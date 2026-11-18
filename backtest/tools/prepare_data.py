#!/usr/bin/env python3
"""把 quant_lab 的固定数据版本转换为 C++ 输入；标准库即可，不联网、不读取凭据。"""
import argparse
import csv
from datetime import date
from decimal import Decimal, InvalidOperation
import hashlib
import json
from pathlib import Path
import re
import shutil
import sys

MAXIMUM = (1 << 63) - 1

def decimal(value):
    if isinstance(value, bool):
        raise ValueError('布尔值不能作为价格')
    result = Decimal(str(value))
    if not result.is_finite():
        raise ValueError('数值必须有限')
    return result

def units(value):
    scaled = decimal(value) * 10000
    if scaled < 0 or scaled != scaled.to_integral_value() or scaled > MAXIMUM:
        raise ValueError('金额必须可精确表示为1/10000元整数')
    return int(scaled)

def day(value):
    return int(date.fromisoformat(value).strftime('%Y%m%d'))

def prepare(sources, destination):
    # 先全部验证和转换，再创建目录；错误输入不会发布半份数据。
    bundles = []
    identities = set()
    provenance = []
    minute_rows = []
    window_rows = []
    for source in sources:
        data = source.read_bytes()
        bundle = json.loads(data)
        metadata = bundle['metadata']
        symbol = metadata['symbol']
        if not re.fullmatch(r'[A-Za-z0-9._-]+', symbol) or symbol in identities:
            raise ValueError('标的名称非法或重复')
        identities.add(symbol)
        if metadata['frequency'] != '1d' or metadata['price_type'] != 'raw':
            raise ValueError('输入必须为原始日线')
        if metadata.get('history_availability') not in ('verified', 'retrospective_assumption'):
            raise ValueError('输入缺少历史可得性说明')
        if metadata.get('event_coverage') != 'reviewed':
            raise ValueError('公司事件覆盖未经核定')
        if bundle.get('suspensions'):
            raise ValueError('当前导入器不自动填补停牌行情；需提供明确的逐日不可交易记录及估值价')
        if metadata.get('volume_unit') not in ('share', 'hand_100_shares') or metadata.get('amount_unit') not in ('CNY', 'thousand_CNY'):
            raise ValueError('必须明确成交量、成交额单位')
        if metadata.get('kind') not in ('real', 'synthetic') or not metadata.get('source') or not metadata.get('event_evidence'):
            raise ValueError('必须注明数据类型、来源和公司事件依据')
        calendar = bundle['calendar']
        if not calendar or sorted(set(calendar)) != calendar:
            raise ValueError('交易日历为空、重复或乱序')
        for d in calendar:
            day(d)
        bars = bundle['bars']; factors = bundle['factors']
        if [b['date'] for b in bars] != calendar or [f['date'] for f in factors] != calendar:
            raise ValueError('行情和因子必须逐日覆盖同一交易日历')
        first = decimal(factors[0]['factor'])
        if first <= 0:
            raise ValueError('复权因子必须为正')
        converted = []
        for bar, factor in zip(bars, factors):
            d = bar['date']
            if day(bar['available_date']) > day(d) or day(factor['available_date']) > day(d) or day(factor['effective_date']) > day(d):
                raise ValueError('输入含尚未生效/可用的数据')
            if set(bar) - {'date','open','high','low','close','volume','amount','available_date','up_limit','down_limit'}:
                raise ValueError('行情含未声明字段，不能混入未来标签')
            o,h,l,c = (decimal(bar[k]) for k in ('open','high','low','close'))
            if not 0 < l <= min(o,c) <= max(o,c) <= h:
                raise ValueError('开高低收关系错误')
            if metadata['kind'] == 'real' and not 0 < decimal(bar['down_limit']) <= l <= h <= decimal(bar['up_limit']):
                raise ValueError('真实行情缺少有效的涨跌停信息')
            volume = decimal(bar['volume']) * (100 if metadata['volume_unit'] == 'hand_100_shares' else 1)
            if volume <= 0 or volume != volume.to_integral_value() or volume > MAXIMUM:
                raise ValueError('成交量必须能表示为整数股')
            turnover = units(decimal(bar['amount']) * (1000 if metadata['amount_unit'] == 'thousand_CNY' else 1))
            f = decimal(factor['factor'])
            if f <= 0:
                raise ValueError('复权因子必须为正')
            # 沿用quant_lab的raw_times_daily_factor_v1：保留当日原始因子。
            # 不除以回测终点因子，避免改变既定的价格刻度及历史输入。
            converted.append([day(d), symbol, units(bar['open']), units(bar['close']), 1,
                              str(f), units(bar.get('up_limit', 0)), units(bar.get('down_limit', 0)), units(bar['high']), units(bar['low']), int(volume), turnover])
        window = bundle.get('execution_window_minutes')
        if window is not None:
            if window.get('price_type') != 'raw' or window.get('volume_unit') != 'share' or window.get('auction_excluded') is not True or not window.get('source'):
                raise ValueError('半小时分钟须声明来源、未复权、股单位、排除集合竞价')
            daily = {b['date']: b for b in bars}
            known = window.get('official_open_known_by_0930', {})
            seen, volumes = {}, {}
            for row in window['bars']:
                d, index, volume = row['date'], row['index'], row['volume']
                if d not in daily or type(index) is not int or not 0 <= index < 30 or type(known.get(d)) is not bool:
                    raise ValueError('半小时日期、序号或开盘价可得性错误')
                start, end = 570 + index, 571 + index
                if row['start'] != f'{start//60:02d}:{start%60:02d}:00' or row['end'] != f'{end//60:02d}:{end%60:02d}:00' or index in seen.setdefault(d,set()):
                    raise ValueError('半小时分钟重复或时间标签错误')
                seen[d].add(index)
                o,h,l,c = (units(row[k]) for k in ('open','high','low','close'))
                if type(volume) is not int or not 0 <= volume <= MAXIMUM or not ((volume == 0 and o == h == l == c == 0) or (volume > 0 and 0 < l <= min(o,c) <= max(o,c) <= h)):
                    raise ValueError('半小时分钟量价关系错误')
                if volume and not units(daily[d]['low']) <= l <= h <= units(daily[d]['high']):
                    raise ValueError('半小时价格超出日线')
                volumes[d] = volumes.get(d,0) + volume
                window_rows.append([day(d),symbol,index,int(known[d]),o,h,l,c,volume])
            if set(known) != set(seen) or any(len(s) != 30 for s in seen.values()):
                raise ValueError('半小时缺分钟或开盘价可得性日期不匹配')
            for d, v in volumes.items():
                if v > decimal(daily[d]['volume']) * (100 if metadata['volume_unit']=='hand_100_shares' else 1):
                    raise ValueError('半小时成交量超过全天')
        section = bundle.get('execution_minutes')
        if section is not None:
            if section.get('price_type') != 'raw' or section.get('volume_unit') != 'share' or section.get('auction_excluded') is not True or not section.get('source'):
                raise ValueError('首分钟须注明来源、未复权、股单位并排除集合竞价')
            seen=set(); daily={b['date']:b for b in bars}
            for row in section['bars']:
                d=row['date']; volume=row['volume']
                if d not in daily or d in seen or row.get('start')!='09:30:00' or row.get('end')!='09:31:00':
                    raise ValueError('首分钟日期重复/缺日线/时间区间错误')
                seen.add(d)
                o,h,l,c=(units(row[k]) for k in ('open','high','low','close'))
                if type(volume) is not int or not 0 <= volume <= MAXIMUM or not ((volume==0 and o==h==l==c==0) or (volume>0 and 0<l<=min(o,c)<=max(o,c)<=h)):
                    raise ValueError('首分钟量价错误')
                if volume and not units(daily[d]['low']) <= l <= h <= units(daily[d]['high']):
                    raise ValueError('首分钟超出日线范围')
                daily_volume=decimal(daily[d]['volume'])*(100 if metadata['volume_unit']=='hand_100_shares' else 1)
                if volume > daily_volume:raise ValueError('首分钟成交量超过全天')
                minute_rows.append([day(d),symbol,'09:30:00','09:31:00',1,o,h,l,c,volume])
        actions = []
        for event in bundle['events']:
            if day(event['announced_date']) > day(event['record_date']):
                raise ValueError('事件公告晚于登记日')
            if event['type'] == 'cash_dividend':
                kind, release, cash, ratio = 'cash_dividend', event['pay_date'], units(event['cash_per_share']), 1
            elif event['type'] == 'split':
                ratio = event['ratio']
                if type(ratio) is not int or ratio < 2:
                    raise ValueError('只支持整数倍送转/拆股')
                kind, release, cash = 'share_distribution', event['list_date'], 0
            else:
                raise ValueError('未知公司事件，不能静默丢弃')
            identity = symbol + '.' + event['id']
            if not re.fullmatch(r'[A-Za-z0-9._-]+', identity):
                raise ValueError('事件编号非法')
            if any(d not in calendar for d in (event['record_date'], event['ex_date'], release)):
                raise ValueError('公司事件日期没有完整覆盖')
            actions.append([identity, symbol, kind, day(event['record_date']), day(event['ex_date']), day(release), cash, ratio])
        bundles.append((symbol, calendar, converted, actions))
        provenance.append({'path': str(source.resolve()), 'sha256': hashlib.sha256(data).hexdigest(),
                           'symbol': symbol, 'metadata': metadata})
    if not bundles:
        raise ValueError('至少提供一个数据版本')
    bundles.sort(key=lambda item: item[0])
    if any(b[1] != bundles[0][1] for b in bundles):
        raise ValueError('第一版多股票数据须覆盖相同交易日历，不能默默丢掉缺失日期')
    destination.mkdir() # 已存在就拒绝，不能覆盖已冻结输入。
    try:
        def write(name, header, rows):
            with (destination/name).open('w', newline='') as f:
                writer=csv.writer(f, lineterminator='\n'); writer.writerow(header); writer.writerows(rows)
        write('market.csv', ['day','symbol','open','close','tradable','factor','upper_limit','lower_limit','high','low','volume_shares','turnover_units'],
              (b[2][i] for i in range(len(bundles[0][1])) for b in bundles))
        write('events.csv', ['id','symbol','type','record_day','ex_day','release_day','cash_per_share','share_ratio'],
              (action for b in bundles for action in b[3]))
        if minute_rows:
            write('first_minute.csv',['day','symbol','start','end','auction_excluded','open','high','low','close','volume_shares'],sorted(minute_rows))
        if window_rows:
            write('execution_window.csv',['day','symbol','index','open_known_by_0930','open','high','low','close','volume_shares'],sorted(window_rows))
        manifest={'format':'quant_daily_v2','money_scale':10000,'adjustment':'raw_times_daily_factor_v1',
                  'dividend_cash_input':'gross_per_share; C++ applies configured dividend_tax','sources':provenance,
                  'files':{n:hashlib.sha256((destination/n).read_bytes()).hexdigest() for n in (['market.csv','events.csv']+(['first_minute.csv'] if minute_rows else [])+(['execution_window.csv'] if window_rows else []))}}
        (destination/'manifest.json').write_text(json.dumps(manifest,ensure_ascii=False,indent=2)+'\n')
    except BaseException:
        shutil.rmtree(destination)
        raise

if __name__ == '__main__':
    parser=argparse.ArgumentParser(description=__doc__)
    parser.add_argument('--bundle',type=Path,action='append',required=True)
    parser.add_argument('--output',type=Path,required=True)
    args=parser.parse_args()
    try:
        prepare(args.bundle,args.output)
        print('已准备数据：',args.output)
    except (ValueError, KeyError, TypeError, OSError, InvalidOperation) as error:
        print('准备失败：',error,file=sys.stderr);sys.exit(1)
