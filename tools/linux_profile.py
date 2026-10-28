#!/usr/bin/env python3
"""在 Linux 上启动独立模拟负载，只采集其被测进程，输出 perf 记录和火焰图。"""
import argparse
import hashlib
import json
import math
import os
from pathlib import Path
import platform
import shutil
import subprocess
import sys
import time
import xml.etree.ElementTree as ET

from perf_support import git_head, host_metadata, parse_linux_stat

ROOT = Path(__file__).resolve().parents[1]
GROUPS = {
    'software': 'task-clock,context-switches,cpu-migrations,page-faults',
    'cpu': '{cycles:u,instructions:u}',
    'branch': '{branches:u,branch-misses:u}',
    'cache': '{cache-references:u,cache-misses:u}',
    'tlb': '{dTLB-loads:u,dTLB-load-misses:u}',
}


def perf_command(mode, output, args, *, pid=None, command=None, group=None):
    if (pid is None) == (command is None):
        raise ValueError('exactly one of pid or command is required')
    cmd = [args.perf, mode]
    if mode == 'record':
        cmd += ['-F', str(args.frequency), '-e', args.event, '--call-graph', args.call_graph,
                '-o', str(output / 'perf.data')]
    else:
        cmd += ['-x', ',', '-e', GROUPS[group], '-o', str(output / 'stat.csv')]
    if pid is not None:
        cmd += ['-p', str(pid), '--', 'sleep', str(args.seconds)]
    else:
        cmd += ['--', *command]
    return cmd


def stop_process(proc):
    if proc.poll() is not None:
        return
    # Only processes started by this invocation; never pkill or kill by a stale saved PID.
    proc.send_signal(__import__('signal').SIGINT)
    try:
        proc.wait(timeout=20)
    except subprocess.TimeoutExpired:
        proc.terminate()
        try:
            proc.wait(timeout=5)
        except subprocess.TimeoutExpired:
            proc.kill()
            proc.wait(timeout=5)


def render_flamegraph(directory, args, title):
    """Reject empty captures; keep perf.data and errors instead of producing a misleading SVG."""
    script = [args.perf, 'script', '-F', 'comm,pid,tid,cpu,time,event,ip,sym,dso', '-i', str(directory / 'perf.data')]
    with (directory / 'perf.stacks').open('w') as out, (directory / 'script.log').open('w') as err:
        subprocess.run(script, stdout=out, stderr=err, check=True, timeout=120)
    collapse = ['perl', str(args.flamegraph_dir / 'stackcollapse-perf.pl'), '--tid', str(directory / 'perf.stacks')]
    with (directory / 'perf.folded').open('w') as out, (directory / 'collapse.log').open('w') as err:
        subprocess.run(collapse, stdout=out, stderr=err, check=True, timeout=120)
    samples = unknown = 0
    for line in (directory / 'perf.folded').read_text().splitlines():
        stack, count = line.rsplit(' ', 1)
        weight = int(count)
        if weight < 0:
            raise RuntimeError('negative folded sample count')
        samples += weight
        if '[unknown]' in stack:
            unknown += weight
    if not samples:
        raise RuntimeError('未采到可绘制的调用栈；查看 perf.log/script.log，延长采样或检查 perf 权限与事件支持。')
    command = ['perl', str(args.flamegraph_dir / 'flamegraph.pl'), '--title', title,
               '--countname', 'samples', str(directory / 'perf.folded')]
    pending = directory / 'flamegraph.pending.svg'
    with pending.open('w') as out, (directory / 'render.log').open('w') as err:
        subprocess.run(command, stdout=out, stderr=err, check=True, timeout=120)
    if ET.parse(pending).getroot().tag != '{http://www.w3.org/2000/svg}svg':
        raise RuntimeError('renderer did not emit SVG')
    pending.rename(directory / 'flamegraph.svg')
    with (directory / 'report.txt').open('w') as out, (directory / 'report.log').open('w') as err:
        subprocess.run([args.perf, 'report', '--stdio', '-i', str(directory / 'perf.data')],
                       stdout=out, stderr=err, check=True, timeout=120)
    return {'svg': str(directory / 'flamegraph.svg'), 'samples': samples,
            'samples_with_unknown_frames': unknown, 'event': args.event,
            'scope': 'on-CPU user-space samples, not elapsed/request latency; thread IDs preserved'}


def finish_capture(path, args, returncode, title):
    if returncode:
        return {'status': 'failed', 'returncode': returncode, 'log': str(path / 'perf.log')}
    if args.mode == 'stat':
        text = (path / 'stat.csv').read_text()
        unavailable = not text.strip() or any(s in text.lower() for s in ('not supported', 'not counted', '<not', 'permission', 'error'))
        return {'status': 'unavailable' if unavailable else 'ok', 'csv': str(path / 'stat.csv'),
                'note': 'Inspect event running percentage; do not replace missing counters with zero.'}
    try:
        return {'status': 'ok', **render_flamegraph(path, args, title)}
    except (OSError, ValueError, RuntimeError, subprocess.SubprocessError, ET.ParseError) as exc:
        return {'status': 'failed', 'error': str(exc), 'directory': str(path)}


