#!/usr/bin/env python3
"""Run one quant_lab Python strategy against the C++ account and fill engine."""
import argparse
from decimal import Decimal
import json
from pathlib import Path
import shutil
import socket
import subprocess
import sys
import tempfile

if __package__:
    from ._trade_prepare import prepare
else:
    from prepare_data import prepare


ACTIONS = {"buy": b"B", "sell": b"S", "hold": b"H"}
RULE_OPTIONS = {
    "initial_cash": "cash",
    "lot_size": "lot",
    "price_tick": "tick",
    "minimum_fee": "minimum-fee",
    "slippage": "slippage",
    "commission": "commission",
    "sell_tax": "sell-tax",
    "transfer_fee": "transfer-fee",
    "dividend_tax": "dividend-tax",
    "invest_fraction": "invest-fraction",
    "opening_offset_ticks": "opening-offset-ticks",
    "max_chase": "max-chase",
    "minute_participation": "minute-participation",
    "retry_seconds": "retry-seconds",
    "crossing_volume_fraction": "crossing-volume-fraction",
    "submission_delay_minutes": "submission-delay-minutes",
}


def serve_strategy(connection, worker, history, trading_days, params):
    from core.common import require
    from core.strategy import get_account_snapshot, get_order_side

    decisions = []
    history_end = 0
    with connection.makefile("rb") as incoming:
        for day in trading_days:
            # D1 is the request version. Money travels in integer 1/10000-yuan units.
            request = incoming.readline(128)
            fields = request.split()
            require(
                request.endswith(b"\n") and len(fields) == 5 and fields[0] == b"D1"
                and fields[1] == day.replace("-", "").encode()
                and all(field.isdigit() for field in fields[2:]),
                f"C++策略请求缺失或与预期交易日不符：{day}",
            )
            cash, quantity, available = map(int, fields[2:])
            require(available <= quantity, "C++账户可卖数量超过持仓")
            while history[history_end]["date"] < day:
                history_end += 1
            snapshot = get_account_snapshot(quantity, Decimal(cash).scaleb(-4), available)
            decision = worker.decide(history[: history_end + 1], snapshot, params)
            side = get_order_side(decision, quantity, available)
            connection.sendall(ACTIONS[side])
            decisions.append({
                "date": day,
                "history_rows": history_end + 1,
                "account": snapshot,
                "decision": decision,
                "order_side": side,
            })
        require(not incoming.read(1), "C++请求了配置范围以外的策略决策")
    return decisions


def publish_result(result, output):
    # Reserve a new destination without replacing an existing result. The
    # completion marker is moved last, once the strategy trace is present.
    output.mkdir()
    try:
        for path in result.iterdir():
            if path.name != "run.txt":
                path.rename(output / path.name)
        (result / "run.txt").rename(output / "run.txt")
    except BaseException:
        shutil.rmtree(output)
        raise


def run_engine(binary, frozen_bundle, market, result, scope, rules, history, worker, params, timeout):
    """Run the native clock, matcher and account. Only daily decisions cross the socket."""
    from core.common import require
    trading_days = [row["date"] for row in history if row["date"] >= scope["start"]]
    prepare([frozen_bundle], market)
    command = [
        str(binary.resolve()), "--strategy", "python", "--data", str(market), "--output", str(result),
        "--start", trading_days[0].replace("-", ""), "--end", trading_days[-1].replace("-", ""),
        "--history-start", history[0]["date"].replace("-", ""), "--execution-model", rules["model"],
        "--strategy-timeout", str(timeout),
    ]
    for key, flag in RULE_OPTIONS.items():
        if key in rules:
            command.extend(["--" + flag, format(Decimal(str(rules[key])).normalize(), "f")])

    # The launcher supplies one end to C++ and keeps the other. The strategy
    # source itself runs in quant_lab's existing worker with resource limits.
    parent, child = socket.socketpair(socket.AF_UNIX, socket.SOCK_STREAM)
    with parent, child:
        parent.settimeout(timeout)
        command.extend(["--strategy-fd", str(child.fileno())])
        process = subprocess.Popen(command, pass_fds=(child.fileno(),))
        child.close()
        try:
            decisions = serve_strategy(parent, worker, history, trading_days, params)
            require(process.wait(timeout=timeout) == 0, "C++回测执行失败")
        finally:
            if process.poll() is None:
                process.kill()
                process.wait()

    return decisions


