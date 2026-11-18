#!/usr/bin/env python3
"""将已取得的Tushare stk_mins格式CSV附加到日线数据版本。只导入，不联网、不读密钥。

必须显式说明时间标签是区间开始还是结束，并确认数据供应方已排除集合竞价。
例如结束标签09:31对应[09:30,09:31)，结束标签09:30绝不当作连续竞价首分钟。
"""
import argparse
import csv
from datetime import datetime, timedelta
from decimal import Decimal
import hashlib
import json
from pathlib import Path


def attach(bundle, rows, *, label, auction_excluded, source):
    if label not in ("start", "end") or auction_excluded is not True or not source:
        raise ValueError("必须明确时间标签、来源，并确认排除集合竞价")
    symbol = bundle["metadata"]["symbol"]
    days = set(bundle["calendar"])
    seen = {}
    for row in rows:
        if row["ts_code"] != symbol:
            continue
        stamp = datetime.fromisoformat(row["trade_time"])
        if stamp.tzinfo is not None:
            raise ValueError("CSV时间须为上海市场本地时间，不带时区")
        start = stamp - timedelta(minutes=1) if label == "end" else stamp
        day = start.date().isoformat()
        if day not in days or start.strftime("%H:%M:%S") != "09:30:00":
            continue
        if start.microsecond or day in seen:
            raise ValueError("首分钟时间精度错误或重复")
        volume = Decimal(row["vol"])
        if not volume.is_finite() or volume < 0 or volume != volume.to_integral_value():
            raise ValueError("stk_mins的vol按整数股解释")
        seen[day] = dict(
            date=day,
            start="09:30:00",
            end="09:31:00",
            volume=int(volume),
            **{k: row[k] for k in ("open", "high", "low", "close")}
        )
    if set(seen) != days:
        raise ValueError("缺少首分钟数据：" + ",".join(sorted(days - set(seen))))
    return {
        **bundle,
        "execution_minutes": dict(
            source=source,
            price_type="raw",
            volume_unit="share",
            auction_excluded=True,
            bars=[seen[d] for d in bundle["calendar"]],
        ),
    }


def main():
    p = argparse.ArgumentParser(description=__doc__)
    p.add_argument("--bundle", required=True, type=Path)
    p.add_argument("--csv", required=True, type=Path)
    p.add_argument("--timestamp-label", required=True, choices=("start", "end"))
    p.add_argument("--auction-excluded", action="store_true", required=True)
    p.add_argument("--source", required=True)
    p.add_argument("--output", required=True, type=Path)
    a = p.parse_args()
    with a.csv.open() as f:
        rows = list(csv.DictReader(f))
    result = attach(
        json.loads(a.bundle.read_text()),
        rows,
        label=a.timestamp_label,
        auction_excluded=a.auction_excluded,
        source=a.source
        + "; csv_sha256="
        + hashlib.sha256(a.csv.read_bytes()).hexdigest(),
    )
    # 复用转换器完整校验，先验证再发布新版本；绝不覆盖原始数据版本。
    from prepare_data import prepare
    import tempfile

    with tempfile.TemporaryDirectory() as temp:
        check = Path(temp) / "bundle.json"
        check.write_text(json.dumps(result))
        prepare([check], Path(temp) / "checked")
    with a.output.open("x") as f:
        json.dump(result, f, ensure_ascii=False, indent=2)
    print("已生成带首分钟数据的新版本：", a.output)


if __name__ == "__main__":
    main()
