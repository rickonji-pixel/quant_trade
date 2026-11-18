"""富途A股适配器：默认CN模拟盘，显式REAL时走HKCC（香港A股通）。不自动解锁账户。"""

from decimal import Decimal
import json
import re
import time
from pathlib import Path

TERMINAL = {
    "FILLED_ALL",
    "CANCELLED_ALL",
    "CANCELLED_PART",
    "FAILED",
    "DISABLED",
    "DELETED",
}


def records(value):
    if isinstance(value, list):
        return value
    return value.to_dict("records")


def integer(value, name):
    number = Decimal(str(value))
    if not number.is_finite() or number != number.to_integral_value():
        raise ValueError(f"{name} is not an integer")
    result = int(number)
    if not 0 <= result < (1 << 63):
        raise ValueError(f"{name} is out of range")
    return result


def scaled(value):
    """外部十进制金额转1/10000元；不能精确表达就报错，不能悄悄四舍五入记账。"""
    return integer(Decimal(str(value)) * 10000, "money")


class FutuAdapter:
    def __init__(
        self,
        *,
        execution_id,
        symbol,
        account_id,
        host="127.0.0.1",
        port=11111,
        receipts=None,
        environment="SIMULATE",
        sdk=None,
        context=None,
    ):
        if not re.fullmatch(r"[0-9]{6}\.(SH|SZ)", symbol):
            raise ValueError("only CN equity symbols are supported")
        if execution_id <= 0 or account_id <= 0:
            raise ValueError("explicit execution/account ID required")
        if sdk is None:
            import futu as sdk
        if environment not in ("SIMULATE", "REAL"):
            raise ValueError("environment must be SIMULATE or REAL")
        self.environment = environment
        self.trd_env = getattr(sdk.TrdEnv, environment)
        self.market = (
            sdk.TrdMarket.CN if environment == "SIMULATE" else sdk.TrdMarket.HKCC
        )
        self.next_fee_query = 0.0
        self.sdk = sdk
        self.context = context or sdk.OpenSecTradeContext(
            filter_trdmarket=self.market, host=host, port=port
        )
        self.account_id = account_id
        self.execution_id = execution_id
        self.symbol = symbol
        code, market = symbol.split(".")
        self.code = market + "." + code
        self.receipts = Path(receipts) if receipts else None
        self.orders = {}
        rows = records(self._ok(self.context.get_acc_list()))
        matching = [
            r
            for r in rows
            if integer(r["acc_id"], "acc_id") == account_id
            and r["trd_env"] == self.trd_env
            and (
                self.market in r.get("trdmarket_auth", [])
                if "trdmarket_auth" in r
                else environment == "SIMULATE"
                and r.get("trd_market", sdk.TrdMarket.CN) == sdk.TrdMarket.CN
            )
            and r.get("acc_status", "ACTIVE") == "ACTIVE"
        ]
        if len(matching) != 1:
            self.context.close()
            raise ValueError(
                "account environment/market permission does not match explicit configuration"
            )

    def _ok(self, response):
        ret, data = response
        if ret != self.sdk.RET_OK:
            raise RuntimeError(f"Futu request failed: {data}")
        return data

    def _args(self):
        return dict(trd_env=self.trd_env, acc_id=self.account_id)

    def get_account(self):
        """读取启动时资金与可卖持仓。已有活动订单/其他证券持仓不交给当前单标的核心管理。"""
        rows = records(
            self._ok(
                self.context.accinfo_query(
                    refresh_cache=True,
                    **self._args(),
                    **(
                        {"currency": self.sdk.Currency.CNH}
                        if self.environment == "REAL"
                        else {}
                    ),
                )
            )
        )
        if len(rows) != 1:
            raise ValueError("account snapshot is not unique")
        account = rows[0]
        positions = records(
            self._ok(
                self.context.position_list_query(refresh_cache=True, **self._args())
            )
        )
        own = [r for r in positions if r["code"] == self.code]
        if len(own) > 1 or any(
            integer(r["qty"], "qty") and r["code"] != self.code for r in positions
        ):
            raise ValueError(
                "single-symbol core requires an isolated account allocation"
            )
        if any(
            str(r["order_status"]) not in TERMINAL
            for r in self.get_orders(refresh=True)
        ):
            raise ValueError("account has open orders; reconcile before starting")
        if scaled(account.get("frozen_cash", 0)) != 0:
            raise ValueError("account cash remains frozen")
        qty = integer(own[0]["qty"], "qty") if own else 0
        available = integer(own[0]["can_sell_qty"], "can_sell_qty") if own else 0
        cash = scaled(
            account["cn_cash"] if self.environment == "REAL" else account["cash"]
        )
        if self.environment == "REAL" and scaled(account["cnh_net_cash_power"]) < cash:
            raise ValueError("人民币现金购买力低于账面现金，需要先核对账户限制")
        return [cash, 0, qty, available, 0]

    def get_orders(self, *, refresh=False):
        """查询最近订单；跨日恢复还要使用history_order_list_query，不能把本次没查到当没发过。"""
        return records(
            self._ok(
                self.context.order_list_query(refresh_cache=refresh, **self._args())
            )
        )

    def submit(self, order):
        """由Python主进程串行调用。任何SDK异常均按结果未知交回上层，不按错误文案猜测重发。"""
        if order["side"] not in (0, 1) or order["quantity"] <= 0 or order["price"] <= 0:
            raise ValueError("invalid order")
        remark = f"qt:{self.execution_id}:{order['id']}"
        if len(remark.encode()) > 64:
            raise ValueError("remark too long")
        rows = records(
            self._ok(
                self.context.place_order(
                    price=float(Decimal(order["price"]) / 10000),
                    qty=order["quantity"],
                    code=self.code,
                    trd_side=(
                        self.sdk.TrdSide.BUY
                        if order["side"] == 0
                        else self.sdk.TrdSide.SELL
                    ),
                    order_type=self.sdk.OrderType.NORMAL,
                    adjust_limit=0,
                    time_in_force=self.sdk.TimeInForce.DAY,
                    remark=remark,
                    **self._args(),
                )
            )
        )
        if len(rows) != 1:
            raise ValueError("submission returned ambiguous order identity")
        broker_id = str(rows[0]["order_id"])
        self.orders[order["id"]] = {**order, "broker_id": broker_id, "remark": remark}
        return broker_id

    def get_reports(self, order_rows=None):
        """把外部订单结束事实与已确认记账凭据合并。缺少费用凭据时继续保留活动订单。

        富途模拟盘不支持deal_list_query/order_fee_query，因此不能以0费用伪造终态。
        receipts JSON按broker_id存：symbol,quantity,amount,fee,confirmed。金额单位1/10000元。
        该凭据应来自用户核对后的模拟盘记账资料；不能由本函数从不完整返回值猜出。
        无成交订单也提供明确的零成交凭据，不能仅凭状态推断所有费用为零。
        """
        rows = {
            str(r["order_id"]): r
            for r in (self.get_orders() if order_rows is None else order_rows)
        }
        receipts = (
            json.loads(self.receipts.read_text())
            if self.receipts and self.receipts.exists()
            else {}
        )
        if self.environment == "REAL":
            receipts = {**receipts, **self._get_real_receipts(rows)}
        reports = []
        for local_id, order in list(self.orders.items()):
            row = rows.get(order["broker_id"])
            if row is None:
                continue
            if (
                row["code"] != self.code
                or str(row.get("remark", "")) != order["remark"]
            ):
                raise ValueError("broker order identity does not match")
            if integer(row["qty"], "qty") != order["quantity"] or str(
                row["trd_side"]
            ) != ("BUY" if order["side"] == 0 else "SELL"):
                raise ValueError("broker order terms do not match")
            if str(row["order_status"]) not in TERMINAL:
                continue
            qty = integer(row["dealt_qty"], "dealt_qty")
            receipt = receipts.get(order["broker_id"])
            if not receipt or receipt.get("confirmed") is not True:
                continue
            if receipt.get("symbol") != self.symbol or receipt.get("quantity") != qty:
                raise ValueError("accounting receipt identity mismatch")
            amount = integer(receipt["amount"], "amount")
            fee = integer(receipt["fee"], "fee")
            report = (local_id, qty, amount, fee, 1)
            reports.append(report)
            del self.orders[local_id]
        return reports

    def _get_real_receipts(self, rows):
        """终态后查真实逐笔成交和订单费用，再形成C++需要的累计记账事实。

        不能用成交均价的显示精度倒算金额。按deal_id去重并累加price*qty；成交明细
        尚未追上订单累计量或费用尚未返回时继续等，不按0元费用释放预留。
        费用查询最多每3.1秒一次，遵守每30秒10次限制；不拖住C++线程。
        """
        terminal = {
            o["broker_id"]: o
            for o in self.orders.values()
            if o["broker_id"] in rows
            and str(rows[o["broker_id"]]["order_status"]) in TERMINAL
        }
        if not terminal or time.monotonic() < self.next_fee_query:
            return {}
        self.next_fee_query = time.monotonic() + 3.1
        fills = records(
            self._ok(
                self.context.deal_list_query(
                    code=self.code, refresh_cache=False, **self._args()
                )
            )
        )
        ret, data = self.context.order_fee_query(
            order_id_list=list(terminal), **self._args()
        )
        if ret != self.sdk.RET_OK:
            return {}  # 终态早于费用时不猜测；下一轮继续查询。
        fee_rows = records(data)
        fees = {str(r["order_id"]): r for r in fee_rows}
        if len(fees) != len(fee_rows):
            raise ValueError("duplicate fee rows")
        result = {}
        for broker_id, order in terminal.items():
            unique = {}
            for fill in fills:
                if str(fill["order_id"]) != broker_id:
                    continue
                if (
                    fill["code"] != self.code
                    or str(fill["trd_side"])
                    != ("BUY" if order["side"] == 0 else "SELL")
                    or str(fill.get("status")) != "OK"
                ):
                    raise ValueError(
                        "invalid or corrected deal requires reconciliation"
                    )
                identity = str(fill["deal_id"])
                fact = (integer(fill["qty"], "deal qty"), scaled(fill["price"]))
                if identity in unique and unique[identity] != fact:
                    raise ValueError("conflicting deal ID")
                unique[identity] = fact
            quantity = sum(q for q, p in unique.values())
            if (
                quantity != integer(rows[broker_id]["dealt_qty"], "dealt_qty")
                or broker_id not in fees
            ):
                continue
            amount = integer(sum(q * p for q, p in unique.values()), "filled amount")
            result[broker_id] = dict(
                symbol=self.symbol,
                quantity=quantity,
                amount=amount,
                fee=scaled(fees[broker_id]["fee_amount"]),
                confirmed=True,
            )
        return result

    def cancel(self, broker_id):
        """只在调用者明确要求撤单时使用；撤单返回成功仍要等订单终态和费用确认。"""
        self._ok(
            self.context.modify_order(
                modify_order_op=self.sdk.ModifyOrderOp.CANCEL,
                order_id=broker_id,
                qty=0,
                price=0,
                adjust_limit=0,
                **self._args(),
            )
        )

    def cancel_order(self, local_id):
        """按C++订单号撤单；撤销与成交竞态以查询到的终态为准，绝不直接重下。"""
        order = self.orders.get(local_id)
        if order is None:
            return
        try:
            self.cancel(order["broker_id"])
        except RuntimeError:
            rows = [
                r for r in self.get_orders() if str(r["order_id"]) == order["broker_id"]
            ]
            if len(rows) != 1 or str(rows[0]["order_status"]) not in TERMINAL:
                raise

    def close(self):
        self.context.close()
