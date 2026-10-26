"""quant_lab冻结策略到C++订单计划的边界。研究目标、执行价格、交易数量分别提供。"""

from pathlib import Path
from decimal import Decimal
import sys
import time


def make_plan(
    *,
    decision,
    position,
    available_position,
    buy_quantity,
    order_id,
    quote,
    limits,
    now_ns=None,
):
    """target=1且空仓才买；target=0且持仓才卖。部分持仓不自动补仓，不隐含调仓策略。

    quote必须为raw（未复权）且未过期；研究历史只用于decide，不能充当执行报价。
    数量以股计，price/fee_reserve等金额字段以1/10000元计。不可卖持仓保留到可卖时处理。
    """
    if type(decision.get("target")) is not int or decision["target"] not in (0, 1):
        raise ValueError("invalid strategy target")
    for name, value in [
        ("position", position),
        ("available_position", available_position),
        ("buy_quantity", buy_quantity),
        ("order_id", order_id),
    ]:
        if type(value) is not int or not 0 <= value < (1 << 63):
            raise ValueError(f"invalid {name}")
    if available_position > position or buy_quantity <= 0 or order_id <= 0:
        raise ValueError("invalid plan inputs")
    now_ns = time.time_ns() if now_ns is None else now_ns
    if (
        quote["price_type"] != "raw"
        or type(quote["observed_at_ns"]) is not int
        or type(quote["expires_at_ns"]) is not int
    ):
        raise ValueError("execution quote must be raw and timestamped")
    if not quote["observed_at_ns"] <= now_ns <= quote["expires_at_ns"]:
        raise ValueError("execution quote is stale or in the future")
    if quote["expires_at_ns"] - quote["observed_at_ns"] > 60_000_000_000:
        raise ValueError("execution quote validity exceeds 60 seconds")
    if type(quote["price"]) is not int or not 0 < quote["price"] < (1 << 63):
        raise ValueError("price must be positive fixed-point int64")
    if decision["target"] == 1:
        if position:
            return None
        side = 0
        quantity = buy_quantity
    else:
        if not available_position:
            return None
        side = 1
        quantity = available_position
    names = (
        "max_order_quantity",
        "max_position",
        "buy_quantity_step",
        "price_tick",
        "fee_reserve",
    )
    values = [limits[n] for n in names]
    if any(type(v) is not int or not 0 <= v < (1 << 63) for v in values):
        raise ValueError("invalid limits")
    return [order_id, side, quantity, quote["price"], *values]


def decide_release(*, lab_repo, workspace, task, release_id, history, position):
    """调用quant_lab公开的冻结加载和受限策略执行接口；不直接exec研究源码。

    load_release会核对冻结材料。Worker在独立进程中执行并限制时间/内存；普通process模式不隔离系统权限。
    该调用不持有富途对象；生产执行研究代码时仍需配置系统沙箱。
    本函数返回策略决策与冻结身份；是否开始交易由独立的运行命令决定。
    """
    repo = Path(lab_repo).resolve()
    sys.path.insert(0, str(repo))
    from core.research import Platform
    from core.sandbox import Worker
    from core.strategy import validate_decision

    loaded = Platform(Path(workspace)).dispatch(
        task, "load_release", release_id=release_id
    )
    if loaded.get("status") != "loaded":
        raise ValueError("release was not loaded")
    package = loaded["release"]
    params = package["candidate"]["params"]
    limits = {"seconds": 5, "memory_mb": 256, "output_bytes": 262144}
    with Worker(
        loaded["source"],
        "strategy",
        limits,
        Path(workspace),
        seed=package["candidate"]["input"]["seed"],
    ) as worker:
        decision = validate_decision(
            worker.decide(
                history, {"quantity": position, "has_position": bool(position)}, params
            )
        )
    return {
        "decision": decision,
        "release_id": release_id,
        "task": task,
        "symbol": package["candidate"]["input"]["scope"]["symbol"],
    }
