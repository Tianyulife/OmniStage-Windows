import json
import socket
import struct
import threading
import unittest
from unittest.mock import patch
from argparse import Namespace
from pathlib import Path
import tempfile
import time

from ost_protocol import HELLO, QUANTUM, RecordCodec
from spatial_sender import ObjectState, run
from sender_latency import LatencyStats, StatusWriter


def block(flags, position=None, gain=None, source=1, stream='1'):
    return {'stream_id': stream, 'frames': 2, 'objects': [{
        'source_host': '100', 'source_id': source, 'type': 1, 'flags': flags,
        'xyz_update': position, 'gain_update': gain, 'call_gain': 0.5,
        'pcm_offset': 0, 'pcm_bytes': 8, 'pcm_null': False}]}


class SenderTests(unittest.TestCase):
    def test_backend_drains_pipeline_before_end_and_verifies_actual_sent_pcm(self):
        acknowledgements = []

        class FakeScript:
            def __init__(self):
                self.exports_sync = self

            def on(self, name, callback):
                self.callback = callback

            def load(self):
                self.callback({'type': 'send', 'payload': {
                    'kind': 'ready', 'qpc_frequency': '1000000000', 'hooks': 9}}, None)
                # Simulate delivery of a 48-period burst after a 420ms IPC pause,
                # before the main consumer can run. The old 16-record inbox failed here.
                first_qpc = time.perf_counter_ns() - 420_000_000
                for index in range(48):
                    item = block(7 if index == 0 else 0, [1, 2, 3], 0)
                    item.update(kind='quantum', quantum=index, start_frame=index * 2,
                                qpc=str(first_qpc + index * 8_000_000),
                                capture_qpc=str(first_qpc + index * 8_000_000 + 100_000))
                    self.callback({'type': 'send', 'payload': item}, struct.pack('<ff', 0.25, -0.5))

            def post(self, value):
                acknowledgements.append(value['count'])

            def stop(self):
                pass

            def status(self):
                if not getattr(self, 'tail_sent', False):
                    self.tail_sent = True
                    item = block(0)
                    item.update(kind='quantum', quantum=48, start_frame=96,
                                qpc=str(time.perf_counter_ns()), capture_qpc=str(time.perf_counter_ns()))
                    self.callback({'type': 'send', 'payload': item}, struct.pack('<ff', 0.25, -0.5))
                return {'failure': None, 'inflight': 0, 'active_passes': 0, 'quanta': 49}

        script = FakeScript()
        with tempfile.TemporaryDirectory() as directory:
            args = Namespace(transport='tcp', bind='127.0.0.1', port=0, pid=None, duration=0.03,
                sample_rate=48000, status=str(Path(directory) / 'status.json'), self_test=True)
            with patch('spatial_sender.debug_privilege', return_value={'enabled': True}), \
                 patch('spatial_sender.network_interfaces', return_value=[dict(address='127.0.0.1', thunderbolt=True)]), \
                 patch('ost_protocol.pack_pcm', side_effect=AssertionError('Thunderbolt compressed PCM')), \
                 patch('spatial_sender.targets', return_value=('test', [])), \
                 patch('spatial_sender.audio_pid', return_value=123), \
                 patch('spatial_sender.qpc_clock', return_value=lambda ticks: int(ticks)), \
                 patch('spatial_sender.AudioScheduling') as scheduling, \
                 patch('spatial_sender.frida.attach') as attach, patch('builtins.print'):
                scheduling.return_value.info = {'mmcss_audio': True}
                attach.return_value.create_script.return_value = script
                self.assertTrue(run(args))
            result = json.loads(Path(args.status).read_text())
        self.assertEqual(sum(acknowledgements), 49)
        self.assertEqual(result['quanta'], 49)
        self.assertEqual(result['pcm_bytes'], 392)
        self.assertEqual(result['outbound_pending'], 0)
        self.assertTrue(result['self_test']['match'])
        self.assertTrue(result['self_test']['clean_end'])
        self.assertEqual(result['transport'], 'thunderbolt')
        self.assertEqual(result['compression'], 'raw')
        self.assertEqual(result['pairing'], 'none')

    def test_status_writer_keeps_the_final_snapshot(self):
        with tempfile.TemporaryDirectory() as directory:
            path = Path(directory) / 'status.json'
            writer = StatusWriter()
            for value in range(100):
                writer.submit(path, {'value': value})
            writer.close()
            self.assertEqual(json.loads(path.read_text())['value'], 99)

    def test_zero_gain_pcm_and_lifecycle_are_preserved(self):
        state = ObjectState()
        pcm = struct.pack('<ff', 0.5, -0.25)
        encoder, decoder = RecordCodec(), RecordCodec()
        writer, reader = socket.socketpair()
        try:
            for sequence, flags in enumerate((7, 0, 8)):
                metadata = state.quantum(block(flags, [1, 2, 3], 0), pcm)
                writer.sendall(encoder.encode(QUANTUM, sequence, metadata, pcm))
                _, _, decoded, decoded_pcm = decoder.receive(reader)
                self.assertEqual(decoded_pcm, pcm)
                self.assertEqual(len(decoded['objects']), 1)
                self.assertEqual(decoded['objects'][0]['effective_gain'], 0)
                self.assertEqual(decoded['objects'][0]['position'], [1, 2, 3])
        finally:
            writer.close()
            reader.close()

    def test_latency_statistics_are_bounded(self):
        stats = LatencyStats()
        for value in range(5000):
            stats.add('test', value)
        summary = stats.summary()['test']
        self.assertEqual(summary['samples'], 4096)
        self.assertEqual(summary['max'], 4999)
        self.assertGreater(summary['p95'], 4500)

    def test_connection_sends_nothing_until_approval_and_decline_never_attaches(self):
        updates = __import__('queue').Queue()
        decision = threading.Event()
        waiting = threading.Event()
        result = []

        def decline(peer):
            waiting.set()
            decision.wait(5)
            return False

        with tempfile.TemporaryDirectory() as directory:
            args = Namespace(transport='tcp', bind='127.0.0.1', port=0, pid=None, duration=0,
                sample_rate=48000, status=str(Path(directory) / 'status.json'), self_test=False,
                discovery=False, status_callback=updates.put, confirm_connection=decline)
            with patch('spatial_sender.network_interfaces', return_value=[]), \
                 patch('spatial_sender.debug_privilege', return_value={'enabled': True}), \
                 patch('spatial_sender.targets', return_value=('test', [])), \
                 patch('spatial_sender.audio_pid', return_value=123), \
                 patch('spatial_sender.frida.attach') as attach, \
                 patch('builtins.print'):
                worker = threading.Thread(target=lambda: result.append(run(args)))
                worker.start()
                client = None
                try:
                    status = updates.get(timeout=5)
                    client = socket.create_connection(('127.0.0.1', status['port']), timeout=2)
                    self.assertTrue(waiting.wait(5))
                    client.settimeout(0.1)
                    with self.assertRaises(socket.timeout):
                        client.recv(1)
                    attach.assert_not_called()
                    decision.set()
                    client.settimeout(3)
                    self.assertEqual(client.recv(1), b'')
                finally:
                    decision.set()
                    if client is not None:
                        client.close()
                    worker.join(5)
                self.assertFalse(worker.is_alive())
                self.assertEqual(result, [True])
                attach.assert_not_called()

    def test_unknown_updates_cache_and_zero_gain(self):
        state = ObjectState()
        first = state.quantum(block(0), b'\0' * 8)['objects'][0]
        self.assertIsNone(first['position'])
        self.assertIsNone(first['effective_gain'])
        second = state.quantum(block(6, [1, 2, 3], 0), b'\0' * 8)['objects'][0]
        third = state.quantum(block(0), b'\0' * 8)['objects'][0]
        self.assertEqual(second['object_id'], third['object_id'])
        self.assertEqual(third['position'], [1, 2, 3])
        self.assertEqual(third['effective_gain'], 0)

    def test_recreation_end_and_stream_reset(self):
        state = ObjectState()
        first = state.quantum(block(1), b'\0' * 8)['objects'][0]
        self.assertEqual(first['position'], [0, 0, 0])
        self.assertEqual(first['effective_gain'], 0.5)
        recreated = state.quantum(block(1), b'\0' * 8)
        self.assertNotEqual(first['object_id'], recreated['objects'][0]['object_id'])
        self.assertEqual(recreated['events'][0]['reason'], 'recreated')
        last = state.quantum(block(8), b'\0' * 8)['objects'][0]
        self.assertTrue(last['end_after_block'])
        new = state.quantum(block(0), b'\0' * 8)['objects'][0]
        self.assertNotEqual(last['object_id'], new['object_id'])
        state.retire('1')
        after = state.quantum(block(0), b'\0' * 8)['objects'][0]
        self.assertNotEqual(new['object_id'], after['object_id'])

    def test_streams_do_not_share_metadata(self):
        state = ObjectState()
        state.quantum(block(6, [1, 2, 3], 0.25), b'\0' * 8)
        other = state.quantum(block(0, stream='2'), b'\0' * 8)['objects'][0]
        self.assertFalse(other['position_known'])
        self.assertFalse(other['gain_known'])

    def test_truncated_object_is_rejected(self):
        with self.assertRaises(ValueError):
            ObjectState().quantum(block(0), b'\0' * 4)

    def test_tcp_fragmentation_and_coalescing(self):
        writer, reader = socket.socketpair()
        metadata = {'text': '坐标', 'qpc': '18446744073709551615'}
        pcm = struct.pack('<ff', 0.25, -0.5)
        encoder, decoder = RecordCodec(), RecordCodec()
        wire = encoder.encode(HELLO, 0, metadata) + encoder.encode(QUANTUM, 1, metadata, pcm)

        def transmit():
            with writer:
                for index in range(0, len(wire), 3):
                    writer.sendall(wire[index:index + 3])

        thread = threading.Thread(target=transmit)
        thread.start()
        with reader:
            self.assertEqual(decoder.receive(reader), (HELLO, 0, metadata, b''))
            self.assertEqual(decoder.receive(reader), (QUANTUM, 1, metadata, pcm))
            with self.assertRaises(EOFError):
                decoder.receive(reader)
        thread.join()


if __name__ == '__main__':
    unittest.main()
