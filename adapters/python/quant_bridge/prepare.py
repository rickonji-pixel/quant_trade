"""加载quant_lab冻结策略，输出一批可交给C++的交易计划；本命令不下单。"""

import argparse
import json
import os
import tempfile
from pathlib import Path
from .lab import decide_release, make_plan
from .runner import validate_config


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--lab-repo", required=True, type=Path)
    parser.add_argument("--workspace", required=True, type=Path)
    parser.add_argument("--task", required=True)
    parser.add_argument("--release", required=True)
    parser.add_argument(
        "--input",
        required=True,
        type=Path,
        help="history、quote、account、limits和数量配置",
    )
    parser.add_argument("--output", required=True, type=Path)
    args = parser.parse_args()
    request = json.loads(args.input.read_text())
    account = request["account"]
    result = decide_release(
        lab_repo=args.lab_repo,
        workspace=args.workspace,
        task=args.task,
        release_id=args.release,
        history=request["history"],
        position=account[2],
    )
    if (
        result["symbol"] != request["symbol"]
        or request["quote"]["symbol"] != request["symbol"]
    ):
        raise ValueError("strategy/quote/execution symbols differ")
    plan = make_plan(
        decision=result["decision"],
        position=account[2],
        available_position=account[3],
        buy_quantity=request["buy_quantity"],
        order_id=request["order_id"],
        quote=request["quote"],
        limits=request["limits"],
    )
    config = {
        "execution_id": request["execution_id"],
        "symbol": request["symbol"],
        "account": account,
        "plans": [] if plan is None else [plan],
        "source": result,
        "quote": request["quote"],
    }
    validate_config(config)
    # 同目录临时文件写完并fsync后，再原子发布；发送服务不会读到半份JSON。
    fd, temporary = tempfile.mkstemp(prefix=".plan-", dir=args.output.parent)
    try:
        with os.fdopen(fd, "w") as output:
            json.dump(config, output, ensure_ascii=False, indent=2)
            output.flush()
            os.fsync(output.fileno())
        os.link(temporary, args.output)  # 目标已存在则失败，不覆盖已发布计划
    finally:
        os.unlink(temporary)
    print(
        f"策略目标={result['decision']['target']}，生成{len(config['plans'])}条计划：{args.output}"
    )


if __name__ == "__main__":
    main()
