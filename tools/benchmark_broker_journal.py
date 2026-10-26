#!/usr/bin/env python3
"""只测Python券商日志的终态回报保存；每轮新库，不包含券商轮询等待或C++记账。"""
import argparse
import hashlib
import json
from pathlib import Path
import sqlite3
import sys
import time

ROOT = Path(__file__).resolve().parents[1]
sys.path.insert(0, str(ROOT / 'adapters/python'))
from quant_bridge.journal import Journal
from benchmark_service import distribution


def split_report(journal, report):
    """2026-10-26修改前的SQL顺序，保留为对照：两次独立提交。"""
    with journal.connection:
        journal.connection.execute('INSERT INTO reports(order_id,payload) VALUES(?,?)',
                                   (report[0], json.dumps(report)))
    if report[4]:
        journal.connection.execute("UPDATE submissions SET state='terminal' WHERE order_id=?", (report[0],))
        journal.connection.commit()


def run(path, count, variant):
    journal = Journal(path, 10, '600036.SH')
    try:
        warmup = 128
        # 预先建立已接单的测试状态，不把准备测试数据的时间算进终态保存。
        with journal.connection:
            journal.connection.executemany('INSERT INTO submissions VALUES(?,?,\'accepted\',?,NULL)',
                ((i, json.dumps({'id': i, 'side': 0, 'quantity': 1, 'price': 100}), f'demo-{i}')
                 for i in range(1, count + warmup + 1)))
        commits = 0
        def trace(sql):
            nonlocal commits
            if sql == 'COMMIT':
                commits += 1
        journal.connection.set_trace_callback(trace)
        save = (lambda report: split_report(journal, report)) if variant == 'split' else journal.record_report
        samples = []
        for i in range(1, count + warmup + 1):
            if i == warmup + 1:
                commits = 0
                cpu_start = time.process_time()
                wall_start = time.perf_counter_ns()
            start = time.perf_counter_ns()
            save((i, 1, 100, 0, 1))
            end = time.perf_counter_ns()
            if i > warmup:
                samples.append(end - start)
        seconds = (time.perf_counter_ns() - wall_start) / 1e9
        cpu = time.process_time() - cpu_start
        journal.connection.set_trace_callback(None)
        expected_commits = count * (2 if variant == 'split' else 1)
        if commits != expected_commits:
            raise RuntimeError(f'expected {expected_commits} commits, got {commits}; check implementation')
        pragmas = {name: journal.connection.execute('PRAGMA ' + name).fetchone()[0]
                   for name in ['journal_mode', 'synchronous', 'fullfsync', 'wal_autocheckpoint']}
    finally:
        journal.close()
    with sqlite3.connect(path.as_uri() + '?mode=ro', uri=True) as db:
        if db.execute('SELECT count(*) FROM reports').fetchone() != (count + warmup,) or db.execute("SELECT count(*) FROM submissions WHERE state='terminal'").fetchone() != (count + warmup,) or db.execute('PRAGMA quick_check').fetchall() != [('ok',)]:
            raise RuntimeError('journal verification failed')
    return {'variant': variant, 'count': count, 'warmup': warmup, 'seconds': seconds,
            'reports_per_second': count / seconds, **distribution(samples), 'commits': commits,
            'cpu_percent_one_core': cpu / seconds * 100, 'pragmas': pragmas, 'verified': True}


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument('--output', type=Path, required=True)
    parser.add_argument('--count', type=int, default=2000)
    parser.add_argument('--rounds', type=int, default=5)
    args = parser.parse_args()
    if not (1 <= args.count <= 100000 and 1 <= args.rounds <= 30):
        parser.error('count must be 1..100000; rounds must be 1..30')
    args.output = args.output.resolve()
    args.output.mkdir(parents=True, exist_ok=False)
    metadata = {'python': sys.version, 'sqlite_runtime': sqlite3.sqlite_version,
                'journal_sha256': hashlib.sha256((ROOT / 'adapters/python/quant_bridge/journal.py').read_bytes()).hexdigest(),
                'benchmark_sha256': hashlib.sha256(Path(__file__).read_bytes()).hexdigest(),
                'boundary': 'one terminal report: durable raw report + durable terminal marker; excludes preparation, broker polling, IPC and C++ storage',
                'trace_callback': 'COMMIT counting enabled in both variants'}
    (args.output / 'metadata.json').write_text(json.dumps(metadata, indent=2) + '\n')
    for round_id in range(1, args.rounds + 1):
        for variant in (['split', 'atomic'] if round_id % 2 else ['atomic', 'split']):
            row = {'round': round_id, **run(args.output / f'{round_id}-{variant}.db', args.count, variant)}
            with (args.output / 'runs.jsonl').open('a') as log:
                log.write(json.dumps(row) + '\n')
            print(json.dumps(row), flush=True)


if __name__ == '__main__':
    main()
