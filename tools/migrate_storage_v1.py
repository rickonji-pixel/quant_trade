#!/usr/bin/env python3
"""停机后将旧版流水库一次性迁移为当前账户/订单表。正常启动不运行此工具。

先通过SQLite backup保留完整旧库，再在一个事务中迁移。不会连接券商或发送订单。
旧格式没有每单预留字段：这里只把相邻快照的预留变化归到当次订单，
不重跑prepare_order/成交计算，也不把推导结果当成券商已确认。
"""
import argparse
import fcntl
import os
from pathlib import Path
import sqlite3

APP_ID = 0x51545244
ACCOUNT_SQL = """CREATE TABLE account_current(
 singleton INTEGER PRIMARY KEY CHECK(singleton=1),sequence INTEGER NOT NULL,
 cash INTEGER NOT NULL,reserved_cash INTEGER NOT NULL,position INTEGER NOT NULL,
 available_position INTEGER NOT NULL,reserved_position INTEGER NOT NULL,max_order_id INTEGER NOT NULL) STRICT"""
ORDERS_SQL = """CREATE TABLE orders(
 order_id INTEGER PRIMARY KEY,quantity INTEGER NOT NULL,limit_price INTEGER NOT NULL,
 filled_quantity INTEGER NOT NULL,filled_amount INTEGER NOT NULL,fee INTEGER NOT NULL,
 side INTEGER NOT NULL,done INTEGER NOT NULL,reserved_cash INTEGER NOT NULL,
 reserved_position INTEGER NOT NULL,last_sequence INTEGER NOT NULL,purpose INTEGER NOT NULL) STRICT"""


def migrate(path, backup=None):
    path = Path(path).resolve()
    if not path.is_file():
        raise ValueError("existing database required")
    backup = Path(backup).resolve() if backup else Path(str(path) + ".v1-backup")
    if backup == path:
        raise ValueError("backup cannot replace source")
    with open(str(path) + ".lock", "a+") as lock:
        fcntl.flock(lock, fcntl.LOCK_EX | fcntl.LOCK_NB)
        db = sqlite3.connect(path.as_uri() + "?mode=rw", uri=True, isolation_level=None)
        try:
            version = db.execute("PRAGMA user_version").fetchone()[0]
            if db.execute("PRAGMA application_id").fetchone()[0] != APP_ID:
                raise ValueError("not a quant_trade database")
            if version == 2:
                return {"changed": False, "version": 2}
            if version != 1:
                raise ValueError("unsupported source format")
            # x创建保证不会覆盖已有备份；backup包含WAL内已提交的数据。
            fd = os.open(backup, os.O_CREAT | os.O_EXCL | os.O_WRONLY, 0o600)
            os.close(fd)
            copied = sqlite3.connect(backup)
            try:
                db.backup(copied)
            finally:
                copied.close()
            db.execute("BEGIN IMMEDIATE")
            try:
                for name in (
                    "order_reserved_cash",
                    "order_reserved_position",
                    "max_order_id",
                ):
                    db.execute(
                        f"ALTER TABLE records ADD COLUMN {name} INTEGER NOT NULL DEFAULT 0"
                    )
                db.execute(ACCOUNT_SQL)
                db.execute(ORDERS_SQL)
                db.execute(
                    "CREATE INDEX orders_active ON orders(order_id) WHERE done=0"
                )
                orders = {}
                last = None
                maximum_id = 0
                expected_sequence = 0
                db.row_factory = sqlite3.Row
                for row in db.execute("SELECT * FROM records ORDER BY sequence"):
                    if row["sequence"] != expected_sequence:
                        raise ValueError("legacy sequence gap")
                    expected_sequence += 1
                    if any(type(row[name]) is not int for name in row.keys()):
                        raise ValueError("noninteger legacy field")
                    if last is None:
                        if (
                            row["purpose"] != 0
                            or row["order_id"] != 0
                            or row["reserved_cash"]
                            or row["reserved_position"]
                        ):
                            raise ValueError("invalid initial account")
                    if (
                        row["cash"] < 0
                        or not 0 <= row["reserved_cash"] <= row["cash"]
                        or row["position"] < 0
                        or row["available_position"] < 0
                        or row["reserved_position"] < 0
                        or row["available_position"] + row["reserved_position"]
                        > row["position"]
                    ):
                        raise ValueError("invalid legacy account")
                    own_cash = own_position = 0
                    purpose = row["purpose"]
                    oid = row["order_id"]
                    if purpose in (1, 2):
                        if last is None or oid <= 0:
                            raise ValueError("order without initial account")
                        prior = orders.get(oid)
                        if (
                            purpose == 1 and (prior is not None or oid <= maximum_id)
                        ) or (purpose == 2 and prior is None):
                            raise ValueError("invalid legacy order sequence")
                        own_cash = (
                            (prior[8] if prior else 0)
                            + row["reserved_cash"]
                            - last["reserved_cash"]
                        )
                        own_position = (
                            (prior[9] if prior else 0)
                            + row["reserved_position"]
                            - last["reserved_position"]
                        )
                        if (
                            row["quantity"] <= 0
                            or row["limit_price"] <= 0
                            or not 0 <= row["filled_quantity"] <= row["quantity"]
                            or row["side"] not in (0, 1)
                            or row["done"] not in (0, 1)
                            or own_cash < 0
                            or own_position < 0
                        ):
                            raise ValueError("invalid legacy order")
                        if row["done"] and (own_cash or own_position):
                            raise ValueError("terminal order retains reserve")
                        orders[oid] = (
                            oid,
                            row["quantity"],
                            row["limit_price"],
                            row["filled_quantity"],
                            row["filled_amount"],
                            row["fee"],
                            row["side"],
                            row["done"],
                            own_cash,
                            own_position,
                            row["sequence"],
                            purpose,
                        )
                        maximum_id = max(maximum_id, oid)
                    elif purpose != 0:
                        raise ValueError("unknown legacy purpose")
                    db.execute(
                        "UPDATE records SET order_reserved_cash=?,order_reserved_position=?,max_order_id=? WHERE sequence=?",
                        (own_cash, own_position, maximum_id, row["sequence"]),
                    )
                    last = dict(row)
                if last:
                    if (
                        sum(o[8] for o in orders.values()) != last["reserved_cash"]
                        or sum(o[9] for o in orders.values())
                        != last["reserved_position"]
                    ):
                        raise ValueError("legacy reservation totals disagree")
                    db.execute(
                        "INSERT INTO account_current VALUES(1,?,?,?,?,?,?,?)",
                        (
                            last["sequence"],
                            last["cash"],
                            last["reserved_cash"],
                            last["position"],
                            last["available_position"],
                            last["reserved_position"],
                            maximum_id,
                        ),
                    )
                db.executemany(
                    "INSERT INTO orders VALUES(?,?,?,?,?,?,?,?,?,?,?,?)",
                    orders.values(),
                )
                db.execute("PRAGMA user_version=2")
                db.execute("COMMIT")
            except BaseException:
                db.execute("ROLLBACK")
                raise
            return {
                "changed": True,
                "version": 2,
                "orders": len(orders),
                "backup": str(backup),
            }
        finally:
            db.close()


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("database", type=Path)
    parser.add_argument("--backup", type=Path)
    args = parser.parse_args()
    print(migrate(args.database, args.backup))


if __name__ == "__main__":
    main()