def run(args):
    if not (args.lab_repo / "core" / "strategy.py").is_file():
        raise ValueError("--lab-repo必须指向quant_lab源码目录")
    sys.path.insert(0, str(args.lab_repo.resolve()))
    from core import data
    from core.account import validate_rules
    from core.common import digest, dumps, read_json, require
    from core.records import platform_version
    from core.research import Platform
    from core.sandbox import Worker

    config_file = read_json(args.config)
    config = config_file.get("config", config_file)
    bundle = data.validate(read_json(args.bundle))
    scope, rules = config["scope"], validate_rules(config["rules"])
    Platform.validate_scope(scope, bundle)
    data_version = digest(bundle)
    require(config.get("data_version", data_version) == data_version, "行情与配置的数据版本不符")
    source = args.strategy.read_text(encoding="utf-8")
    source_hash = digest(source.encode())
    require(config.get("source_sha256", source_hash) == source_hash, "策略与配置的源码指纹不符")
    params = read_json(args.params) if args.params else config.get("params", {})
    require(isinstance(params, dict) and len(dumps(params)) <= 16384, "策略参数必须是小型JSON对象")
    seed = config.get("seed", 0)
    require(type(seed) is int and 0 <= seed <= 2**32 - 1, "随机种子范围错误")
    limits = config.get("limits", {"seconds": 60, "memory_mb": 256, "output_bytes": 1048576})
    require(set(limits) == {"seconds", "memory_mb", "output_bytes"}, "策略运行限制字段错误")
    require(type(limits["seconds"]) in (int, float) and 0 < limits["seconds"] <= 300, "策略执行时间须在(0, 300]秒内")
    require(type(limits["memory_mb"]) is int and 32 <= limits["memory_mb"] <= 1024, "策略内存限制须为32至1024MiB")
    require(type(limits["output_bytes"]) is int and 1024 <= limits["output_bytes"] <= 4 * 1024 * 1024, "策略输出限制须为1KiB至4MiB")
    mode = config.get("execution_mode", "process")
    platform_hash = platform_version()["sha256"]
    if args.output.exists():
        raise FileExistsError("结果目录已存在，请选择新路径")
    history = data.view(bundle, scope["history_start"], scope["end"])
    timeout = int(limits["seconds"]) + 5

    with tempfile.TemporaryDirectory(prefix=".py-backtest-", dir=args.output.parent) as directory:
        work = Path(directory)
        market, result = work / "market", work / "result"
        frozen_bundle = work / "bundle.json"
        frozen_bundle.write_text(dumps(bundle) + "\n", encoding="utf-8")
        if rules["model"] == "opening_window_v4":
            from contextlib import nullcontext
            from core.daily_policy import DailyStrategy
            session = nullcontext(DailyStrategy(source, limits, work, seed, mode))
        else:
            session = Worker(source, "strategy", limits, work, seed, mode)
        with session as worker:
            decisions = run_engine(args.binary, frozen_bundle, market, result, scope, rules, history, worker, params, timeout)

        require(platform_version()["sha256"] == platform_hash, "回测期间Python平台源码发生变化")
        (result / "python_strategy.py").write_text(source, encoding="utf-8")
        trace = {
            "data_version": data_version,
            "source_sha256": source_hash,
            "python_platform_sha256": platform_hash,
            "scope": scope,
            "rules": rules,
            "params": params,
            "seed": seed,
            "execution_mode": mode,
            "limits": limits,
            "decisions": decisions,
        }
        (result / "python_decisions.json").write_text(dumps(trace) + "\n", encoding="utf-8")
        publish_result(result, args.output)


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--lab-repo", type=Path, required=True)
    parser.add_argument("--binary", type=Path, required=True)
    parser.add_argument("--bundle", type=Path, required=True)
    parser.add_argument("--config", type=Path, required=True, help="quant_lab任务配置或运行的input.json")
    parser.add_argument("--strategy", type=Path, required=True)
    parser.add_argument("--params", type=Path, help="可选参数JSON文件，覆盖配置中的params")
    parser.add_argument("--output", type=Path, required=True)
    args = parser.parse_args()
    try:
        run(args)
    except Exception as error:
        parser.exit(1, f"Python策略回测失败：{error}\n")


if __name__ == "__main__":
    main()
