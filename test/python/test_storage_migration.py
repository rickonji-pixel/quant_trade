"""旧库一次性迁移测试；不改任何用户数据库。"""

import importlib.util
from pathlib import Path
import sqlite3
from contextlib import closing
import tempfile
import unittest

spec = importlib.util.spec_from_file_location(
    "migration", Path(__file__).resolve().parents[2] / "tools/migrate_storage_v1.py"
)
migration = importlib.util.module_from_spec(spec)
spec.loader.exec_module(migration)

ROWS = [
    (0, 100000, 0, 100, 100, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0),
    (1, 100000, 1100, 100, 100, 0, 1, 10, 100, 0, 0, 0, 0, 0, 1),
    (2, 100000, 1200, 100, 90, 10, 2, 10, 100, 0, 0, 0, 1, 0, 1),
    (3, 100400, 1100, 96, 96, 0, 2, 10, 100, 4, 410, 10, 1, 1, 2),
    (4, 99400, 0, 106, 96, 0, 1, 10, 100, 10, 990, 10, 0, 1, 2),
]


def create(path, rows):
    with closing(sqlite3.connect(path)) as db, db:
        db.execute(
            "CREATE TABLE records(sequence INTEGER PRIMARY KEY,cash INTEGER,reserved_cash INTEGER,position INTEGER,available_position INTEGER,reserved_position INTEGER,order_id INTEGER,quantity INTEGER,limit_price INTEGER,filled_quantity INTEGER,filled_amount INTEGER,fee INTEGER,side INTEGER,done INTEGER,purpose INTEGER) STRICT"
        )
        db.execute("PRAGMA application_id=" + str(migration.APP_ID))
        db.execute("PRAGMA user_version=1")
        db.executemany(
            "INSERT INTO records VALUES(?,?,?,?,?,?,?,?,?,?,?,?,?,?,?)", rows
        )


class MigrationTests(unittest.TestCase):
    def test_current_state_and_maximum_id_survive_out_of_order_completion(self):
        with tempfile.TemporaryDirectory() as d:
            path = Path(d) / "old.db"
            create(path, ROWS)
            result = migration.migrate(path)
            with closing(sqlite3.connect(path)) as db, db:
                self.assertEqual(
                    db.execute(
                        "SELECT sequence,cash,max_order_id FROM account_current"
                    ).fetchone(),
                    (4, 99400, 2),
                )
                self.assertEqual(
                    db.execute(
                        "SELECT order_id,done,reserved_cash,reserved_position FROM orders ORDER BY order_id"
                    ).fetchall(),
                    [(1, 1, 0, 0), (2, 1, 0, 0)],
                )
                self.assertEqual(db.execute("PRAGMA user_version").fetchone(), (2,))
            with closing(sqlite3.connect(result["backup"])) as old, old:
                self.assertEqual(old.execute("PRAGMA user_version").fetchone(), (1,))
                self.assertEqual(
                    old.execute("SELECT * FROM records ORDER BY sequence").fetchall(),
                    ROWS,
                )
            self.assertFalse(migration.migrate(path)["changed"])

    def test_active_orders_keep_own_reserves(self):
        with tempfile.TemporaryDirectory() as d:
            path = Path(d) / "old.db"
            create(path, ROWS[:3])
            migration.migrate(path)
            with closing(sqlite3.connect(path)) as db, db:
                self.assertEqual(
                    db.execute(
                        "SELECT order_id,reserved_cash,reserved_position FROM orders ORDER BY order_id"
                    ).fetchall(),
                    [(1, 1100, 0), (2, 100, 10)],
                )

    def test_bad_input_rolls_back_schema_and_keeps_backup(self):
        with tempfile.TemporaryDirectory() as d:
            path = Path(d) / "old.db"
            create(path, [ROWS[0], ROWS[2]])
            with self.assertRaises(ValueError):
                migration.migrate(path)
            with closing(sqlite3.connect(path)) as db, db:
                self.assertEqual(db.execute("PRAGMA user_version").fetchone(), (1,))
                self.assertEqual(
                    len(db.execute("PRAGMA table_info(records)").fetchall()), 15
                )
                self.assertIsNone(
                    db.execute(
                        "SELECT 1 FROM sqlite_schema WHERE name='account_current'"
                    ).fetchone()
                )
            self.assertTrue(Path(str(path) + ".v1-backup").exists())


if __name__ == "__main__":
    unittest.main()