def wait_for_pids(load, file, timeout=20):
    deadline = time.monotonic() + timeout
    while time.monotonic() < deadline:
        if load.poll() is not None:
            raise RuntimeError('模拟负载在服务就绪前退出，查看 load.log')
        try:
            pids = json.loads(file.read_text())
            if set(pids) == {'cpp_trader', 'broker_helper'}:
                return pids
        except (FileNotFoundError, json.JSONDecodeError):
            pass
        time.sleep(.05)
    raise RuntimeError('等待模拟服务进程超时，查看 load.log')


def verify_process_tree(pids, load_pid):
    # Confirm that both targets still belong to this run immediately before attaching.
    for role, parent in [('cpp_trader', load_pid), ('broker_helper', pids['cpp_trader'])]:
        text = Path(f'/proc/{pids[role]}/stat').read_text()
        stat = parse_linux_stat(text, os.sysconf('SC_CLK_TCK'), os.sysconf('SC_PAGE_SIZE'))
        if stat['parent_pid'] != parent:
            raise RuntimeError('进程关系已改变，拒绝采集可能复用的 PID')


def service_capture(path, args, group):
    # This is an explicitly instrumented diagnostic run; never mix with baseline.
    load_command = [sys.executable, '-B', str(ROOT / 'tools/service_load.py'), '--binary', str(args.binary),
        '--output', str(path / 'load'), '--rates', str(args.rate), '--rounds', '1',
        '--duration', str(args.seconds + 5), '--warmup', str(args.warmup), '--ack-delay-ms', str(args.ack_delay_ms)]
    captures = []
    result = {'load_command': load_command, 'group': group, 'roles': {}}
    with (path / 'load.log').open('w') as log:
        load = subprocess.Popen(load_command, stdout=log, stderr=subprocess.STDOUT)
        try:
            pids = wait_for_pids(load, path / 'load' / f'r1-rate{args.rate:g}' / 'pids.json')
            deadline = time.monotonic() + args.warmup + 1
            while time.monotonic() < deadline:
                if load.poll() is not None:
                    raise RuntimeError('负载在采集前退出')
                time.sleep(.05)
            verify_process_tree(pids, load.pid)
            result['pids'] = pids
            for role in args.roles:
                output = path / role
                output.mkdir()
                cmd = perf_command(args.mode, output, args, pid=pids[role], group=group)
                (output / 'command.json').write_text(json.dumps(cmd, indent=2)+'\n')
                f = (output / 'perf.log').open('w')
                try:
                    proc = subprocess.Popen(cmd, stdout=f, stderr=subprocess.STDOUT, env={**os.environ, 'LC_ALL': 'C'})
                except BaseException:
                    f.close()
                    raise
                captures.append((role, output, proc, f))
            codes = {role: proc.wait(timeout=args.seconds + 20) for role, output, proc, f in captures}
            # Let accepted work drain and verify the actual databases, even if perf is unavailable.
            code = load.wait(timeout=60)
            result['load_returncode'] = code
            if code:
                result['load_error'] = '模拟负载或账本校验失败，查看 load.log；采样仍保留作诊断。'
            for role, output, proc, f in captures:
                f.close()
                result['roles'][role] = finish_capture(output, args, codes[role], f'{role}: {args.event}')
        finally:
            for role, output, proc, f in captures:
                stop_process(proc)
                f.close()
            stop_process(load)
    return result


def structure_capture(path, args, group):
    command = [str(args.binary), f'--case={args.target}', f'--count={args.count}',
               f'--capacity={args.capacity}', '--sample-every=0']
    cmd = perf_command(args.mode, path, args, command=command, group=group)
    (path / 'command.json').write_text(json.dumps(cmd, indent=2)+'\n')
    with (path / 'perf.log').open('w') as log:
        proc = subprocess.Popen(cmd, stdout=log, stderr=subprocess.STDOUT, env={**os.environ, 'LC_ALL':'C'})
        try:
            code = proc.wait(timeout=300)
        finally:
            stop_process(proc)
    return {'command': cmd, 'group': group, 'roles': {args.target: finish_capture(path, args, code, f'{args.target}: {args.event}')}}


