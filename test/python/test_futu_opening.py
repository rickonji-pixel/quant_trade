"""真实交易接口的合同测试：用SDK替身检查市场、币种、逐笔金额和撤单；不联网。"""

from types import SimpleNamespace
import unittest
from quant_bridge.futu_adapter import FutuAdapter
from test_bridge import FakeContext, SDK


class RealContext(FakeContext):
    def __init__(self):
        super().__init__()
        self.fee_ready = True
        self.deals = []

    def get_acc_list(self):
        return 0, [
            dict(
                acc_id=123, trd_env="REAL", trdmarket_auth=["HKCC"], acc_status="ACTIVE"
            )
        ]

    def deal_list_query(self, **kw):
        self.last_deal_args = kw
        return 0, self.deals

    def order_fee_query(self, **kw):
        return (
            (0, [dict(order_id="broker-1", fee_amount="5.13")])
            if self.fee_ready
            else (0, [])
        )

    def accinfo_query(self, **kw):
        self.account_args = kw
        return 0, [
            dict(
                cash="9999", cn_cash="3000", cnh_net_cash_power="3000", frozen_cash="0"
            )
        ]

    def position_list_query(self, **kw):
        return 0, []


class FutuOpeningTests(unittest.TestCase):
    def setUp(self):
        self.sdk = SimpleNamespace(**vars(SDK))
        self.sdk.TrdEnv = SimpleNamespace(SIMULATE="SIMULATE", REAL="REAL")
        self.sdk.TrdMarket = SimpleNamespace(CN="CN", HKCC="HKCC")
        self.sdk.Currency = SimpleNamespace(CNH="CNH")
        self.context = RealContext()
        self.adapter = FutuAdapter(
            execution_id=42,
            symbol="600036.SH",
            account_id=123,
            environment="REAL",
            sdk=self.sdk,
            context=self.context,
        )
        self.addCleanup(self.adapter.close)

    def submit(self):
        self.adapter.submit(dict(id=1, side=0, quantity=300, price=200000))
        self.context.rows[0].update(order_status="CANCELLED_PART", dealt_qty=100)
        self.context.deals = [
            dict(
                deal_id="d1",
                order_id="broker-1",
                code="SH.600036",
                qty=40,
                price="19.99",
                trd_side="BUY",
                status="OK",
            ),
            dict(
                deal_id="d2",
                order_id="broker-1",
                code="SH.600036",
                qty=60,
                price="20",
                trd_side="BUY",
                status="OK",
            ),
        ]

    def test_exact_deal_sum_duplicate_dedup_and_real_env(self):
        self.submit()
        self.context.deals.append(dict(self.context.deals[0]))
        self.assertEqual(self.context.calls[0]["trd_env"], "REAL")
        self.assertEqual(self.adapter.get_reports(), [(1, 100, 19996000, 51300, 1)])
        self.assertEqual(self.adapter.get_reports(), [])

    def test_missing_fee_does_not_release_order(self):
        self.submit()
        self.context.fee_ready = False
        self.assertEqual(self.adapter.get_reports(), [])
        self.assertIn(1, self.adapter.orders)
        self.context.fee_ready = True
        self.adapter.next_fee_query = 0
        self.assertEqual(self.adapter.get_reports()[0][1], 100)

    def test_fill_rows_lagging_order_waits(self):
        self.submit()
        self.context.deals.pop()
        self.assertEqual(self.adapter.get_reports(), [])

    def test_cancel_uses_broker_id_and_does_not_manufacture_terminal(self):
        self.submit()
        self.adapter.cancel_order(1)
        self.assertEqual(self.context.calls[-1]["modify_order_op"], "CANCEL")
        self.assertEqual(self.context.calls[-1]["order_id"], "broker-1")
        self.assertIn(1, self.adapter.orders)

    def test_cash_uses_actual_cnh_not_hkd_equivalent(self):
        self.assertEqual(self.adapter.get_account()[0], 30000000)
        self.assertEqual(self.context.account_args["currency"], "CNH")

    def test_conflicting_deal_cannot_be_booked(self):
        self.submit()
        self.context.deals.append({**self.context.deals[0], "qty": 41})
        with self.assertRaises(ValueError):
            self.adapter.get_reports()


if __name__ == "__main__":
    unittest.main()
