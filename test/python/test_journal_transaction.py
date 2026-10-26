"""终态回报和终态标记必须一同提交，失败时一同回滚；不连接真实券商。"""
import os
from pathlib import Path
import sqlite3
import subprocess
import sys
import tempfile
import unittest

from quant_bridge.journal import Journal


class JournalTransactionTests(unittest.TestCase):
    def setUp(self):
        self.temp = tempfile.TemporaryDirectory(prefix='qt-journal-', dir='/tmp')
        self.path = Path(self.temp.name) / 'journal.db'
        self.journal = Journal(self.path, 10, '600036.SH')
        self.journal.begin_submission({'id': 1, 'side': 0, 'quantity': 2, 'price': 100})
        self.journal.record_outcome(1, 'accepted', 'demo-1')

    def tearDown(self):
        self.journal.close()
        self.temp.cleanup()

    def check_saved(self, state, reports):
        # 独立连接能看见才算已经提交，不只检查当前连接的事务内视图。
        with sqlite3.connect(self.path) as db:
            self.assertEqual(db.execute('SELECT state FROM submissions WHERE order_id=1').fetchone(), (state,))
            self.assertEqual(db.execute('SELECT count(*) FROM reports').fetchone(), (reports,))

    def test_partial_then_terminal_commits_once_each_and_survives_reopen(self):
        sql = []
        self.journal.connection.set_trace_callback(sql.append)
        self.journal.record_report((1, 1, 100, 0, 0))
        self.check_saved('accepted', 1)
        self.journal.record_report((1, 2, 200, 0, 1))
        self.check_saved('terminal', 2)
        self.assertEqual(sum(statement == 'COMMIT' for statement in sql), 2)
        self.journal.close()
        self.journal = Journal(self.path, 10, '600036.SH')
        self.check_saved('terminal', 2)

    def test_terminal_update_failure_rolls_back_report_too(self):
        self.journal.record_report((1, 1, 100, 0, 0))
        self.journal.connection.execute("CREATE TRIGGER reject_terminal BEFORE UPDATE OF state ON submissions WHEN NEW.state='terminal' BEGIN SELECT RAISE(ABORT, 'injected terminal failure'); END")
        with self.assertRaises(sqlite3.IntegrityError):
            self.journal.record_report((1, 2, 200, 0, 1))
        self.check_saved('accepted', 1)
        self.assertFalse(self.journal.connection.in_transaction)
        self.journal.connection.execute('DROP TRIGGER reject_terminal')
        self.journal.record_report((1, 2, 200, 0, 1))
        self.check_saved('terminal', 2)

    def test_unknown_report_remains_available_for_reconciliation(self):
        # 保留原行为：未知订单回报也先留原始记录，再交C++暂停并核对。
        # 事务合并不能顺便把这种异常回报过滤掉，丢失券商事实。
        self.journal.record_report((99, 1, 100, 0, 1))
        self.check_saved('accepted', 1)
        with sqlite3.connect(self.path) as db:
            self.assertEqual(db.execute('SELECT order_id FROM reports').fetchall(), [(99,)])

    def test_committed_terminal_survives_exit_without_close(self):
        self.journal.close()
        code = """
import os, sys
from quant_bridge.journal import Journal
journal = Journal(sys.argv[1], 10, '600036.SH')
journal.record_report((1, 2, 200, 0, 1))
os._exit(0)
"""
        subprocess.run([sys.executable, '-B', '-c', code, str(self.path)], check=True, timeout=5, env=os.environ.copy())
        self.journal = Journal(self.path, 10, '600036.SH')
        self.check_saved('terminal', 1)
