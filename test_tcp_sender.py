import hashlib
import os
import queue
import socket
import threading
import time
import unittest
from unittest.mock import patch

from ost_protocol import RecordCodec, HELLO, QUANTUM, END
from sender_latency import LatencyStats
from tcp_sender import TcpRecordWriter, write_packet
from capture_credit import CaptureCredits


class TCPTests(unittest.TestCase):
    def test_slow_credit_post_does_not_block_incoming_retention(self):
        active, release = threading.Event(), threading.Event()
        counts = []

        def post(message):
            active.set()
            release.wait(2)
            counts.append(message['count'])

        credits = CaptureCredits(post, LatencyStats())
        try:
            credits.retained()
            self.assertTrue(active.wait(1))
            before = time.perf_counter()
            for _ in range(48):
                credits.retained()
            self.assertLess(time.perf_counter() - before, 0.1)
        finally:
            release.set()
            credits.close()
        self.assertEqual(sum(counts), 49)
        self.assertEqual(credits.snapshot()['capture_credits_pending'], 0)

    def test_close_drains_record_enqueued_during_idle_timeout(self):
        timed_out = threading.Event()
        resume = threading.Event()
        original_queue = queue.Queue

        class IdleTimeoutQueue(original_queue):
            first = True

            def get(self, *args, **kwargs):
                if self.first:
                    self.first = False
                    timed_out.set()
                    resume.wait(2)
                    raise queue.Empty
                return super().get(*args, **kwargs)

        left, right = socket.socketpair()
        right.settimeout(2)
        with patch('tcp_sender.queue.Queue', side_effect=[IdleTimeoutQueue(32), original_queue(32)]):
            writer = TcpRecordWriter(left, RecordCodec(), LatencyStats())
        try:
            self.assertTrue(timed_out.wait(1))
            writer.submit(END, {'clean': True})
            # Reproduce an idle get() timing out just as the final record and close arrive.
            writer.closing.set()
            resume.set()
            writer.close()
            self.assertEqual(RecordCodec().receive(right)[:3], (END, 0, {'clean': True}))
            self.assertEqual(writer.snapshot()['outbound_pending'], 0)
        finally:
            resume.set()
            left.close()
            right.close()

    def test_partial_write_resumes_after_120ms_without_repeating_prefix(self):
        now = [0]
        wire = bytearray()

        class ShortSocket:
            calls = 0

            def send(self, data):
                self.calls += 1
                if self.calls == 2:
                    raise BlockingIOError()
                count = min(3, len(data))
                wire.extend(data[:count])
                return count

        def wait(read, write, errors, timeout):
            if len(wire) == 3 and now[0] < 120_000_000:
                now[0] += 10_000_000
                return [], [], []
            now[0] += 1000
            return [], write, []

        packet = b'authenticated-record-with-no-repeated-prefix'
        self.assertEqual(write_packet(ShortSocket(), packet, 250_000_000,
                                      clock=lambda: now[0], wait=wait), len(packet))
        self.assertEqual(bytes(wire), packet)
        self.assertGreaterEqual(now[0], 120_000_000)

    def test_persistent_stall_expires_instead_of_waiting_forever(self):
        now = [0]

        def wait(read, write, errors, timeout):
            now[0] += 10_000_000
            return [], [], []

        with self.assertRaisesRegex(TimeoutError, 'deadline'):
            write_packet(object(), b'record', 250_000_000, clock=lambda: now[0], wait=wait)
        self.assertEqual(now[0], 250_000_000)

    def test_pipeline_recovers_from_600ms_pause_without_disconnect_or_data_loss(self):
        left, right = socket.socketpair()
        left.setsockopt(socket.SOL_SOCKET, socket.SO_SNDBUF, 4096)
        right.setsockopt(socket.SOL_SOCKET, socket.SO_RCVBUF, 4096)
        right.settimeout(3)
        key = os.urandom(32)
        report, errors = {}, []
        latencies = LatencyStats()
        writer = TcpRecordWriter(left, RecordCodec(), latencies)
        originals = [os.urandom(32768) for _ in range(16)]

        def receive():
            try:
                time.sleep(0.6)
                codec = RecordCodec()
                digest = hashlib.sha256()
                received = 0
                while True:
                    kind, _, metadata, pcm = codec.receive(right)
                    if kind == QUANTUM:
                        self.assertEqual(pcm, originals[received])
                        digest.update(pcm)
                        received += 1
                    elif kind == END:
                        report.update(match=digest.hexdigest() == metadata['pcm_sha256'], count=received)
                        return
            except Exception as error:
                errors.append(error)

        worker = threading.Thread(target=receive, daemon=True)
        worker.start()
        try:
            writer.submit(HELLO, {'protocol': 'OST/2'})
            before = time.perf_counter()
            for pcm in originals:
                writer.submit(QUANTUM, {'objects': [{}]}, pcm)
            # Producer is not held up by the sleeping receiver.
            self.assertLess(time.perf_counter() - before, 0.1)
            writer.flush()
            snapshot = writer.snapshot()
            writer.submit(END, {'pcm_sha256': snapshot['pcm_sha256']})
            writer.close()
            worker.join(3)
            self.assertFalse(errors)
            self.assertEqual(report, {'match': True, 'count': 16})
            self.assertEqual(snapshot['pcm_bytes'], 16 * 32768)
            self.assertLessEqual(snapshot['outbound_high_water'], 32)
            self.assertGreater(snapshot['tcp_recovery_episodes'], 0)
            self.assertGreater(snapshot['tcp_recovery_completed'], 0)
            self.assertGreater(snapshot['tcp_late_records'], 0)
            self.assertEqual(snapshot['tcp_recovery_state'], 'normal')
        finally:
            left.close()
            right.close()
            worker.join(1)

    def test_transport_failure_cannot_append_end_to_partial_record(self):
        left, right = socket.socketpair()
        left.setsockopt(socket.SOL_SOCKET, socket.SO_SNDBUF, 4096)
        right.setsockopt(socket.SOL_SOCKET, socket.SO_RCVBUF, 4096)
        writer = TcpRecordWriter(left, RecordCodec(), LatencyStats())
        try:
            writer.submit(QUANTUM, {'objects': [{}]}, os.urandom(512 * 1024))
            with self.assertRaisesRegex(OSError, 'no write progress'):
                writer.flush()
            self.assertLess(writer.snapshot()['network_bytes'], 512 * 1024)
            with self.assertRaises(OSError):
                writer.submit(END, {})
            with self.assertRaises(OSError):
                writer.close()
            self.assertFalse(writer.encoder.is_alive())
            self.assertFalse(writer.network.is_alive())
            self.assertEqual(writer.snapshot()['tcp_active_write_ms'], 0)
        finally:
            left.close()
            right.close()

    def test_no_progress_fails_before_absolute_recovery_limit(self):
        now = [0]

        def wait(read, write, errors, timeout):
            now[0] += 10_000_000
            return [], [], []

        with self.assertRaisesRegex(TimeoutError, 'no write progress for 1000 ms'):
            write_packet(object(), b'record', 1_500_000_000, clock=lambda: now[0], wait=wait)
        self.assertEqual(now[0], 1_000_000_000)

    def test_trickling_progress_cannot_extend_absolute_recovery_deadline(self):
        now = [0]
        sent = bytearray()

        class TricklingSocket:
            def send(self, data):
                sent.extend(data[:1])
                return 1

        def wait(read, write, errors, timeout):
            now[0] += 100_000_000
            return [], write, []

        with self.assertRaisesRegex(TimeoutError, 'recovery deadline'):
            write_packet(TricklingSocket(), bytes(100), 1_500_000_000,
                         clock=lambda: now[0], wait=wait)
        self.assertLess(len(sent), 100)
        self.assertEqual(now[0], 1_500_000_000)


if __name__ == '__main__':
    unittest.main()
