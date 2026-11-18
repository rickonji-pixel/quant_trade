"""09:30盘口执行状态机。只安排普通子订单，资金和订单状态仍由C++统一管理。

一次买入意图可以对应多笔子订单：首单 -> 撤单 -> 等终态落库 -> 剩余量重报。
首次参考价和目标股数只定一次，重报不得抬高追价边界，也不得重新买满目标股数。
本模块不调用券商下单接口；DecisionClient通过Unix域套接字把请求交给C++。
"""

from datetime import datetime, time as wall_time
import json
from pathlib import Path
import sqlite3
from zoneinfo import ZoneInfo
from .client import PlanStatus

MODEL = "opening_book_v3"
WINDOW_MODEL = "opening_window_v4"
SHANGHAI = ZoneInfo("Asia/Shanghai")
SECOND = 1_000_000_000
RATE_SCALE = 100_000_000
DEFAULTS = dict(
    retry_seconds=5, execution_seconds=60, max_chase_rate=500_000, quote_max_age_ms=2000
)
LIMIT_KEYS = (
    "max_order_quantity",
    "max_position",
    "buy_quantity_step",
    "price_tick",
    "fee_reserve",
)


def integer(value, name, minimum=0):
    if type(value) is not int or not minimum <= value < (1 << 63):
        raise ValueError(f"{name}必须为大于等于{minimum}的int64整数")
    return value


def window(day, model=MODEL):
    date = datetime.strptime(day, "%Y-%m-%d").date()
    if date.isoformat() != day:
        raise ValueError("交易日期格式错误")
    begin = int(datetime.combine(date, wall_time(9, 30), SHANGHAI).timestamp()) * SECOND
    return begin, begin + (1800 if model == WINDOW_MODEL else 60) * SECOND


def validate_intent(intent):
    if intent.get("execution_model") not in (MODEL, WINDOW_MODEL) or intent.get("kind") != "opening_intent":
        raise ValueError("不是支持的开盘交易意图，旧限价计划不能混入")
    integer(intent.get("execution_id"), "execution_id", 1)
    integer(intent.get("intent_id"), "intent_id", 1)
    if not isinstance(intent.get("symbol"), str) or not intent["symbol"]:
        raise ValueError("缺少标的")
    integer(intent.get("side"), "side")
    if intent["side"] not in (0, 1):
        raise ValueError("买卖方向错误")
    allow_existing = intent.get("allow_existing_position", False)
    if type(allow_existing) is not bool or (allow_existing and intent["side"] != 0):
        raise ValueError("允许已有持仓的标记只用于显式买入")
    integer(intent.get("quantity"), "quantity")  # 0表示执行时按可用资金/可卖数量计算。
    window(intent["trading_day"])
    limits = intent["limits"]
    for key in LIMIT_KEYS:
        integer(limits.get(key), key, 0 if key == "fee_reserve" else 1)
    if intent["execution_model"] == WINDOW_MODEL:
        bounds = intent.get("daily_limits", {})
        if bounds.get("trading_day") != intent["trading_day"]:
            raise ValueError("半小时委托须提供执行日的正式涨跌停边界")
        for key in ("upper", "lower"):
            integer(bounds.get(key), key, 1)
            if bounds[key] % limits["price_tick"]:
                raise ValueError("涨跌停边界不在价格档位")
        if bounds["lower"] > bounds["upper"]:
            raise ValueError("涨跌停边界倒置")
    duration = 1800 if intent["execution_model"] == WINDOW_MODEL else 60
    policy = {**DEFAULTS, "execution_seconds": duration, **intent.get("policy", {})}
    if set(policy) != set(DEFAULTS):
        raise ValueError("不支持的执行参数")
    for key, value in policy.items():
        integer(value, key)
    if not (
        0 < policy["retry_seconds"] <= 60
        and policy["execution_seconds"] == duration
        and 0 <= policy["max_chase_rate"] < RATE_SCALE
        and 0 < policy["quote_max_age_ms"] <= 5000
    ):
        raise ValueError("追价参数错误")
    return policy


