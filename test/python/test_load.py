"""木桩延迟、开环发送、超时和客户端背压的合同测试；不连接券商。"""
import json
from pathlib import Path
import socket
import sys
import tempfile
import threading
import time
import unittest

from quant_bridge.load_client import OpenLoopClient
from quant_bridge.protocol import Kind, SIZE, encode, decode
from quant_bridge.stub_broker import DelayedStubBroker

sys.path.insert(0, str(Path(__file__).resolve().parents[2] / 'tools'))
from service_load import histogram


class FakeClock:
    def __init__(self):
        self.now = 1_000_000_000
    def __call__(self):
        return self.now
    def sleep(self, seconds):
        self.now += round(seconds * 1_000_000_000)


class StubBrokerTests(unittest.TestCase):
    def test_acceptance_delay_and_later_terminal_are_separate(self):
        clock = FakeClock()
        with tempfile.TemporaryDirectory() as temporary:
            path = Path(temporary) / 'stub.jsonl'
            stub = DelayedStubBroker({'ack_delay_ms': 1, 'completion_delay_ms': 2, 'trace_path': str(path)}, clock=clock, sleep=clock.sleep)
            stub.observe_received(1)
            self.assertEqual(stub.submit({'id': 1, 'quantity': 3, 'price': 100}), 'stub-1')
            self.assertEqual(stub.observations[1]['accepted_ns'] - stub.observations[1]['received_ns'], 1_000_000)
            self.assertEqual(stub.get_reports(), [])
            self.assertAlmostEqual(stub.get_next_report_wait(), .002)
            clock.sleep(.002)
            self.assertEqual(stub.get_reports(), [(1, 3, 300, 0, 1)])
            self.assertIsNone(stub.get_next_report_wait())
            stub.close()
            self.assertEqual(json.loads(path.read_text())['report_released_ns'], clock())

    def test_duplicate_order_does_not_create_second_submission(self):
        clock = FakeClock()
        stub = DelayedStubBroker({'ack_delay_ms': 0}, clock=clock, sleep=clock.sleep)
        order = {'id': 1, 'quantity': 1, 'price': 100}
        stub.submit(order)
        with self.assertRaises(ValueError):
            stub.submit(order)
        self.assertEqual(len(stub.pending), 1)

    def test_invalid_delay_and_trace_overwrite_rejected(self):
        for value in [-1, float('nan'), float('inf'), True]:
            with self.assertRaises(ValueError):
                DelayedStubBroker({'ack_delay_ms': value})
        with tempfile.TemporaryDirectory() as temporary:
            path = Path(temporary) / 'trace'
            path.write_text('preserve')
            with self.assertRaises(FileExistsError):
                DelayedStubBroker({'trace_path': str(path)})
            self.assertEqual(path.read_text(), 'preserve')


