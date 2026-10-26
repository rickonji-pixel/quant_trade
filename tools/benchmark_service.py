#!/usr/bin/env python3
"""离线跨进程基准：Unix接单→Python模拟券商→C++终态落盘确认。单笔闭环。"""
import argparse
import hashlib
import json
import os
from pathlib import Path
import signal
import sqlite3
import subprocess
import sys
import time

ROOT = Path(__file__).resolve().parents[1]
sys.path.insert(0, str(ROOT / 'adapters/python'))
from quant_bridge.client import DecisionClient, PlanStatus
from run_engine_benchmarks import verify_database


def distribution(values):
    ordered = sorted(values)
    return {'p50_ns': ordered[(len(ordered) * 50 + 99) // 100 - 1],
            'p99_ns': ordered[(len(ordered) * 99 + 99) // 100 - 1], 'max_ns': ordered[-1]}


def run(binary, base, count, warmup):
    base.mkdir(mode=0o700)
    config = base / 'broker.json'
    config.write_text(json.dumps({'execution_id': 10, 'symbol': '600036.SH',
                                 'account': [1_000_000_000, 0, 0, 0, 0], 'plans': []}))
    command = [str(binary), '--mode', 'demo', '--socket', str(base / 'trade.sock'),
               '--database', str(base / 'cpp.db'), '--journal', str(base / 'broker.db'),
               '--config', str(config), '--python', sys.executable]
    env = {**os.environ, 'PYTHONPATH': str(ROOT / 'adapters/python'), 'PYTHONDONTWRITEBYTECODE': '1'}
    client = DecisionClient(base / 'trade.sock', 10, timeout=5)
    acceptance, terminal = [], []
    queries = 0
    with (base / 'service.log').open('w') as log:
        proc = subprocess.Popen(command, env=env, stdout=log, stderr=subprocess.STDOUT,
                                start_new_session=True, cwd=ROOT)
        try:
            deadline = time.monotonic() + 10
            while True:
                if proc.poll() is not None:
                    raise RuntimeError(f'service exited; see {base / "service.log"}')
                try:
                    state = client.connect()
                    break
                except OSError:
                    if time.monotonic() >= deadline:
                        raise TimeoutError('service startup timed out')
                    time.sleep(0.01)
            if state[6] != 0 or state[8] != 0:
                raise RuntimeError('benchmark requires fresh idle account')
            for order_id in range(1, count + warmup + 1):
                if order_id == warmup + 1:
                    measured_start = time.perf_counter_ns()
                plan = [order_id, 0, 1, 100, 1, 2_000_000, 1, 1, 0]
                start = time.perf_counter_ns()
                reply = client.submit(plan)
                accepted = time.perf_counter_ns()
                if reply[1] != PlanStatus.ACCEPTED or reply[4] != 2 * order_id - 1:
                    raise RuntimeError(f'unexpected acceptance: {reply}')
                deadline = time.monotonic() + 5
                while True:
                    state = client.get_account()
                    # GetAccount的余额来自工作账户，单看余额不足以证明落盘。
                    # 必须同时确认保存序号与活动订单归零，才能判定本单终态已保存。
                    if order_id > warmup:
                        queries += 1
                    if state[6] == 2 * order_id and state[8] == 0:
                        if state[1:6] != (1_000_000_000 - order_id * 100, 0, order_id, 0, 0):
                            raise RuntimeError(f'account mismatch: {state}')
                        break
                    if time.monotonic() >= deadline:
                        raise TimeoutError('terminal acknowledgment timed out')
                    time.sleep(0.0005)
                ended = time.perf_counter_ns()
                if order_id > warmup:
                    acceptance.append(accepted - start)
                    terminal.append(ended - start)
            seconds = (time.perf_counter_ns() - measured_start) / 1e9
            client.close()
            proc.send_signal(signal.SIGTERM)
            if proc.wait(timeout=8) != 0:
                raise RuntimeError(f'service did not drain cleanly; see {base / "service.log"}')
        finally:
            client.close()
            if proc.poll() is None:
                proc.terminate()
                try:
                    proc.wait(timeout=8)
                except subprocess.TimeoutExpired:
                    # 只清理本工具创建的进程组，不操作其他调试/交易实例。
                    os.killpg(proc.pid, signal.SIGKILL)
                    proc.wait()
    checks = verify_database(base / 'cpp.db', count + warmup)
    with sqlite3.connect((base / 'broker.db').as_uri() + '?mode=ro', uri=True) as db:
        expected = count + warmup
        if db.execute("SELECT count(*) FROM submissions WHERE state='terminal'").fetchone() != (expected,) or db.execute('SELECT count(*) FROM reports').fetchone() != (expected,):
            raise RuntimeError('broker journal mismatch')
    return {'count': count, 'warmup': warmup, 'max_inflight': 1, 'seconds': seconds,
            'orders_per_second': count / seconds, 'acceptance': distribution(acceptance),
            'terminal_observed': distribution(terminal), 'query_count': queries,
            'database_checks': checks, 'service_returncode': proc.returncode,
            'terminal_detection': 'GetAccount committed_sequence=2*order_id and active_orders=0; poll sleep 500us plus socket roundtrip; observation delay included',
            'command': command}


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument('--binary', type=Path, required=True)
    parser.add_argument('--output', type=Path, required=True)
    parser.add_argument('--rounds', type=int, default=5)
    parser.add_argument('--count', type=int, default=200)
    args = parser.parse_args()
    if not (1 <= args.rounds <= 30 and 1 <= args.count <= 10000):
        parser.error('rounds must be 1..30; count must be 1..10000')
    args.output = args.output.resolve()
    args.binary = args.binary.resolve(strict=True)
    if len(os.fsencode(args.output / 'round-30/trade.sock')) >= 104:
        parser.error('use a shorter output path for Unix socket')
    args.output.mkdir(parents=True, exist_ok=False)
    metadata = {'binary': str(args.binary), 'binary_sha256': hashlib.sha256(args.binary.read_bytes()).hexdigest(),
                'python': sys.version, 'sqlite_runtime': sqlite3.sqlite_version,
                'load': 'serial closed-loop; local Python DemoAdapter; no quant_lab strategy/outbox; no Futu/network',
                'source_sha256': {str(p.relative_to(ROOT)): hashlib.sha256(p.read_bytes()).hexdigest()
                                  for p in (ROOT / 'adapters/python/quant_bridge').glob('*.py')}}
    (args.output / 'metadata.json').write_text(json.dumps(metadata, indent=2) + '\n')
    for round_id in range(1, args.rounds + 1):
        row = {'round': round_id, **run(args.binary, args.output / f'round-{round_id}', args.count, 32)}
        with (args.output / 'runs.jsonl').open('a') as log:
            log.write(json.dumps(row) + '\n')
        print(json.dumps({key: row[key] for key in ['round', 'orders_per_second', 'acceptance', 'terminal_observed']}), flush=True)


if __name__ == '__main__':
    main()
