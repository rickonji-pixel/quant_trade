"""Compare complete single-symbol timelines against quant_lab's existing Python engine."""
import copy
import csv
from decimal import Decimal
import importlib.util
import json
from pathlib import Path
import random
import subprocess
import sys
import tempfile

binary, lab, module = map(Path, sys.argv[1:4])
sys.path.insert(0, str(lab))
from core import backtest, fixtures
spec=importlib.util.spec_from_file_location('export_data', module)
export=importlib.util.module_from_spec(spec);spec.loader.exec_module(export)

def run_case(root, index, bundle, rules, targets, start=None, end=None, ma=False):
    scope=fixtures.scope(bundle)
    if start: scope['start']=start
    if end: scope['end']=end
    decide=lambda history, holding, params: {'target':targets[history[-1]['date']], 'reason':'fixed target'}
    expected=backtest.run(bundle,scope,rules,decide,{})
    backtest.validate_result(expected,bundle,scope,rules)
    source=root/f'{index}.json';source.write_text(json.dumps(bundle))
    data=root/f'data{index}';export.prepare([source],data)
    decisions=root/f'targets{index}.csv'
    decisions.write_text(''.join(f'{d.replace("-","")},{target}\n' for d,target in targets.items()))
    output=root/f'out{index}'
    def money(k):return str(export.units(rules[k]))
    def rate(k):return str(int(Decimal(rules[k])*100000000))
    command=[str(binary),str(data),str(decisions),str(output),scope['start'].replace('-',''),scope['end'].replace('-',''),
             money('initial_cash'),str(rules['lot_size']),money('price_tick'),money('minimum_fee'),rate('slippage'),rate('commission'),
             rate('sell_tax'),rate('transfer_fee'),rate('dividend_tax'),rate('invest_fraction'),rules['model'],str(rules.get('opening_offset_ticks',3))]
    if rules['model']=='opening_book_v3':command.extend([rate('max_chase'),rate('minute_participation')])
    if ma:
        command=[sys.argv[4], '--data',str(data),'--output',str(output),'--short','5','--long','20','--strategy','buy_hold' if ma=='buy_hold' else 'ma']
        command.extend(['--execution-model',rules['model'],'--opening-offset-ticks',str(rules.get('opening_offset_ticks',3))])
        for arg,key in [('--cash','initial_cash'),('--lot','lot_size'),('--tick','price_tick'),('--minimum-fee','minimum_fee'),
                        ('--slippage','slippage'),('--commission','commission'),('--sell-tax','sell_tax'),('--transfer-fee','transfer_fee'),
                        ('--dividend-tax','dividend_tax'),('--invest-fraction','invest_fraction')]:
            command.extend([arg,str(rules[key])])
    completed=subprocess.run(command,capture_output=True,text=True)
    assert completed.returncode==0,(index,completed.stderr)
    def rows(name):
        with (output/name).open() as f:return list(csv.DictReader(f))
    actual=rows('daily.csv');assert len(actual)==len(expected['daily'])
    for a,b in zip(actual,expected['daily']):
        for key in ('cash','receivable','equity'):
            assert Decimal(a[key])==Decimal(b[key]),(index,key,a,b)
        assert int(a['quantity_'+bundle['metadata']['symbol']])==b['quantity']
    orders=rows('orders.csv');assert len(orders)==len(expected['orders']),(index,orders,expected['orders'])
    for a,b in zip(orders,expected['orders']):
        assert a['status']==b['status'] and int(a['quantity'])==b['quantity'],(index,a,b)
        assert a['decision_day']==b['decision_date'].replace('-','')
        if 'submitted_limit' in b:
            assert Decimal(a['submitted_limit'])==Decimal(b['submitted_limit']),(index,a,b)
    filled=rows('fills.csv');assert len(filled)==len(expected['fills'])
    for a,b in zip(filled,expected['fills']):
        assert int(a['quantity'])==b['quantity'] and Decimal(a['price'])==Decimal(b['price']) and Decimal(a['fee'])==Decimal(b['fee']),(index,a,b)
    summary=rows('summary.csv')[0]
    for cpp,py in [('total_return','return'),('max_daily_drawdown','max_drawdown')]:
        assert abs(Decimal(summary[cpp])-Decimal(expected['metrics'][py])) <= Decimal('0.000000011')

