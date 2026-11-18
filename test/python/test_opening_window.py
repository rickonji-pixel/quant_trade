"""半小时实盘执行器的离线合同测试。不会连接券商或发真实订单。"""
import copy
import json
import tempfile
import unittest
from pathlib import Path
from types import SimpleNamespace
from quant_bridge.opening_execution import (
    WINDOW_MODEL, ExecutionStore, OpeningExecutor, window, validate_quote, SECOND,
)
from quant_bridge.futu_book import FutuBook
from test_opening_execution import FakeCore


class WindowExecutionTests(unittest.TestCase):
    def setUp(self):
        self.tmp=tempfile.TemporaryDirectory();self.addCleanup(self.tmp.cleanup)
        self.store=ExecutionStore(Path(self.tmp.name)/'execution.db');self.addCleanup(self.store.close)
        self.intent=dict(kind='opening_intent',execution_model=WINDOW_MODEL,execution_id=42,intent_id=1,
                         symbol='600036.SH',trading_day='2026-11-06',side=0,quantity=300,
                         daily_limits=dict(trading_day='2026-11-06',upper=220000,lower=180000),
                         limits=dict(max_order_quantity=1000,max_position=2000,buy_quantity_step=100,price_tick=100,fee_reserve=50000))
        self.store.add(self.intent);self.state=self.store.get_jobs()[0][1]
        self.core=FakeCore();self.quotes=[]
        self.executor=OpeningExecutor(self.store,self.core,self.core,self.quotes.append)
        self.begin,self.end=window(self.intent['trading_day'],WINDOW_MODEL)

    def step(self,seconds=0,ask=200300,**changes):
        now=self.begin+seconds*SECOND
        book=dict(symbol=self.intent['symbol'],price_type='raw',observed_at_ns=now,
                  ask=ask,bid=ask-100,ask_size=1000,bid_size=1000,
                  official_open=200000,open_date=self.intent['trading_day'],open_observed_at_ns=self.begin-300*SECOND)
        book.update(changes)
        self.executor.step(self.intent,self.state,book,now)

    def test_official_open_not_first_ask_and_no_cancel_on_rise(self):
        self.step()
        self.assertEqual(self.core.plans[-1][2:4],[300,201000])
        self.assertEqual(self.state['reference'],200000)
        for second,ask in [(5,201500),(60,201800),(900,200500)]:self.step(second,ask)
        self.assertEqual(len(self.core.plans),1);self.assertEqual(self.core.cancels,[])
        validate_quote(self.quotes[0],dict(id=1,side=0,price=201000),now_ns=self.begin)

    def test_prepare_defaults_to_window_without_future_price(self):
        from unittest.mock import patch
        from quant_bridge import prepare
        root=Path(self.tmp.name);source=root/'request.json';output=root/'intent.json'
        request=dict(execution_id=42,symbol=self.intent['symbol'],account=[100000000,0,0,0,0],
                     history=[dict(date='2026-11-05')],order_id=1,trading_day=self.intent['trading_day'],
                     limits=self.intent['limits'],daily_limits=self.intent['daily_limits'])
        source.write_text(json.dumps(request))
        argv=['prepare','--lab-repo',str(root),'--workspace',str(root),'--task','T','--release','R',
              '--input',str(source),'--output',str(output)]
        with patch('sys.argv',argv),patch.object(prepare,'decide_release',return_value=dict(symbol=self.intent['symbol'],decision=dict(action='buy',reason='test'))):
            prepare.main()
        result=json.loads(output.read_text())
        self.assertEqual(result['execution_model'],WINDOW_MODEL)
        self.assertEqual(result['daily_limits'],self.intent['daily_limits'])
        self.assertNotIn('quote',result)
        self.assertTrue(result['allow_existing_position'])

    def test_deadline_partial_fill_waits_for_committed_terminal(self):
        self.step();self.executor.step(self.intent,self.state,None,self.end)
        self.assertEqual(self.core.cancels,[1])
        self.core.finish(200,acked=False)
        self.executor.step(self.intent,self.state,None,self.end+SECOND)
        self.assertEqual(self.state['filled'],0)
        self.core.account[6]=2;self.core.account[8]=0
        self.executor.step(self.intent,self.state,None,self.end+2*SECOND)
        self.executor.step(self.intent,self.state,None,self.end+3*SECOND)
        self.assertEqual((self.state['filled'],self.state['status']),(200,'done'))
        self.assertEqual(len(self.core.plans),1)

    def test_cash_sized_at_cap_and_daily_price_limit(self):
        self.core.account[1]=60300000
        self.step()
        self.assertEqual(self.core.plans[-1][2],200)
        self.assertEqual(self.core.plans[-1][3],201000)

    def test_missing_or_previous_day_open_waits(self):
        self.step(open_date='2026-11-05');self.assertFalse(self.core.plans)
        self.step(open_observed_at_ns=self.begin+SECOND);self.assertFalse(self.core.plans)
        self.step(2);self.assertTrue(self.core.plans)

    def test_daily_upper_clamps_limit(self):
        self.intent['daily_limits']['upper']=200500
        self.step()
        self.assertEqual(self.core.plans[-1][3],200500)
        validate_quote(self.quotes[-1],dict(id=1,side=0,price=200500),now_ns=self.begin)

    def test_sell_uses_fixed_lower_limit(self):
        self.intent['side']=1
        self.core.account[3]=self.core.account[4]=300
        self.step()
        self.assertEqual(self.core.plans[-1][1:4],[1,300,199000])
        self.step(5,ask=198000)
        self.assertEqual(self.core.cancels,[])
        validate_quote(self.quotes[-1],dict(id=1,side=1,price=199000),now_ns=self.begin)

    def test_restart_preserves_order_number_and_fixed_limit(self):
        self.core.lose_reply=True
        with self.assertRaises(TimeoutError):self.step()
        self.state=self.store.get_jobs()[0][1]
        self.step(3,ask=201900)
        self.assertEqual(len(self.core.plans),1)
        self.assertEqual(self.state['reference'],200000)

    def test_late_start_does_not_extend_deadline_and_stale_quote_rejected(self):
        self.step(1799)
        q=self.quotes[-1]
        self.assertEqual(q['expires_at_ns'],self.end)
        with self.assertRaises(ValueError):validate_quote(q,dict(id=1,side=0,price=201000),now_ns=self.end)
        self.executor.step(self.intent,self.state,None,self.end)
        self.assertEqual(self.core.cancels,[1])

    def test_futu_reads_official_open_separately(self):
        class Rows:
            def to_dict(self,orient):
                return [dict(code='SH.600036',data_date='2026-11-06',data_time='09:25:01',
                             open_price='20',volume=300000,suspension=False)]
        class Context:
            def subscribe(self,codes,types,**kw):self.types=types;return 0,None
            def get_order_book(self,*args,**kw):
                return 0,dict(code='SH.600036',svr_recv_time_ask='2026-11-06 09:30:00',Ask=[('20.03',1000)],Bid=[('20.02',1000)])
            def get_stock_quote(self,*args):return 0,Rows()
            def close(self):pass
        ctx=Context();sdk=SimpleNamespace(RET_OK=0,SubType=SimpleNamespace(ORDER_BOOK='BOOK',QUOTE='QUOTE'))
        feed=FutuBook('600036.SH',sdk=sdk,context=ctx,with_open=True)
        book=feed.get_book(0)
        self.assertEqual((book['ask'],book['official_open']),(200300,200000))
        self.assertEqual(ctx.types,['BOOK','QUOTE'])


if __name__=='__main__':unittest.main()
