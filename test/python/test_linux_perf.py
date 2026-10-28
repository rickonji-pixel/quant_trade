"""Linux 工具的可移植合同测试；合成调用栈只用于检验渲染器，不作为实测结果。"""
import json
from pathlib import Path
import shutil
import subprocess
import sys
import tarfile
import tempfile
from types import SimpleNamespace
import unittest
from unittest.mock import patch

ROOT=Path(__file__).resolve().parents[2]
sys.path.insert(0,str(ROOT/'tools'))
from perf_support import git_head, parse_linux_stat
from linux_profile import finish_capture, perf_command, render_flamegraph
from package_linux_source import package_source


class LinuxPerfTests(unittest.TestCase):
    def test_proc_stat_uses_ticks_and_pages_and_handles_parentheses_in_name(self):
        fields=['0']*22
        fields[0]='S';fields[1]='42';fields[11]='123';fields[12]='27';fields[19]='5678';fields[21]='10'
        result=parse_linux_stat('123 (name with ) parentheses) '+' '.join(fields),100,4096)
        self.assertEqual(result,{'parent_pid':42,'cpu_seconds':1.5,'rss_kib':40,'start_ticks':5678})

    def test_archive_head_does_not_accidentally_read_parent_git_repository(self):
        with tempfile.TemporaryDirectory() as d, patch('perf_support.subprocess.check_output') as git:
            root=Path(d)
            self.assertIsNone(git_head(root))
            (root/'SOURCE_MANIFEST.json').write_text(json.dumps({'git_head':'archive-head'}))
            self.assertEqual(git_head(root),'archive-head')
            git.assert_not_called()

    def args(self):
        return SimpleNamespace(perf='fake-perf',frequency=99,event='cpu-clock:u',call_graph='dwarf,16384',
                               seconds=20,mode='record',flamegraph_dir=ROOT/'tools/vendor/FlameGraph')

    def test_capture_targets_the_service_pid_not_the_generator(self):
        args=self.args()
        cmd=perf_command('record',Path('/tmp/profile'),args,pid=2468)
        self.assertEqual(cmd[cmd.index('-p')+1],'2468')
        self.assertNotIn('-a',cmd)
        self.assertIn('cpu-clock:u',cmd)
        self.assertEqual(cmd[-3:],['--','sleep','20'])
        with self.assertRaises(ValueError):perf_command('record',Path('/tmp/profile'),args,pid=1,command=['wrong'])
        cmd=perf_command('stat',Path('/tmp/profile'),args,command=['benchmark','--case=spsc'],group='cache')
        self.assertNotIn('-p',cmd)
        self.assertEqual(cmd[-3:],['--','benchmark','--case=spsc'])
        self.assertIn('{cache-references:u,cache-misses:u}',cmd)

    def test_missing_counters_are_unavailable_not_zero_or_success(self):
        args=self.args();args.mode='stat'
        with tempfile.TemporaryDirectory() as d:
            path=Path(d)
            for text in ['', '<not supported>,,cycles,0,100.00', '<not counted>,,cycles,0,0.0']:
                (path/'stat.csv').write_text(text)
                self.assertEqual(finish_capture(path,args,0,'test')['status'],'unavailable')
            (path/'stat.csv').write_text('12345,,cycles:u,20000000,100.00\n')
            self.assertEqual(finish_capture(path,args,0,'test')['status'],'ok')
            self.assertEqual(finish_capture(path,args,1,'test')['status'],'failed')

    @unittest.skipUnless(shutil.which('perl'),'Perl is required for bundled FlameGraph renderer')
    def test_real_renderer_with_synthetic_perf_frames_and_empty_capture(self):
        args=self.args();actual_run=subprocess.run
        fixture=('cpp_trader 123/125 [000] 100.010: cpu-clock:u:\n'
                 '        100a hot_function (/tmp/test-binary)\n'
                 '        1000 main (/tmp/test-binary)\n\n')*3
        def fake_perf(command,**kwargs):
            if command[0]=='fake-perf':
                kwargs['stdout'].write(fixture if command[1]=='script' else 'synthetic test report\n')
                return subprocess.CompletedProcess(command,0)
            return actual_run(command,**kwargs)
        with tempfile.TemporaryDirectory() as d,patch('linux_profile.subprocess.run',side_effect=fake_perf):
            result=render_flamegraph(Path(d),args,'SYNTHETIC TEST ONLY')
            self.assertEqual(result['samples'],3)
            self.assertTrue((Path(d)/'flamegraph.svg').exists())
            self.assertIn('hot_function',(Path(d)/'perf.folded').read_text())
        fixture=''
        with tempfile.TemporaryDirectory() as d,patch('linux_profile.subprocess.run',side_effect=fake_perf):
            with self.assertRaises(RuntimeError):render_flamegraph(Path(d),args,'EMPTY TEST')
            self.assertFalse((Path(d)/'flamegraph.svg').exists())

    def test_package_contains_working_sources_without_databases_or_builds(self):
        with tempfile.TemporaryDirectory() as d:
            root=Path(d)/'project';root.mkdir()
            for name in ['CMakeLists.txt','README.md','docs/13-linux-cvm.md','src/main.cpp','tools/new_uncommitted.py','tools/vendor/FlameGraph/docs/cddl1.txt','build/secret.cpp','adapters/python/.env','adapters/python/live.db']:
                path=root/name;path.parent.mkdir(parents=True,exist_ok=True);path.write_text('fixture')
            archive=Path(d)/'source.tar.gz'
            info=package_source(root,archive)
            self.assertGreater(info['size_bytes'],0)
            with tarfile.open(archive) as f:
                names=f.getnames()
                self.assertIn('quant_trade/tools/new_uncommitted.py',names)
                self.assertIn('quant_trade/tools/vendor/FlameGraph/docs/cddl1.txt',names)
                self.assertFalse(any('.env' in n or 'live.db' in n or '/build/' in n for n in names))
                manifest=json.load(f.extractfile('quant_trade/SOURCE_MANIFEST.json'))
                self.assertIn('src/main.cpp',manifest['files_sha256'])
            with self.assertRaises(FileExistsError):package_source(root,archive)
