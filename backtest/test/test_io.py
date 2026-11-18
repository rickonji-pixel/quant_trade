"""输入边界、命令行和输出发布测试，不依赖quant_lab安装。"""
import copy
import csv
import importlib.util
import json
from pathlib import Path
import subprocess
import sys
import tempfile

binary, exporter = map(Path,sys.argv[1:3])
spec=importlib.util.spec_from_file_location('prepare',exporter)
prepare=importlib.util.module_from_spec(spec);spec.loader.exec_module(prepare)

def bundle():
    dates=['2024-01-02','2024-01-03','2024-01-04','2024-01-05']
    return dict(metadata=dict(symbol='A',frequency='1d',price_type='raw',kind='synthetic',source='handwritten test',
        event_coverage='reviewed',event_evidence='synthetic no event',history_availability='verified',
        volume_unit='hand_100_shares',amount_unit='thousand_CNY'),calendar=dates,events=[],suspensions=[],
        bars=[dict(date=d,available_date=d,open=str(10+i),high=str(11+i),low=str(9+i),close=str(10+i),volume='10.25',amount='20') for i,d in enumerate(dates)],
        factors=[dict(date=d,available_date=d,effective_date=d,factor='1') for d in dates])

def invoke(data,out,*args):
    return subprocess.run([str(binary),'--data',str(data),'--output',str(out),'--short','1','--long','2','--execution-model','opening_limit_v2',*args],capture_output=True,text=True)

