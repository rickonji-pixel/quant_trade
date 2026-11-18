"""真实独立进程/Unix路径/SQLite合同测试；所有券商调用都使用离线模拟。"""

import json
import fcntl
import os
from pathlib import Path
import signal
import socket
import sqlite3
from contextlib import closing
import subprocess
import sys
import tempfile
import threading
import time
import unittest
from quant_bridge.client import DecisionClient, PlanStatus
from quant_bridge.protocol import Kind, encode, decode, SIZE
from quant_bridge.decision_service import Outbox
from quant_bridge.runner import serve, DemoAdapter

PLAN = [1, 0, 100, 200000, 1000, 2000, 100, 100, 100000]


def configuration(plans=()):
    return dict(
        execution_id=10,
        symbol="600036.SH",
        account=[100000000, 0, 1000, 800, 0],
        plans=list(plans),
    )


def wait_for(fn, timeout=8):
    deadline = time.monotonic() + timeout
    while time.monotonic() < deadline:
        try:
            result = fn()
            if result:
                return result
        except (OSError, sqlite3.Error):
            pass
        time.sleep(0.01)
    raise AssertionError("condition timed out")


def receive(connection):
    data = bytearray()
    while len(data) < SIZE:
        chunk = connection.recv(SIZE - len(data))
        if not chunk:
            raise ConnectionError("EOF")
        data.extend(chunk)
    return decode(data)


class OutboxTests(unittest.TestCase):
    def test_reconnect_looks_up_same_id_and_conflict_blocks_restart(self):
        with tempfile.TemporaryDirectory() as d:
            path = Path(d) / "plan.json"
            path.write_text(json.dumps(configuration([PLAN])))
            out = Outbox(Path(d) / "out.db", 10, "600036.SH")
            out.import_file(path)

            class Client:
                def submit(self, p):
                    raise ConnectionError("reply lost")

                def lookup(self, p):
                    return (p[0], PlanStatus.DUPLICATE, 0, 0, 1, 0, 0, 0, 0)

            with self.assertRaises(ConnectionError):
                out.send_next(Client())
            self.assertEqual(out.get_next()[3], "attempting")
            self.assertTrue(out.send_next(Client()))
            self.assertIsNone(out.get_next())
            out.set_state(1, "needs_review")
            out.close()
            out = Outbox(Path(d) / "out.db", 10, "600036.SH")
            with self.assertRaises(RuntimeError):
                out.get_next()
            out.close()

    def test_expiry_and_same_id_different_payload(self):
        with tempfile.TemporaryDirectory() as d:
            path = Path(d) / "plan.json"
            config = configuration([PLAN])
            config["quote"] = {"expires_at_ns": 1}
            path.write_text(json.dumps(config))
            out = Outbox(Path(d) / "out.db", 10, "600036.SH")
            out.import_file(path)
            self.assertTrue(out.send_next(object()))  # 过期计划不接触socket。
            other = Path(d) / "other.json"
            config["plans"] = [[*PLAN[:2], 200, *PLAN[3:]]]
            other.write_text(json.dumps(config))
            with self.assertRaises(ValueError):
                out.import_file(other)
            out.close()

    def test_uncertain_sdk_submission_only_once(self):
        class Unknown(DemoAdapter):
            def __init__(self):
                super().__init__()
                self.calls = 0

            def submit(self, order):
                self.calls += 1
                raise TimeoutError("possibly sent")

        with tempfile.TemporaryDirectory() as d:
            base = Path(d)
            parent, child = socket.socketpair()
            parent.settimeout(3)
            adapter = Unknown()
            errors = []

            def worker():
                try:
                    serve(
                        fd=child.detach(),
                        database=base / "cpp.db",
                        journal_path=base / "broker.db",
                        config=configuration(),
                        adapter=adapter,
                    )
                except BaseException as e:
                    errors.append(e)

            thread = threading.Thread(target=worker)
            thread.start()
            try:
                self.assertEqual(receive(parent)[0], Kind.HELLO)
                parent.sendall(encode(Kind.SUBMIT, [1, 0, 100, 200000]))
                self.assertEqual(receive(parent)[0], Kind.FAILURE)
                parent.sendall(encode(Kind.SUBMIT, [1, 0, 100, 200000]))
                self.assertEqual(receive(parent)[0], Kind.FAILURE)
                parent.sendall(encode(Kind.FINISHED, [2]))
            finally:
                parent.close()
                thread.join(5)
            self.assertFalse(thread.is_alive())
            self.assertEqual(errors, [])
            self.assertEqual(adapter.calls, 1)
            with closing(sqlite3.connect(base / "broker.db")) as db, db:
                self.assertEqual(
                    db.execute("SELECT state FROM submissions").fetchone(),
                    ("attempting",),
                )

    def test_broker_cancel_frame_waits_and_reports_actual_partial_fill(self):
        class Waiting(DemoAdapter):
            def __init__(self):super().__init__();self.cancel_calls=0
            def submit(self,order):self.order=order;return 'broker-1'
            def cancel_order(self,identity):
                self.cancel_calls+=1
                self.pending.append((identity,40,40*self.order['price'],0,1))
        with tempfile.TemporaryDirectory() as d:
            base=Path(d);parent,child=socket.socketpair();parent.settimeout(3)
            adapter=Waiting();errors=[]
            def worker():
                try:serve(fd=child.detach(),database=base/'cpp.db',journal_path=base/'broker.db',config=configuration(),adapter=adapter)
                except BaseException as exc:errors.append(exc)
            thread=threading.Thread(target=worker);thread.start()
            try:
                self.assertEqual(receive(parent)[0],Kind.HELLO)
                parent.sendall(encode(Kind.SUBMIT,[1,0,100,200000]))
                parent.sendall(encode(Kind.CANCEL_SUBMIT,[1])+encode(Kind.CANCEL_SUBMIT,[1]))
                kind,report=receive(parent)
                self.assertEqual(kind,Kind.REPORT);self.assertEqual(report[:5],(1,40,8000000,0,1))
                parent.sendall(encode(Kind.FINISHED,[0]))
            finally:parent.close();thread.join(5)
            self.assertFalse(thread.is_alive());self.assertEqual(errors,[]);self.assertEqual(adapter.cancel_calls,1)
            with closing(sqlite3.connect(base/'broker.db')) as db:
                self.assertEqual(db.execute('SELECT state FROM submissions').fetchone(),('terminal',))


