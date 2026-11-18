"""用回放时钟推进开盘执行器，并把累计回报送进真实 C++ 交易引擎。"""

import argparse
import json
import os
from pathlib import Path
import socket
import subprocess
import sys
import tempfile
import time

ADAPTERS = Path(__file__).resolve().parents[2] / "adapters" / "python"
sys.path.insert(0, str(ADAPTERS))

from quant_bridge.client import DecisionClient, PlanStatus
from quant_bridge.opening_execution import (
    ExecutionStore, OpeningExecutor, OrderReader, integer, validate_intent,
    validate_quote, window, WINDOW_MODEL,
)
from quant_bridge.protocol import Kind, SIZE, decode, encode
from quant_bridge.runner import validate_config

IO_TIMEOUT = 5
NS_PER_MS = 1_000_000
ACCOUNT_FIELDS = (
    "execution_id", "cash", "reserved_cash", "position", "available_position",
    "reserved_position", "committed_sequence", "highest_order_id", "active_orders",
)


class ReplayClient(DecisionClient):
    """订单仍走实盘客户端。离线控制通道只确认券商实际收到了什么。"""

    def __init__(self, path, execution_id, broker):
        super().__init__(path, execution_id)
        self.broker = broker
        self.actions = []
        self.now_ns = 0
        self.quote = None

    def publish_quote(self, quote):
        self.quote = quote

    def check_broker_action(self, kind, values):
        frame = bytearray()
        deadline = time.monotonic() + IO_TIMEOUT
        while len(frame) < SIZE:
            remaining = deadline - time.monotonic()
            if remaining <= 0:
                raise TimeoutError("离线券商未收到下撤单指令")
            self.broker.settimeout(remaining)
            data = self.broker.recv(SIZE - len(frame))
            if not data:
                raise ConnectionError("离线券商提前断开")
            frame.extend(data)
        if bytes(frame) != encode(kind, values):
            raise ValueError(f"券商收到的指令不符：{decode(frame)}")

    def submit(self, plan):
        validate_quote(
            self.quote, dict(id=plan[0], side=plan[1], price=plan[3]),
            now_ns=self.now_ns,
        )
        reply = super().submit(plan)
        if reply[1] == PlanStatus.ACCEPTED:
            self.check_broker_action(Kind.SUBMIT, plan[:4])
            self.actions.append({"submit": plan[:4]})
        return reply

    def cancel(self, order_id):
        result = super().cancel(order_id)
        if result == 0:
            self.check_broker_action(Kind.CANCEL_SUBMIT, [order_id])
            self.actions.append({"cancel": order_id})
        return result


def wait_until(process, condition, operation):
    """等待真实 C++ 处理确认。这里等待的是进程调度，回放时间由场景提供。"""
    deadline = time.monotonic() + IO_TIMEOUT
    while process.poll() is None and time.monotonic() < deadline:
        if condition():
            return
        time.sleep(0.001)
    raise RuntimeError(f"C++ 未完成{operation}，进程退出码 {process.poll()}")


def deliver_report(report, broker, reader, client, process):
    order_id, quantity, amount, fee, done = report
    broker.sendall(encode(Kind.REPORT, report))

    def committed():
        row = reader.get_order(order_id)
        return row and (
            row["filled_quantity"], row["filled_amount"], row["fee"], row["done"]
        ) == (quantity, amount, fee, done) and (
            client.get_account()[6] >= row["last_sequence"]
        )

    # 上一步的回报必须先落库，并被交易线程确认。下一步才能基于该账户行动。
    wait_until(process, committed, f"订单 {order_id} 的回报记账")