with tempfile.TemporaryDirectory() as tmp:
    root=Path(tmp); rng=random.Random(29);count=0
    for i in range(24):
        bundle=fixtures.bundle();rules=fixtures.rules()
        rules.update(commission='0.0013',minimum_fee='1.23',sell_tax='0.0005',transfer_fee='0.000013',slippage='0.0003',dividend_tax='0.2')
        rules['invest_fraction']=rng.choice(['0.51','0.95','1'])
        if i%3==0:bundle['bars'][1].update(open='30',high='31',low='9')
        targets={d:rng.randrange(2) for d in bundle['calendar']}
        run_case(root,count,bundle,rules,targets,start=bundle['calendar'][2] if i%4==0 else None);count+=1
    for offset in (0,1,3,5):
        for slippage in ('0','0.0003','0.004'):
            bundle=fixtures.bundle();rules=fixtures.rules()
            rules.update(model='opening_limit_v2',opening_offset_ticks=offset,slippage=slippage)
            targets={d:int(i%3!=2) for i,d in enumerate(bundle['calendar'])}
            run_case(root,count,bundle,rules,targets);count+=1
    for participation in ('0.01','0.1','1'):
        for slip in ('0','0.001','0.006'):
            bundle=fixtures.bundle();rules=fixtures.rules()
            rules.update(model='opening_book_v3',max_chase='0.005',minute_participation=participation,retry_seconds=5,execution_seconds=60,slippage=slip)
            bundle['execution_minutes']=dict(source='synthetic differential fixture',price_type='raw',volume_unit='share',auction_excluded=True,
                bars=[dict(date=b['date'],start='09:30:00',end='09:31:00',open=str(Decimal(b['open'])+Decimal('0.02')),high=b['high'],low=b['low'],close=b['close'],volume=20000) for b in bundle['bars']])
            targets={d:int(i%3!=2) for i,d in enumerate(bundle['calendar'])}
            run_case(root,count,bundle,rules,targets);count+=1
    for kind in ('cash_dividend','split'):
        bundle=fixtures.bundle();rules=fixtures.rules();rules['dividend_tax']='0.2'
        for i,row in enumerate(bundle['bars']):
            price='10' if i<3 else ('9' if kind=='cash_dividend' else '5')
            row.update(open=price,close=price,high=str(Decimal(price)+1),low=str(Decimal(price)-1))
            bundle['factors'][i]['factor']='1' if i<3 else ('1.111111111111111' if kind=='cash_dividend' else '2')
        event={'id':'event','type':kind,'announced_date':'2024-01-02','record_date':'2024-01-04','ex_date':'2024-01-05'}
        if kind=='cash_dividend':event.update(cash_per_share='1',pay_date='2024-01-09')
        else:event.update(ratio=2,list_date='2024-01-05')
        bundle['events']=[event]
        targets={d:int(i<3) for i,d in enumerate(bundle['calendar'])}
        run_case(root,count,bundle,rules,targets);count+=1
    real_path=lab/'data/f8e6e366513ff8463285489a87f46b7f5270403d3f1a0e0798622f3df1725b70.json'
    if real_path.exists():
        bundle=json.loads(real_path.read_text());rules=fixtures.rules();rules['dividend_tax']='0.2'
        values=[];targets={};target=0
        for row,factor in zip(bundle['bars'],bundle['factors']):
            values.append(Decimal(row['close'])*Decimal(factor['factor']))
            if len(values)>=20:
                fast=sum(values[-5:])/5;slow=sum(values[-20:])/20
                if fast>slow:target=1
                elif fast<slow:target=0
            targets[row['date']]=target
        run_case(root,count,bundle,rules,targets,ma=True);count+=1
        run_case(root,count,bundle,rules,{d:1 for d in bundle['calendar']},ma='buy_hold');count+=1
    print(f'Python/C++完整结果对照：{count}个场景通过')
