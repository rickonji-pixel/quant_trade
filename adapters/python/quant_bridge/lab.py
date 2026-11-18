"""quant_lab冻结策略到C++订单计划的边界。研究目标、执行价格、交易数量分别提供。"""

from pathlib import Path
from decimal import Decimal
import sys
import time
from .opening_limit import MODEL, validate_opening_quote


def get_order_side(decision, position, available_position):
    """兼容只传 target 的旧计划调用，也接收策略的显式动作。"""
    if "action" in decision:
        side = decision["action"]
        if "target" in decision or side not in ("buy", "sell", "hold"):
            raise ValueError("invalid strategy action")
    else:
        if type(decision.get("target")) is not int or decision["target"] not in (0, 1):
            raise ValueError("invalid strategy target")
        side = "sell" if decision["target"] == 0 else ("hold" if position else "buy")
    return "hold" if side == "sell" and not available_position else side


def make_plan(
    *,
    decision,
    position,
    available_position,
    buy_quantity,
    order_id,
    quote,
    limits,
    now_ns=None,
):
    """把显式动作或持仓目标转成旧定价模式的订单。

    quote必须为raw（未复权）且未过期；研究历史只用于decide，不能充当执行报价。
    数量以股计，price/fee_reserve等金额字段以1/10000元计。不可卖持仓保留到可卖时处理。
    """
    order_side = get_order_side(decision, position, available_position)
    for name, value in [
        ("position", position),
        ("available_position", available_position),
        ("buy_quantity", buy_quantity),
        ("order_id", order_id),
    ]:
        if type(value) is not int or not 0 <= value < (1 << 63):
            raise ValueError(f"invalid {name}")
    if available_position > position or buy_quantity <= 0 or order_id <= 0:
        raise ValueError("invalid plan inputs")
    now_ns = time.time_ns() if now_ns is None else now_ns
    if (
        quote["price_type"] != "raw"
        or type(quote["observed_at_ns"]) is not int
        or type(quote["expires_at_ns"]) is not int
    ):
        raise ValueError("execution quote must be raw and timestamped")
    if not quote["observed_at_ns"] <= now_ns <= quote["expires_at_ns"]:
        raise ValueError("execution quote is stale or in the future")
    if quote.get("execution_model") != MODEL and quote["expires_at_ns"] - quote["observed_at_ns"] > 60_000_000_000:
        raise ValueError("execution quote validity exceeds 60 seconds")
    if type(quote["price"]) is not int or not 0 < quote["price"] < (1 << 63):
        raise ValueError("price must be positive fixed-point int64")
    if order_side == "hold":
        return None
    side = 0 if order_side == "buy" else 1
    quantity = buy_quantity if side == 0 else available_position
    names = (
        "max_order_quantity",
        "max_position",
        "buy_quantity_step",
        "price_tick",
        "fee_reserve",
    )
    values = [limits[n] for n in names]
    if any(type(v) is not int or not 0 <= v < (1 << 63) for v in values):
        raise ValueError("invalid limits")
    if quote.get("execution_model") == MODEL:
        validate_opening_quote(quote, side, limits["price_tick"], now_ns=now_ns)
    return [order_id, side, quantity, quote["price"], *values]


def decide_release(*, lab_repo, workspace, task, release_id, history, account, next_session=False):
    """调用quant_lab公开的冻结加载和受限策略执行接口；不直接exec研究源码。

    load_release会核对冻结材料。Worker在独立进程中执行并限制时间/内存；普通process模式不隔离系统权限。
    该调用不持有富途对象；生产执行研究代码时仍需配置系统沙箱。
    本函数返回策略决策与冻结身份；是否开始交易由独立的运行命令决定。
    """
    repo = Path(lab_repo).resolve()
    sys.path.insert(0, str(repo))
    from core.research import Platform
    from core.sandbox import Worker
    from core.strategy import get_account_snapshot, validate_decision

    if not isinstance(account, list) or len(account) != 5 or any(
        type(value) is not int or not 0 <= value < (1 << 63) for value in account
    ):
        raise ValueError("invalid account snapshot")
    cash, reserved_cash, position, available, reserved_position = account
    if reserved_cash > cash or available + reserved_position > position:
        raise ValueError("invalid account reservations")
    snapshot = get_account_snapshot(
        position, Decimal(cash - reserved_cash).scaleb(-4), position if next_session else available
    )
    loaded = Platform(Path(workspace)).dispatch(
        task, "load_release", release_id=release_id
    )
    if loaded.get("status") != "loaded":
        raise ValueError("release was not loaded")
    package = loaded["release"]
    params = package["candidate"]["params"]
    frozen_input = package["candidate"]["input"]
    limits = frozen_input.get("limits", {"seconds": 5, "memory_mb": 256, "output_bytes": 262144})
    if next_session:
        import json
        import subprocess
        from core.records import verify_platform
        directory = verify_platform(Path(workspace), frozen_input["platform"])
        if frozen_input.get("random_policy") != "fresh_process_per_decision_date_v1":
            raise ValueError("旧冻结策略缺少逐日独立决策契约，须在新实验中重算、评审")
        request = dict(source=loaded["source"], limits=limits, scratch=str(Path(workspace).resolve()),
                       seed=frozen_input["seed"], execution_mode=frozen_input.get("execution_mode", "process"),
                       history=history, account=account, params=params)
        command = [sys.executable, "-I", "-B", "-c",
                   "import sys; sys.path.insert(0, sys.argv[1]); from core.daily_policy import paper_decision; paper_decision()",
                   str(directory)]
        output = subprocess.run(command, input=json.dumps(request), text=True, capture_output=True)
        if output.returncode:
            raise ValueError("冻结平台执行收盘决策失败：" + output.stderr[-2000:])
        decision = validate_decision(json.loads(output.stdout))
    else:
        with Worker(
            loaded["source"],
            "strategy",
            limits,
            Path(workspace),
            seed=frozen_input["seed"],
            execution_mode=frozen_input.get("execution_mode", "process"),
        ) as worker:
            decision = validate_decision(worker.decide(history, snapshot, params))
    return {
        "decision": decision,
        "release_id": release_id,
        "task": task,
        "symbol": frozen_input["scope"]["symbol"],
        "rules": frozen_input.get("rules", {}),
        "backtest_engine": frozen_input.get("backtest_engine"),
    }
