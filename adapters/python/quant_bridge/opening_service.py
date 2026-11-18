"""常驻首分钟执行服务：quant_lab发目标，本服务读盘口，C++负责订单和资金。

本程序显式运行后才会发单；它不启动C++，也不替用户解锁富途账户。
从spool读取prepare生成的opening_intent文件；与旧decision_service二选一，不能同时接同一执行单元。
"""

import argparse
import fcntl
import json
import signal
import time
from pathlib import Path
from .client import DecisionClient, broker_binding
from .futu_book import FutuBook
from .opening_execution import (
    ExecutionStore,
    OrderReader,
    OpeningExecutor,
    validate_intent,
)
from .prepare import publish_broker_quote


def check_intent_account(intent, config):
    if (intent["execution_id"] != config["execution_id"] or intent["symbol"] != config["symbol"]
            or broker_binding(intent.get("broker", {})) != broker_binding(config)):
        raise ValueError("意图的券商环境、账户、执行编号或证券与运行服务不符")


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    for name in ("socket", "database", "broker-config", "spool", "journal"):
        parser.add_argument("--" + name, required=True, type=Path)
    parser.add_argument("--host", default="127.0.0.1")
    parser.add_argument("--port", type=int, default=11111)
    parser.add_argument("--engine-directory", type=Path, help="quant_lab 的 artifacts/engines，按冻结策略指纹选程序")
    args = parser.parse_args()
    config = json.loads(args.broker_config.read_text())
    # 锁绑定服务socket，不能通过换一个执行日志文件绕开单执行器约束。
    with open(str(args.socket) + ".executor.lock", "a+") as lock:
        fcntl.flock(lock, fcntl.LOCK_EX | fcntl.LOCK_NB)
        store = ExecutionStore(args.journal)
        client = DecisionClient(args.socket, config["execution_id"], binding=broker_binding(config), symbol=config["symbol"])
        reader = OrderReader(args.database, config["execution_id"])
        books = FutuBook(config["symbol"], host=args.host, port=args.port, with_open=True)
        executor = OpeningExecutor(
            store,
            client,
            reader,
            lambda q: publish_broker_quote(args.broker_config, {**config, "quote": q}),
            args.engine_directory,
        )
        running = True

        def stop(*_):
            nonlocal running
            running = False

        signal.signal(signal.SIGTERM, stop)
        signal.signal(signal.SIGINT, stop)
        try:
            while running:
                for path in sorted(args.spool.glob("*.json")):
                    intent = json.loads(path.read_text())
                    validate_intent(intent)
                    check_intent_account(intent, config)
                    store.add(intent)
                try:
                    if client.connection is None:
                        client.connect()
                    for intent, state in store.get_jobs():
                        check_intent_account(intent, config)
                        if state["status"] == "done":
                            continue
                        # 盘口不可用时仍推进超时撤单，不能因为行情中断而让订单一直挂着。
                        try:
                            book = books.get_book(intent["side"])
                        except (RuntimeError, ConnectionError, OSError):
                            book = None
                        executor.step(intent, state, book, time.time_ns())
                        break  # 先结束最早的未完成意图，再处理下一天。
                except (ConnectionError, TimeoutError, OSError):
                    client.close()  # 状态已落盘；下轮重连查原编号，不生成另一笔。
                time.sleep(0.1)
        finally:
            books.close()
            reader.close()
            client.close()
            store.close()


if __name__ == "__main__":
    main()
