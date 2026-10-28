#!/usr/bin/env python3
"""启动真实交易服务，以固定到达率经Unix入口施压；只使用延迟木桩和新临时账本。"""
import argparse
from collections import Counter
import hashlib
import json
import math
import os
from pathlib import Path
import platform
import signal
import sqlite3
import subprocess
import sys
import time
import tempfile

from perf_support import git_head, host_metadata, sample_processes

ROOT = Path(__file__).resolve().parents[1]
sys.path.insert(0, str(ROOT / 'adapters/python'))
from quant_bridge.client import DecisionClient
from quant_bridge.load_client import OpenLoopClient


def histogram(values):
    ordered = sorted(values)
    if not ordered:
        return {'count': 0, 'mean_ms': None, 'p50_ms': None, 'p99_ms': None, 'p999_ms': None, 'max_ms': None}
    at = lambda numerator, denominator: ordered[(len(ordered) * numerator + denominator - 1) // denominator - 1] / 1e6
    return {'count': len(ordered), 'mean_ms': sum(ordered) / len(ordered) / 1e6, 'p50_ms': at(50, 100), 'p99_ms': at(99, 100),
            'p999_ms': at(999, 1000), 'max_ms': ordered[-1] / 1e6}


def observe(database, output, stop, ready, pids, interval):
    """独立进程观察提交后的终态行；记录的是可见时刻，精度受轮询与调度影响。"""
    connection = sqlite3.connect(database.resolve().as_uri() + '?mode=ro', uri=True,
                                 isolation_level=None, timeout=1)
    last_sequence = -1
    terminals, resources, gaps = {}, [], []
    last_poll = None
    next_resource = 0
    ready.touch(exist_ok=False)
    try:
        while True:
            rows = connection.execute('SELECT sequence,order_id,purpose,done FROM records WHERE sequence>? ORDER BY sequence LIMIT 8192', (last_sequence,)).fetchall()
            now = time.monotonic_ns()
            if last_poll is not None:
                gaps.append(now - last_poll)
            last_poll = now
            for sequence, order_id, purpose, done in rows:
                last_sequence = sequence
                if purpose == 2 and done:
                    if str(order_id) in terminals:
                        raise RuntimeError('duplicate persisted terminal record')
                    terminals[str(order_id)] = {'terminal_visible_ns': now, 'terminal_sequence': sequence}
            if now >= next_resource:
                resources.extend(sample_processes(pids))
                next_resource = now + 1_000_000_000
            if stop.exists() and len(rows) < 8192:
                break
            time.sleep(interval)
    finally:
        connection.close()
    output.write_text(json.dumps({'terminals': terminals, 'resources': resources,
                                 'poll_gap': histogram(gaps), 'interval_seconds': interval}, indent=2) + '\n')


def verify_run(base, samples, stub):
    """核对真实账本、客户端回执和木桩接收集合；压力下未应答不能被误当成功。"""
    with sqlite3.connect((base / 'cpp.db').as_uri() + '?mode=ro', uri=True) as db:
        if db.execute('PRAGMA quick_check').fetchall() != [('ok',)]:
            raise RuntimeError('C++ database integrity check failed')
        orders = db.execute('SELECT order_id,quantity,limit_price,filled_quantity,filled_amount,fee,side,done,reserved_cash,reserved_position FROM orders').fetchall()
        ids = {row[0] for row in orders}
        if any(row[1:] != (1, 100, 1, 100, 0, 0, 1, 0, 0) for row in orders):
            raise RuntimeError('unexpected persisted order/accounting')
        count = len(ids)
        expected_account = [(2 * count, 1_000_000_000 - 100 * count, 0, count, 0, 0, max(ids, default=0))]
        actual_account = db.execute('SELECT sequence,cash,reserved_cash,position,available_position,reserved_position,max_order_id FROM account_current').fetchall()
        if actual_account != expected_account:
            raise RuntimeError(f'final account mismatch: {actual_account} != {expected_account}')
        if db.execute('SELECT count(*),min(sequence),max(sequence) FROM records').fetchone() != (2 * count + 1, 0, 2 * count):
            raise RuntimeError('storage sequence gap or wrong record count')
        bad = db.execute('SELECT order_id FROM records WHERE order_id>0 GROUP BY order_id HAVING count(*)!=2 OR sum(purpose=1)!=1 OR sum(purpose=2)!=1').fetchall()
        if bad:
            raise RuntimeError('order missing preparation or terminal record')
        preparation_sequences = dict(db.execute('SELECT order_id,sequence FROM records WHERE purpose=1'))
        if any(row.get('status') == 1 and row['save_sequence'] != preparation_sequences.get(row['order_id']) for row in samples):
            raise RuntimeError('client acceptance sequence differs from persisted preparation')
    sent = {row['order_id'] for row in samples if 'sent_ns' in row}
    accepted = {row['order_id'] for row in samples if row.get('status') == 1}
    rejected = {row['order_id'] for row in samples if 'status' in row and row['status'] != 1}
    stub_ids = {row['order_id'] for row in stub if 'accepted_ns' in row}
    if not accepted <= ids <= sent or rejected & ids or ids != stub_ids:
        raise RuntimeError('client, persisted orders and stub submission sets disagree')
    with sqlite3.connect((base / 'broker.db').as_uri() + '?mode=ro', uri=True) as db:
        journal_ids = {row[0] for row in db.execute("SELECT order_id FROM submissions WHERE state='terminal'")}
        if journal_ids != ids or db.execute('SELECT count(*) FROM submissions').fetchone()[0] != count or db.execute('SELECT count(*) FROM reports').fetchone()[0] != count:
            raise RuntimeError('broker journal mismatch')
    return {'passed': True, 'persisted_orders': count, 'client_accepted': len(accepted),
            'persisted_without_client_response': sorted(ids - accepted), 'no_duplicate_submission': True}


def summarize(result, observer, pids):
    rows = [r for r in result['samples'] if r['measured']]
    accepted = [r for r in rows if r.get('status') == 1]
    mstart, mend = result['measured_start_ns'], result['offering_end_ns']
    duration = result['duration_seconds']
    in_window = lambda key: [r for r in result['samples'] if mstart <= r.get(key, -1) < mend]
    metrics = {
        'schedule_to_response': histogram([r['response_ns'] - r['scheduled_ns'] for r in rows if 'response_ns' in r]),
        'schedule_to_acceptance': histogram([r['response_ns'] - r['scheduled_ns'] for r in accepted]),
        'send_start_to_acceptance': histogram([r['response_ns'] - r['send_started_ns'] for r in accepted]),
        'schedule_to_stub_ok': histogram([r['accepted_ns'] - r['scheduled_ns'] for r in rows if 'accepted_ns' in r]),
        'send_start_to_stub_ok': histogram([r['accepted_ns'] - r['send_started_ns'] for r in rows if 'accepted_ns' in r]),
        'schedule_to_terminal_visible': histogram([r['terminal_visible_ns'] - r['scheduled_ns'] for r in rows if 'terminal_visible_ns' in r]),
        'generator_lag': histogram([r['generated_ns'] - r['scheduled_ns'] for r in rows]),
        'client_queue': histogram([r['send_started_ns'] - r['scheduled_ns'] for r in rows if 'sent_ns' in r]),
        'send_start_to_stub_received': histogram([r['received_ns'] - r['send_started_ns'] for r in rows if 'received_ns' in r]),
        'stub_received_to_sdk_start': histogram([r['sdk_started_ns'] - r['received_ns'] for r in rows if 'sdk_started_ns' in r]),
        'stub_sdk_duration': histogram([r['accepted_ns'] - r['sdk_started_ns'] for r in rows if 'accepted_ns' in r]),
    }
    # 逐笔检查时间顺序，不能只检查分位数而漏掉少数负延迟。
    for row in rows:
        for first, second in [('scheduled_ns', 'generated_ns'), ('send_started_ns', 'sent_ns'),
                              ('send_started_ns', 'response_ns'), ('send_started_ns', 'received_ns'),
                              ('received_ns', 'sdk_started_ns'), ('sdk_started_ns', 'accepted_ns'),
                              ('accepted_ns', 'terminal_due_ns'), ('terminal_due_ns', 'report_released_ns'),
                              ('report_released_ns', 'terminal_visible_ns')]:
            if first in row and second in row and row[second] < row[first]:
                raise RuntimeError(f'noncausal timestamp: order {row["order_id"]}: {first} > {second}')
    resource_summary = {}
    for role, pid in pids.items():
        items = [r for r in observer['resources'] if r['pid'] == pid and mstart <= r['time_ns'] <= mend]
        used = None
        if len(items) >= 2:
            used = (items[-1]['cpu_seconds'] - items[0]['cpu_seconds']) / ((items[-1]['time_ns'] - items[0]['time_ns']) / 1e9) * 100
        resource_summary[role] = {'cpu_percent_one_core': used, 'max_rss_kib': max((r['rss_kib'] for r in items), default=None)}
    return {'offered_rps': result['configured_rate'], 'offered': len(rows),
            'arrival_generation_complete': len(result['samples']) == result['planned_offered_total'],
            'accepted_within_timeout': sum(not r.get('timed_out', False) for r in accepted),
            'sent': sum('sent_ns' in r for r in rows), 'responses': sum('response_ns' in r for r in rows),
            'accepted': len(accepted), 'status_counts': dict(Counter(str(r['status']) for r in rows if 'status' in r)),
            'client_dropped': sum(r.get('client_dropped', False) for r in rows),
            'timed_out': sum(r.get('timed_out', False) for r in rows),
            'unanswered_sent': sum('sent_ns' in r and 'response_ns' not in r for r in rows),
            'unsent': sum('sent_ns' not in r and not r.get('client_dropped') for r in rows),
            'sent_rps_in_window': len(in_window('sent_ns')) / duration,
            'accepted_rps_in_window': sum(r.get('status') == 1 for r in in_window('response_ns')) / duration,
            'stub_ok_rps_in_window': len(in_window('accepted_ns')) / duration,
            'terminal_rps_in_window': len(in_window('terminal_visible_ns')) / duration,
            'peak_pending': result['peak_pending'], 'peak_unsent': result['peak_unsent'],
            'transport_error': result['transport_error'], 'latency': metrics, 'resources': resource_summary,
            'terminal_observer_poll_gap': observer['poll_gap']}


def run_one(binary, base, rate, args):
    base.mkdir(mode=0o700)
    # Keep only the socket under a short path; databases stay on the requested disk.
    with tempfile.TemporaryDirectory(prefix='qt-sock-', dir='/tmp') as socket_dir:
        return run_service(binary, base, rate, args, Path(socket_dir) / 'trade.sock')


def run_service(binary, base, rate, args, socket_path):
    configuration = {'execution_id': 20261026, 'symbol': 'STUB.TEST',
                     'account': [1_000_000_000, 0, 0, 0, 0], 'plans': [],
                     'stub': {'ack_delay_ms': args.ack_delay_ms, 'completion_delay_ms': args.completion_delay_ms,
                              'jitter_ms': args.jitter_ms, 'seed': args.seed, 'trace_path': str(base / 'stub.jsonl')}}
    (base / 'broker.json').write_text(json.dumps(configuration))
    command = [str(binary), '--mode', 'stub', '--socket', str(socket_path),
               '--database', str(base / 'cpp.db'), '--journal', str(base / 'broker.db'),
               '--config', str(base / 'broker.json'), '--python', sys.executable]
    environment = {**os.environ, 'PYTHONPATH': str(ROOT / 'adapters/python'), 'PYTHONDONTWRITEBYTECODE': '1'}
    client = DecisionClient(socket_path, 20261026, timeout=5)
    observer_process = None
    pids = {}
    with (base / 'service.log').open('w') as log, (base / 'observer.log').open('w') as observer_log:
        proc = subprocess.Popen(command, cwd=ROOT, env=environment, stdout=log, stderr=subprocess.STDOUT,
                                start_new_session=True)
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
                raise RuntimeError('load test requires a fresh idle account')
            child = subprocess.check_output(['pgrep', '-P', str(proc.pid)], text=True).split()
            if len(child) != 1:
                raise RuntimeError('expected one broker helper child')
            pids = {'cpp_trader': proc.pid, 'broker_helper': int(child[0])}
            (base / 'pids.json').write_text(json.dumps(pids, indent=2) + '\n')
            observer_process = subprocess.Popen([sys.executable, '-B', str(Path(__file__).resolve()), '_observe',
                str(base / 'cpp.db'), str(base / 'observer.json'), str(base / 'observer.stop'),
                str(base / 'observer.ready'), ','.join(map(str, pids.values())), str(args.observe_ms / 1000)],
                cwd=ROOT, env=environment, stdout=observer_log, stderr=subprocess.STDOUT)
            deadline = time.monotonic() + 5
            while not (base / 'observer.ready').exists():
                if observer_process.poll() is not None or time.monotonic() >= deadline:
                    raise RuntimeError(f'observer startup failed; see {base / "observer.log"}')
                time.sleep(0.01)
            load = OpenLoopClient(client.connection, rate=rate, duration=args.duration, warmup=args.warmup,
                                  max_pending=args.max_pending, response_timeout=args.response_timeout,
                                  drain_timeout=args.drain_timeout)
            result = load.run()
            client.close()
            proc.send_signal(signal.SIGTERM)
            if proc.wait(timeout=10) != 0:
                raise RuntimeError(f'service did not drain cleanly; see {base / "service.log"}')
        finally:
            client.close()
            if proc.poll() is None:
                proc.terminate()
                try:
                    proc.wait(timeout=10)
                except subprocess.TimeoutExpired:
                    proc.kill()
                    proc.wait(timeout=5)
            if observer_process is not None:
                (base / 'observer.stop').touch()
                try:
                    observer_process.wait(timeout=5)
                except subprocess.TimeoutExpired:
                    observer_process.kill()
                    observer_process.wait(timeout=5)
    if observer_process.returncode != 0:
        raise RuntimeError(f'observer failed; see {base / "observer.log"}')
    stub = [json.loads(line) for line in (base / 'stub.jsonl').read_text().splitlines()]
    indexed_stub = {r['order_id']: r for r in stub}
    observed = json.loads((base / 'observer.json').read_text())
    for row in result['samples']:
        row.update(indexed_stub.get(row['order_id'], {}))
        row.update(observed['terminals'].get(str(row['order_id']), {}))
    checks = verify_run(base, result['samples'], stub)
    persisted = checks['persisted_orders']
    if len(observed['terminals']) != persisted:
        raise RuntimeError('terminal observer did not cover all persisted orders')
    summary = summarize(result, observed, pids)
    summary.update(correctness=checks, command=command, pids=pids)
    with (base / 'samples.jsonl').open('x') as output:
        for row in result.pop('samples'):
            output.write(json.dumps(row) + '\n')
    (base / 'timeline.json').write_text(json.dumps(result, indent=2) + '\n')
    (base / 'summary.json').write_text(json.dumps(summary, indent=2) + '\n')
    return summary


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument('--binary', type=Path, default=ROOT / 'build/perf-release/cpp_trader')
    parser.add_argument('--output', type=Path, required=True, help='必须是尚不存在的结果目录；数据库位于此处，socket 自动使用独立短路径')
    parser.add_argument('--rates', default='100,300,600,1000', help='预定每秒到达数，逗号分隔')
    parser.add_argument('--duration', type=float, default=10)
    parser.add_argument('--warmup', type=float, default=2)
    parser.add_argument('--rounds', type=int, default=3)
    parser.add_argument('--ack-delay-ms', type=float, default=1)
    parser.add_argument('--completion-delay-ms', type=float, default=1)
    parser.add_argument('--jitter-ms', type=float, default=0)
    parser.add_argument('--seed', type=int, default=42)
    parser.add_argument('--max-pending', type=int, default=4096)
    parser.add_argument('--response-timeout', type=float, default=5)
    parser.add_argument('--drain-timeout', type=float, default=30)
    parser.add_argument('--observe-ms', type=float, default=5)
    args = parser.parse_args()
    try:
        rates = [float(value) for value in args.rates.split(',')]
        if not rates or any(not math.isfinite(x) or not 0 < x <= 100000 for x in rates):
            raise ValueError('rates must be finite numbers in 0..100000')
        if not 1 <= args.rounds <= 30 or not 0 < args.duration <= 120 or not 0 <= args.warmup <= 30:
            raise ValueError('invalid rounds or duration')
        numeric = [args.duration, args.warmup, args.ack_delay_ms, args.completion_delay_ms, args.jitter_ms,
                   args.response_timeout, args.drain_timeout, args.observe_ms]
        if any(not math.isfinite(value) for value in numeric) or any(not 0 <= value <= 10000 for value in numeric[2:5]):
            raise ValueError('invalid finite timing arguments')
        if not 0 < args.response_timeout <= 120 or not 0 < args.drain_timeout <= 120 or not 0 < args.observe_ms <= 1000:
            raise ValueError('invalid observation/response/drain timeout')
        if not 1 <= args.max_pending <= 100000 or any(math.ceil((args.duration + args.warmup) * rate) > 1000000 for rate in rates):
            raise ValueError('invalid max-pending or too many offered requests')
        binary = args.binary.resolve(strict=True)
        cache = (binary.parent / 'CMakeCache.txt').read_text()
        if 'CMAKE_BUILD_TYPE:STRING=Release' not in cache or 'QUANT_SANITIZER:STRING=\n' not in cache:
            raise ValueError('use the repository Release build without sanitizer')
        args.output = args.output.resolve()
    except (ValueError, OSError) as exc:
        parser.error(str(exc))
    args.output.mkdir(parents=True, exist_ok=False, mode=0o700)
    metadata = {'started_utc': time.strftime('%Y-%m-%dT%H:%M:%SZ', time.gmtime()), 'platform': platform.platform(),
                'python': sys.version, 'sqlite_runtime': sqlite3.sqlite_version, 'clock': str(time.get_clock_info('monotonic')),
                'build_cache_flags': [line for line in cache.splitlines() if line.startswith(('CMAKE_CXX_FLAGS', 'CMAKE_BUILD_TYPE:', 'CMAKE_CXX_COMPILER:', 'QUANT_SANITIZER:'))],
                'binary': str(binary), 'binary_sha256': hashlib.sha256(binary.read_bytes()).hexdigest(),
                'parameters': {key: str(value) if isinstance(value, Path) else value for key, value in vars(args).items()},
                'git_head': git_head(ROOT), 'host': host_metadata(),
                'source_sha256': {str(p.relative_to(ROOT)): hashlib.sha256(p.read_bytes()).hexdigest()
                    for folder in ['src', 'include', 'adapters/python/quant_bridge', 'tools'] for p in (ROOT / folder).glob('*') if p.is_file()},
                'load': 'open-loop scheduled arrivals; one current protocol connection; send and receive independent; no retries',
                'latency': 'primary origin is scheduled arrival, includes client/socket queues; pre-send-call origin additionally provided; terminal is read-only observer visibility'}
    (args.output / 'metadata.json').write_text(json.dumps(metadata, indent=2) + '\n')
    summaries = []
    for round_id in range(1, args.rounds + 1):
        # 各档保持从低到高，方便观察积压拐点；每档、每轮均启动新服务和新账本。
        for rate in rates:
            tag = f'r{round_id}-rate{rate:g}'
            try:
                summary = run_one(binary, args.output / tag, rate, args)
            except Exception as exc:
                (args.output / 'failure.json').write_text(json.dumps({'run': tag, 'error': repr(exc)}, indent=2) + '\n')
                raise
            row = {'round': round_id, **summary}
            summaries.append(row)
            with (args.output / 'runs.jsonl').open('a') as output:
                output.write(json.dumps(row) + '\n')
            print(json.dumps({key: row[key] for key in ['round', 'offered_rps', 'accepted_rps_in_window', 'offered',
                              'accepted', 'client_dropped', 'timed_out', 'peak_pending']} |
                             {'acceptance_latency_ms': row['latency']['schedule_to_acceptance'],
                              'stub_ok_latency_ms': row['latency']['schedule_to_stub_ok']}), flush=True)
    (args.output / 'summary.json').write_text(json.dumps(summaries, indent=2) + '\n')
    metadata['host_after'] = host_metadata()
    (args.output / 'metadata.json').write_text(json.dumps(metadata, indent=2) + '\n')
    print(f'Results: {args.output}', flush=True)


if __name__ == '__main__':
    def interrupted(signum, frame):
        raise KeyboardInterrupt(f'interrupted by signal {signum}')
    signal.signal(signal.SIGTERM, interrupted)
    if len(sys.argv) > 1 and sys.argv[1] == '_observe':
        observe(Path(sys.argv[2]), Path(sys.argv[3]), Path(sys.argv[4]), Path(sys.argv[5]),
                [int(pid) for pid in sys.argv[6].split(',')], float(sys.argv[7]))
    else:
        main()