def main():
    p = argparse.ArgumentParser(description=__doc__)
    p.add_argument('--target', choices=['service','spsc','mutex','pool','heap'], default='service')
    p.add_argument('--mode', choices=['record','stat'], default='record')
    p.add_argument('--output', type=Path, required=True)
    p.add_argument('--binary', type=Path)
    p.add_argument('--perf', default='perf')
    p.add_argument('--flamegraph-dir', type=Path, default=ROOT / 'tools/vendor/FlameGraph')
    p.add_argument('--seconds', type=int, default=20, help='service 采集秒数；基础结构按 count 运行')
    p.add_argument('--frequency', type=int, default=99)
    p.add_argument('--event', default='cpu-clock:u', help='默认软件 CPU 时钟，适用于未暴露硬件计数器的 CVM；可指定 cycles:u')
    p.add_argument('--call-graph', choices=['dwarf,16384','fp'], default='dwarf,16384')
    p.add_argument('--stat-group', choices=['all',*GROUPS], default='all')
    p.add_argument('--roles', default='cpp_trader,broker_helper')
    p.add_argument('--rate', type=float, default=600)
    p.add_argument('--warmup', type=float, default=2)
    p.add_argument('--ack-delay-ms', type=float, default=1)
    p.add_argument('--count', type=int, default=100_000_000)
    p.add_argument('--capacity', type=int, choices=[16,1024], default=16)
    a=p.parse_args()
    if platform.system() != 'Linux': p.error('perf 采集只能在 Linux/CVM 运行；不能用 Mac 结果冒充。')
    if not shutil.which(a.perf): p.error('找不到 perf，请按 docs/13-linux-cvm.md 安装匹配内核的工具。')
    if not 1 <= a.seconds <= 110 or not 1 <= a.frequency <= 999 or not 1 <= a.count <= 1_000_000_000:
        p.error('invalid seconds/frequency/count')
    if not math.isfinite(a.rate) or not 0 < a.rate <= 5000 or not math.isfinite(a.warmup) or not 0 <= a.warmup <= 5 or not math.isfinite(a.ack_delay_ms) or not 0 <= a.ack_delay_ms <= 10:
        p.error('invalid rate/warmup/delay')
    a.roles = a.roles.split(',')
    if not a.roles or len(set(a.roles)) != len(a.roles) or any(x not in ('cpp_trader','broker_helper') for x in a.roles):
        p.error('roles must be cpp_trader,broker_helper or either one')
    a.binary = (a.binary or ROOT / ('build/linux-o2/cpp_trader' if a.target == 'service' else 'build/linux-structures-o2/structure_benchmark')).resolve()
    if not a.binary.is_file(): p.error('先运行 bash tools/linux_build.sh；没有找到被测二进制。')
    a.flamegraph_dir = a.flamegraph_dir.resolve()
    if a.mode == 'record' and (not shutil.which('perl') or any(not (a.flamegraph_dir/x).is_file() for x in ['stackcollapse-perf.pl','flamegraph.pl'])):
        p.error('缺少 Perl 或随包附带的 FlameGraph 脚本。')
    a.output = a.output.resolve()
    a.output.mkdir(parents=True, exist_ok=False, mode=0o700)
    metadata = {'parameters': {k: str(v) if isinstance(v, Path) else v for k,v in vars(a).items()},
                'host_before': host_metadata(), 'instrumented_diagnostic': True,
                'binary_sha256': hashlib.sha256(a.binary.read_bytes()).hexdigest(), 'git_head': git_head(ROOT),
                'build_cache': (a.binary.parent / 'CMakeCache.txt').read_text() if (a.binary.parent / 'CMakeCache.txt').is_file() else None,
                'flamegraph_upstream': json.loads((a.flamegraph_dir / 'UPSTREAM.json').read_text()) if (a.flamegraph_dir / 'UPSTREAM.json').is_file() else None,
                'perf_version': subprocess.check_output([a.perf,'--version'], text=True).strip(),
                'note':'No sysctl changes or automatic sudo. Missing PMU counters remain unavailable, never zero.'}
    (a.output / 'metadata.json').write_text(json.dumps(metadata, indent=2)+'\n')
    groups = list(GROUPS) if a.mode == 'stat' and a.stat_group == 'all' else [a.stat_group if a.mode=='stat' else 'record']
    results=[]
    try:
        for group in groups:
            path=a.output/group;path.mkdir()
            result=service_capture(path,a,group) if a.target=='service' else structure_capture(path,a,group)
            results.append(result)
            (a.output/'summary.json').write_text(json.dumps(results,indent=2)+'\n')
            print(json.dumps(result),flush=True)
    except BaseException as exc:
        (a.output/'failure.json').write_text(json.dumps({'error':repr(exc)},indent=2)+'\n')
        raise
    finally:
        metadata['host_after']=host_metadata()
        (a.output/'metadata.json').write_text(json.dumps(metadata,indent=2)+'\n')
    if any(r.get('load_returncode', 0) != 0 for r in results) or any(role['status']!='ok' for r in results for role in r['roles'].values()):
        print('部分采集不可用或负载失败：检查各目录 perf.log、stat.csv 和 load.log。权限不足时可在测试 CVM 上用 sudo 重新运行本命令；硬件计数器未暴露不能靠 sudo 修复。',file=sys.stderr)
        return 1
    print(f'Results: {a.output}',flush=True)
    return 0


if __name__ == '__main__':
    raise SystemExit(main())
