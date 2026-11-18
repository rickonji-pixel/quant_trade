"""加载quant_lab冻结策略，输出一批可交给C++的交易计划；本命令不下单。"""

import argparse
import json
import os
import tempfile
from pathlib import Path
from .lab import decide_release, get_order_side, make_plan
from .runner import validate_config
from .client import broker_binding
from .opening_limit import MODEL, make_opening_quote
from .opening_execution import MODEL as BOOK_MODEL, WINDOW_MODEL, validate_intent


def publish_broker_quote(path, config):
    """先同步券商外发检查使用的报价，再发布计划，避免同一限价要手工改两份。

    仅改相同执行单元的quote；账户、模式等启动配置保留原样。写临时文件后原子替换，
    辅助进程不会读到半份JSON；失败则本次计划不会发布给决策发送服务。
    """
    path = Path(path)
    broker = json.loads(path.read_text())
    if (
        broker.get("execution_id") != config["execution_id"]
        or broker.get("symbol") != config["symbol"]
    ):
        raise ValueError("broker config execution identity differs")
    broker["quote"] = config["quote"]
    fd, temporary = tempfile.mkstemp(prefix=".quote-", dir=path.parent)
    try:
        with os.fdopen(fd, "w") as output:
            json.dump(broker, output, ensure_ascii=False, indent=2)
            output.flush()
            os.fsync(output.fileno())
        os.chmod(temporary, path.stat().st_mode)
        os.replace(temporary, path)
    finally:
        if os.path.exists(temporary):
            os.unlink(temporary)


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--lab-repo", required=True, type=Path)
    parser.add_argument("--workspace", required=True, type=Path)
    parser.add_argument("--task", required=True)
    parser.add_argument("--release", required=True)
    parser.add_argument(
        "--input",
        required=True,
        type=Path,
        help="history、quote、account、limits和数量配置",
    )
    parser.add_argument("--output", required=True, type=Path)
    parser.add_argument(
        "--broker-config", type=Path, help="同步更新交易服务的配置quote，再发布计划"
    )
    parser.add_argument(
        "--execution-model",
        choices=(WINDOW_MODEL, BOOK_MODEL, MODEL, "provided_limit"),
        default=WINDOW_MODEL,
        help="默认生成次日半小时固定限价意图；opening_service读取正式开盘价定价",
    )
    parser.add_argument(
        "--opening-offset-ticks",
        type=int,
        default=3,
        help="买入加/卖出减多少个最小价位，默认3",
    )
    parser.add_argument("--socket", type=Path, help="用 C++ 服务确认的账户作决策，替代输入文件中的账户")
    parser.add_argument("--paper", action="store_true", help="要求使用模拟账户配置和 C++ 评审的冻结策略")
    args = parser.parse_args()
    print(json.dumps(publish(args, json.loads(args.input.read_text())), ensure_ascii=False))


