#!/usr/bin/env python3
"""顺序执行优化构建的基础结构基准，轮换场景顺序，保留每轮结果和构建证据。"""
import argparse
import hashlib
import json
import os
from pathlib import Path
import platform
import shlex
import subprocess
import sys
import time

from perf_support import git_head, host_metadata

ROOT = Path(__file__).resolve().parents[1]


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument('--binary', type=Path, default=ROOT / 'build/structures-o2/structure_benchmark')
    parser.add_argument('--output', type=Path, required=True)
    parser.add_argument('--count', type=int, default=10_000_000)
    parser.add_argument('--rounds', type=int, default=3)
    parser.add_argument('--warmup', type=int, default=100_000)
    parser.add_argument('--producer-cpu', type=int)
    parser.add_argument('--consumer-cpu', type=int)
    args = parser.parse_args()
    if not 1 <= args.count <= 1_000_000_000 or not 1 <= args.rounds <= 30 or not 0 <= args.warmup <= 10_000_000:
        parser.error('invalid count/rounds/warmup')
    binary = args.binary.resolve(strict=True)
    cache = (binary.parent / 'CMakeCache.txt').read_text()
    commands = json.loads((binary.parent / 'compile_commands.json').read_text())
    if 'CMAKE_BUILD_TYPE:STRING=Release' not in cache:
        parser.error('Release build required')
    for row in commands:
        flags = shlex.split(row['command']) if 'command' in row else row['arguments']
        optimization = [f for f in flags if f.startswith('-O')]
        if not optimization or optimization[-1] not in ('-O2', '-O3') or any(f.startswith(('-fsanitize', '-flto')) for f in flags):
            parser.error('requires -O2/-O3 without sanitizers or LTO')
    args.output = args.output.resolve()
    args.output.mkdir(parents=True, exist_ok=False)
    source_files = [ROOT / 'include/spsc_queue.h', ROOT / 'include/order_pool.h', ROOT / 'include/order_state.h', ROOT / 'include/order.h',
                    ROOT / 'benchmark/structure_benchmark.cpp', ROOT / 'benchmark/structure_heap.cpp', ROOT / 'benchmark/platform.h', ROOT / 'benchmark/CMakeLists.txt', ROOT / 'tools/perf_support.py', Path(__file__).resolve()]
    metadata = {'platform': platform.platform(), 'cpu_count': os.cpu_count(), 'python': sys.version,
                'started_utc': time.strftime('%Y-%m-%dT%H:%M:%SZ', time.gmtime()),
                'binary': str(binary), 'binary_sha256': hashlib.sha256(binary.read_bytes()).hexdigest(),
                'git_head': git_head(ROOT), 'host': host_metadata(),
                'source_sha256': {str(p.relative_to(ROOT)): hashlib.sha256(p.read_bytes()).hexdigest() for p in source_files},
                'parameters': {k: str(v) if isinstance(v, Path) else v for k, v in vars(args).items()},
                'method': 'sequential runs; each case warms up separately; case order rotates/reverses; batch wall/CPU timing; queue latency only from separate sampled runs; no baseline subtraction',
                'compile_commands': commands}
    (args.output / 'metadata.json').write_text(json.dumps(metadata, indent=2) + '\n')
    (args.output / 'CMakeCache.txt').write_text(cache)
    cases = [(name, capacity, sample) for capacity in (16, 1024) for sample in (0, 64) for name in ('spsc', 'mutex')]
    cases += [(name, 16, 0) for name in ('pool', 'heap', 'clock', 'empty')]
    results = []
    for round_id in range(1, args.rounds+1):
        offset = (round_id-1)*3 % len(cases)
        ordered = cases[offset:] + cases[:offset]
        if round_id % 2 == 0:
            ordered = ordered[::-1]
        for name, capacity, sample in ordered:
            command = [str(binary), f'--case={name}', f'--count={args.count}', f'--warmup={args.warmup}',
                       f'--capacity={capacity}', f'--sample-every={sample}']
            if name in ('spsc', 'mutex'):
                for role in ('producer', 'consumer'):
                    cpu = getattr(args, f'{role}_cpu')
                    if cpu is not None: command.append(f'--{role}-cpu={cpu}')
            tag = f'r{round_id}-{name}-c{capacity}-sample{sample}'
            try:
                proc = subprocess.run(command, capture_output=True, text=True, timeout=300)
                (args.output / f'{tag}.stdout').write_text(proc.stdout)
                (args.output / f'{tag}.stderr').write_text(proc.stderr)
                if proc.returncode: raise RuntimeError(f'{tag} failed with exit {proc.returncode}')
                row = {'round': round_id, **json.loads(proc.stdout), 'command': command}
                if row['correctness'] != 'passed': raise RuntimeError('validation failed')
                results.append(row)
                with (args.output / 'runs.jsonl').open('a') as f: f.write(json.dumps(row) + '\n')
                print(json.dumps({k: row[k] for k in ('round','case','capacity','sample_every','operations_per_second','amortized_ns_per_operation','correctness')}), flush=True)
            except Exception as exc:
                (args.output / 'failure.json').write_text(json.dumps({'command': command, 'error': repr(exc)}, indent=2)+'\n')
                raise
    (args.output / 'summary.json').write_text(json.dumps(results, indent=2) + '\n')
    metadata['host_after'] = host_metadata()
    (args.output / 'metadata.json').write_text(json.dumps(metadata, indent=2) + '\n')
    print(f'Results: {args.output}', flush=True)


if __name__ == '__main__':
    main()
