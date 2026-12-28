from argparse import Namespace
from dataclasses import replace
import hashlib
import json
import os
from pathlib import Path
import queue
import socket
import struct
import tempfile
import threading
import time
import unittest
from unittest.mock import patch

from l2_protocol import (DATA, DISCOVER, BROADCAST, ZERO_SESSION, HEADER, ETHERNET,
                        FRAGMENT_BYTES, Reassembler, frames, parse_frame)
from l2_receiver import decode_record
from l2_sender import RawRecordWriter
from l2_transport import RawServer, connect
from l2_interfaces import select_interface
from ost_protocol import RecordCodec, HELLO, QUANTUM, END
from sender_latency import LatencyStats

A, B = bytes.fromhex('020000000001'), bytes.fromhex('020000000002')
SESSION = b'S' * 16


class L2Tests(unittest.TestCase):
    def test_fragmentation_reorder_duplicate_crc_and_exact_float_bits(self):
        pcm = struct.pack('<8I', 0x7fa12345, 0x80000000, 0x7f800000, 0xff800000, 0, 1, 0xffffffff, 42) * 10000
        packet = RecordCodec(compress=False).encode(QUANTUM, 7, {'frames': 80000}, pcm)
        wire = list(frames(B, A, DATA, SESSION, 7, packet, 123))
        self.assertTrue(all(len(x) <= 1514 for x in wire))
        self.assertTrue(all(x[12:14] == b'\x88\xb5' and x[14:18] == b'OSTL' for x in wire))
        receiver = Reassembler()
        receiver.add(parse_frame(wire[-1]), 0)
        receiver.add(parse_frame(wire[-1]), 1)
        complete = None
        for value in reversed(wire[:-1]):
            complete = receiver.add(parse_frame(value), 2)
        self.assertEqual(decode_record(7, complete)[3], pcm)
        self.assertEqual(receiver.duplicates, 1)
        self.assertEqual(receiver.bytes, 0)
        damaged = bytearray(wire[0]); damaged[-1] ^= 1
        with self.assertRaisesRegex(ValueError, 'CRC'):
            parse_frame(damaged)

    def test_missing_fragment_does_not_block_next_record_and_expires(self):
        receiver = Reassembler()
        first = list(frames(B, A, DATA, SESSION, 0, bytes(4000), 1))
        receiver.add(parse_frame(first[0]), 0)
        next_frame = next(frames(B, A, DATA, SESSION, 1, b'next', 2))
        self.assertEqual(receiver.add(parse_frame(next_frame), 1), b'next')
        receiver.expire(50_000_000)
        self.assertEqual(receiver.expired, 1)
        self.assertEqual(receiver.bytes, 0)

    def test_reassembly_memory_is_bounded_and_inconsistent_headers_rejected(self):
        receiver = Reassembler(max_bytes=10000, max_records=2)
        for seq in range(10):
            fragment = parse_frame(next(frames(B, A, DATA, SESSION, seq, bytes(4000), 1)))
            receiver.add(fragment, 0)
            self.assertLessEqual(receiver.bytes, 10000)
            self.assertLessEqual(len(receiver.pending), 2)
        self.assertEqual(receiver.evicted, 8)
        with self.assertRaisesRegex(ValueError, 'Inconsistent'):
            receiver.add(replace(fragment, timestamp_ns=2), 1)

    def test_ordinary_interface_is_rejected(self):
        with patch('l2_interfaces.interfaces', return_value=[]):
            with self.assertRaisesRegex(ValueError, 'Thunderbolt'):
                select_interface('WLAN')

    def test_raw_writer_drops_stale_audio_without_failing_connection(self):
        class Connection:
            def check(self): pass
            def snapshot(self): return {}
            def send_record(self, packet, sequence, deadline):
                return 1, len(packet), True
        writer = RawRecordWriter(Connection(), None, LatencyStats())
        try:
            old = time.perf_counter_ns() - 300_000_000
            writer.submit(QUANTUM, {}, bytes(4), capture_ns=old, ready_ns=old)
            writer.submit(QUANTUM, {'objects': [{}]}, bytes(4))
            writer.flush()
            self.assertEqual(writer.snapshot()['l2_dropped_records'], 1)
            self.assertEqual(writer.snapshot()['quanta'], 1)
            writer.check()
        finally:
            writer.close()

    def test_discovery_session_and_stream_without_any_socket(self):
        class Adapter:
            backend = 'in-memory Ethernet test'
            def __init__(self, mac):
                self.interface = dict(mac=mac.hex())
                self.incoming = queue.Queue()
                self.sent = []
                self.closed = False
            def send(self, value):
                self.sent.append(value)
                self.other.incoming.put(value)
            def receive(self, timeout=0.01):
                try: return self.incoming.get(timeout=timeout)
                except queue.Empty: return None
            def close(self): self.closed = True
        left, right = Adapter(A), Adapter(B)
        left.other, right.other = right, left
        result, errors = [], []
        with tempfile.TemporaryDirectory() as directory, \
             patch('l2_transport.Pcap', side_effect=[left, right]), \
             patch('socket.socket', side_effect=AssertionError('IP socket opened')):
            server = RawServer('test-thunderbolt-left')
            def accept():
                try: result.append(server.accept(threading.Event(), Path(directory) / 'stop'))
                except Exception as error: errors.append(error)
            worker = threading.Thread(target=accept)
            worker.start()
            client = None
            writer = None
            try:
                client = connect('test-thunderbolt-right', timeout=2)
                worker.join(2)
                self.assertFalse(errors)
                self.assertFalse(worker.is_alive())
                session = result[0][0]
                writer = RawRecordWriter(session, None, LatencyStats())
                writer.submit(HELLO, {'compression': 'raw', 'protocol': 'OST/2'})
                original = os.urandom(120000)
                writer.submit(QUANTUM, {'objects': [{}]}, original)
                writer.flush()
                first = client.receive_record(1)
                self.assertEqual(decode_record(*first)[0], HELLO)
                second = client.receive_record(1)
                self.assertEqual(decode_record(*second)[3], original)
                deadline = time.monotonic() + 1
                while session.snapshot()['l2_rtt_samples'] == 0 and time.monotonic() < deadline:
                    time.sleep(0.01)
                self.assertGreater(session.snapshot()['l2_rtt_samples'], 0)
                self.assertTrue(all(frame[12:14] == b'\x88\xb5' for frame in left.sent + right.sent))
            finally:
                if writer: writer.close()
                if client:
                    client.close(); client.adapter.close()
                server.close()

    def test_game_capture_backend_uses_l2_without_socket_calls(self):
        from spatial_sender import run
        packets = []
        class Connection:
            def check(self): pass
            def snapshot(self): return {}
            def close(self): pass
            def send_record(self, packet, sequence, deadline):
                packets.append((sequence, packet))
                return 1, len(packet), True
        connection = Connection()
        class Server:
            adapter = type('Adapter', (), {'interface': {'mac': A.hex()}, 'backend': 'mock Npcap'})()
            def __init__(self, device): pass
            def accept(self, *args): return connection, (B.hex(), 0)
            def close(self): pass
        class Script:
            def __init__(self): self.exports_sync = self
            def on(self, name, callback): self.callback = callback
            def post(self, value): pass
            def stop(self): pass
            def status(self): return {'failure': None, 'inflight': 0, 'active_passes': 0}
            def load(self):
                self.callback({'type': 'send', 'payload': {'kind': 'ready', 'qpc_frequency': '1000000000', 'hooks': 9}}, None)
                now = str(time.perf_counter_ns())
                self.callback({'type': 'send', 'payload': dict(kind='quantum', stream_id='1', quantum=0,
                    start_frame=0, frames=2, qpc=now, capture_qpc=now,
                    objects=[dict(source_host='1', source_id=1, type=1, flags=7, xyz_update=[0,0,-1],
                        gain_update=1, call_gain=1, pcm_offset=0, pcm_bytes=8, pcm_null=False)])}, struct.pack('<ff', .5, -.5))
        with tempfile.TemporaryDirectory() as directory:
            args = Namespace(transport='l2', interface='mock-thunderbolt', bind='', port=0, pid=None,
                duration=.03, sample_rate=48000, status=str(Path(directory)/'status.json'), self_test=False)
            with patch('spatial_sender.RawServer', Server), \
                 patch('spatial_sender.debug_privilege', return_value={'enabled': True}), \
                 patch('spatial_sender.targets', return_value=('test', [])), \
                 patch('spatial_sender.audio_pid', return_value=123), \
                 patch('spatial_sender.qpc_clock', return_value=lambda ticks: int(ticks)), \
                 patch('spatial_sender.AudioScheduling') as scheduling, \
                 patch('spatial_sender.frida.attach') as attach, \
                 patch('socket.socket', side_effect=AssertionError('IP socket opened')), \
                 patch('ost_protocol.pack_pcm', side_effect=AssertionError('Compression called')), \
                 patch('builtins.print'):
                scheduling.return_value.info = {}
                attach.return_value.create_script.return_value = Script()
                self.assertTrue(run(args))
            result = json.loads(Path(args.status).read_text())
        self.assertEqual(result['protocol'], 'OST-L2/1')
        self.assertEqual(result['quanta'], 1)
        self.assertEqual(result['pcm_bytes'], 8)
        decoded = [decode_record(seq, packet) for seq, packet in packets]
        self.assertEqual(next(x[3] for x in decoded if x[0] == QUANTUM), struct.pack('<ff', .5, -.5))


if __name__ == '__main__':
    unittest.main()
