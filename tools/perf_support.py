"""压测辅助信息：Linux 从 /proc 读累计 CPU，源码包不依赖 .git。"""
import json
import os
from pathlib import Path
import platform
import subprocess
import time


def git_head(root):
    try:
        # Do not accidentally identify a parent repository when unpacked inside one.
        if (root / '.git').exists():
            return subprocess.check_output(['git', '-C', str(root), 'rev-parse', 'HEAD'],
                                           text=True, stderr=subprocess.DEVNULL).strip()
    except (OSError, subprocess.CalledProcessError):
        pass
    manifest = root / 'SOURCE_MANIFEST.json'
    if manifest.exists():
        return json.loads(manifest.read_text()).get('git_head')
    return None


def parse_linux_stat(text, ticks, page_bytes):
    # comm (field 2) may contain whitespace and closing parentheses.
    fields = text[text.rindex(')') + 2:].split()  # starts with field 3 (state)
    return {'parent_pid': int(fields[1]), 'cpu_seconds': (int(fields[11]) + int(fields[12])) / ticks,
            'rss_kib': int(fields[21]) * page_bytes // 1024, 'start_ticks': int(fields[19])}


def sample_processes(pids):
    if platform.system() == 'Linux':
        rows = []
        for pid in pids:
            try:
                stats = parse_linux_stat(Path(f'/proc/{pid}/stat').read_text(),
                                         os.sysconf('SC_CLK_TCK'), os.sysconf('SC_PAGE_SIZE'))
            except (FileNotFoundError, ProcessLookupError):
                continue
            rows.append({'time_ns': time.monotonic_ns(), 'pid': pid,
                         'cpu_seconds': stats['cpu_seconds'], 'rss_kib': stats['rss_kib']})
        return rows
    result = subprocess.run(['ps', '-p', ','.join(map(str, pids)), '-o', 'pid=,time=,rss='],
                            capture_output=True, text=True, timeout=2)
    now = time.monotonic_ns()
    rows = []
    for line in result.stdout.splitlines():
        pid, used, rss = line.split()
        days = 0
        if '-' in used:
            day, used = used.split('-')
            days = int(day)
        seconds = 0.0
        for part in used.split(':'):
            seconds = seconds * 60 + float(part)
        rows.append({'time_ns': now, 'pid': int(pid), 'cpu_seconds': days * 86400 + seconds, 'rss_kib': int(rss)})
    return rows


def host_metadata():
    result = {'captured_monotonic_ns': time.monotonic_ns(), 'platform': platform.platform(), 'cpu_count': os.cpu_count(),
              'resource_clock': '/proc/PID/stat user+system ticks' if platform.system() == 'Linux' else 'ps cumulative CPU time'}
    if platform.system() == 'Linux':
        for name in ['os-release']:
            path = Path('/etc') / name
            if path.exists(): result[name] = path.read_text()
        for name, filename in [('perf_event_paranoid','/proc/sys/kernel/perf_event_paranoid'),
                               ('cpu_stat','/proc/stat')]:
            path = Path(filename)
            if path.exists(): result[name] = path.read_text().strip()
        result['allowed_cpus'] = sorted(os.sched_getaffinity(0))
        result['clock_ticks_per_second'] = os.sysconf('SC_CLK_TCK')
        try:
            result['lscpu'] = subprocess.check_output(['lscpu'], text=True, timeout=5)
        except (OSError, subprocess.SubprocessError):
            result['lscpu'] = None
    return result
