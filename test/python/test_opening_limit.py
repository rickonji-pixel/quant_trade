"""报价->计划->发件箱的端到端边界检查；不连接券商、不下真实订单。"""
from datetime import datetime
import copy
import json
from pathlib import Path
import tempfile
import unittest
from unittest.mock import patch
from quant_bridge import prepare
from quant_bridge.opening_limit import make_opening_quote, validate_opening_quote, SHANGHAI
from quant_bridge.lab import make_plan
from quant_bridge.decision_service import Outbox
from quant_bridge.client import PlanStatus


def ns(clock, day="2026-11-06"):
    return int(datetime.fromisoformat(f"{day}T{clock}").replace(tzinfo=SHANGHAI).timestamp())*1_000_000_000


class OpeningLimitTests(unittest.TestCase):
    def quote(self):
        return dict(symbol="600036.SH",price_type="raw",trading_day="2026-11-06",auction_complete=True,
                    open_price=100000,observed_at_ns=ns("09:25:00"),expires_at_ns=ns("09:30:00"),
                    upper_limit=110000,lower_limit=90000)

    def test_price_and_clock_boundaries(self):
        for side, expected in ((0,100300),(1,99700)):
            quote=make_opening_quote(self.quote(),side,100,now_ns=ns("09:25:00"))
            self.assertEqual(quote["price"],expected)
            validate_opening_quote(quote,side,100,now_ns=ns("09:29:59"))
            with self.assertRaises(ValueError):
                validate_opening_quote(quote,side,100,now_ns=ns("09:30:00"))
        for now in (ns("09:24:59"),ns("09:30:00"),ns("09:25:00", "2026-11-09")):
            with self.subTest(now=now),self.assertRaises(ValueError):
                make_opening_quote(self.quote(),0,100,now_ns=now)
        for changes in ({"auction_complete":False},{"price_type":"qfq"},{"open_price":0},{"open_price":100001},
                        {"observed_at_ns":ns("09:25:01")},{"expires_at_ns":ns("09:24:00")}):
            with self.subTest(changes=changes),self.assertRaises(ValueError):
                make_opening_quote({**self.quote(),**changes},0,100,now_ns=ns("09:25:00"))

    def test_tick_limits_and_tampering(self):
        quote=self.quote();quote["upper_limit"]=100200;quote["lower_limit"]=99800
        self.assertEqual(make_opening_quote(quote,0,100,now_ns=ns("09:25:00"))["price"],100200)
        self.assertEqual(make_opening_quote(quote,1,100,now_ns=ns("09:25:00"))["price"],99800)
        self.assertEqual(make_opening_quote(self.quote(),0,500,now_ns=ns("09:25:00"))["price"],101500)
        self.assertEqual(make_opening_quote(self.quote(),0,100,0,now_ns=ns("09:25:00"))["price"],100000)
        for offset in (-1, True, 1.5, 1<<63):
            with self.assertRaises(ValueError):make_opening_quote(self.quote(),0,100,offset,now_ns=ns("09:25:00"))
        prepared=make_opening_quote(self.quote(),0,100,now_ns=ns("09:25:00"))
        for changes in ({"price":100400},{"side":1},{"price_tick":500},{"expires_at_ns":ns("15:00:00")}):
            with self.subTest(changes=changes),self.assertRaises(ValueError):
                validate_opening_quote({**prepared,**changes},0,100,now_ns=ns("09:25:00"))

    def test_same_plan_sent_once_and_never_repriced_at_930(self):
        quote=make_opening_quote(self.quote(),0,100,now_ns=ns("09:25:00"))
        limits=dict(max_order_quantity=1000,max_position=2000,buy_quantity_step=100,price_tick=100,fee_reserve=10000)
        plan=make_plan(decision={"target":1},position=0,available_position=0,buy_quantity=100,order_id=1,
                       quote=quote,limits=limits,now_ns=ns("09:25:01"))
        self.assertEqual(plan[3],100300)
        class Client:
            sent=[]
            def submit(self,p):
                self.sent.append(p);return [p[0],PlanStatus.ACCEPTED]
        client=Client()
        with tempfile.TemporaryDirectory() as directory:
            root=Path(directory);path=root/'plan.json'
            path.write_text(json.dumps(dict(execution_id=1,symbol="600036.SH",account=[100000000,0,0,0,0],plans=[plan],quote=quote)))
            outbox=Outbox(root/'outbox.db',1,"600036.SH")
            try:
                outbox.import_file(path)
                with patch('quant_bridge.decision_service.time.time_ns',return_value=ns("09:25:01")):
                    self.assertTrue(outbox.send_next(client))
                with patch('quant_bridge.decision_service.time.time_ns',return_value=ns("09:30:00")):
                    self.assertFalse(outbox.send_next(client))
                self.assertEqual(client.sent,[plan])
            finally:outbox.close()

    def test_unsent_plan_expires_at_930_without_submission(self):
        quote=make_opening_quote(self.quote(),0,100,now_ns=ns("09:25:00"))
        class Client:
            def submit(self,plan):raise AssertionError("9:30不应补发旧报价")
        with tempfile.TemporaryDirectory() as directory:
            root=Path(directory);path=root/'plan.json'
            plan=[1,0,100,100300,1000,2000,100,100,10000]
            path.write_text(json.dumps(dict(execution_id=1,symbol="600036.SH",account=[100000000,0,0,0,0],plans=[plan],quote=quote)))
            outbox=Outbox(root/'outbox.db',1,"600036.SH")
            try:
                outbox.import_file(path)
                with patch('quant_bridge.decision_service.time.time_ns',return_value=ns("09:30:00")):
                    self.assertTrue(outbox.send_next(Client()))
                self.assertEqual(outbox.connection.execute('SELECT state FROM plans').fetchone()[0],'expired')
            finally:outbox.close()

    def test_prepare_cli_explicit_legacy_model_publishes_pricing_evidence(self):
        with tempfile.TemporaryDirectory() as directory:
            root=Path(directory);input_path=root/'input.json';output=root/'plan.json'
            broker_path=root/'broker.json'
            broker_path.write_text(json.dumps(dict(execution_id=1,symbol="600036.SH",plans=[],keep="unchanged")))
            request=dict(execution_id=1,symbol="600036.SH",account=[100000000,0,0,0,0],
                         history=[{"date":"2026-11-05"}],buy_quantity=100,order_id=1,quote=self.quote(),
                         limits=dict(max_order_quantity=1000,max_position=2000,buy_quantity_step=100,price_tick=100,fee_reserve=10000))
            input_path.write_text(json.dumps(request))
            argv=['prepare','--execution-model','opening_limit_v2','--lab-repo',str(root),'--workspace',str(root),'--task','T','--release','R',
                  '--input',str(input_path),'--output',str(output),'--broker-config',str(broker_path)]
            decision=dict(symbol="600036.SH",decision={"target":1,"reason":"yesterday"})
            with patch('sys.argv',argv),patch.object(prepare,'decide_release',return_value=decision),\
                 patch('quant_bridge.opening_limit.time.time_ns',return_value=ns("09:25:01")):
                prepare.main()
            config=json.loads(output.read_text())
            self.assertEqual(config['plans'][0][3],100300)
            self.assertEqual(config['quote']['open_price'],100000)
            self.assertEqual(config['quote']['opening_offset_ticks'],3)
            broker=json.loads(broker_path.read_text())
            self.assertEqual(broker['quote'],config['quote'])
            self.assertEqual(broker['keep'],'unchanged')
            self.assertEqual(broker['plans'],[])

    def test_wrong_broker_identity_never_updates_configuration(self):
        with tempfile.TemporaryDirectory() as directory:
            path=Path(directory)/'broker.json';original=json.dumps(dict(execution_id=2,symbol="600036.SH"))
            path.write_text(original)
            with self.assertRaises(ValueError):
                prepare.publish_broker_quote(path,dict(execution_id=1,symbol="600036.SH",quote=self.quote()))
            self.assertEqual(path.read_text(),original)


if __name__ == '__main__':unittest.main()