def get_limit(reference, side, tick, rate):
    """买入上限向下、卖出下限向上取到价格档位，绝不超过固定0.5%边界。"""
    numerator = reference * (RATE_SCALE + (rate if side == 0 else -rate))
    denominator = RATE_SCALE * tick
    return (
        numerator // denominator
        if side == 0
        else (numerator + denominator - 1) // denominator
    ) * tick


def get_book_price(book, intent, policy, now):
    """坏行情返回None。校验盘口原始时间，不用本机读取时间冒充一笔新行情。"""
    begin, end = window(intent["trading_day"], intent["execution_model"])
    if (
        not book
        or book.get("symbol") != intent["symbol"]
        or book.get("price_type") != "raw"
    ):
        return None
    stamp = book.get("observed_at_ns")
    if (
        type(stamp) is not int
        or not begin <= stamp <= now < end
        or now - stamp > policy["quote_max_age_ms"] * 1_000_000
    ):
        return None
    price = book.get("ask" if intent["side"] == 0 else "bid")
    size = book.get("ask_size" if intent["side"] == 0 else "bid_size")
    if (
        type(price) is not int
        or not 0 < price < (1 << 63)
        or price % intent["limits"]["price_tick"]
        or type(size) is not int
        or size <= 0
    ):
        return None
    bid, ask = book.get("bid", 0), book.get("ask", 0)
    if (
        type(bid) is not int
        or type(ask) is not int
        or bid < 0
        or ask < 0
        or (bid and ask and bid > ask)
    ):
        return None
    return price


def validate_quote(quote, order, *, now_ns):
    """券商辅助进程外发前独立复核。报价绑定具体子订单，不能拿上单缓存复用。"""
    for name in (
        "price",
        "reference_price",
        "price_tick",
        "order_id",
        "observed_at_ns",
        "expires_at_ns",
        "max_chase_rate",
        "quote_max_age_ms",
    ):
        integer(quote.get(name), name, 0 if name == "max_chase_rate" else 1)
    begin, end = window(quote["trading_day"], quote.get("execution_model"))
    if (
        quote.get("execution_model") not in (MODEL, WINDOW_MODEL)
        or quote.get("price_type") != "raw"
        or quote.get("side") != order["side"]
        or quote["order_id"] != order["id"]
        or quote["price"] != order["price"]
        or not begin
        <= quote["observed_at_ns"]
        <= now_ns
        < quote["expires_at_ns"]
        <= end
        or quote["expires_at_ns"] - quote["observed_at_ns"]
        > quote["quote_max_age_ms"] * 1_000_000
        or not 0 < quote["quote_max_age_ms"] <= 5000
        or quote["max_chase_rate"] >= RATE_SCALE
    ):
        raise ValueError("盘口报价身份、时间或有效期不符")
    tick = quote["price_tick"]
    if quote["price"] % tick or quote["reference_price"] % tick:
        raise ValueError("报价档位错误")
    cap = get_limit(
        quote["reference_price"], order["side"], tick, quote["max_chase_rate"]
    )
    if (order["side"] == 0 and order["price"] > cap) or (
        order["side"] == 1 and order["price"] < cap
    ):
        raise ValueError("委托价超出首次参考价追价边界")
    if quote["execution_model"] == WINDOW_MODEL:
        # 开盘参考值来自今日正式成交报价，不能把首个卖一冒充开盘价。
        if quote.get("reference_kind") != "official_open" or quote.get("open_date") != quote["trading_day"]:
            raise ValueError("半小时限价单缺少当日正式开盘价依据")
        for key in ("upper_limit", "lower_limit", "open_observed_at_ns"):
            integer(quote.get(key), key, 1)
        if (not quote["lower_limit"] <= quote["reference_price"] <= quote["upper_limit"]
                or not quote["lower_limit"] <= order["price"] <= quote["upper_limit"]
                or quote["upper_limit"] % tick or quote["lower_limit"] % tick
                or not begin - 300 * SECOND <= quote["open_observed_at_ns"] <= now_ns):
            raise ValueError("正式开盘价时间或涨跌停边界错误")


