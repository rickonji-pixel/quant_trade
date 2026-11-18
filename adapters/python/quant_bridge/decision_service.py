"""quant_lab 常驻计划发送端：等待新计划文件，经 Unix socket 交给独立交易服务。

quant_lab 的 prepare 命令原子发布 *.json；本进程将计划先保存到发件箱，再发送。
上游也可以直接使用 Outbox.enqueue/DecisionClient 接口接到自己的决策循环。
不启动 C++；停止本进程不影响 C++ 已接受订单。没有新计划时持续等待。
"""

import argparse
import fcntl
import hashlib
import json
from pathlib import Path
import signal
import sqlite3
import time
from .client import DecisionClient, PlanStatus
from .runner import validate_config


class Outbox:
    """发送状态存盘，进程重启后继续核对同一编号。只由决策进程操作，不碰交易库。"""

    def __init__(self, path, execution_id, symbol):
        self.connection = sqlite3.connect(path)
        self.connection.execute("PRAGMA journal_mode=WAL")
        self.connection.execute("PRAGMA synchronous=FULL")
        self.connection.executescript(
            """
            CREATE TABLE IF NOT EXISTS identity(id INTEGER PRIMARY KEY CHECK(id=1),execution_id INTEGER,symbol TEXT);
            CREATE TABLE IF NOT EXISTS plans(order_id INTEGER PRIMARY KEY,payload TEXT NOT NULL,expires_ns INTEGER NOT NULL,state TEXT NOT NULL,reply TEXT);
            CREATE TABLE IF NOT EXISTS imports(path TEXT PRIMARY KEY,digest TEXT NOT NULL);
        """
        )
        self.connection.execute(
            "INSERT OR IGNORE INTO identity VALUES(1,?,?)", (execution_id, symbol)
        )
        self.connection.commit()
        if self.connection.execute(
            "SELECT execution_id,symbol FROM identity"
        ).fetchone() != (execution_id, symbol):
            self.connection.close()
            raise ValueError("outbox execution identity differs")
        self.execution_id = execution_id
        self.symbol = symbol

    def close(self):
        self.connection.close()

    def import_file(self, path):
        """每个发布文件只导入一次；同编号不同内容直接报错，不悄悄覆盖旧订单。"""
        path = Path(path)
        if path.stat().st_size > 1_000_000:
            raise ValueError("plan file too large")
        raw = path.read_bytes()
        digest = hashlib.sha256(raw).hexdigest()
        previous = self.connection.execute(
            "SELECT digest FROM imports WHERE path=?", (str(path.resolve()),)
        ).fetchone()
        if previous:
            if previous != (digest,):
                raise ValueError("published plan file changed")
            return
        decoded=json.loads(raw)
        if decoded.get("kind")=="opening_intent":
            raise ValueError("首分钟意图请交给quant_bridge.opening_service")
        config = validate_config(decoded)
        if (
            config["execution_id"] != self.execution_id
            or config["symbol"] != self.symbol
        ):
            raise ValueError("plan execution identity differs")
        expiry = config.get("quote", {}).get("expires_at_ns", 0)
        if type(expiry) is not int or expiry < 0 or expiry >= (1 << 63):
            raise ValueError("invalid expiry")
        if (
            self.connection.execute(
                "SELECT count(*) FROM plans WHERE state IN ('pending','attempting')"
            ).fetchone()[0]
            + len(config["plans"])
            > 1024
        ):
            return  # 有界积压：保留文件，下轮再导入，不丢计划也不无限装进内存。
        with self.connection:
            for plan in config["plans"]:
                payload = json.dumps(plan, separators=(",", ":"))
                old = self.connection.execute(
                    "SELECT payload,expires_ns FROM plans WHERE order_id=?", (plan[0],)
                ).fetchone()
                if old and old != (payload, expiry):
                    raise ValueError("same order ID has different contents")
                self.connection.execute(
                    "INSERT OR IGNORE INTO plans VALUES(?,?,?,'pending',NULL)",
                    (plan[0], payload, expiry),
                )
            self.connection.execute(
                "INSERT INTO imports VALUES(?,?)", (str(path.resolve()), digest)
            )

    def get_next(self):
        if self.connection.execute(
            "SELECT 1 FROM plans WHERE state='needs_review' LIMIT 1"
        ).fetchone():
            raise RuntimeError("发件箱有待核对订单，先核对后再继续发送")
        return self.connection.execute(
            "SELECT order_id,payload,expires_ns,state FROM plans WHERE state IN ('pending','attempting') ORDER BY order_id LIMIT 1"
        ).fetchone()

    def set_state(self, order_id, state, reply=None):
        with self.connection:
            self.connection.execute(
                "UPDATE plans SET state=?,reply=? WHERE order_id=?",
                (state, json.dumps(reply), order_id),
            )

    def send_next(self, client):
        row = self.get_next()
        if row is None:
            return False
        order_id, payload, expiry, state = row
        plan = json.loads(payload)
        reply = None
        if state == "attempting":
            # 上次可能已接单；先只查询，不能因新报价过期就把在途订单当作不存在。
            reply = client.lookup(plan)
            if reply[1] == PlanStatus.NOT_FOUND:
                reply = None
        if reply is None:
            if expiry and time.time_ns() >= expiry:
                self.set_state(order_id, "expired")
                return True
            self.set_state(
                order_id, "attempting"
            )  # 必须先落盘，再让socket接触订单字节。
            reply = client.submit(plan)
        status = PlanStatus(reply[1])
        if status in (PlanStatus.ACCEPTED, PlanStatus.DUPLICATE):
            self.set_state(order_id, "accepted", reply)
        elif status == PlanStatus.REJECTED:
            self.set_state(order_id, "rejected", reply)
        elif status in (PlanStatus.RETRY_LATER, PlanStatus.STOPPING):
            return False
        else:
            self.set_state(order_id, "needs_review", reply)
            raise RuntimeError(
                f"订单 {order_id} 需要核对：{status.name}；禁止换编号重发"
            )
        return True


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--socket", required=True, type=Path)
    parser.add_argument("--inbox", required=True, type=Path)
    parser.add_argument("--outbox", required=True, type=Path)
    parser.add_argument("--execution-id", required=True, type=int)
    parser.add_argument("--symbol", required=True)
    args = parser.parse_args()
    args.inbox.mkdir(parents=True, exist_ok=True)
    stopped = False

    def stop(signum, frame):
        nonlocal stopped
        stopped = True

    signal.signal(signal.SIGINT, stop)
    signal.signal(signal.SIGTERM, stop)
    # 防止两个发送进程同时消费同一发件箱。交易端同样只接受一个活动决策连接。
    with open(str(args.outbox) + ".lock", "a+") as lock:
        fcntl.flock(lock, fcntl.LOCK_EX | fcntl.LOCK_NB)
        outbox = Outbox(args.outbox, args.execution_id, args.symbol)
        client = DecisionClient(args.socket, args.execution_id)
        unavailable = False
        try:
            print("决策发送服务已启动，等待计划；不会启动交易服务。", flush=True)
            while not stopped:
                for path in sorted(args.inbox.glob("*.json")):
                    outbox.import_file(path)
                try:
                    if client.connection is None:
                        client.connect()
                        print("已连接交易服务", flush=True)
                        unavailable = False
                    progressed = outbox.send_next(client)
                    if not progressed:
                        client.get_account()  # 空闲也检测连接；断开后退避重连。
                        time.sleep(0.1)
                except (OSError, ConnectionError):
                    client.close()
                    if not unavailable:
                        print("交易连接暂不可用，保留原编号等待重连。", flush=True)
                        unavailable = True
                    time.sleep(0.2)
        finally:
            client.close()
            outbox.close()


if __name__ == "__main__":
    main()
