"""quant_lab 的交易客户端：连接已经运行的 C++，从不启动或关闭交易服务。"""

import socket
from enum import IntEnum
from .protocol import Kind, SIZE, encode, decode


class PlanStatus(IntEnum):
    ACCEPTED = 1
    REJECTED = 2
    RETRY_LATER = 3
    DUPLICATE = 4
    STALE_ID = 5
    CONFLICT = 6
    STOPPING = 7
    NOT_FOUND = 8


def broker_binding(config):
    env, account = config.get("environment"), config.get("broker_account_id")
    if env not in ("REAL", "SIMULATE") or type(account) is not int or not 0 < account < 1 << 63:
        raise ValueError("须显式指定 environment 和正整数 broker_account_id")
    return {"environment": env, "broker_account_id": account}


def binding_fields(binding, symbol):
    import re
    if not re.fullmatch(r"[0-9]{6}\.(SH|SZ)", symbol):
        raise ValueError("券商账户绑定的证券代码无效")
    ticker, market = symbol.split(".")
    return [1 if binding["environment"] == "SIMULATE" else 2, binding["broker_account_id"],
            int(ticker) + (1_000_000 if market == "SH" else 2_000_000)]


class DecisionClient:
    """同步接口供决策线程调用；C++ 一侧仍是非阻塞收发。

    submit 返回的是持久化接单回执，不是成交。网络超时不等于下单失败：
    调用者保存原编号，重连后先 lookup，不能自行换个新编号再次发送。
    """

    def __init__(self, path, execution_id, timeout=1.0, *, binding=None, symbol=None):
        self.path = str(path)
        self.execution_id = execution_id
        self.binding_fields = binding_fields(broker_binding(binding), symbol) if binding is not None else []
        self.timeout = timeout
        self.connection = None

    def close(self):
        if self.connection is not None:
            self.connection.close()
            self.connection = None

    def connect(self):
        self.close()
        self.connection = socket.socket(socket.AF_UNIX, socket.SOCK_STREAM)
        self.connection.settimeout(self.timeout)
        try:
            self.connection.connect(self.path)
            state = self._exchange(
                Kind.DECISION_HELLO, [self.execution_id, *self.binding_fields], Kind.ACCOUNT_STATE
            )
            if state[0] != self.execution_id:
                raise ValueError("execution identity differs")
            return state
        except BaseException:
            self.close()
            raise

    def _exchange(self, kind, values, expected):
        if self.connection is None:
            raise ConnectionError("not connected")
        try:
            self.connection.sendall(encode(kind, values))
            data = bytearray()
            while len(data) < SIZE:
                part = self.connection.recv(SIZE - len(data))
                if not part:
                    raise ConnectionError("trading service disconnected")
                data.extend(part)
            actual, result = decode(data)
            if actual != expected:
                raise ValueError("unexpected trading response")
            return result
        except BaseException:
            self.close()
            raise

    def get_account(self):
        return self._exchange(Kind.GET_ACCOUNT, [], Kind.ACCOUNT_STATE)

    def _plan(self, kind, plan):
        result = self._exchange(kind, plan, Kind.PLAN_RESULT)
        if result[0] != plan[0]:
            raise ValueError("reply order ID differs")
        PlanStatus(result[1])
        if result[1] in (PlanStatus.ACCEPTED, PlanStatus.DUPLICATE) and result[4] <= 0:
            raise ValueError("acceptance without durable sequence")
        return result

    def submit(self, plan):
        return self._plan(Kind.PLAN, plan)

    def lookup(self, plan):
        return self._plan(Kind.LOOKUP_PLAN, plan)

    def cancel(self, order_id):
        """只取得撤单排队回执。须继续等原订单终态落库，不能凭这个返回值重报。"""
        result = self._exchange(Kind.CANCEL_PLAN, [order_id], Kind.CANCEL_RESULT)
        if result[0] != order_id or result[1] not in range(5):
            raise ValueError("invalid cancellation response")
        return result[1]