@unittest.skipUnless(
    os.environ.get("QUANT_CPP_SERVICE_BINARY"), "requires built C++ service"
)
class ServiceTests(unittest.TestCase):
    def setUp(self):
        # macOS Unix socket路径很短，测试目录用/tmp，而不是较长的默认TMPDIR。
        self.temp = tempfile.TemporaryDirectory(prefix="qt-", dir="/tmp")
        self.base = Path(self.temp.name)
        self.config_path = self.base / "broker.json"
        self.config_path.write_text(json.dumps(configuration()))
        self.processes = []
        self.clients = []
        self.logs = []

    def tearDown(self):
        for client in self.clients:
            client.close()
        for proc in reversed(self.processes):
            if proc.poll() is None:
                proc.terminate()
                try:
                    proc.wait(6)
                except subprocess.TimeoutExpired:
                    proc.kill()
                    proc.wait()
        for log in self.logs:
            log.close()
        self.temp.cleanup()

    def spawn(self, args):
        log = open(self.base / f"log{len(self.logs)}.txt", "w+")
        self.logs.append(log)
        proc = subprocess.Popen(
            args, stdout=log, stderr=subprocess.STDOUT, start_new_session=True
        )
        self.processes.append(proc)
        return proc

    def start_trader(self, resume=False, mode="demo", python=None):
        args = [
            os.environ["QUANT_CPP_SERVICE_BINARY"],
            "--mode",
            mode,
            "--socket",
            str(self.base / "trade.sock"),
            "--database",
            str(self.base / "cpp.db"),
            "--journal",
            str(self.base / "broker.db"),
            "--config",
            str(self.config_path),
            "--python",
            str(python or sys.executable),
        ]
        if mode == "futu":
            args.extend(["--account-id", "123"])
        if resume:
            args.append("--resume")
        proc = self.spawn(args)

        def ready():
            if proc.poll() is not None:
                self.logs[-1].seek(0)
                self.fail(self.logs[-1].read())
            return (self.base / "trade.sock").exists()

        wait_for(ready)
        return proc

    def client(self):
        c = DecisionClient(self.base / "trade.sock", 10)
        self.clients.append(c)
        wait_for(c.connect)
        return c

    def account(self):
        with closing(sqlite3.connect(self.base / "cpp.db")) as db, db:
            return db.execute(
                "SELECT cash,reserved_cash,position,available_position,reserved_position FROM account_current WHERE singleton=1"
            ).fetchone()

    def terminal_count(self):
        with closing(sqlite3.connect(self.base / "broker.db")) as db, db:
            return db.execute(
                "SELECT count(*) FROM submissions WHERE state='terminal'"
            ).fetchone()[0]

    def test_idle_stream_disconnect_duplicate_and_restart(self):
        proc = self.start_trader()
        time.sleep(0.1)
        self.assertIsNone(proc.poll())
        c = self.client()
        reply = c.submit(PLAN)
        self.assertEqual(reply[1], PlanStatus.ACCEPTED)
        # 只有交易准备日志已经提交后，才能收到接单回执。
        with closing(sqlite3.connect(self.base / "cpp.db")) as db, db:
            self.assertIsNotNone(
                db.execute(
                    "SELECT 1 FROM records WHERE sequence=? AND order_id=1", (reply[4],)
                ).fetchone()
            )
        c.close()
        wait_for(lambda: self.terminal_count() == 1)
        wait_for(lambda: self.account() == (80000000, 0, 1100, 800, 0))
        self.assertIsNone(proc.poll())
        c = self.client()
        self.assertEqual(c.lookup(PLAN)[1], PlanStatus.DUPLICATE)
        changed = PLAN.copy()
        changed[2] = 200
        self.assertEqual(c.submit(changed)[1], PlanStatus.CONFLICT)
        self.assertEqual(c.submit(PLAN)[1], PlanStatus.DUPLICATE)
        second = PLAN.copy()
        second[0] = 2
        second[1] = 1
        self.assertEqual(c.submit(second)[1], PlanStatus.ACCEPTED)
        wait_for(lambda: self.account() == (100000000, 0, 1000, 700, 0))
        c.close()
        proc.terminate()
        self.assertEqual(proc.wait(6), 0)
        cfg = configuration()
        cfg["account"] = list(self.account())
        self.config_path.write_text(json.dumps(cfg))
        proc = self.start_trader(resume=True)
        c = self.client()
        self.assertEqual(c.lookup(PLAN)[1], PlanStatus.DUPLICATE)
        self.assertEqual(c.lookup(second)[1], PlanStatus.DUPLICATE)
        self.assertEqual(self.terminal_count(), 2)
        c.close()
        proc.terminate()
        self.assertEqual(proc.wait(6), 0)

    def test_partial_frames_lost_reply_and_bad_client_do_not_stop_trading(self):
        proc = self.start_trader()
        raw = socket.socket(socket.AF_UNIX, socket.SOCK_STREAM)
        raw.settimeout(3)
        raw.connect(str(self.base / "trade.sock"))
        hello = encode(Kind.DECISION_HELLO, [10])
        raw.sendall(hello[:17])
        raw.sendall(hello[17:])
        self.assertEqual(receive(raw)[0], Kind.ACCOUNT_STATE)
        plan = encode(Kind.PLAN, PLAN)
        raw.sendall(plan[:9])
        raw.sendall(plan[9:])
        raw.close()  # 故意不读接单回执。
        wait_for(lambda: self.terminal_count() == 1)
        c = self.client()
        self.assertEqual(c.lookup(PLAN)[1], PlanStatus.DUPLICATE)
        c.close()
        bad = socket.socket(socket.AF_UNIX, socket.SOCK_STREAM)
        bad.settimeout(3)
        bad.connect(str(self.base / "trade.sock"))
        bad.sendall(b"BAD!" + hello[4:])
        self.assertEqual(bad.recv(1), b"")
        bad.close()
        self.assertIsNone(proc.poll())
        c = self.client()
        self.assertEqual(c.get_account()[0], 10)

    def test_decision_starts_first_and_restarts_without_duplicate(self):
        inbox = self.base / "inbox"
        inbox.mkdir()
        args = [
            sys.executable,
            "-B",
            "-m",
            "quant_bridge.decision_service",
            "--socket",
            str(self.base / "trade.sock"),
            "--inbox",
            str(inbox),
            "--outbox",
            str(self.base / "outbox.db"),
            "--execution-id",
            "10",
            "--symbol",
            "600036.SH",
        ]
        decision = self.spawn(args)
        time.sleep(0.1)
        self.assertIsNone(decision.poll())
        trader = self.start_trader()
        time.sleep(0.1)
        self.assertIsNone(trader.poll())
        tmp = inbox / ".pending"
        tmp.write_text(json.dumps(configuration([PLAN])))
        tmp.rename(inbox / "001.json")

        def accepted():
            with closing(sqlite3.connect(self.base / "outbox.db")) as db, db:
                return db.execute(
                    "SELECT state FROM plans WHERE order_id=1"
                ).fetchone() == ("accepted",)

        wait_for(accepted)
        decision.terminate()
        self.assertEqual(decision.wait(3), 0)
        wait_for(lambda: self.terminal_count() == 1)
        self.assertIsNone(trader.poll())
        decision = self.spawn(args)
        time.sleep(0.3)
        self.assertIsNone(decision.poll())
        self.assertEqual(self.terminal_count(), 1)
        decision.terminate()
        self.assertEqual(decision.wait(3), 0)
        trader.terminate()
        self.assertEqual(trader.wait(6), 0)

    def test_restart_uses_current_tables_without_checkpoint_or_audit_history(self):
        proc = self.start_trader()
        c = self.client()
        c.submit(PLAN)
        wait_for(lambda: self.account() == (80000000, 0, 1100, 800, 0))
        c.close()
        proc.kill()
        proc.wait(3)  # 故意不走正常退出，不能依赖退出时写检查点。

        def helper_released():
            with open(str(self.base / "broker.db") + ".lock", "a+") as lock:
                fcntl.flock(lock, fcntl.LOCK_EX | fcntl.LOCK_NB)
                return True

        wait_for(helper_released)
        with closing(sqlite3.connect(self.base / "cpp.db")) as db, db:
            self.assertEqual(
                db.execute(
                    "SELECT purpose FROM records ORDER BY sequence DESC LIMIT 1"
                ).fetchone(),
                (2,),
            )
            db.execute("DELETE FROM records")  # 仅临时测试库：证明启动不读取历史流水。
        proc = self.start_trader()  # 不传--resume也自动识别旧库。
        c = self.client()
        self.assertEqual(c.lookup(PLAN)[1], PlanStatus.DUPLICATE)
        second = PLAN.copy()
        second[0] = 2
        second[1] = 1
        self.assertEqual(c.submit(second)[1], PlanStatus.ACCEPTED)
        wait_for(lambda: self.account() == (100000000, 0, 1000, 700, 0))
        c.close()
        proc.terminate()
        self.assertEqual(proc.wait(6), 0)

    def test_startup_queries_broker_account_and_updates_only_current_account(self):
        # 真正运行C++/Python进程，替换的仅是SDK适配器；不连接OpenD。
        wrapper = self.base / "fake-python"
        wrapper.write_text(
            "#!"
            + sys.executable
            + "\n"
            + r"""
import sys,json
from pathlib import Path
from quant_bridge import runner
sys.argv=[sys.argv[0]]+sys.argv[4:]
class FakeFutu(runner.DemoAdapter):
    def __init__(self,execution_id,symbol,account_id,receipts,**kwargs):
        super().__init__();self.account_id=account_id;self.environment=kwargs["environment"]
    def get_account(self):
        config=Path(sys.argv[sys.argv.index('--config')+1])
        with open(str(config)+'.queries','a') as trace:trace.write('account\n')
        return json.loads(config.read_text())['test_broker_account']
runner.FutuAdapter=FakeFutu
runner.main()
"""
        )
        wrapper.chmod(0o700)
        config = configuration()
        config["test_broker_account"] = [100000000, 0, 1000, 800, 0]
        self.config_path.write_text(json.dumps(config))
        proc = self.start_trader(mode="futu", python=wrapper)
        proc.terminate()
        self.assertEqual(proc.wait(6), 0)
        config["test_broker_account"] = [
            110000000,
            0,
            1000,
            1000,
            0,
        ]  # 旧配置account故意不改。
        self.config_path.write_text(json.dumps(config))
        proc = self.start_trader(mode="futu", python=wrapper)
        self.assertEqual(self.account(), tuple(config["test_broker_account"]))
        with closing(sqlite3.connect(self.base / "cpp.db")) as db, db:
            self.assertEqual(
                db.execute(
                    "SELECT sequence,max_order_id FROM account_current"
                ).fetchone(),
                (1, 0),
            )
            self.assertEqual(db.execute("SELECT count(*) FROM orders").fetchone(), (0,))
        self.assertEqual(
            Path(str(self.config_path) + ".queries").read_text().splitlines(),
            ["account", "account"],
        )
        proc.terminate()
        self.assertEqual(proc.wait(6), 0)

    def test_unfinished_order_blocks_start_even_when_account_reservations_are_zero(
        self,
    ):
        proc = self.start_trader()
        c = self.client()
        c.submit(PLAN)
        wait_for(lambda: self.account() == (80000000, 0, 1100, 800, 0))
        c.close()
        proc.terminate()
        self.assertEqual(proc.wait(6), 0)
        with closing(sqlite3.connect(self.base / "cpp.db")) as db, db:
            db.execute("UPDATE orders SET done=0 WHERE order_id=1")
        restarted = self.spawn(proc.args)
        self.assertEqual(restarted.wait(3), 1)
        self.logs[-1].seek(0)
        self.assertIn("unfinished local orders", self.logs[-1].read())
        self.assertEqual(self.account(), (80000000, 0, 1100, 800, 0))

    def test_terminal_interrupt_keeps_broker_alive_until_drain(self):
        proc = self.start_trader()
        c = self.client()
        self.assertEqual(c.submit(PLAN)[1], PlanStatus.ACCEPTED)
        os.killpg(proc.pid, signal.SIGINT)
        self.assertEqual(proc.wait(6), 0)
        self.assertEqual(self.account(), (80000000, 0, 1100, 800, 0))
        self.assertEqual(self.terminal_count(), 1)

    def test_slow_reader_does_not_block_broker_processing(self):
        proc = self.start_trader()
        c = self.client()
        self.assertEqual(c.submit(PLAN)[1], PlanStatus.ACCEPTED)
        connection = c.connection
        connection.setblocking(False)
        packet = encode(Kind.GET_ACCOUNT) * 8192
        try:
            connection.send(packet)
        except BlockingIOError:
            pass
        # 不读取服务端回复；交易线程仍须消费成交与存储确认。
        wait_for(lambda: self.account() == (80000000, 0, 1100, 800, 0))
        self.assertIsNone(proc.poll())
        c.close()


if __name__ == "__main__":
    unittest.main()