class ExecutionStore:
    """保存的是执行进度，不复制C++账户。每次外部动作前先提交SQLite事务。

    每执行单元每天只允许一个意图；同一意图文件重复导入幂等，改内容则报错。
    """

    def __init__(self, path):
        self.db = sqlite3.connect(path)
        self.db.execute("PRAGMA synchronous=FULL")
        self.db.execute(
            "CREATE TABLE IF NOT EXISTS jobs (day TEXT PRIMARY KEY, intent TEXT NOT NULL, state TEXT NOT NULL)"
        )
        self.db.commit()

    def add(self, intent):
        validate_intent(intent)
        body = json.dumps(intent, sort_keys=True, separators=(",", ":"))
        row = self.db.execute(
            "SELECT intent FROM jobs WHERE day=?", (intent["trading_day"],)
        ).fetchone()
        if row:
            if row[0] != body:
                raise ValueError("当天已有另一个交易意图，禁止重复加仓")
            return
        state = dict(
            status="waiting",
            reference=0,
            target=0,
            filled=0,
            children=[],
            active=None,
            next_check_ns=0,
            stop_reason="",
        )
        with self.db:
            self.db.execute(
                "INSERT INTO jobs VALUES (?,?,?)",
                (intent["trading_day"], body, json.dumps(state)),
            )

    def get_jobs(self):
        return [
            (json.loads(i), json.loads(s))
            for i, s in self.db.execute("SELECT intent,state FROM jobs ORDER BY day")
        ]

    def save(self, intent, state):
        with self.db:
            self.db.execute(
                "UPDATE jobs SET state=? WHERE day=?",
                (json.dumps(state), intent["trading_day"]),
            )

    def close(self):
        self.db.close()


class OrderReader:
    """只读C++已提交订单。先核对执行单元，再读取金额，避免连错库。

    SQLite提交和交易线程收到存储确认之间有短暂间隙；step还会检查账户的确认序号，
    两边都确认后才允许重报，不能只看到数据库done=1就立刻释放预算。
    """

    def __init__(self, path, execution_id):
        self.db = sqlite3.connect(Path(path).resolve().as_uri() + "?mode=ro", uri=True)
        identity = self.db.execute(
            "SELECT execution_id FROM execution_context WHERE singleton=1"
        ).fetchone()
        if identity != (execution_id,):
            self.db.close()
            raise ValueError("C++数据库执行单元不匹配")
        self.db.row_factory = sqlite3.Row

    def get_order(self, order_id):
        row = self.db.execute(
            "SELECT * FROM orders WHERE order_id=?", (order_id,)
        ).fetchone()
        return dict(row) if row else None

    def close(self):
        self.db.close()


