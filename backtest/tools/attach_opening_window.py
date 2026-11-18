#!/usr/bin/env python3
"""把已取得的Tushare分钟记录加入日线数据版本，不联网、不覆盖旧版本。

本导入器针对已核对的结束时间标签：09:31代表[09:30,09:31)。09:30标签含竞价
及开盘边界成交，不能当成纯9:25竞价快照。调用者必须显式确认这个映射。
逐日要求该边界记录的首笔价与日线正式开盘价一致，才标记
开盘价截至9:30已知；无法确认的日子仍保留分钟数据，V4明确不模拟买入。
"""
import argparse
import hashlib
import json
from decimal import Decimal
from pathlib import Path


def attach(bundle, raw_paths, *, confirmed_end_labels):
    if not confirmed_end_labels:
        raise ValueError("必须先确认结束时间标签和09:30竞价记录，不能自动猜测")
    by_time, receipts = {}, []
    symbol = bundle["metadata"]["symbol"]
    for path in raw_paths:
        content = path.read_bytes()
        payload = json.loads(content)
        receipts.append(dict(file=path.name, sha256=hashlib.sha256(content).hexdigest()))
        for row in payload["rows"]:
            if row["ts_code"] != symbol:
                raise ValueError("分钟证券与日线不符")
            stamp = row["trade_time"]
            if stamp in by_time and by_time[stamp] != row:
                raise ValueError("重复分钟内容不同")
            by_time[stamp] = row
    rows, known = [], {}
    for daily in bundle["bars"]:
        day = daily["date"]
        auction = by_time.get(day + " 09:30:00")
        known[day] = bool(auction and Decimal(str(auction["vol"])) > 0
                          and Decimal(str(auction["open"])) == Decimal(daily["open"]))
        for i in range(30):
            start, end = 570+i, 571+i
            end_text = f"{end//60:02d}:{end%60:02d}:00"
            raw = by_time.get(day + " " + end_text)
            if raw is None:
                raise ValueError(f"缺少{day} {end_text}，不能把缺失当作零成交")
            volume = Decimal(str(raw["vol"]))
            if volume != volume.to_integral_value() or volume < 0:
                raise ValueError("分钟成交量不是非负整数股")
            row = dict(date=day, index=i, start=f"{start//60:02d}:{start%60:02d}:00", end=end_text, volume=int(volume))
            # 供应商零成交分钟可能携带上一笔价格。明确零成交后归零，禁止把沿用价格撮合。
            row.update({k: str(raw[k]) if volume else "0" for k in ("open", "high", "low", "close")})
            rows.append(row)
    result = dict(bundle)
    result["execution_window_minutes"] = dict(
        price_type="raw", volume_unit="share", auction_excluded=True,
        source="Tushare stk_mins; confirmed end-labelled continuous minutes; auction marker checked against raw daily open",
        source_files=receipts, official_open_known_by_0930=known, bars=rows,
    )
    return result


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--bundle", type=Path, required=True)
    parser.add_argument("--raw-directory", type=Path, required=True)
    parser.add_argument("--output", type=Path, required=True)
    parser.add_argument("--confirmed-end-labels", action="store_true")
    args = parser.parse_args()
    receipts = sorted(p for p in args.raw_directory.glob("*.json") if p.name != "manifest.json")
    result = attach(json.loads(args.bundle.read_text()), receipts, confirmed_end_labels=args.confirmed_end_labels)
    with args.output.open("x") as output:
        json.dump(result, output, ensure_ascii=False, sort_keys=True, separators=(",", ":"))
        output.write("\n")
    known = result["execution_window_minutes"]["official_open_known_by_0930"]
    print(f"导入{len(known)}日、{len(known)*30}根分钟；开盘参考价确认{sum(known.values())}日")


if __name__ == "__main__":
    main()
