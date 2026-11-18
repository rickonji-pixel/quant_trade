"""用可控时钟、盘口和订单事实验证执行竞态；不连接券商。"""

import copy
import json
from pathlib import Path
import tempfile
import unittest
from quant_bridge.opening_execution import *
from quant_bridge.journal import Journal
from quant_bridge.futu_book import FutuBook
from types import SimpleNamespace


class FakeCore:
    def __init__(self):
        self.account = [42, 100_000_000, 0, 0, 0, 0, 0, 0, 0]
        self.orders = {}
        self.plans = []
        self.cancels = []
        self.lose_reply = False

    def get_account(self):
        return list(self.account)

    def get_order(self, identity):
        return self.orders.get(identity)

    def submit(self, plan):
        assert not self.account[8], "旧订单没结束不能重报"
        self.plans.append(plan)
        self.account[7] = plan[0]
        self.account[8] = 1
        self.account[6] += 1
        self.orders[plan[0]] = dict(
            order_id=plan[0],
            quantity=plan[2],
            limit_price=plan[3],
            side=plan[1],
            done=0,
            filled_quantity=0,
            last_sequence=self.account[6],
        )
        if self.lose_reply:
            self.lose_reply = False
            raise TimeoutError()
        return [plan[0], 1, 0, 0, self.account[6]]

    def lookup(self, plan):
        return [plan[0], 4 if plan[0] in self.orders else 8, 0, 0, self.account[6]]

    def cancel(self, identity):
        self.cancels.append(identity)
        return 0

    def finish(self, quantity, *, acked=True):
        plan = self.plans[-1]
        r = self.orders[plan[0]]
        r.update(done=1, filled_quantity=quantity, last_sequence=r["last_sequence"] + 1)
        if acked:
            self.account[6] = r["last_sequence"]
            self.account[8] = 0
        if plan[1] == 0:
            self.account[1] -= quantity * plan[3]
            self.account[3] += quantity
        else:
            self.account[1] += quantity * plan[3]
            self.account[3] -= quantity
            self.account[4] -= quantity


