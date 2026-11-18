"""9:25开盘限价：定一次价格，9:30不改用卖一价，也不生成第二笔订单。

金额沿用C++协议的1/10000元整数单位。这里只生成和检查报价，不调用券商。
行情提供方必须明确给出当天集合竞价已结束的原始开盘价，不能拿昨收或复权价顶替。
"""
from datetime import datetime, time as wall_time
from zoneinfo import ZoneInfo
import time

MODEL = "opening_limit_v2"
DEFAULT_OFFSET_TICKS = 3
SHANGHAI = ZoneInfo("Asia/Shanghai")


def _integer(value, name, *, positive=False):
    if type(value) is not int or not (1 if positive else 0) <= value < (1 << 63):
        raise ValueError(f"{name} must be a fixed-point non-negative int64")
    return value


def make_opening_quote(quote, side, price_tick, offset_ticks=DEFAULT_OFFSET_TICKS, *, now_ns=None):
    """在上海时间[9:25,9:30)将已确认开盘行情变成限价报价，保留定价依据供外发复核。

    买入加x档、卖出减x档，并收紧到当天已提供的涨跌停边界。有效期绝不越过9:30；
    已交给券商的DAY订单仍按券商规则有效，报价过期只禁止再提交新订单。
    """
    now = time.time_ns() if now_ns is None else _integer(now_ns, "now_ns")
    if type(side) is not int or side not in (0, 1):
        raise ValueError("side must be 0 or 1")
    tick = _integer(price_tick, "price_tick", positive=True)
    offset = _integer(offset_ticks, "offset_ticks")
    opening = _integer(quote.get("open_price"), "open_price", positive=True)
    observed = _integer(quote.get("observed_at_ns"), "observed_at_ns")
    expiry = _integer(quote.get("expires_at_ns"), "expires_at_ns")
    today = datetime.fromtimestamp(now // 1_000_000_000, SHANGHAI).date()
    begin = int(datetime.combine(today, wall_time(9, 25), SHANGHAI).timestamp()) * 1_000_000_000
    end = int(datetime.combine(today, wall_time(9, 30), SHANGHAI).timestamp()) * 1_000_000_000
    if quote.get("price_type") != "raw" or quote.get("auction_complete") is not True:
        raise ValueError("需要已确认集合竞价结束的未复权开盘行情")
    if quote.get("trading_day") != today.isoformat() or not begin <= observed <= now < min(expiry, end):
        raise ValueError("开盘限价只在当天9:25至9:30前生成和提交；行情不得过期")
    if opening % tick:
        raise ValueError("开盘价不是有效价格档位")
    upper = _integer(quote.get("upper_limit", 0), "upper_limit")
    lower = _integer(quote.get("lower_limit", 0), "lower_limit")
    if upper % tick or lower % tick or (upper and opening > upper) or (lower and opening < lower):
        raise ValueError("开盘价与涨跌停边界不一致")
    price = opening + (1 if side == 0 else -1) * offset * tick
    price = min(price, upper) if side == 0 and upper else price
    if side == 1:
        price = max(price, lower, tick)
    _integer(price, "limit_price", positive=True)
    return {**quote, "price": price, "expires_at_ns": min(expiry, end),
            "execution_model": MODEL, "side": side, "price_tick": tick, "opening_offset_ticks": offset}


def validate_opening_quote(quote, side, price_tick, *, now_ns=None):
    """外发前重算同一限价并核对方向/档位/时间；不拉新卖一、不追价、不重发。"""
    if quote.get("execution_model") != MODEL or quote.get("side") != side or quote.get("price_tick") != price_tick:
        raise ValueError("开盘报价的模型、方向或价格单位不符")
    expected = make_opening_quote(quote, side, price_tick, quote.get("opening_offset_ticks"), now_ns=now_ns)
    if quote.get("price") != expected["price"] or quote.get("expires_at_ns") != expected["expires_at_ns"]:
        raise ValueError("开盘委托限价或提交截止时间被修改")
