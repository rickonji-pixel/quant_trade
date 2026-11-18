#!/usr/bin/env python3
"""比较已经完成的C++回测结果，第一份是基准；不重新执行策略。"""
import argparse
import csv
from decimal import Decimal
import json
from pathlib import Path

# 策略及其参数允许不同；数据、账户初值、成交口径和历史范围必须一致。
KEYS=['source_sha256','input_content_id','--cash','--lot','--tick','--minimum-fee','--commission','--sell-tax','--transfer-fee',
      '--slippage','--dividend-tax','--invest-fraction','--start','--end','--history-start','--daily-range-check',
      '--execution-model','--opening-offset-ticks','--max-chase','--minute-participation']

def read(directory):
    text=(directory/'run.txt').read_text()
    if not text.endswith('status=complete\n'):raise ValueError('结果缺少完成标记')
    # manifest来自输入文件，不能让其文本覆盖前面的运行参数。
    args=dict(line.split('=',1) for line in text.split('input_manifest:',1)[0].splitlines() if '=' in line)
    if any(k not in args for k in KEYS):raise ValueError('结果缺少数据标识或交易参数')
    with (directory/'summary.csv').open() as f:rows=list(csv.DictReader(f))
    if len(rows)!=1:raise ValueError('统计文件应只有一行')
    return args,rows[0]

def compare(paths):
    if len(paths)<2:raise ValueError('至少提供一个基准和一个候选结果')
    runs=[read(p) for p in paths]
    differences=[key for key in KEYS if any(args[key]!=runs[0][0][key] for args,_ in runs[1:])]
    rows=[]
    for path,(_,summary) in zip(paths,runs):
        row={'result':str(path),**summary}
        if not differences:row['net_profit_difference_from_first']=str(Decimal(summary['net_profit'])-Decimal(runs[0][1]['net_profit']))
        rows.append(row)
    return {'comparable':not differences,'differences':differences,'rows':rows}

if __name__=='__main__':
    parser=argparse.ArgumentParser(description=__doc__);parser.add_argument('results',type=Path,nargs='+');args=parser.parse_args()
    try:print(json.dumps(compare(args.results),ensure_ascii=False,indent=2))
    except (ValueError,KeyError,OSError) as exc:parser.exit(1,str(exc)+'\n')
