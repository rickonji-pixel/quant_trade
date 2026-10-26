#!/usr/bin/env python3
"""串行测量；每轮新建数据库，计时结束后逐表核账。只运行内存模拟券商。"""
import argparse
import hashlib
import json
import platform
import sqlite3
import statistics
import subprocess
import time
from pathlib import Path


def verify_database(path, total):
    # 不重放记账；直接核对本负载唯一确定的最终值和操作流水完整性。
    with sqlite3.connect(path.resolve().as_uri() + '?mode=ro', uri=True) as db:
        checks = {
            'integrity': db.execute('PRAGMA quick_check').fetchall() == [('ok',)],
            'account': db.execute('SELECT sequence,cash,reserved_cash,position,available_position,reserved_position,max_order_id FROM account_current').fetchall()
                       == [(2 * total, 1_000_000_000 - 100 * total, 0, total, 0, 0, total)],
            'order_ids': db.execute('SELECT count(*),min(order_id),max(order_id) FROM orders').fetchone() == (total, 1, total),
            'orders': db.execute('SELECT count(*) FROM orders WHERE quantity!=1 OR limit_price!=100 OR filled_quantity!=1 OR filled_amount!=100 OR fee!=0 OR side!=0 OR done!=1 OR reserved_cash!=0 OR reserved_position!=0 OR purpose!=2').fetchone() == (0,),
            'record_sequences': db.execute('SELECT count(*),min(sequence),max(sequence) FROM records').fetchone() == (2 * total + 1, 0, 2 * total),
            'record_counts': db.execute('SELECT purpose,count(*) FROM records GROUP BY purpose ORDER BY purpose').fetchall() == [(0, 1), (1, total), (2, total)],
            'record_orders': db.execute('SELECT count(*) FROM (SELECT order_id FROM records WHERE order_id>0 GROUP BY order_id HAVING count(*)!=2 OR sum(purpose=1)!=1 OR sum(purpose=2)!=1)').fetchone() == (0,),
        }
    if not all(checks.values()):
        raise RuntimeError(f'database verification failed: {checks}')
    return checks


def summarize(rows):
    result = {}
    for mode, variant in sorted({(r['mode'], r['variant']) for r in rows}):
        subset = [r for r in rows if r['mode'] == mode and r['variant'] == variant]
        result[f'{mode}/{variant}'] = {
            key: {'min': min(values), 'median': statistics.median(values), 'max': max(values)}
            for key in ['orders_per_second', 'p50_ns', 'p99_ns', 'max_ns', 'cpu_percent_one_core',
                        'completion_queries', 'iterations', 'place_retries', 'observed_peak_inflight']
            if (values := [r[key] for r in subset])
        }
    return result


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument('--binary', type=Path, required=True)
    parser.add_argument('--output', type=Path, required=True, help='必须是尚不存在的输出目录')
    parser.add_argument('--rounds', type=int, default=5)
    parser.add_argument('--core-count', type=int, default=1_000_000)
    parser.add_argument('--sqlite-count', type=int, default=10_000)
    args = parser.parse_args()
    if not (1 <= args.rounds <= 30 and 1 <= args.core_count <= 1_000_000 and 1 <= args.sqlite_count <= 1_000_000):
        parser.error('rounds must be 1..30; counts must be 1..1000000')
    args.binary = args.binary.resolve(strict=True)
    args.output = args.output.resolve()
    args.output.mkdir(parents=True, exist_ok=False)
    root = Path(__file__).resolve().parents[1]
    metadata = {
        'started_utc': time.strftime('%Y-%m-%dT%H:%M:%SZ', time.gmtime()),
        'platform': platform.platform(), 'binary': str(args.binary),
        'binary_sha256': hashlib.sha256(args.binary.read_bytes()).hexdigest(),
        'rounds': args.rounds, 'core_count': args.core_count, 'sqlite_count': args.sqlite_count,
        'load': 'closed-loop; one-share buys at 100 integer money units; 128 warmup; max 64 active; one terminal report per order',
        'latency': 'successful place entry to observation of terminal storage acknowledgment; excludes failed place attempts and external queues',
        'cpu': 'process user+system CPU during timed region / wall time; 100% = one core; both C++ threads included',
        'source_sha256': {str(p.relative_to(root)): hashlib.sha256(p.read_bytes()).hexdigest()
                          for folder in ['src', 'include', 'benchmark'] for p in (root / folder).glob('*') if p.is_file()},
    }
    (args.output / 'metadata.json').write_text(json.dumps(metadata, indent=2) + '\n')
    rows = []
    for round_id in range(args.rounds):
        for mode, count in [('core', args.core_count), ('sqlite', args.sqlite_count)]:
            variants = [('original_polling', 'busy', 'always'), ('progress_only', 'busy', 'progress')]
            if mode == 'sqlite':
                variants.append(('idle_sleep', 'sleep', 'progress'))
            # 同一轮不同时运行两个负载；轮换先后，减少固定顺序造成的偏差。
            offset = round_id % len(variants)
            for variant, wait, scan in variants[offset:] + variants[:offset]:
                database = args.output / f'{mode}-{round_id + 1}-{variant}.db'
                command = [str(args.binary), mode, str(count)]
                if mode == 'sqlite':
                    command.append(str(database))
                command += [f'--wait={wait}', f'--completion-scan={scan}']
                start = time.monotonic()
                completed = subprocess.run(command, capture_output=True, text=True, timeout=135)
                row = {'round': round_id + 1, 'variant': variant, 'command': command,
                       'process_wall_seconds': time.monotonic() - start, 'returncode': completed.returncode,
                       'stderr': completed.stderr}
                if completed.returncode:
                    (args.output / 'failure.json').write_text(json.dumps(row, indent=2) + '\n')
                    raise RuntimeError(f'benchmark failed: {row}')
                row.update(json.loads(completed.stdout))
                if mode == 'sqlite':
                    row['database_checks'] = verify_database(database, count + row['warmup'])
                rows.append(row)
                with (args.output / 'runs.jsonl').open('a') as log:
                    log.write(json.dumps(row) + '\n')
                print(json.dumps({k: row[k] for k in ['mode', 'round', 'variant', 'orders_per_second',
                                'p50_ns', 'p99_ns', 'max_ns', 'cpu_percent_one_core', 'observed_peak_inflight']}), flush=True)
    (args.output / 'summary.json').write_text(json.dumps(summarize(rows), indent=2) + '\n')
    print(f'Results: {args.output}', flush=True)


if __name__ == '__main__':
    main()
