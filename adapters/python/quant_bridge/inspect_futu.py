"""读取富途账户，或把订单日志与外部订单核对；不会自动下单或重发。"""

import argparse
import json
import sqlite3
from pathlib import Path
from contextlib import ExitStack
from .futu_adapter import FutuAdapter, records, TERMINAL, integer, scaled
from .recovery import export_evidence


def reconcile(adapter, submissions, rows):
    """按唯一remark查找，再与已持久化的broker_id交叉核对；查不到/查到多条都保留未知。

    该函数从不调用submit。它只把已匹配外部订单放入适配器，用同一费用凭据规则取终态。
    """
    unresolved = []
    for item in submissions:
        order = json.loads(item["payload"])
        remark = f"qt:{adapter.execution_id}:{order['id']}"
        matches = [row for row in rows if str(row.get("remark", "")) == remark]
        if len(matches) != 1:
            unresolved.append(
                {"order_id": order["id"], "reason": "未找到唯一的券商订单，不能重发"}
            )
            continue
        row = matches[0]
        broker_id = str(row["order_id"])
        if item.get("broker_id") and item["broker_id"] != broker_id:
            raise ValueError("persisted broker ID conflicts with remark lookup")
        if (
            row["code"] != adapter.code
            or integer(row["qty"], "qty") != order["quantity"]
            or str(row["trd_side"]) != ("BUY" if order["side"] == 0 else "SELL")
            or scaled(row["price"]) != order["price"]
        ):
            raise ValueError("recovery matched order has different terms")
        adapter.orders[order["id"]] = {
            **order,
            "broker_id": broker_id,
            "remark": remark,
        }
    reports = adapter.get_reports(rows)
    for order_id in adapter.orders:
        unresolved.append(
            {"order_id": order_id, "reason": "订单尚未结束，或缺少最终金额/费用凭据"}
        )
    return reports, unresolved


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--symbol", required=True)
    parser.add_argument("--account-id", required=True, type=int)
    parser.add_argument("--execution-id", required=True, type=int)
    parser.add_argument("--journal", type=Path)
    parser.add_argument("--receipts", type=Path)
    parser.add_argument("--core-db", type=Path, help="C++账本；导出证据时必填")
    parser.add_argument("--start", help="跨日核对历史订单时提供YYYY-MM-DD")
    parser.add_argument("--end", help="跨日核对历史订单时提供YYYY-MM-DD")
    parser.add_argument(
        "--output", type=Path, help="写出完整的恢复证据，不提供则仅打印"
    )
    parser.add_argument("--environment",choices=("SIMULATE","REAL"),default="SIMULATE")
    args = parser.parse_args()
    if args.output and not args.core_db:
        parser.error("--output requires --core-db")
    adapter = FutuAdapter(
        execution_id=args.execution_id,
        symbol=args.symbol,
        account_id=args.account_id,
        receipts=args.receipts,
        environment=args.environment,
    )
    try:
        if not args.journal:
            if args.output:
                parser.error("--output requires --journal")
            print(
                json.dumps(
                    {
                        "execution_id": args.execution_id,
                        "symbol": args.symbol,
                        "account": adapter.get_account(),
                    },
                    ensure_ascii=False,
                    indent=2,
                )
            )
            return
        # 只读URI，不修改适配器日志。运行中的进程持有同名锁，核对工具也要先取得它。
        import fcntl

        with ExitStack() as resources:
            lock = resources.enter_context(open(str(args.journal) + ".lock", "a+"))
            fcntl.flock(lock, fcntl.LOCK_EX | fcntl.LOCK_NB)
            active_ids = None
            if args.core_db:
                core_lock = resources.enter_context(
                    open(str(args.core_db) + ".lock", "a+")
                )
                fcntl.flock(core_lock, fcntl.LOCK_EX | fcntl.LOCK_NB)
                core = sqlite3.connect(
                    args.core_db.resolve().as_uri() + "?mode=ro", uri=True
                )
                try:
                    if core.execute(
                        "SELECT execution_id FROM execution_context WHERE singleton=1"
                    ).fetchone() != (args.execution_id,):
                        raise ValueError("C++ execution identity differs")
                    active_ids = {
                        row[0]
                        for row in core.execute(
                            "SELECT order_id FROM orders WHERE done=0"
                        )
                    }
                finally:
                    core.close()
            connection = sqlite3.connect(
                args.journal.resolve().as_uri() + "?mode=ro", uri=True
            )
            try:
                connection.row_factory = sqlite3.Row
                identity = connection.execute(
                    "SELECT execution_id,symbol FROM identity"
                ).fetchall()
                if [tuple(x) for x in identity] != [(args.execution_id, args.symbol)]:
                    raise ValueError("journal identity mismatch")
                submissions = [
                    dict(row)
                    for row in connection.execute(
                        "SELECT * FROM submissions ORDER BY order_id"
                    )
                ]
            finally:
                connection.close()
            # 所有外发都先写本账本；同时持有两进程锁后，缺少外发意图才可认定从未提交。
            never_submitted = []
            if active_ids is not None:
                journal_ids = {item["order_id"] for item in submissions}
                never_submitted = sorted(active_ids - journal_ids)
                submissions = [
                    item for item in submissions if item["order_id"] in active_ids
                ]
            rows = adapter.get_orders()
            if bool(args.start) != bool(args.end):
                parser.error("--start and --end must be supplied together")
            if args.start:
                historical = records(
                    adapter._ok(
                        adapter.context.history_order_list_query(
                            start=args.start, end=args.end, **adapter._args()
                        )
                    )
                )
                by_id = {str(row["order_id"]): row for row in historical}
                by_id.update({str(row["order_id"]): row for row in rows})
                rows = list(by_id.values())
            reports, unresolved = reconcile(adapter, submissions, rows)
            document = {
                "execution_id": args.execution_id,
                "reports": reports,
                "never_submitted": never_submitted,
                "unresolved": unresolved,
                "confirmed": False,
            }
            if not unresolved:
                document["account"] = adapter.get_account()
                document["confirmed"] = True
                if args.output:
                    export_evidence(document, args.output)
            elif args.output:
                raise ValueError(f"核对尚未完成：{unresolved}")
            print(json.dumps(document, ensure_ascii=False, indent=2))
    finally:
        adapter.close()


if __name__ == "__main__":
    main()
