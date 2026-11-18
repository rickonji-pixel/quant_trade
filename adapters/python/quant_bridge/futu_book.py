"""富途盘口读入。只订阅/读取行情，不持有交易账户，也不下单。"""

from datetime import datetime
from .opening_execution import SHANGHAI
from .futu_adapter import scaled, integer


class FutuBook:
    def __init__(self, symbol, *, host="127.0.0.1", port=11111, sdk=None, context=None, with_open=False):
        if sdk is None:
            import futu as sdk
        self.sdk = sdk
        self.symbol = symbol
        code, market = symbol.split(".")
        self.code = market + "." + code
        self.context = context or sdk.OpenQuoteContext(host=host, port=port)
        self.with_open = with_open
        subscriptions = [sdk.SubType.ORDER_BOOK]
        if with_open:
            subscriptions.append(sdk.SubType.QUOTE)
        ret, data = self.context.subscribe(
            [self.code], subscriptions, subscribe_push=False
        )
        if ret != sdk.RET_OK:
            self.context.close()
            raise RuntimeError(f"盘口订阅失败: {data}")

    def get_book(self, side):
        ret, data = self.context.get_order_book(self.code, num=1)
        if ret != self.sdk.RET_OK:
            raise RuntimeError(f"盘口读取失败: {data}")
        if data.get("code") != self.code:
            raise ValueError("盘口证券不符")
        key = "ask" if side == 0 else "bid"
        stamp = data.get("svr_recv_time_" + key)
        # 没有服务端盘口时间就不能证明是9:30后的新盘口。宁可等下一笔，不用本地now顶替。
        if not stamp:
            return None
        try:
            dt = datetime.fromisoformat(stamp)
            if dt.tzinfo is None:
                dt = dt.replace(tzinfo=SHANGHAI)
        except (TypeError, ValueError):
            return None
        result = dict(
            symbol=self.symbol,
            price_type="raw",
            observed_at_ns=int(dt.timestamp() * 1_000_000_000),
        )
        for field in ("Ask", "Bid"):
            rows = data.get(field, [])
            name = field.lower()
            result[name] = scaled(rows[0][0]) if rows else 0
            result[name + "_size"] = integer(rows[0][1], "盘口数量") if rows else 0
        if self.with_open:
            # 实时报价中的open_price才是正式开盘价。盘口Ask[0]只用于确认当前可交易行情，
            # 不再承担开盘参考价的职责。报价日期和时间一并传递，禁止沿用昨天的数据。
            ret, quotes = self.context.get_stock_quote([self.code])
            if ret != self.sdk.RET_OK:
                raise RuntimeError(f"正式开盘价读取失败: {quotes}")
            rows = quotes.to_dict("records")
            if len(rows) != 1 or rows[0].get("code") != self.code:
                raise ValueError("开盘报价证券不符")
            row = rows[0]
            try:
                stamp = row["data_time"]
                if len(stamp) < 11 or stamp[4] != "-":
                    stamp = row["data_date"] + " " + stamp
                observed = datetime.fromisoformat(stamp)
                if observed.tzinfo is None:
                    observed = observed.replace(tzinfo=SHANGHAI)
                opening = scaled(row["open_price"])
            except (KeyError, ValueError, TypeError):
                return None
            if row.get("suspension") or opening <= 0 or integer(row["volume"], "成交量") <= 0:
                return None
            result.update(official_open=opening, open_date=row["data_date"],
                          open_observed_at_ns=int(observed.timestamp() * 1_000_000_000))
        return result

    def close(self):
        self.context.close()
