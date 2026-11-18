"""适配器自己的持久化账本：用于阻止重复外发，不替代C++账户账本。"""

import json
import sqlite3
from pathlib import Path


class Journal:
    def __init__(self, path, execution_id, symbol):
        self.connection = sqlite3.connect(path)
        self.connection.execute("PRAGMA journal_mode=WAL")
        self.connection.execute("PRAGMA synchronous=FULL")
        self.connection.executescript(
            """
          CREATE TABLE IF NOT EXISTS identity(singleton INTEGER PRIMARY KEY CHECK(singleton=1),
              execution_id INTEGER NOT NULL,symbol TEXT NOT NULL);
          CREATE TABLE IF NOT EXISTS submissions(order_id INTEGER PRIMARY KEY,payload TEXT NOT NULL,
              state TEXT NOT NULL,broker_id TEXT,error TEXT);
          CREATE TABLE IF NOT EXISTS reports(sequence INTEGER PRIMARY KEY AUTOINCREMENT,
              order_id INTEGER NOT NULL,payload TEXT NOT NULL);
          CREATE TABLE IF NOT EXISTS deadlines(order_id INTEGER PRIMARY KEY,deadline_ns INTEGER NOT NULL);
          CREATE TABLE IF NOT EXISTS cancellations(order_id INTEGER PRIMARY KEY,state TEXT NOT NULL);
        """
        )
        existing = self.connection.execute(
            "SELECT execution_id,symbol FROM identity"
        ).fetchall()
        if existing and existing != [(execution_id, symbol)]:
            self.connection.close()
            raise ValueError("adapter journal identity differs")
        with self.connection:
            self.connection.execute(
                "INSERT OR IGNORE INTO identity VALUES(1,?,?)", (execution_id, symbol)
            )
        self.execution_id = execution_id

    def begin_submission(self, order):
        """先持久化attempting再调用SDK。重复请求一律拒绝，不把进程重启当作重发理由。"""
        payload = json.dumps(order, sort_keys=True, separators=(",", ":"))
        with self.connection:
            self.connection.execute(
                "INSERT INTO submissions VALUES(?,?, 'attempting',NULL,NULL)",
                (order["id"], payload),
            )

    def record_outcome(self, order_id, state, broker_id=None, error=None):
        with self.connection:
            changed = self.connection.execute(
                "UPDATE submissions SET state=?,broker_id=?,error=? WHERE order_id=?",
                (state, broker_id, error, order_id),
            ).rowcount
            if changed != 1:
                raise ValueError("outcome has no submission")

    def record_report(self, report):
        """同一事务保存原始回报和终态标记，提交成功后调用者才可向C++发送。

        一条回报仍独立提交，不等待其他订单凑批；部分成交不修改提交状态。
        终态更新失败时原始回报也回滚，避免留下两项信息提交了一半的状态。
        """
        with self.connection:
            self.connection.execute(
                "INSERT INTO reports(order_id,payload) VALUES(?,?)",
                (report[0], json.dumps(report)),
            )
            if report[4]:
                self.connection.execute(
                    "UPDATE submissions SET state='terminal' WHERE order_id=?",
                    (report[0],),
                )

    def get_submissions(self):
        self.connection.row_factory = sqlite3.Row
        return [
            dict(r)
            for r in self.connection.execute(
                "SELECT * FROM submissions ORDER BY order_id"
            )
        ]

    def close(self):
        self.connection.close()

    def begin_cancel(self, order_id):
        """撤单也先记意图；重复命令不会再次调用SDK。未知结果留待核对。"""
        row = self.connection.execute(
            "SELECT state FROM submissions WHERE order_id=?", (order_id,)
        ).fetchone()
        if row is None:
            raise ValueError("cancel has no submitted order")
        if row[0] == "terminal":
            return False
        with self.connection:
            return (
                self.connection.execute(
                    "INSERT OR IGNORE INTO cancellations VALUES(?,'attempting')",
                    (order_id,),
                ).rowcount
                == 1
            )

    def confirm_cancel_request(self, order_id):
        with self.connection:
            self.connection.execute(
                "UPDATE cancellations SET state='requested' WHERE order_id=?",
                (order_id,),
            )

    def set_deadline(self, order_id, deadline_ns):
        with self.connection:
            self.connection.execute(
                "INSERT INTO deadlines VALUES(?,?)", (order_id, deadline_ns)
            )

    def get_due_cancellations(self, now_ns):
        return [
            r[0]
            for r in self.connection.execute(
                "SELECT d.order_id FROM deadlines d JOIN submissions s USING(order_id) LEFT JOIN cancellations c USING(order_id) WHERE d.deadline_ns<=? AND s.state!='terminal' AND c.order_id IS NULL",
                (now_ns,),
            )
        ]