def validate_scenario(scenario):
    if type(scenario.get("version")) is not int or scenario["version"] != 1:
        raise ValueError("回放场景版本必须为 1")
    intent = scenario["intent"]
    validate_intent(intent)
    validate_config(dict(
        execution_id=intent["execution_id"], symbol=intent["symbol"],
        account=scenario["initial_account"], plans=[],
    ))
    steps = scenario["steps"]
    if not isinstance(steps, list) or not steps:
        raise ValueError("回放需要至少一个时间步")
    previous_ms = -1
    for step in steps:
        if not isinstance(step, dict) or set(step) - {"at_ms", "book", "reports"}:
            raise ValueError("时间步字段非法")
        at_ms = integer(step["at_ms"], "at_ms")
        if at_ms < previous_ms or at_ms > 86_400_000:
            raise ValueError("时间步必须按时间排列且在开盘后一天内")
        previous_ms = at_ms
        book = step.get("book")
        if book is not None:
            fields = {"observed_ms", "ask", "ask_size", "bid", "bid_size"}
            if intent["execution_model"] == WINDOW_MODEL:
                fields.update({"official_open", "open_observed_ms"})
            if not isinstance(book, dict) or set(book) != fields:
                raise ValueError("盘口需包含采样时间、买一和卖一的价量")
            for field in ("ask", "ask_size", "bid", "bid_size"):
                integer(book[field], field)
            observed = book["observed_ms"]
            if type(observed) is not int or not -86_400_000 <= observed <= at_ms:
                raise ValueError("盘口采样时间不可晚于回放当前时间")
            if intent["execution_model"] == WINDOW_MODEL:
                integer(book["official_open"], "正式开盘价", 1)
                if type(book["open_observed_ms"]) is not int or not -300000 <= book["open_observed_ms"] <= at_ms:
                    raise ValueError("正式开盘报价时间错误")
        if not isinstance(step.get("reports", []), list):
            raise ValueError("reports 必须为列表")
        for report in step.get("reports", []):
            if not isinstance(report, list) or len(report) != 5:
                raise ValueError("回报需要订单编号、累计股数、累计金额、累计费用、终态")
            for i, value in enumerate(report):
                integer(value, "回报字段", int(i == 0))
            if report[4] not in (0, 1):
                raise ValueError("终态只能为 0 或 1")
    return intent, steps


def run_steps(scenario, intent, steps, root, process, broker):
    client = ReplayClient(root / "trade.sock", intent["execution_id"], broker)
    reader = None
    store = None
    try:
        wait_until(process, (root / "trade.sock").exists, "启动")
        client.connect()
        reader = OrderReader(root / "trade.db", intent["execution_id"])
        store = ExecutionStore(root / "execution.db")
        store.add(intent)
        _, state = store.get_jobs()[0]
        executor = OpeningExecutor(store, client, reader, client.publish_quote)
        begin, _ = window(intent["trading_day"], intent["execution_model"])
        book = None
        timeline = []
        for step in steps:
            at_ms = step["at_ms"]
            client.now_ns = begin + at_ms * NS_PER_MS
            for report in step.get("reports", []):
                deliver_report(report, broker, reader, client, process)
            if "book" in step:
                snapshot = step["book"]
                book = None if snapshot is None else dict(
                    symbol=intent["symbol"], price_type="raw",
                    observed_at_ns=begin + snapshot["observed_ms"] * NS_PER_MS,
                    **{k: snapshot[k] for k in ("ask", "ask_size", "bid", "bid_size")},
                )
                if book is not None and intent["execution_model"] == WINDOW_MODEL:
                    book.update(official_open=snapshot["official_open"],open_date=intent["trading_day"],
                                open_observed_at_ns=begin+snapshot["open_observed_ms"]*NS_PER_MS)
            client.actions = []
            executor.step(intent, state, book, client.now_ns)
            timeline.append(dict(
                at_ms=at_ms, actions=client.actions,
                account=dict(zip(ACCOUNT_FIELDS, client.get_account(), strict=True)),
                filled=state["filled"], status=state["status"],
            ))
        if state["status"] != "done" or timeline[-1]["account"]["active_orders"] != 0:
            raise ValueError("场景结束时仍有未处理意图或活动订单，请补齐收尾时间步和回报")
        return dict(
            version=1, intent=intent, initial_account=scenario["initial_account"],
            timeline=timeline, execution=state,
            orders=[reader.get_order(c["plan"][0]) for c in state["children"]],
        )
    finally:
        if reader:
            reader.close()
        if store:
            store.close()
        client.close()


