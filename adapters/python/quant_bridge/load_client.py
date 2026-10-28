"""按预定到达率发送的非阻塞压测客户端；不等上一条回执才发下一条。"""
from collections import deque
import math
import selectors
import socket
import time

from .protocol import Kind, SIZE, encode, decode


class OpenLoopClient:
    """一条Unix连接上同时收发；保留每条请求的计划时间，暴露服务变慢后的积压。

    max_pending约束尚未收到响应的请求和本地发送队列；超过时记为客户端丢弃。
    已发送请求超时后仍保留编号等待核对，绝不自动重发。
    """
    def __init__(self, connection, *, rate, duration, warmup=0, max_pending=4096,
                 response_timeout=5, drain_timeout=30):
        values = (rate, duration, warmup, response_timeout, drain_timeout)
        if any(isinstance(v, bool) or not isinstance(v, (int, float)) or not math.isfinite(v) for v in values):
            raise ValueError('load times and rate must be finite numbers')
        if rate <= 0 or duration <= 0 or warmup < 0 or response_timeout <= 0 or drain_timeout <= 0:
            raise ValueError('invalid load duration/rate/timeout')
        if type(max_pending) is not int or max_pending <= 0:
            raise ValueError('max_pending must be positive')
        self.count = math.ceil((duration + warmup) * rate)
        if self.count > 1_000_000:
            raise ValueError('at most 1000000 offered requests per run')
        self.connection = connection
        self.rate, self.duration, self.warmup = rate, duration, warmup
        self.max_pending = max_pending
        self.response_timeout_ns = int(response_timeout * 1e9)
        self.drain_ns = int(drain_timeout * 1e9)
        self.rows = []
        self.timeline = []
        self.peak_pending = 0
        self.peak_unsent = 0
        self.error = None

    def run(self):
        self.connection.setblocking(False)
        start = time.monotonic_ns() + 20_000_000
        measured_start = start + int(self.warmup * 1e9)
        stop = measured_start + int(self.duration * 1e9)
        pending, outgoing = {}, deque()
        incoming = bytearray()
        offset = 0
        next_id = 1
        responses = 0
        next_sample = start
        with selectors.DefaultSelector() as selector:
            selector.register(self.connection, selectors.EVENT_READ)
            try:
                while True:
                    now = time.monotonic_ns()
                    # 计划时间由起点和序号计算，不随响应速度向后推迟。
                    generated = 0
                    while next_id <= self.count and generated < 256:
                        scheduled = start + int((next_id - 1) * 1e9 / self.rate)
                        if scheduled >= stop or scheduled > now:
                            break
                        row = {'order_id': next_id, 'scheduled_ns': scheduled, 'generated_ns': time.monotonic_ns(),
                               'measured': scheduled >= measured_start}
                        self.rows.append(row)
                        if len(pending) >= self.max_pending:
                            row['client_dropped'] = True
                        else:
                            pending[next_id] = row
                            outgoing.append((row, encode(Kind.PLAN, [next_id, 0, 1, 100, 1, 2_000_000, 1, 1, 0])))
                        next_id += 1
                        generated += 1
                    self.peak_pending = max(self.peak_pending, len(pending))
                    self.peak_unsent = max(self.peak_unsent, len(outgoing))
                    if now >= next_sample:
                        self.timeline.append({'time_ns': now, 'generated': len(self.rows), 'pending': len(pending),
                                              'unsent': len(outgoing), 'responses': responses})
                        next_sample = now + 1_000_000_000
                    finished_offering = next_id > self.count or start + int((next_id - 1) * 1e9 / self.rate) >= stop
                    if finished_offering and not pending:
                        break
                    if now >= stop + self.drain_ns:
                        self.error = 'drain_deadline'
                        break
                    # 有待发数据才监听可写，否则可写事件会导致空转。
                    selector.modify(self.connection, selectors.EVENT_READ | (selectors.EVENT_WRITE if outgoing else 0))
                    next_arrival = stop if finished_offering else start + int((next_id - 1) * 1e9 / self.rate)
                    wait_ns = min(50_000_000, max(0, next_arrival - now)) if not finished_offering else 50_000_000
                    for _, events in selector.select(wait_ns / 1e9):
                        if events & selectors.EVENT_READ:
                            for _ in range(64):
                                try:
                                    chunk = self.connection.recv(SIZE * 64)
                                except BlockingIOError:
                                    break
                                if not chunk:
                                    raise ConnectionError('service disconnected before drain')
                                incoming.extend(chunk)
                                observed = time.monotonic_ns()
                                while len(incoming) >= SIZE:
                                    kind, result = decode(incoming[:SIZE])
                                    del incoming[:SIZE]
                                    if kind != Kind.PLAN_RESULT:
                                        raise ValueError('unexpected load response kind')
                                    row = pending.pop(result[0], None)
                                    if row is None or 'sent_ns' not in row:
                                        raise ValueError('unknown/duplicate/unsent response ID')
                                    responses += 1
                                    if result[1] not in range(1, 9) or (result[1] in (1, 4) and result[4] <= 0):
                                        raise ValueError('invalid response status or durable sequence')
                                    row.update(response_ns=observed, status=result[1], place_error=result[2],
                                               prepare_error=result[3], save_sequence=result[4])
                        if events & selectors.EVENT_WRITE:
                            for _ in range(64):
                                if not outgoing:
                                    break
                                row, packet = outgoing[0]
                                # 起点必须在send调用前：对端可能在本线程返回前已经处理完。
                                send_attempt_ns = time.monotonic_ns()
                                try:
                                    sent = self.connection.send(memoryview(packet)[offset:])
                                except BlockingIOError:
                                    break
                                if sent <= 0:
                                    raise ConnectionError('load send returned zero')
                                now_sent = time.monotonic_ns()
                                row.setdefault('send_started_ns', send_attempt_ns)
                                offset += sent
                                if offset == SIZE:
                                    row['sent_ns'] = now_sent
                                    outgoing.popleft()
                                    offset = 0
            except (OSError, ValueError) as exc:
                self.error = f'{type(exc).__name__}: {exc}'
        ended = time.monotonic_ns()
        # 超时按计划到达时间计算；晚回来的响应也记录，不把慢请求从分母删除。
        for row in self.rows:
            if not row.get('client_dropped'):
                until = row.get('response_ns', ended)
                row['timed_out'] = until - row['scheduled_ns'] > self.response_timeout_ns
        return {'planned_offered_total': self.count, 'start_ns': start, 'measured_start_ns': measured_start, 'offering_end_ns': stop,
                'client_end_ns': ended, 'configured_rate': self.rate, 'duration_seconds': self.duration,
                'warmup_seconds': self.warmup, 'max_pending': self.max_pending,
                'peak_pending': self.peak_pending, 'peak_unsent': self.peak_unsent,
                'transport_error': self.error, 'timeline': self.timeline, 'samples': self.rows}