class OpeningTests(unittest.TestCase):
    def setUp(self):
        self.tmp = tempfile.TemporaryDirectory()
        self.addCleanup(self.tmp.cleanup)
        self.path = Path(self.tmp.name) / "execution.db"
        self.store = ExecutionStore(self.path)
        self.addCleanup(lambda: self.store.close())
        self.intent = dict(
            kind="opening_intent",
            execution_model=MODEL,
            execution_id=42,
            intent_id=1,
            symbol="600036.SH",
            trading_day="2026-11-06",
            side=0,
            quantity=300,
            limits=dict(
                max_order_quantity=1000,
                max_position=2000,
                buy_quantity_step=100,
                price_tick=100,
                fee_reserve=50000,
            ),
        )
        self.store.add(self.intent)
        self.state = self.store.get_jobs()[0][1]
        self.core = FakeCore()
        self.quotes = []
        self.executor = OpeningExecutor(
            self.store, self.core, self.core, self.quotes.append
        )
        self.begin, self.end = window(self.intent["trading_day"])

    def book(self, price=200000, seconds=0):
        return dict(
            symbol=self.intent["symbol"],
            price_type="raw",
            ask=price,
            bid=price - 100,
            ask_size=100,
            bid_size=100,
            observed_at_ns=self.begin + int(seconds * SECOND),
        )

    def step(self, seconds=0, price=200000, book=True):
        self.executor.step(
            self.intent,
            self.state,
            self.book(price, seconds) if book else None,
            self.begin + int(seconds * SECOND),
        )

    def reload(self):
        self.state = self.store.get_jobs()[0][1]

    def test_prepare_default_creates_priced_later_intent(self):
        from unittest.mock import patch
        from quant_bridge import prepare

        root = Path(self.tmp.name)
        source = root / "request.json"
        output = root / "intent.json"
        source.write_text(
            json.dumps(
                dict(
                    execution_id=42,
                    symbol="600036.SH",
                    account=[100000000, 0, 0, 0, 0],
                    history=[dict(date="2026-11-05")],
                    order_id=1,
                    trading_day="2026-11-06",
                    buy_quantity=0,
                    limits=self.intent["limits"],
                )
            )
        )
        argv = [
            "prepare",
            "--lab-repo",
            str(root),
            "--workspace",
            str(root),
            "--task",
            "T",
            "--release",
            "R",
            "--input",
            str(source),
            "--output",
            str(output),
        ]
        # 这组测试固定复算V3语义，新命令的默认值已切换到半小时V4。
        argv[1:1] = ["--execution-model", MODEL]
        with patch("sys.argv", argv), patch.object(
            prepare,
            "decide_release",
            return_value=dict(
                symbol="600036.SH", decision=dict(target=1, reason="buy")
            ),
        ):
            prepare.main()
        intent = json.loads(output.read_text())
        validate_intent(intent)
        self.assertEqual(intent["execution_model"], MODEL)
        self.assertEqual(intent["quantity"], 0)
        self.assertNotIn("quote", intent)
        self.assertNotIn("plans", intent)

        request = json.loads(source.read_text())
        request["account"] = [100000000, 20000000, 300, 200, 100]
        source.write_text(json.dumps(request))
        explicit_output = root / "explicit.json"
        argv[-1] = str(explicit_output)
        with patch("sys.argv", argv), patch.object(
            prepare,
            "decide_release",
            return_value=dict(symbol="600036.SH", decision=dict(action="buy", reason="add")),
        ) as decide:
            prepare.main()
        self.assertEqual(decide.call_args.kwargs["account"], request["account"])
        explicit = json.loads(explicit_output.read_text())
        validate_intent(explicit)
        self.assertTrue(explicit["allow_existing_position"])

    def test_explicit_buy_intent_accepts_existing_position(self):
        self.core.account[3] = 100
        self.step()
        self.assertFalse(self.core.plans)
        self.assertEqual(self.state["stop_reason"], "target_already_held")

        explicit = {**self.intent, "allow_existing_position": True}
        store = ExecutionStore(Path(self.tmp.name) / "explicit.db")
        self.addCleanup(store.close)
        store.add(explicit)
        state = store.get_jobs()[0][1]
        executor = OpeningExecutor(store, self.core, self.core, self.quotes.append)
        executor.step(explicit, state, self.book(), self.begin)
        self.assertEqual(self.core.plans[0][2:4], [300, 200000])

    def test_first_quote_stale_preopen_empty_and_crossed(self):
        self.step(-1)
        self.assertFalse(self.core.plans)
        for b in (
            None,
            self.book(seconds=-1),
            {**self.book(), "ask_size": 0},
            {**self.book(), "bid": 210000},
            {**self.book(), "price_type": "qfq"},
        ):
            self.executor.step(self.intent, self.state, b, self.begin + SECOND)
        self.assertFalse(self.core.plans)
        self.step()
        self.assertEqual(self.core.plans[0][2:4], [300, 200000])
        validate_quote(
            self.quotes[0], dict(id=1, side=0, price=200000), now_ns=self.begin
        )

    def test_cancel_ack_never_permits_resubmit_fill_during_cancel(self):
        self.step()
        self.step(4, 200300)
        self.assertFalse(self.core.cancels)
        self.step(5, 200300)
        self.assertEqual(self.core.cancels, [1])
        self.assertEqual(len(self.core.plans), 1)
        self.step(6, 200300)
        self.assertEqual(len(self.core.plans), 1)
        self.core.finish(100, acked=False)
        self.step(7, 200300)
        self.assertEqual(self.state["filled"], 0)
        self.core.account[6] = 2
        self.core.account[8] = 0
        self.step(8, 200300)
        self.assertEqual(self.state["filled"], 100)
        self.step(8.1, 200300)
        self.assertEqual(self.core.plans[-1][2:4], [200, 200300])
        self.assertEqual(self.state["reference"], 200000)
        self.core.finish(200)
        self.step(9)
        self.step(9.1)
        self.assertEqual(self.state["filled"], 300)
        self.assertEqual(self.state["status"], "done")

    def test_better_quote_keeps_queue_priority(self):
        self.step()
        self.step(5, 199900)
        self.step(10, 200000)
        self.assertEqual(len(self.core.plans), 1)
        self.assertFalse(self.core.cancels)

    def test_fixed_cap_cancels_no_rolling_anchor(self):
        self.step()
        self.step(5, 200900)
        self.core.finish(100)
        self.step(6, 200900)
        self.step(6.1, 200900)
        self.step(11.1, 201100)
        self.assertEqual(self.state["reference"], 200000)
        self.assertEqual(self.state["stop_reason"], "chase_limit_exceeded")
        self.core.finish(0)
        self.step(12)
        self.step(12.1)
        self.assertEqual(len(self.core.plans), 2)
        self.assertEqual(self.state["status"], "done")

    def test_deadline_cancels_without_quote_and_late_first_quote_never_extends_it(self):
        self.step(59)
        self.step(60, book=False)
        self.assertEqual(self.core.cancels, [1])
        self.core.finish(100)
        self.step(61, book=False)
        self.step(62, book=False)
        self.assertEqual(self.state["status"], "done")
        self.assertEqual(self.state["filled"], 100)

    def test_lost_submission_reply_restart_uses_original_order(self):
        self.core.lose_reply = True
        with self.assertRaises(TimeoutError):
            self.step()
        self.reload()
        self.step(1)
        self.assertEqual(len(self.core.plans), 1)
        self.step(5, 200100)
        self.assertEqual(self.core.cancels, [1])

    def test_order_size_cap_does_not_change_total_target(self):
        self.intent["limits"]["max_order_quantity"] = 200
        self.step()
        self.assertEqual(self.state["target"], 300)
        self.assertEqual(self.core.plans[-1][2], 200)
        self.core.finish(200)
        self.step(1)
        self.step(5)
        self.assertEqual(self.core.plans[-1][2], 100)

    def test_cash_resizing_and_odd_remainder(self):
        self.core.account[1] = 60_050_000
        self.step()
        self.core.finish(100)
        self.step(1)
        self.step(5, 200100)
        self.assertEqual(self.core.plans[-1][2], 100)  # 余额无法按新价格买200股
        self.core.finish(100)
        self.step(6)
        self.step(10, 200100)
        self.assertEqual(self.state["status"], "done")
        self.assertEqual(self.state["filled"], 200)

    def test_no_quote_no_fill_and_no_new_order_after_deadline(self):
        self.step(60)
        self.assertEqual(self.state["status"], "done")
        self.assertFalse(self.core.plans)

    def test_duplicate_intent_is_idempotent_conflict_rejected(self):
        self.store.add(self.intent)
        with self.assertRaises(ValueError):
            self.store.add({**self.intent, "quantity": 200})
        self.assertEqual(len(self.store.get_jobs()), 1)

    def test_sell_uses_bid_and_downward_cap(self):
        self.intent["side"] = 1
        self.intent["quantity"] = 300
        self.core.account[3:6] = [300, 300, 0]
        self.step()
        self.assertEqual(self.core.plans[0][3], 199900)
        self.step(5, 198800)
        self.assertEqual(self.state["stop_reason"], "chase_limit_exceeded")

    def test_broker_deadline_survives_decision_process_and_cancel_deduplicates(self):
        journal = Journal(Path(self.tmp.name) / "broker.db", 42, self.intent["symbol"])
        self.addCleanup(journal.close)
        journal.begin_submission(dict(id=1, quantity=300, side=0, price=200000))
        journal.set_deadline(1, self.end)
        self.assertEqual(journal.get_due_cancellations(self.end - 1), [])
        self.assertEqual(journal.get_due_cancellations(self.end), [1])
        self.assertTrue(journal.begin_cancel(1))
        self.assertFalse(journal.begin_cancel(1))
        journal.confirm_cancel_request(1)
        self.assertEqual(journal.get_due_cancellations(self.end), [])

    def test_quote_timestamp_not_replaced_with_local_clock(self):
        class Context:
            def subscribe(self, *a, **k):
                return 0, None

            def get_order_book(self, *a, **k):
                return 0, dict(
                    code="SH.600036",
                    Ask=[(20, 100)],
                    Bid=[(19.99, 200)],
                    svr_recv_time_ask="2026-11-06 09:30:00.000",
                )

            def close(self):
                pass

        b = FutuBook(
            "600036.SH",
            sdk=SimpleNamespace(
                RET_OK=0, SubType=SimpleNamespace(ORDER_BOOK="ORDER_BOOK")
            ),
            context=Context(),
        )
        self.assertEqual(b.get_book(0)["observed_at_ns"], self.begin)
        self.assertIsNone(b.get_book(1))


if __name__ == "__main__":
    unittest.main()
