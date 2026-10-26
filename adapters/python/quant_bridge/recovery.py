"""离线核对材料导出。不会下单、撤单，也不会因为查不到就重试。"""

import argparse
import json
from pathlib import Path
from .protocol import Kind, encode


def export_evidence(document, destination):
    """把核对后的账户和终态回报转换为C++恢复工具输入；输出文件用x模式避免覆盖证据。"""
    if document.get("confirmed") is not True:
        raise ValueError("recovery evidence must be explicitly confirmed")
    execution_id = document["execution_id"]
    account = document["account"]
    reports = document["reports"]
    never_submitted = document.get("never_submitted", [])
    if len(account) != 5 or len(reports) + len(never_submitted) > 64:
        raise ValueError("invalid evidence size")
    packets = [
        encode(
            Kind.HELLO, [execution_id, *account, len(reports) + len(never_submitted)]
        )
    ]
    ids = set()
    for report in reports:
        if len(report) != 5 or report[0] in ids or report[4] not in (0, 1):
            raise ValueError("invalid/duplicate report")
        ids.add(report[0])
        packets.append(encode(Kind.REPORT, report))
    for order_id in never_submitted:
        if type(order_id) is not int or order_id <= 0 or order_id in ids:
            raise ValueError("invalid never-submitted order ID")
        ids.add(order_id)
        packets.append(encode(Kind.NEVER_SUBMITTED, [order_id]))
    with Path(destination).open("xb") as output:
        for packet in packets:
            output.write(packet)
        output.flush()
        import os

        os.fsync(output.fileno())


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("input", type=Path)
    parser.add_argument("output", type=Path)
    args = parser.parse_args()
    export_evidence(json.loads(args.input.read_text()), args.output)


if __name__ == "__main__":
    main()