class OpeningExecutor:
    def __init__(self, store, client, reader, publish_quote, engine_directory=None):
        self.engine_directory = engine_directory
        self.store, self.client, self.reader, self.publish_quote = (
            store,
            client,
            reader,
            publish_quote,
        )

    def step(self, intent, state, book, now):
        """推进一步，不sleep。外层每100ms调用；SDK等待不会堵住C++交易线程。"""
        if state["status"] == "done":
            return
        policy = validate_intent(intent)
        fixed_window = intent["execution_model"] == WINDOW_MODEL
        begin, end = window(intent["trading_day"], intent["execution_model"])
        if now < begin:
            return
        account = self.client.get_account()
        if account[0] != intent["execution_id"]:
            raise ValueError("C++执行单元不符")
        if account[8] < 0:
            raise ConnectionError("交易服务正在排空，重连后读取已同步账户")
        active = state["active"]
        price = get_book_price(book, intent, policy, now)
        if now >= end:
            state["stop_reason"] = "execution_window_ended"
        if not fixed_window and state["reference"] and price:
            cap = get_limit(
                state["reference"],
                intent["side"],
                intent["limits"]["price_tick"],
                policy["max_chase_rate"],
            )
            if (intent["side"] == 0 and price > cap) or (
                intent["side"] == 1 and price < cap
            ):
                state["stop_reason"] = "chase_limit_exceeded"
        self.store.save(intent, state)
        if active is not None:
            child = state["children"][active]
            plan = child["plan"]
            row = self.reader.get_order(plan[0])
            if row:
                if (row["quantity"], row["limit_price"], row["side"]) != (
                    plan[2],
                    plan[3],
                    plan[1],
                ):
                    raise ValueError("订单库与执行日志内容不同")
                child["phase"] = (
                    "accepted" if child["phase"] == "submitting" else child["phase"]
                )
                if row["done"]:
                    if not 0 <= row["filled_quantity"] <= plan[2]:
                        raise ValueError("券商累计成交量异常")
                    if account[6] < row["last_sequence"] or account[8] != 0:
                        return
                    child.update(phase="settled", filled=row["filled_quantity"])
                    state["filled"] += row["filled_quantity"]
                    state["active"] = None
                    self.store.save(intent, state)
                    return  # 下一轮才取新盘口、重算现金；本轮不沿用撤单前那份账户。
            if child["phase"] == "submitting":
                reply = self.client.lookup(plan)
                status = PlanStatus(reply[1])
                if status == PlanStatus.NOT_FOUND:
                    if state["stop_reason"] or now >= child["quote"]["expires_at_ns"]:
                        child["phase"] = "not_submitted"
                        state["active"] = None
                        self.store.save(intent, state)
                        return
                    self.publish_quote(child["quote"])
                    status = PlanStatus(self.client.submit(plan)[1])
                if status in (PlanStatus.ACCEPTED, PlanStatus.DUPLICATE):
                    child["phase"] = "accepted"
                elif status == PlanStatus.RETRY_LATER:
                    return
                elif status == PlanStatus.REJECTED:
                    child["phase"] = "rejected"
                    state["active"] = None
                    state["stop_reason"] = "core_rejected"
                else:
                    raise ValueError(f"下单结果不明确，保留原编号核对: {status.name}")
                self.store.save(intent, state)
                return
            due = now >= state["next_check_ns"]
            worse = price and (
                price > plan[3] if intent["side"] == 0 else price < plan[3]
            )
            if (
                state["stop_reason"]
                or child["phase"] == "cancelling"
                or (not fixed_window and due and worse)
            ):
                child["phase"] = "cancelling"
                self.store.save(intent, state)
                if child.get("cancel_sent"):
                    return
                result = self.client.cancel(plan[0])
                if result in (3, 4):
                    raise ValueError("C++无法确认原订单可撤，保留订单等待核对")
                if result in (0, 1):
                    child["cancel_sent"] = True
                    self.store.save(intent, state)
                # 0=排队、1=已结束、2=稍后再试：全都不是允许重报的依据。
            elif due:
                state["next_check_ns"] = now + policy["retry_seconds"] * SECOND
                self.store.save(intent, state)
            return
        if account[8] != 0:
            raise ValueError("账户存在本执行器以外的活动订单，不能重复分配资金")
        if state["stop_reason"] or (
            state["reference"] and state["filled"] >= state["target"]
        ):
            state["status"] = "done"
            self.store.save(intent, state)
            return
        if not price or now < state["next_check_ns"]:
            return
        if fixed_window:
            # V4将一笔固定限价单留在市场，不按盘口跳动撤改。正式开盘价只锁定一次；
            # 盘口超出限价也可以保持挂单，回落后由交易所撮合，直到10:00撤余单。
            opening = book.get("official_open")
            if (book.get("open_date") != intent["trading_day"] or type(opening) is not int
                    or opening <= 0 or opening % intent["limits"]["price_tick"]
                    or type(book.get("open_observed_at_ns")) is not int
                    or not begin - 300 * SECOND <= book["open_observed_at_ns"] <= now):
                return
            if state["reference"] and opening != state["reference"]:
                raise ValueError("同一交易日正式开盘价发生变化，保留已锁定的限价并停止新增委托")
            reference = state["reference"] or opening
            bounds = intent["daily_limits"]
            if not bounds["lower"] <= reference <= bounds["upper"]:
                raise ValueError("正式开盘价与执行日涨跌停价格不一致")
            price = get_limit(reference, intent["side"], intent["limits"]["price_tick"], policy["max_chase_rate"])
            price = min(price, bounds["upper"]) if intent["side"] == 0 else max(price, bounds["lower"])
        if (
            not state["reference"] and intent["side"] == 0 and account[3] > 0
            and not intent.get("allow_existing_position", False)
        ):
            state.update(status="done", stop_reason="target_already_held")
            self.store.save(intent, state)
            return
        limits = intent["limits"]
        lot = limits["buy_quantity_step"]
        if intent["side"] == 0:
            quantity = max(
                0, (account[1] - account[2] - limits["fee_reserve"]) // price
            )
            quantity = min(
                quantity,
                max(0, limits["max_position"] - account[3]),
            )
            quantity = quantity // lot * lot
        else:
            quantity = account[4]  # C++ 已在 available_position 中扣掉卖单预留。
        if fixed_window and intent.get("source", {}).get("backtest_engine"):
            from .native_plan import window_plan
            maximum = limits["max_order_quantity"]
            maximum = min(maximum, max(0, limits["max_position"]-account[3]) if intent["side"] == 0 else account[4])
            if intent["quantity"]:
                maximum = min(maximum, intent["quantity"])
            if state["reference"]:
                maximum = min(maximum, state["target"]-state["filled"])
            if intent["side"] == 0:
                maximum = maximum // lot * lot
            price, quantity, estimated_fee = window_plan(intent, reference, account[1]-account[2], maximum, self.engine_directory)
            limits = {**limits, "fee_reserve": max(limits["fee_reserve"], estimated_fee)}
            if intent["side"] == 0:
                quantity = min(quantity, max(0, account[1]-account[2]-limits["fee_reserve"]) // price // lot * lot)
        if not state["reference"]:
            state["reference"] = reference if fixed_window else price
            state["target"] = (
                min(quantity, intent["quantity"]) if intent["quantity"] else quantity
            )
            if intent["side"] == 0:
                state["target"] = state["target"] // lot * lot
        quantity = min(
            quantity, state["target"] - state["filled"], limits["max_order_quantity"]
        )
        if intent["side"] == 0:
            quantity = quantity // lot * lot
        if quantity <= 0:
            state.update(status="done", stop_reason="insufficient_cash_or_quantity")
            self.store.save(intent, state)
            return
        order_id = (
            max(
                account[7],
                intent["intent_id"] - 1,
                max((c["plan"][0] for c in state["children"]), default=0),
            )
            + 1
        )
        integer(order_id, "order_id", 1)
        quote = dict(
            execution_model=intent["execution_model"],
            symbol=intent["symbol"],
            price_type="raw",
            trading_day=intent["trading_day"],
            price=price,
            reference_price=state["reference"],
            side=intent["side"],
            order_id=order_id,
            observed_at_ns=book["observed_at_ns"],
            expires_at_ns=min(
                end, book["observed_at_ns"] + policy["quote_max_age_ms"] * 1_000_000
            ),
            price_tick=limits["price_tick"],
            max_chase_rate=policy["max_chase_rate"],
            quote_max_age_ms=policy["quote_max_age_ms"],
        )
        if "broker" in intent:
            quote["broker"] = intent["broker"]
        if fixed_window:
            quote.update(reference_kind="official_open", open_date=book["open_date"],
                         open_observed_at_ns=book["open_observed_at_ns"],
                         upper_limit=bounds["upper"], lower_limit=bounds["lower"])
        plan = [
            order_id,
            intent["side"],
            quantity,
            price,
            *[limits[k] for k in LIMIT_KEYS],
        ]
        state["active"] = len(state["children"])
        state["children"].append(
            dict(plan=plan, quote=quote, phase="submitting", filled=0)
        )
        state["status"] = "executing"
        state["next_check_ns"] = now + policy["retry_seconds"] * SECOND
        self.store.save(
            intent, state
        )  # 在发布报价/发请求之前持久化编号，崩溃后lookup同一单。
        self.publish_quote(quote)
        status = PlanStatus(self.client.submit(plan)[1])
        if status in (PlanStatus.ACCEPTED, PlanStatus.DUPLICATE):
            state["children"][-1]["phase"] = "accepted"
        elif status == PlanStatus.REJECTED:
            state.update(active=None, stop_reason="core_rejected")
        elif status != PlanStatus.RETRY_LATER:
            raise ValueError(f"新订单未被受理: {status.name}")
        self.store.save(intent, state)