with tempfile.TemporaryDirectory() as temporary:
    root=Path(temporary); source=root/'source.json'; original=bundle(); source.write_text(json.dumps(original));data=root/'data'
    prepare.prepare([source],data)
    rows=list(csv.DictReader((data/'market.csv').open()))
    assert rows[0]['volume_shares']=='1025' and rows[0]['turnover_units']=='200000000'
    out=root/'result'; result=invoke(data,out,'--cash','10000.005')
    assert result.returncode==0,result.stderr
    assert (out/'run.txt').read_text().endswith('status=complete\n')
    assert list(csv.DictReader((out/'summary.csv').open()))[0]['initial_cash']=='10000.0100'
    assert '--execution-model=opening_limit_v2' in (out/'run.txt').read_text()
    opening=root/'opening';assert invoke(data,opening,'--strategy','buy_hold','--quantity','100').returncode==0
    first=list(csv.DictReader((opening/'orders.csv').open()))[0]
    assert first['submitted_limit']=='11.0300' and first['filled_price']=='11.0000',first
    files={f.name:f.read_bytes() for f in out.iterdir()}
    assert invoke(data,out).returncode!=0
    assert files=={f.name:f.read_bytes() for f in out.iterdir()},'不得覆盖以前结果'
    original_csv=(data/'market.csv').read_text()
    def bad_csv(text):
        (data/'market.csv').write_text(text); target=root/'bad-output'
        result=invoke(data,target);assert result.returncode!=0,(text,result.stdout)
        assert not target.exists(),'失败不能留下成功结果'
    bad_csv(original_csv.replace('100000,100000,1,1,','100000,100000,1,nan,',1))
    bad_csv(original_csv.replace('20240103,A','20240102,A'))
    bad_csv(original_csv.replace('20240103,A','20240103,B'))
    bad_csv(original_csv.replace('20240103,A,','20240103,A,extra,'))
    bad_csv(original_csv.replace('20240103,A,110000,110000,1,1,','20240103,A,110000,110000,1,2,'))
    bad_csv(original_csv.replace('20240103,A','20240230,A'))
    (data/'market.csv').write_text(original_csv)
    for args in [('--commission','-0.1'),('--cash','0'),('--lot','0'),('--tick','0'),('--start','20240103','--history-start','20240104'),('--slippage','1'),('--daily-range-check','2'),('--opening-offset-ticks','-1'),('--execution-model','ask1')]:
        result=invoke(data,root/'bad-output',*args);assert result.returncode!=0,args
        assert not (root/'bad-output').exists()
    for i,change in enumerate([
        lambda b:b['bars'][1].update(future_label=1),
        lambda b:b['bars'][1].update(available_date='2024-02-01'),
        lambda b:b['factors'][1].update(factor='NaN'),
        lambda b:b['bars'][1].update(volume='0.000001'),
        lambda b:b['bars'][1].update(high='1'),
        lambda b:b['metadata'].update(volume_unit='unknown'),
        lambda b:b.update(events=[dict(id='event',type='unknown',announced_date='2024-01-02',record_date='2024-01-03')]),
    ]):
        bad=copy.deepcopy(original);change(bad);source.write_text(json.dumps(bad));target=root/f'bad-data{i}'
        try:prepare.prepare([source],target)
        except (ValueError,KeyError):pass
        else:raise AssertionError('错误输入应该被拒绝')
        assert not target.exists()
    source.write_text(json.dumps(original))
    before={f.name:f.read_bytes() for f in data.iterdir()}
    try:prepare.prepare([source],data)
    except FileExistsError:pass
    else:raise AssertionError('冻结输入不可覆盖')
    assert before=={f.name:f.read_bytes() for f in data.iterdir()}
    warm=root/'warm';assert invoke(data,warm,'--start','20240104','--history-start','20240103').returncode==0
    assert list(csv.DictReader((warm/'decisions.csv').open()))[0]['visible_days']=='2'
    spec2=importlib.util.spec_from_file_location('compare_results',exporter.parent/'compare_results.py')
    compare=importlib.util.module_from_spec(spec2);spec2.loader.exec_module(compare)
    repeated=root/'repeated';assert invoke(data,repeated,'--cash','10000.005').returncode==0
    assert compare.compare([out,repeated])['comparable']
    different=root/'different';assert invoke(data,different,'--cash','9999').returncode==0
    assert not compare.compare([out,different])['comparable']
    assert '--cash' in compare.compare([out,different])['differences']
    other_offset=root/'other-offset';assert invoke(data,other_offset,'--cash','10000.005','--opening-offset-ticks','5').returncode==0
    assert '--opening-offset-ticks' in compare.compare([out,other_offset])['differences']
    # 默认V3需要分钟文件，不能悄悄退回日线。
    missing=invoke(data,root/'missing-minute','--execution-model','opening_book_v3')
    assert missing.returncode!=0 and not (root/'missing-minute').exists()
    with_minutes=copy.deepcopy(original)
    with_minutes['execution_minutes']=dict(source='synthetic test',price_type='raw',volume_unit='share',auction_excluded=True,
        bars=[dict(date=b['date'],start='09:30:00',end='09:31:00',open=b['open'],high=b['high'],low=b['low'],close=b['close'],volume=1000) for b in original['bars']])
    minute_source=root/'minute.json';minute_source.write_text(json.dumps(with_minutes));minute_data=root/'minute-data'
    prepare.prepare([minute_source],minute_data)
    assert (minute_data/'first_minute.csv').exists()
    assert invoke(minute_data,root/'minute-out','--execution-model','opening_book_v3').returncode==0
    spec3=importlib.util.spec_from_file_location('attach',exporter.parent/'attach_first_minute.py')
    attach=importlib.util.module_from_spec(spec3);spec3.loader.exec_module(attach)
    csv_rows=[]
    for b in original['bars']:
        for minute in ('09:30:00','09:31:00'):
            csv_rows.append(dict(ts_code='A',trade_time=b['date']+' '+minute,open=b['open'],high=b['high'],low=b['low'],close=b['close'],vol='1000'))
    result=attach.attach(original,csv_rows,label='end',auction_excluded=True,source='provider attestation')
    assert len(result['execution_minutes']['bars'])==len(original['calendar'])
    assert all(b['start']=='09:30:00' for b in result['execution_minutes']['bars'])
    try:attach.attach(original,csv_rows,label='end',auction_excluded=False,source='unknown')
    except ValueError:pass
    else:raise AssertionError('必须明确排除集合竞价')
    print('数据转换、异常输入、日期范围、输出保护及结果比较全部通过')
