"""Thunderbolt-only libpcap/BPF receive verifier; does not render spatial audio."""
import argparse
import hashlib
import json
import queue
import time

from l2_interfaces import interfaces
from l2_protocol import STOP
from l2_transport import connect
from ost_protocol import RecordCodec, HEADER, HELLO, QUANTUM, END, ERROR


class MemoryConnection:
    def __init__(self, value):
        self.value, self.offset = value, 0

    def recv(self, size):
        value = self.value[self.offset:self.offset + size]
        self.offset += len(value)
        return value


def decode_record(sequence, packet):
    if len(packet) < HEADER.size:
        raise ValueError('Truncated OST record')
    _, _, _, size, inner_sequence = HEADER.unpack_from(packet)
    if inner_sequence != sequence or size + HEADER.size != len(packet):
        raise ValueError('L2 and record boundary/sequence mismatch')
    decoder = RecordCodec()
    decoder.expected_sequence = sequence  # L2 loss is counted, not a TCP framing failure.
    return decoder.receive(MemoryConnection(packet))


def receive(session, duration=0, report_path=None):
    digest = hashlib.sha256()
    quanta = pcm_bytes = invalid = 0
    hello = None
    deadline = time.monotonic() + duration if duration else float('inf')
    result = {}
    try:
        while time.monotonic() < deadline:
            try:
                sequence, packet = session.receive_record(0.2)
            except queue.Empty:
                continue
            try:
                kind, _, metadata, pcm = decode_record(sequence, packet)
            except (ValueError, KeyError, TypeError, UnicodeError):
                invalid += 1
                continue
            if kind == HELLO:
                if metadata.get('compression') != 'raw':
                    raise ValueError('OST-L2 requires raw PCM')
                hello = metadata
                print('HELLO received: Thunderbolt Layer 2 / raw Float32 PCM', flush=True)
            elif kind == QUANTUM:
                if hello is None:
                    raise ValueError('HELLO was lost; reconnect before rendering')
                # Integrate the existing Mac spatial renderer here. A missing quantum
                # is silence at its start_frame; never replay the previous block.
                digest.update(pcm)
                quanta += 1
                pcm_bytes += len(pcm)
                if quanta % 100 == 0:
                    print(f'{quanta} quanta; {pcm_bytes/1e6:.2f} MB; {session.snapshot()}', flush=True)
            elif kind == ERROR:
                raise RuntimeError(metadata.get('error', 'Sender capture error'))
            elif kind == END:
                result.update(sender_clean=metadata['clean'],
                    hash_match=(metadata['pcm_sha256'] == digest.hexdigest() and
                                metadata['quanta'] == quanta and metadata['pcm_bytes'] == pcm_bytes))
                break
    finally:
        result.update(protocol='OST-L2/1', quanta=quanta, pcm_bytes=pcm_bytes,
                      invalid_records=invalid, pcm_sha256=digest.hexdigest(), **session.snapshot())
        if report_path:
            from pathlib import Path
            Path(report_path).write_text(json.dumps(result, indent=2), encoding='utf-8')
    return result


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument('--list', action='store_true')
    parser.add_argument('--interface')
    parser.add_argument('--peer-mac')
    parser.add_argument('--duration', type=float, default=0)
    parser.add_argument('--report', default='ost-l2-receiver.json')
    args = parser.parse_args()
    if args.list:
        print(json.dumps(interfaces(), ensure_ascii=True, indent=2))
        return
    if not args.interface:
        parser.error('--interface is required; run --list first')
    session = connect(args.interface, peer_mac=args.peer_mac)
    result = {}
    try:
        print('Connected without IP. Confirm this MAC in the Windows sender window.', flush=True)
        result = receive(session, args.duration, args.report)
        print(json.dumps(result, indent=2))
    finally:
        try:
            if 'sender_clean' not in result:
                session.send_control(STOP, {'reason': 'receiver_closed'})
        finally:
            session.close()
            session.adapter.close()


if __name__ == '__main__':
    main()
