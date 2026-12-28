import json
import os
from pathlib import Path
import socket
import struct
import tempfile
import threading
import unittest
from unittest.mock import patch
import zlib

from ost_protocol import RecordCodec, pack_pcm, unpack_pcm, HEADER, HELLO, QUANTUM
from ost_pairing import lan_address, load_identity
from ost_discovery import transport_for_address


class OSTTests(unittest.TestCase):
    def test_float_bits_roundtrip_including_nan_infinity_and_negative_zero(self):
        special = struct.pack('<8I', 0, 0x80000000, 0x7fc00001, 0x7fa12345,
                              0x7f800000, 0xff800000, 1, 0xffffffff)
        for pcm in (b'', special * 500, os.urandom(32768), bytes(61440)):
            codec, packed = pack_pcm(pcm)
            self.assertEqual(unpack_pcm(codec, packed, len(pcm)), pcm)

    def test_decompression_limits_and_trailing_data(self):
        packed = zlib.compress(bytes(10000))
        for data, size in ((packed, 4), (packed + b'junk', 10000), (packed[:-1], 10000)):
            with self.assertRaises(ValueError):
                unpack_pcm('shuffle32-zlib1', data, size)

    def test_raw_bypasses_compression_and_preserves_wire_bytes(self):
        pcm = struct.pack('<4I', 0x7fa12345, 0x80000000, 0xffffffff, 0) * 1000
        with patch('ost_protocol.pack_pcm', side_effect=AssertionError('Compression called')):
            packet = RecordCodec(compress=False).encode(QUANTUM, 0, {'frames': 4000}, pcm)
        magic, version, kind, size, seq = HEADER.unpack_from(packet)
        self.assertEqual((magic, version, kind, seq), (b'OST2', 2, QUANTUM, 0))
        self.assertEqual(size, len(packet) - HEADER.size)
        length = struct.unpack_from('!I', packet, HEADER.size)[0]
        meta = json.loads(packet[HEADER.size + 4:HEADER.size + 4 + length])
        self.assertEqual(meta['_ost']['codec'], 'raw')
        self.assertEqual(packet[HEADER.size + 4 + length:], pcm)  # No tag or handshake.

    def test_pcm_corruption_and_duplicate_sequence_rejected(self):
        packet = RecordCodec(compress=False).encode(QUANTUM, 0, {}, bytes(1920))
        for tamper in (True, False):
            left, right = socket.socketpair()
            try:
                receiver = RecordCodec()
                damaged = bytearray(packet)
                if tamper:
                    damaged[-1] ^= 1
                left.sendall(damaged)
                if tamper:
                    with self.assertRaisesRegex(ValueError, 'checksum'):
                        receiver.receive(right)
                else:
                    self.assertEqual(receiver.receive(right)[3], bytes(1920))
                    left.sendall(packet)
                    with self.assertRaisesRegex(ValueError, 'sequence'):
                        receiver.receive(right)
            finally:
                left.close()
                right.close()

    def test_keyless_stream_over_real_tcp_in_both_modes(self):
        for compress in (False, True):
            with self.subTest(compress=compress):
                server = socket.socket()
                server.bind(('127.0.0.1', 0))
                server.listen(1)
                errors = []
                pcm = os.urandom(61440)

                def send():
                    try:
                        with server.accept()[0] as connection:
                            connection.settimeout(3)
                            codec = RecordCodec(compress=compress)
                            packet = codec.encode(HELLO, 0, {'protocol': 'OST/2'})
                            packet += codec.encode(QUANTUM, 1, {'frames': 480}, pcm)
                            for offset in range(0, len(packet), 137):
                                connection.sendall(packet[offset:offset + 137])
                    except Exception as error:
                        errors.append(error)

                worker = threading.Thread(target=send)
                worker.start()
                try:
                    with socket.create_connection(server.getsockname(), timeout=3) as client:
                        codec = RecordCodec()
                        self.assertEqual(codec.receive(client)[:3], (HELLO, 0, {'protocol': 'OST/2'}))
                        self.assertEqual(codec.receive(client)[3], pcm)
                finally:
                    worker.join(5)
                    server.close()
                self.assertFalse(errors)
                self.assertFalse(worker.is_alive())

    def test_old_framing_is_rejected(self):
        left, right = socket.socketpair()
        try:
            left.sendall(HEADER.pack(b'OST1', 1, HELLO, 36, 0))
            with self.assertRaisesRegex(ValueError, 'header'):
                RecordCodec().receive(right)
        finally:
            left.close()
            right.close()

    def test_thunderbolt_uses_actual_local_endpoint_not_ip_range(self):
        interfaces = [dict(address='169.254.49.104', thunderbolt=True),
                      dict(address='169.254.1.1', thunderbolt=False)]
        self.assertEqual(transport_for_address('169.254.49.104', interfaces), 'thunderbolt')
        self.assertEqual(transport_for_address('169.254.1.1', interfaces), 'lan')
        self.assertEqual(transport_for_address('0.0.0.0', interfaces), 'lan')

    def test_device_identity_needs_no_secret_and_preserves_old_id(self):
        with tempfile.TemporaryDirectory() as directory:
            p = Path(directory) / 'identity.json'
            identity = load_identity(p)
            self.assertEqual(set(identity), {'device_id'})
            p.write_text(json.dumps(dict(identity, secret='unused legacy secret')))
            self.assertEqual(load_identity(p), identity)

    def test_lan_policy(self):
        for address in ('127.0.0.1', '192.168.1.10', '10.1.2.3', '172.16.0.1', '169.254.1.2'):
            self.assertTrue(lan_address(address))
        for address in ('8.8.8.8', '100.64.0.1', '0.0.0.0', '224.0.0.251', '::1'):
            self.assertFalse(lan_address(address))


if __name__ == '__main__':
    unittest.main()
