"""同一Python策略通过真实Unix套接字驱动C++，逐日核对现金、持仓、费用及成交金额。"""
import csv
import json
from decimal import Decimal
from pathlib import Path
import subprocess
import sys
import tempfile

binary, lab, launcher = map(Path,sys.argv[1:4])
sys.path.insert(0,str(lab))
from tests.test_opening_window import fixture
from core import fixtures, backtest
from core.strategy import load_strategy

SOURCE='''def decide(history, holding, params):
    return {"target": 1 if len(history) % 3 != 2 else 0, "reason": "fixed test signal"}
'''

with tempfile.TemporaryDirectory(prefix='window-parity-') as temporary:
    root=Path(temporary)
    for crossing in ('0','0.5'):
        bundle,rules=fixture();rules['crossing_volume_fraction']=crossing
        for day in range(len(bundle['calendar'])):
            for index,price,volume in [(4,'20.02',20000),(12,'20.03',10000)]:
                row=bundle['execution_window_minutes']['bars'][day*30+index]
                row.update(open=price,high='20.09',low='20.01',close='20.04',volume=volume)
            bundle['execution_window_minutes']['bars'][day*30+6].update(low='20.09')
        scope=fixtures.scope(bundle)
        expected=backtest.run(bundle,scope,rules,load_strategy(SOURCE),{})
        backtest.validate_result(expected,bundle,scope,rules)
        prefix=root/crossing;prefix.mkdir()
        (prefix/'bundle.json').write_text(json.dumps(bundle))
        (prefix/'config.json').write_text(json.dumps(dict(scope=scope,rules=rules,params={})))
        (prefix/'strategy.py').write_text(SOURCE)
        result=subprocess.run([sys.executable,'-B',str(launcher),'--lab-repo',str(lab),'--binary',str(binary),
            '--bundle',str(prefix/'bundle.json'),'--config',str(prefix/'config.json'),'--strategy',str(prefix/'strategy.py'),
            '--output',str(prefix/'result')],text=True,capture_output=True)
        if result.returncode:raise AssertionError(result.stdout+'\n'+result.stderr)
        daily=list(csv.DictReader((prefix/'result/daily.csv').open()))
        for actual,want in zip(daily,expected['daily'],strict=True):
            assert Decimal(actual['cash'])==Decimal(want['cash']),(actual,want)
            assert Decimal(actual['equity'])==Decimal(want['equity']),(actual,want)
            assert int(actual['quantity_HAND'])==want['quantity'],(actual,want)
        fills=list(csv.DictReader((prefix/'result/fills.csv').open()))
        for actual,want in zip(fills,expected['fills'],strict=True):
            assert int(actual['quantity'])==want['quantity']
            for key in ('price','notional','fee'):assert Decimal(actual[key])==Decimal(want[key]),(key,actual,want)
    print('Python/C++ window parity passed: strict and crossing-volume scenarios')
