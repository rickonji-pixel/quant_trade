"""跨语言接入的合同测试；所有账户/订单均为临时测试数据，不连接OpenD。"""

import json
import os
from pathlib import Path
import socket
import sqlite3
import tempfile
import unittest
from types import SimpleNamespace
from quant_bridge.protocol import Kind, encode, decode, Decoder, SIZE
from quant_bridge.journal import Journal
from quant_bridge.lab import make_plan
from quant_bridge.futu_adapter import FutuAdapter, scaled
from quant_bridge.runner import DemoAdapter, validate_config
from quant_bridge.recovery import export_evidence
from quant_bridge.inspect_futu import reconcile


class ProtocolTests(unittest.TestCase):
    def test_splits_coalescing_and_signed_values(self):
        frames = encode(Kind.REPORT, [1, -(1 << 63), (1 << 63) - 1]) + encode(
            Kind.FAILURE, [7]
        )
        for split in range(len(frames) + 1):
            decoder = Decoder()
            result = decoder.feed(frames[:split]) + decoder.feed(frames[split:])
            decoder.finish()
            self.assertEqual(len(result), 2)
            self.assertEqual(result[0][1][1], -(1 << 63))

    def test_invalid_frame_and_partial_disconnect(self):
        decoder = Decoder()
        decoder.feed(b"Q")
        with self.assertRaises(ValueError):
            decoder.finish()
        with self.assertRaises(ValueError):
            decode(b"BAD!" + encode(Kind.PLAN)[4:])
        with self.assertRaises(ValueError):
            encode(Kind.PLAN, [True])
        with self.assertRaises(ValueError):
            encode(Kind.PLAN, [1 << 63])

    def test_journal_duplicate_and_restart(self):
        with tempfile.TemporaryDirectory() as d:
            path = Path(d) / "journal.db"
            order = {"id": 1, "side": 0, "quantity": 100, "price": 100}
            journal = Journal(path, 42, "600036.SH")
            journal.begin_submission(order)
            journal.close()
            journal = Journal(path, 42, "600036.SH")
            self.assertEqual(journal.get_submissions()[0]["state"], "attempting")
            with self.assertRaises(sqlite3.IntegrityError):
                journal.begin_submission(order)
            journal.close()
            with self.assertRaises(ValueError):
                Journal(path, 43, "600036.SH")

    def test_target_price_and_quantity_boundaries(self):
        kw = dict(
            decision={"target": 1},
            position=0,
            available_position=0,
            buy_quantity=100,
            order_id=1,
            quote={
                "price_type": "raw",
                "price": 200000,
                "observed_at_ns": 10,
                "expires_at_ns": 20,
            },
            limits=dict(
                max_order_quantity=1000,
                max_position=2000,
                buy_quantity_step=100,
                price_tick=100,
                fee_reserve=100000,
            ),
            now_ns=15,
        )
        self.assertEqual(
            make_plan(**kw), [1, 0, 100, 200000, 1000, 2000, 100, 100, 100000]
        )
        self.assertIsNone(make_plan(**{**kw, "position": 100}))
        with self.assertRaises(ValueError):
            make_plan(**{**kw, "now_ns": 30})
        with self.assertRaises(ValueError):
            make_plan(**{**kw, "quote": {**kw["quote"], "price_type": "qfq"}})
        self.assertEqual(
            make_plan(
                **{
                    **kw,
                    "decision": {"target": 0},
                    "position": 100,
                    "available_position": 40,
                }
            )[2],
            40,
        )

    def test_evidence_export_no_overwrite(self):
        with tempfile.TemporaryDirectory() as d:
            path = Path(d) / "evidence.bin"
            data = {
                "confirmed": True,
                "execution_id": 1,
                "account": [1000, 0, 10, 10, 0],
                "reports": [[1, 10, 100, 0, 1]],
            }
            export_evidence(data, path)
            self.assertEqual(len(path.read_bytes()), SIZE * 2)
            with self.assertRaises(FileExistsError):
                export_evidence(data, path)


class FakeContext:
    def __init__(self):
        self.calls = []
        self.rows = []
        self.closed = False

    def get_acc_list(self):
        return 0, [{"acc_id": 123, "trd_env": "SIMULATE", "trd_market": "CN"}]

    def place_order(self, **kw):
        self.calls.append(kw)
        self.rows = [
            {
                "order_id": "broker-1",
                "code": kw["code"],
                "remark": kw["remark"],
                "qty": kw["qty"],
                "trd_side": kw["trd_side"],
                "order_status": "FILLED_ALL",
                "dealt_qty": kw["qty"],
            }
        ]
        return 0, self.rows

    def order_list_query(self, **kw):
        return 0, self.rows

    def modify_order(self, **kw):
        self.calls.append(kw)
        return 0, []

    def close(self):
        self.closed = True


SDK = SimpleNamespace(
    RET_OK=0,
    TrdMarket=SimpleNamespace(CN="CN"),
    TrdEnv=SimpleNamespace(SIMULATE="SIMULATE"),
    TrdSide=SimpleNamespace(BUY="BUY", SELL="SELL"),
    OrderType=SimpleNamespace(NORMAL="NORMAL"),
    TimeInForce=SimpleNamespace(DAY="DAY"),
    ModifyOrderOp=SimpleNamespace(CANCEL="CANCEL"),
)


class FutuContractTests(unittest.TestCase):
    def test_explicit_simulate_identity_and_final_receipt(self):
        with tempfile.TemporaryDirectory() as d:
            receipts = Path(d) / "receipts.json"
            context = FakeContext()
            adapter = FutuAdapter(
                execution_id=42,
                symbol="600036.SH",
                account_id=123,
                receipts=receipts,
                sdk=SDK,
                context=context,
            )
            self.assertEqual(
                adapter.submit({"id": 7, "side": 0, "quantity": 100, "price": 200000}),
                "broker-1",
            )
            self.assertEqual(context.calls[0]["trd_env"], "SIMULATE")
            self.assertEqual(context.calls[0]["remark"], "qt:42:7")
            self.assertEqual(adapter.get_reports(), [])  # 未提供费用，不能用0提前结束
            receipts.write_text(
                json.dumps(
                    {
                        "broker-1": {
                            "symbol": "600036.SH",
                            "quantity": 100,
                            "amount": 20000000,
                            "fee": 10000,
                            "confirmed": True,
                        }
                    }
                )
            )
            self.assertEqual(adapter.get_reports(), [(7, 100, 20000000, 10000, 1)])
            self.assertEqual(adapter.get_reports(), [])
            adapter.close()
            self.assertTrue(context.closed)

    def test_recovery_lookup_never_resubmits(self):
        context = FakeContext()
        adapter = FutuAdapter(
            execution_id=42,
            symbol="600036.SH",
            account_id=123,
            sdk=SDK,
            context=context,
        )
        item = {
            "payload": json.dumps(
                {"id": 7, "side": 0, "quantity": 100, "price": 200000}
            ),
            "broker_id": None,
        }
        reports, unresolved = reconcile(adapter, [item], [])
        self.assertFalse(reports)
        self.assertEqual(len(unresolved), 1)
        self.assertEqual(context.calls, [])
        adapter.close()

    def test_wrong_account_and_inexact_money(self):
        context = FakeContext()
        with self.assertRaises(ValueError):
            FutuAdapter(
                execution_id=1,
                symbol="600036.SH",
                account_id=99,
                sdk=SDK,
                context=context,
            )
        self.assertTrue(context.closed)
        self.assertEqual(scaled("1.2345"), 12345)
        with self.assertRaises(ValueError):
            scaled("1.23456")


if __name__ == "__main__":
    unittest.main()
