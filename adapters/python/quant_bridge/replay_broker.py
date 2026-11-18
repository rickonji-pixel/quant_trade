"""离线回放券商。向本地回放器报告真实下撤单动作，接收指定的累计成交回报。"""

import select
import socket

from .protocol import Decoder, Kind, SIZE, encode


class ReplayBroker:
    def __init__(self, path):
        self.connection = socket.socket(socket.AF_UNIX, socket.SOCK_STREAM)
        self.connection.settimeout(3)
        try:
            self.connection.connect(path)
        except BaseException:
            self.connection.close()
            raise
        self.decoder = Decoder()

    def submit(self, order):
        self.connection.sendall(encode(Kind.SUBMIT, [
            order["id"], order["side"], order["quantity"], order["price"],
        ]))
        return f"replay-{order['id']}"

    def cancel_order(self, order_id):
        # 回放器收到撤单请求后仍可注入成交，只有终态回报才能结束这笔单。
        self.connection.sendall(encode(Kind.CANCEL_SUBMIT, [order_id]))

    def get_reports(self):
        if not select.select([self.connection], [], [], 0)[0]:
            return []
        chunk = self.connection.recv(SIZE * 64)
        if not chunk:
            raise ConnectionError("replay controller disconnected")
        reports = []
        for kind, values in self.decoder.feed(chunk):
            if kind != Kind.REPORT or values[4] not in (0, 1) or any(values[5:]):
                raise ValueError("invalid replay broker report")
            reports.append(values[:5])
        return reports

    def close(self):
        self.connection.close()