def publish(args, request):
    if args.output.exists():
        raise FileExistsError("已发布的计划文件不能覆盖")
    binding_account = None
    if args.broker_config and args.execution_model in (BOOK_MODEL, WINDOW_MODEL):
        binding_account = broker_binding(json.loads(args.broker_config.read_text()))
    if args.paper:
        if args.socket is None or args.broker_config is None or args.execution_model != WINDOW_MODEL:
            raise ValueError("模拟盘须指定交易服务、模拟配置及半小时模型")
        broker = json.loads(args.broker_config.read_text())
        if (broker.get("environment", "SIMULATE"), broker["execution_id"], broker["symbol"]) != (
                "SIMULATE", request["execution_id"], request["symbol"]):
            raise ValueError("模拟盘配置环境、执行单元或股票不符")
    if args.socket is not None:
        from .client import DecisionClient
        client = DecisionClient(str(args.socket) + ".account" if binding_account else args.socket, request["execution_id"],
                                binding=binding_account, symbol=request["symbol"])
        try:
            snapshot = client.connect()
            if snapshot[8] != 0:
                raise ValueError("服务未就绪或有未完订单，不能按此账户生成新意图")
            account = list(snapshot[1:6])
        finally:
            client.close()
    else:
        account = request["account"]
    if args.opening_offset_ticks < 0:
        raise ValueError("opening-offset-ticks must be non-negative")
    if args.execution_model in (MODEL, BOOK_MODEL, WINDOW_MODEL):
        # 这里沿用前一天收盘产生的决策口径：策略不能看到执行日尚未结束的日线。
        trading_day = (
            request["trading_day"]
            if args.execution_model in (BOOK_MODEL, WINDOW_MODEL)
            else request["quote"]["trading_day"]
        )
        if any(row["date"] >= trading_day for row in request["history"]):
            raise ValueError("策略历史只能包含执行日前已经结束的交易日")
    result = decide_release(
        lab_repo=args.lab_repo,
        workspace=args.workspace,
        task=args.task,
        release_id=args.release,
        history=request["history"],
        account=account,
        next_session=args.execution_model == WINDOW_MODEL,
    )
    if result["symbol"] != request["symbol"]:
        raise ValueError("strategy/execution symbols differ")
    binding = result.get("backtest_engine")
    if args.paper and not binding:
        raise ValueError("此冻结策略缺少 C++ 回测记录，须先用研究平台重新评审")
    if binding and result["rules"]["model"] != args.execution_model:
        raise ValueError("模拟执行模型和冻结策略的回测模型不符")
    decision = result["decision"]
    next_session = args.execution_model == WINDOW_MODEL
    order_side = get_order_side(decision, account[2], account[2] if next_session else account[3])
    if args.execution_model in (BOOK_MODEL, WINDOW_MODEL):
        if order_side == "hold":
            return {"side": "hold", "release": args.release, "published": False}
        side = 0 if order_side == "buy" else 1
        # 盘前仅保存方向/数量上限，不填写未来才知道的卖一价。
        config = dict(
            kind="opening_intent",
            execution_model=args.execution_model,
            execution_id=request["execution_id"],
            intent_id=request["order_id"],
            symbol=request["symbol"],
            trading_day=request["trading_day"],
            side=side,
            quantity=request.get("buy_quantity", 0) if side == 0 else (account[2] if next_session else account[3]),
            limits=request["limits"],
            source=result,
        )
        if binding_account:
            config["broker"] = binding_account
        if decision.get("action") == "buy":
            config["allow_existing_position"] = True
        if args.execution_model == WINDOW_MODEL:
            config["daily_limits"] = request["daily_limits"]
            if binding:
                from decimal import Decimal
                rules = result["rules"]
                if (rules["lot_size"] != request["limits"]["buy_quantity_step"] or
                    Decimal(rules["price_tick"]) * 10000 != request["limits"]["price_tick"]):
                    raise ValueError("交易单位或价格档位与冻结策略不一致")
                config["policy"] = {"max_chase_rate": int(Decimal(rules["max_chase"]) * 100_000_000)}
        validate_intent(config)
    else:
        if (
            result["symbol"] != request["symbol"]
            or request["quote"]["symbol"] != request["symbol"]
        ):
            raise ValueError("strategy/quote/execution symbols differ")
        quote = request["quote"]
        plan = None
        if order_side != "hold":
            if args.execution_model == MODEL:
                quote = make_opening_quote(
                    quote,
                    0 if order_side == "buy" else 1,
                    request["limits"]["price_tick"],
                    args.opening_offset_ticks,
                )
            plan = make_plan(
                decision=decision,
                position=account[2],
                available_position=account[3],
                buy_quantity=request["buy_quantity"],
                order_id=request["order_id"],
                quote=quote,
                limits=request["limits"],
            )
        config = {
            "execution_id": request["execution_id"],
            "symbol": request["symbol"],
            "account": account,
            "plans": [] if plan is None else [plan],
            "source": result,
            "quote": quote,
        }
        validate_config(config)
        if args.broker_config and plan is not None:
            publish_broker_quote(args.broker_config, config)
    # 同目录临时文件写完并fsync后，再原子发布；发送服务不会读到半份JSON。
    fd, temporary = tempfile.mkstemp(prefix=".plan-", dir=args.output.parent)
    try:
        with os.fdopen(fd, "w") as output:
            json.dump(config, output, ensure_ascii=False, indent=2)
            output.flush()
            os.fsync(output.fileno())
        os.link(temporary, args.output)  # 目标已存在则失败，不覆盖已发布计划
    finally:
        os.unlink(temporary)
    return {"side": order_side, "release": args.release, "published": True, "output": str(args.output)}


if __name__ == "__main__":
    main()