class LoadClientTests(unittest.TestCase):
    def test_offers_continue_before_first_response_and_late_responses_remain(self):
        client, server = socket.socketpair()
        peer = {'received_before_first_reply': 0, 'error': None}
        def serve():
            buffered = bytearray()
            pending = []
            first_reply = True
            server.settimeout(.002)
            try:
                while True:
                    try:
                        chunk = server.recv(SIZE * 64)
                        if not chunk:
                            break
                        buffered.extend(chunk)
                    except socket.timeout:
                        pass
                    while len(buffered) >= SIZE:
                        kind, plan = decode(buffered[:SIZE])
                        del buffered[:SIZE]
                        if kind != Kind.PLAN:
                            raise ValueError('wrong kind')
                        pending.append(plan[0])
                        if first_reply:
                            peer['received_before_first_reply'] += 1
                    if not first_reply or len(pending) >= 5:
                        for order_id in pending:
                            server.sendall(encode(Kind.PLAN_RESULT, [order_id, 1, 0, 0, order_id]))
                        if pending:
                            first_reply = False
                        pending.clear()
            except OSError:
                pass
            except BaseException as exc:
                peer['error'] = exc
            finally:
                server.close()
        worker = threading.Thread(target=serve)
        worker.start()
        try:
            result = OpenLoopClient(client, rate=500, duration=.08, max_pending=128,
                                    response_timeout=.001, drain_timeout=.3).run()
        finally:
            client.close()
            worker.join(1)
        self.assertFalse(worker.is_alive())
        self.assertIsNone(peer['error'])
        self.assertGreaterEqual(peer['received_before_first_reply'], 5)
        self.assertIsNone(result['transport_error'])
        self.assertEqual(len(result['samples']), 40)
        self.assertEqual(sum('response_ns' in r for r in result['samples']), 40)
        self.assertGreater(sum(r['timed_out'] for r in result['samples']), 0)
        self.assertEqual(len({r['order_id'] for r in result['samples']}), 40)

    def test_no_response_bounds_pending_and_counts_drops_and_missing_samples(self):
        client, server = socket.socketpair()
        try:
            result = OpenLoopClient(client, rate=1000, duration=.03, max_pending=4,
                                    response_timeout=.01, drain_timeout=.02).run()
            self.assertEqual(len(result['samples']), 30)
            self.assertEqual(result['peak_pending'], 4)
            self.assertEqual(sum(r.get('client_dropped', False) for r in result['samples']), 26)
            self.assertEqual(sum('response_ns' in r for r in result['samples']), 0)
            self.assertEqual(sum(r.get('timed_out', False) for r in result['samples']), 4)
            self.assertEqual(result['transport_error'], 'drain_deadline')
            self.assertIsNone(histogram([])['p99_ms'])
        finally:
            client.close()
            server.close()

    def test_peer_can_finish_before_send_returns_but_start_timestamp_is_earlier(self):
        client, server = socket.socketpair()
        accepted = {}
        accepted_event = threading.Event()
        class SlowReturn:
            def fileno(self): return client.fileno()
            def setblocking(self, flag): client.setblocking(flag)
            def recv(self, size): return client.recv(size)
            def send(self, packet):
                sent = client.send(packet)
                if not accepted_event.wait(.3):
                    raise TimeoutError('peer did not process the sent frame')
                time.sleep(.001)  # 确保模拟返回发生在对端处理之后。
                return sent
        def peer():
            try:
                data = bytearray()
                while len(data) < SIZE:
                    part = server.recv(SIZE - len(data))
                    if not part: return
                    data.extend(part)
                _, plan = decode(data)
                accepted[plan[0]] = time.monotonic_ns()
                accepted_event.set()
                server.sendall(encode(Kind.PLAN_RESULT, [plan[0], 1, 0, 0, 1]))
                # 保持连接到客户端正常排空，避免把EOF混入本测试。
                while server.recv(1): pass
            finally:
                server.close()
        worker = threading.Thread(target=peer)
        worker.start()
        try:
            result = OpenLoopClient(SlowReturn(), rate=1, duration=.01, response_timeout=1, drain_timeout=.3).run()
            row = result['samples'][0]
            self.assertIsNone(result['transport_error'])
            self.assertLessEqual(row['send_started_ns'], accepted[1])
            self.assertLess(accepted[1], row['sent_ns'])
        finally:
            client.close()
            worker.join(1)
        self.assertFalse(worker.is_alive())

    def test_nearest_rank_tail_and_argument_validation(self):
        self.assertEqual(histogram(range(1, 1001))['p999_ms'], 999 / 1e6)
        self.assertEqual(histogram([1_000_000, 3_000_000, 11_000_000])['mean_ms'], 5)
        self.assertIsNone(histogram([])['mean_ms'])
        self.assertEqual(histogram([7_000_000])['mean_ms'], 7)
        client, server = socket.socketpair()
        try:
            for kwargs in [{'rate': 0, 'duration': 1}, {'rate': float('nan'), 'duration': 1},
                           {'rate': 1e6, 'duration': 2}, {'rate': 1, 'duration': 1, 'max_pending': 0}]:
                with self.assertRaises(ValueError):
                    OpenLoopClient(client, **kwargs)
        finally:
            client.close()
            server.close()
