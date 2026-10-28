"""可控的离线券商木桩，模拟同步接口等待；只在显式stub模式启用。"""
import heapq
import json
import math
from pathlib import Path
import random
import time


def milliseconds(value, name):
    if isinstance(value, bool) or not isinstance(value, (int, float)) or not math.isfinite(value) or not 0 <= value <= 10000:
        raise ValueError(f'{name} must be finite milliseconds in 0..10000')
    return int(value * 1_000_000)


class DelayedStubBroker:
    """收到订单后等待ack_delay，再返回模拟受理编号；稍后提供一条全成终态。

    等待发生在Python辅助进程，保留当前同步券商接口的串行调用方式。
    采样存在内存中，close时统一写出，避免逐单写采样文件干扰被测路径。
    """
    def __init__(self, config, *, clock=time.monotonic_ns, sleep=time.sleep):
        if not isinstance(config, dict):
            raise ValueError('stub configuration must be an object')
        self.ack_delay_ns = milliseconds(config.get('ack_delay_ms', 1), 'ack_delay_ms')
        self.completion_delay_ns = milliseconds(config.get('completion_delay_ms', 1), 'completion_delay_ms')
        self.jitter_ns = milliseconds(config.get('jitter_ms', 0), 'jitter_ms')
        seed = config.get('seed', 42)
        if type(seed) is not int:
            raise ValueError('stub seed must be an integer')
        self.random = random.Random(seed)
        self.clock, self.sleep = clock, sleep
        self.pending = []
        self.observations = {}
        self.trace = None
        if config.get('trace_path'):
            self.trace = Path(config['trace_path']).open('x')

    def observe_received(self, order_id):
        """辅助进程解码到完整Submit帧时调用，早于辅助账本准备保存。"""
        if order_id in self.observations:
            raise ValueError('duplicate stub submission')
        if len(self.observations) >= 1_000_000:
            raise RuntimeError('stub trace limit exceeded')
        self.observations[order_id] = {'order_id': order_id, 'received_ns': self.clock()}

    def submit(self, order):
        order_id = order['id']
        if order_id not in self.observations:
            self.observe_received(order_id)
        observation = self.observations[order_id]
        if 'accepted_ns' in observation:
            raise ValueError('duplicate stub submission')
        observation['sdk_started_ns'] = self.clock()
        delay = self.ack_delay_ns + self.random.randrange(self.jitter_ns + 1)
        observation['requested_ack_delay_ns'] = delay
        if delay:
            self.sleep(delay / 1_000_000_000)
        accepted = self.clock()
        observation['accepted_ns'] = accepted
        due = accepted + self.completion_delay_ns
        observation['terminal_due_ns'] = due
        heapq.heappush(self.pending, (due, order_id, order['quantity'], order['price']))
        return f'stub-{order_id}'

    def get_next_report_wait(self):
        if not self.pending:
            return None
        return max(0, self.pending[0][0] - self.clock()) / 1_000_000_000

    def get_reports(self):
        reports = []
        now = self.clock()
        while self.pending and self.pending[0][0] <= now:
            _, order_id, quantity, price = heapq.heappop(self.pending)
            self.observations[order_id]['report_released_ns'] = now
            reports.append((order_id, quantity, quantity * price, 0, 1))
        return reports

    def close(self):
        if self.trace is not None:
            try:
                for row in self.observations.values():
                    self.trace.write(json.dumps(row) + '\n')
            finally:
                self.trace.close()
                self.trace = None
