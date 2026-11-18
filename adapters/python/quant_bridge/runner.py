"""交易服务内部的 Python 券商辅助进程；由 C++ 启动，不负责启动 C++ 或 quant_lab。"""

import argparse
import fcntl
import json
import os
from pathlib import Path
import select
import socket
import time
from .protocol import Kind, Decoder, encode
from .journal import Journal
from .stub_broker import DelayedStubBroker
from .replay_broker import ReplayBroker
from .futu_adapter import FutuAdapter
from .opening_limit import MODEL, validate_opening_quote
from .opening_execution import MODEL as BOOK_MODEL, WINDOW_MODEL, validate_quote, window


class DemoAdapter:
    """离线合同实现：每单分两次成交，费用为明确的模拟数据0，帮助调试跨语言链路。"""

    def __init__(self):
        self.pending = []

    def submit(self, order):
        half = max(1, order["quantity"] // 2)
        self.pending.append(
            (
                order["id"],
                half,
                half * order["price"],
                0,
                int(half == order["quantity"]),
            )
        )
        if half < order["quantity"]:
            self.pending.append(
                (
                    order["id"],
                    order["quantity"],
                    order["quantity"] * order["price"],
                    0,
                    1,
                )
            )
        return f"demo-{order['id']}"

    def get_reports(self):
        reports = self.pending
        self.pending = []
        return reports

    def cancel_order(self, order_id):
        # 离线演示的待回报已经是确定的成交事实；取消只返回已有累计终态，不撤回成交。
        pass

    def close(self):
        pass


def validate_config(config):
    """启动前检查整批输入，避免Python发一半计划后才发现后半批字段错误。"""
    if type(config["execution_id"]) is not int or not 0 < config["execution_id"] < (
        1 << 63
    ):
        raise ValueError("invalid execution_id")
    if not isinstance(config["symbol"], str) or not config["symbol"]:
        raise ValueError("symbol required")
    account = config["account"]
    plans = config["plans"]
    if (
        not isinstance(account, list)
        or len(account) != 5
        or any(type(x) is not int or not 0 <= x < (1 << 63) for x in account)
    ):
        raise ValueError("invalid account")
    cash, reserved, position, available, reserved_position = account
    if reserved or reserved_position or available > position:
        raise ValueError("initial account must be idle")
    if not isinstance(plans, list) or len(plans) > 64:
        raise ValueError("at most 64 plans per batch")
    last = 0
    for plan in plans:
        if not isinstance(plan, list) or len(plan) != 9:
            raise ValueError("each plan requires 9 integers")
        encode(Kind.PLAN, plan)
        if plan[0] <= last or plan[1] not in (0, 1):
            raise ValueError("plan IDs must increase; side is 0/1")
        last = plan[0]
    encode(Kind.HELLO, [config["execution_id"], *account, len(plans)])
    return config


def serve(
    *,
    fd,
    database,
    journal_path,
    config,
    adapter,
    poll_interval=0.01,
    resume=False,
    config_path=None,
):
    """只接 C++ Submit、调用SDK、回传Report，整个进程持续运行到C++停止。

    durable journal 在调用 SDK 前写 attempting；超时/断线绝不重新调用 place_order。
    决策服务断线不会关闭此连接；真正的券商连接失败才让交易服务停止并核对。
    """
    validate_config(config)
    if Path(database).exists() != resume:
        raise ValueError(
            "new run requires new database; resumed run requires existing database and --resume"
        )
    # 先锁适配器账本，防止两进程同时外发；C++还会独立锁自己的数据库。
    lock = open(str(journal_path) + ".lock", "a+")
    try:
        fcntl.flock(lock, fcntl.LOCK_EX | fcntl.LOCK_NB)
    except BaseException:
        lock.close()
        raise
    journal = None
    parent = None
    try:
        journal = Journal(journal_path, config["execution_id"], config["symbol"])
        previous = journal.get_submissions()
        if previous and not resume:
            raise ValueError("adapter journal contains orders; use recovery first")
        if any(item["state"] != "terminal" for item in previous):
            # 异常重启可先由cpp_recover完成核对；这里要求每个旧请求都已有本地终态，
            # C++直接检查当前账户和订单表；适配器日志本身不能替代本地订单记账。
            if not resume:
                raise ValueError("adapter has unresolved submissions; reconcile first")
            import sqlite3

            with sqlite3.connect(
                Path(database).resolve().as_uri() + "?mode=ro", uri=True
            ) as check:
                latest = check.execute(
                    "SELECT reserved_cash,reserved_position FROM account_current WHERE singleton=1"
                ).fetchone()
                if latest != (0, 0):
                    raise ValueError("C++ current account has unresolved reservations")
                for item in previous:
                    order = json.loads(item["payload"])
                    row = check.execute(
                        "SELECT done,quantity,limit_price,side FROM orders WHERE order_id=?",
                        (order["id"],),
                    ).fetchone()
                    if row != (1, order["quantity"], order["price"], order["side"]):
                        raise ValueError(
                            "old submission has no matching recovered terminal order"
                        )
        identity_path = Path(str(database) + ".identity.json")
        broker_mode = "demo"
        if isinstance(adapter, FutuAdapter):
            broker_mode = "futu"
        elif isinstance(adapter, DelayedStubBroker):
            broker_mode = "stub"
        elif isinstance(adapter, ReplayBroker):
            broker_mode = "replay"
        from .client import broker_binding, binding_fields
        actual_binding = None
        if isinstance(adapter, FutuAdapter):
            actual_binding = broker_binding(dict(environment=adapter.environment, broker_account_id=adapter.account_id))
            if "broker_account_id" in config and broker_binding(config) != actual_binding:
                raise ValueError("配置与券商已核对的账户身份不一致")
        wire = binding_fields(actual_binding, config["symbol"]) if actual_binding else []
        identity = {
            "execution_id": config["execution_id"],
            "symbol": config["symbol"],
            "broker_mode": broker_mode,
            "broker_account_id": (
                adapter.account_id if isinstance(adapter, FutuAdapter) else 0
            ),
            "journal": str(Path(journal_path).resolve()),
        }
        if actual_binding:
            identity["environment"] = actual_binding["environment"]
        if resume:
            saved_identity = json.loads(identity_path.read_text())
            if saved_identity != identity:
                legacy = {k: v for k, v in identity.items() if k != "environment"}
                if not actual_binding or saved_identity != legacy or broker_binding(config) != actual_binding:
                    raise ValueError("execution identity changed")
                # 旧记录身份字段、显式环境配置和券商查询全部对上后才升级。
                import tempfile
                with tempfile.NamedTemporaryFile(mode="w", dir=identity_path.parent, delete=False) as replacement:
                    json.dump(identity, replacement)
                    replacement.flush()
                    os.fsync(replacement.fileno())
                os.replace(replacement.name, identity_path)
        else:
            with identity_path.open("x") as identity_file:
                json.dump(identity, identity_file)
                identity_file.flush()
                os.fsync(identity_file.fileno())

        parent = socket.socket(fileno=fd)
        parent.setblocking(False)
        outgoing = bytearray(
            encode(Kind.HELLO, [config["execution_id"], *config["account"], *wire])
        )
        decoder = Decoder()
        next_poll = 0.0
        failed = False
        finished = None

        def queue(kind, values):
            packet = encode(kind, values)
            if len(outgoing) + len(packet) > 80 * 128:
                raise RuntimeError("broker output full; retain journals and reconcile")
            outgoing.extend(packet)

        while finished is None:
            # 木桩按预定终态时刻唤醒；真实券商仍沿用自己的查询频率。
            wait = 0.01
            if isinstance(adapter, DelayedStubBroker):
                due = adapter.get_next_report_wait()
                if due is not None:
                    wait = min(wait, due)
            readable, writable, _ = select.select(
                [parent], [parent] if outgoing else [], [], wait
            )
            if writable:
                try:
                    sent = parent.send(outgoing)
                    if sent == 0:
                        raise ConnectionError("C++ socket closed")
                    del outgoing[:sent]
                except BlockingIOError:
                    pass
            if readable:
                try:
                    chunk = parent.recv(80 * 64)
                except BlockingIOError:
                    chunk = None
                if chunk == b"":
                    decoder.finish()
                    raise ConnectionError(
                        "trading process disconnected; retain journals"
                    )
                for kind, values in decoder.feed(chunk or b""):
                    if kind == Kind.FINISHED:
                        finished = list(values)
                        break
                    if kind == Kind.CANCEL_SUBMIT and not failed:
                        try:
                            if values[0] <= 0 or any(values[1:]):
                                raise ValueError("invalid cancellation frame")
                            if journal.begin_cancel(values[0]):
                                adapter.cancel_order(values[0])
                                journal.confirm_cancel_request(values[0])
                        except Exception as exc:
                            failed = True
                            queue(Kind.FAILURE, [4])
                            print(f"撤单结果需核对：{values[0]}: {exc}", flush=True)
                        continue
                    if kind != Kind.SUBMIT or failed:
                        failed = True
                        queue(Kind.FAILURE, [2])
                        break
                    order_id, side, quantity, price, *padding = values
                    if (
                        any(padding)
                        or order_id <= 0
                        or side not in (0, 1)
                        or quantity <= 0
                        or price <= 0
                    ):
                        failed = True
                        queue(Kind.FAILURE, [2])
                        break
                    order = dict(id=order_id, side=side, quantity=quantity, price=price)
                    try:
                        if isinstance(adapter, DelayedStubBroker):
                            adapter.observe_received(order_id)
                        journal.begin_submission(order)
                        if isinstance(adapter, FutuAdapter):
                            # 常驻后不能使用启动时的一份旧报价。每次发送读取原子更新的配置文件，
                            # 确认这是本单价格的有效原始报价；过期就停止核对，不带旧价直接下单。
                            latest = (
                                json.loads(Path(config_path).read_text())
                                if config_path
                                else config
                            )
                            quote = latest.get("quote", {})
                            if quote.get("execution_model") in (BOOK_MODEL, WINDOW_MODEL):
                                try:
                                    if broker_binding(quote.get("broker", {})) != actual_binding:
                                        raise ValueError("委托所属券商环境或账户不匹配")
                                    validate_quote(quote, order, now_ns=time.time_ns())
                                except ValueError:
                                    # SDK尚未被调用，明确零成交关闭，不能把已过期报价继续外发。
                                    report = (order_id, 0, 0, 0, 1)
                                    journal.record_report(report)
                                    queue(Kind.REPORT, report)
                                    continue
                                journal.set_deadline(
                                    order_id, window(quote["trading_day"], quote["execution_model"])[1]
                                )
                            if quote.get("execution_model") == MODEL:
                                validate_opening_quote(
                                    quote, side, quote.get("price_tick")
                                )
                            if (
                                latest["execution_id"] != config["execution_id"]
                                or latest["symbol"] != config["symbol"]
                                or quote.get("symbol") != config["symbol"]
                                or quote.get("price_type") != "raw"
                                or type(quote.get("expires_at_ns")) is not int
                                or time.time_ns() > quote["expires_at_ns"]
                                or quote.get("price") != price
                            ):
                                raise ValueError(
                                    "current execution quote missing, expired or price differs"
                                )
                        broker_id = adapter.submit(order)
                        journal.record_outcome(order_id, "accepted", broker_id)
                    except Exception as exc:
                        failed = True
                        queue(Kind.FAILURE, [1])
                        print(f"券商提交结果需核对：{order_id}: {exc}", flush=True)
                        break
            if not failed and finished is None:
                try:
                    # 决策进程断线/退出也不延长DAY订单执行窗口。辅助进程独立到时撤单。
                    for order_id in journal.get_due_cancellations(time.time_ns()):
                        if journal.begin_cancel(order_id):
                            adapter.cancel_order(order_id)
                            journal.confirm_cancel_request(order_id)
                except Exception as exc:
                    failed = True
                    queue(Kind.FAILURE, [4])
                    print(f"截止撤单需核对：{exc}", flush=True)
            now = time.monotonic()
            if (
                not failed
                and finished is None
                and (isinstance(adapter, DelayedStubBroker) or now >= next_poll)
            ):
                try:
                    for report in adapter.get_reports():
                        journal.record_report(report)
                        queue(Kind.REPORT, report)
                except Exception as exc:
                    failed = True
                    queue(Kind.FAILURE, [3])
                    print(f"券商回报需核对：{exc}", flush=True)
                next_poll = now + poll_interval
        return {"finished": finished, "submissions": journal.get_submissions()}
    finally:
        if parent:
            parent.close()
        if journal:
            journal.close()
        lock.close()
        adapter.close()


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--fd", type=int, required=True)
    parser.add_argument("--mode", choices=("demo", "stub", "replay", "futu"), required=True)
    parser.add_argument("--database", type=Path, required=True)
    parser.add_argument("--journal", type=Path, required=True)
    parser.add_argument("--config", type=Path, required=True)
    parser.add_argument("--resume", action="store_true")
    parser.add_argument("--account-id", type=int)
    parser.add_argument("--receipts", type=Path)
    args = parser.parse_args()
    config = json.loads(args.config.read_text())
    # 富途模式从券商读取账户；配置文件不再充当第二份必须手动同步的余额。
    if args.mode == "futu":
        config.setdefault("account", [0, 0, 0, 0, 0])
    config = validate_config(config)
    if config["plans"]:
        parser.error(
            "broker config plans must be empty; send plans through decision socket"
        )
    if args.mode == "replay":
        if args.resume or args.account_id is not None or args.receipts is not None:
            parser.error("replay requires a fresh offline account")
        adapter = ReplayBroker(config["replay_socket"])
        interval = 0.01
    elif args.mode in ("demo", "stub"):
        adapter = (
            DelayedStubBroker(config.get("stub", {}))
            if args.mode == "stub"
            else DemoAdapter()
        )
        if args.resume:
            import sqlite3

            with sqlite3.connect(
                args.database.resolve().as_uri() + "?mode=ro", uri=True
            ) as db:
                row = db.execute(
                    "SELECT cash,reserved_cash,position,available_position,reserved_position FROM account_current WHERE singleton=1"
                ).fetchone()
                if row is None:
                    raise ValueError("stored account missing")
                config["account"] = list(row)
        interval = 0.01
    else:
        if not args.account_id:
            parser.error("explicit account ID required")
        adapter = FutuAdapter(
            execution_id=config["execution_id"],
            symbol=config["symbol"],
            account_id=args.account_id,
            receipts=args.receipts,
            environment=config.get("environment", "SIMULATE"),
            host=config.get("opend_host", "127.0.0.1"),
            port=config.get("opend_port", 11111),
        )
        try:
            config["account"] = adapter.get_account()
        except BaseException:
            adapter.close()
            raise
        interval = 3.1
    serve(
        fd=args.fd,
        database=args.database,
        journal_path=args.journal,
        config=config,
        adapter=adapter,
        poll_interval=interval,
        resume=args.resume,
        config_path=args.config,
    )


if __name__ == "__main__":
    main()