def replay(binary, scenario):
    intent, steps = validate_scenario(scenario)
    # 使用独立的短路径私有目录，隔离模拟账本，并适配 Unix socket 路径长度限制。
    with tempfile.TemporaryDirectory(prefix="qreplay-", dir="/tmp") as tmp:
        root = Path(tmp)
        config = root / "broker.json"
        config.write_text(json.dumps(dict(
            execution_id=intent["execution_id"], symbol=intent["symbol"],
            account=scenario["initial_account"], plans=[],
            replay_socket=str(root / "broker.sock"),
        )), encoding="utf-8")
        with socket.socket(socket.AF_UNIX, socket.SOCK_STREAM) as listener, (
            root / "process.log"
        ).open("w+") as log:
            listener.bind(str(root / "broker.sock"))
            listener.listen(1)
            listener.settimeout(IO_TIMEOUT)
            process = subprocess.Popen([
                str(Path(binary).resolve()), "--mode", "replay", "--python", sys.executable,
                "--socket", str(root / "trade.sock"), "--database", str(root / "trade.db"),
                "--journal", str(root / "broker.db"), "--config", str(config),
            ], env={**os.environ, "PYTHONPATH": str(ADAPTERS)}, stdout=log, stderr=log)
            try:
                broker, _ = listener.accept()
                with broker:
                    broker.settimeout(IO_TIMEOUT)
                    result = run_steps(scenario, intent, steps, root, process, broker)
                    process.terminate()
                    if process.wait(timeout=IO_TIMEOUT) != 0:
                        raise RuntimeError("回放交易进程未正常收尾")
                return result
            except (OSError, ValueError, RuntimeError, subprocess.TimeoutExpired) as exc:
                log.seek(0)
                raise RuntimeError(f"{exc}\n{log.read(8000)}".rstrip()) from exc
            finally:
                if process.poll() is None:
                    process.terminate()
                    try:
                        process.wait(timeout=IO_TIMEOUT)
                    except subprocess.TimeoutExpired:
                        process.kill()
                        process.wait()


def check_expected(result, expected):
    """按事件顺序定位第一个差异，便于区分下单变化和账务变化。"""
    actual_steps, expected_steps = result["timeline"], expected["timeline"]
    if len(actual_steps) != len(expected_steps):
        raise ValueError("回放时间步数量与基线不同")
    for index, (actual, reference) in enumerate(zip(actual_steps, expected_steps)):
        if actual != reference:
            fields = [key for key in actual if actual[key] != reference.get(key)]
            raise ValueError(
                f"第 {index + 1} 步（开盘后 {actual['at_ms']} 毫秒）与基线不同：{', '.join(fields)}"
            )
    if result != expected:
        raise ValueError("最终订单、执行状态或初始条件与基线不同")


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--binary", type=Path, required=True)
    parser.add_argument("--scenario", type=Path, required=True)
    parser.add_argument("--expect", type=Path, help="与先前回放结果逐步对照")
    args = parser.parse_args()
    try:
        scenario = json.loads(args.scenario.read_text(encoding="utf-8"))
        result = replay(args.binary, scenario)
        if args.expect:
            check_expected(result, json.loads(args.expect.read_text(encoding="utf-8")))
    except (OSError, ValueError, KeyError, TypeError, RuntimeError) as exc:
        parser.exit(1, f"开盘回放失败：{exc}\n")
    print(json.dumps(result, ensure_ascii=False, indent=2))


if __name__ == "__main__":
    main()
