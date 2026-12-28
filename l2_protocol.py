"""OST-L2/1: experimental EtherType 0x88B5, no IP/UDP/TCP headers."""
from dataclasses import dataclass
import json
import struct
import time
import zlib

ETHERTYPE = 0x88B5
MAGIC = b'OSTL'
VERSION = 1
DISCOVER, OFFER, START, DATA, PING, PONG, STOP = range(1, 8)
ETHERNET = struct.Struct('!6s6sH')
# magic, version, kind, flags, session UUID, sequence, total, offset, crc32,
# fragment index/count, sender monotonic nanoseconds (QPC-backed on Windows).
HEADER = struct.Struct('!4sBBH16sQIIIHHQ')
MTU = 1500
FRAGMENT_BYTES = MTU - HEADER.size
MAX_RECORD = 4 * 1024 * 1024 + 20
BROADCAST = b'\xff' * 6
ZERO_SESSION = bytes(16)


def mac_bytes(value):
    result = bytes.fromhex(value.replace(':', '').replace('-', '')) if isinstance(value, str) else value
    if len(result) != 6 or result == bytes(6) or result[0] & 1:
        raise ValueError('Unicast MAC address required')
    return result


def mac_text(value):
    return ':'.join(f'{b:02x}' for b in value)


@dataclass(frozen=True)
class Fragment:
    destination: bytes
    source: bytes
    kind: int
    session: bytes
    sequence: int
    total: int
    offset: int
    index: int
    count: int
    timestamp_ns: int
    payload: bytes


def frames(destination, source, kind, session, sequence, payload, timestamp_ns=None):
    if len(session) != 16 or kind not in range(1, 8) or not 1 <= len(payload) <= MAX_RECORD:
        raise ValueError('Invalid L2 message')
    if kind != DATA and len(payload) > FRAGMENT_BYTES:
        raise ValueError('Oversized L2 control message')
    count = (len(payload) + FRAGMENT_BYTES - 1) // FRAGMENT_BYTES
    stamp = time.perf_counter_ns() if timestamp_ns is None else timestamp_ns
    eth = ETHERNET.pack(destination, source, ETHERTYPE)
    for index in range(count):
        offset = index * FRAGMENT_BYTES
        part = payload[offset:offset + FRAGMENT_BYTES]
        header = HEADER.pack(MAGIC, VERSION, kind, 0, session, sequence, len(payload),
                             offset, zlib.crc32(part), index, count, stamp)
        yield (eth + header + part).ljust(60, b'\0')  # NIC supplies FCS.


def parse_frame(frame):
    if len(frame) < ETHERNET.size + HEADER.size:
        raise ValueError('Truncated L2 frame')
    destination, source, etype = ETHERNET.unpack_from(frame)
    values = HEADER.unpack_from(frame, ETHERNET.size)
    magic, version, kind, flags, session, seq, total, offset, crc, index, count, stamp = values
    expected_count = (total + FRAGMENT_BYTES - 1) // FRAGMENT_BYTES
    if (etype != ETHERTYPE or magic != MAGIC or version != VERSION or flags or
            kind not in range(1, 8) or not 1 <= total <= MAX_RECORD or count != expected_count or
            index >= count or offset != index * FRAGMENT_BYTES or
            (kind != DATA and count != 1) or source[0] & 1 or source == bytes(6)):
        raise ValueError('Invalid L2 header')
    size = min(FRAGMENT_BYTES, total - offset)
    payload = frame[ETHERNET.size + HEADER.size:ETHERNET.size + HEADER.size + size]
    if len(payload) != size or zlib.crc32(payload) != crc:
        raise ValueError('L2 fragment CRC mismatch')
    return Fragment(destination, source, kind, session, seq, total, offset, index, count, stamp, payload)


def control(value):
    return json.dumps(value, separators=(',', ':'), allow_nan=False).encode('utf-8')


class Reassembler:
    """Complete messages immediately; expire partial messages without head-of-line blocking."""
    def __init__(self, timeout_ms=50, max_bytes=8 * 1024 * 1024, max_records=16):
        self.timeout_ns = int(timeout_ms * 1e6)
        self.max_bytes, self.max_records = max_bytes, max_records
        self.pending = {}
        self.bytes = self.expired = self.duplicates = self.evicted = 0

    def expire(self, now_ns=None):
        now = time.perf_counter_ns() if now_ns is None else now_ns
        for key, entry in list(self.pending.items()):
            if now - entry['first'] >= self.timeout_ns:
                self.bytes -= entry['total']
                del self.pending[key]
                self.expired += 1

    def add(self, fragment, now_ns=None):
        now = time.perf_counter_ns() if now_ns is None else now_ns
        self.expire(now)
        key = (fragment.source, fragment.session, fragment.sequence, fragment.kind)
        entry = self.pending.get(key)
        if entry is None:
            if fragment.total > self.max_bytes:
                raise ValueError('L2 record exceeds reassembly memory limit')
            while self.pending and (len(self.pending) >= self.max_records or self.bytes + fragment.total > self.max_bytes):
                oldest = next(iter(self.pending))
                self.bytes -= self.pending.pop(oldest)['total']
                self.evicted += 1
            entry = dict(first=now, total=fragment.total, count=fragment.count,
                         timestamp=fragment.timestamp_ns, parts={})
            self.pending[key] = entry
            self.bytes += fragment.total
        if (entry['total'], entry['count'], entry['timestamp']) != (fragment.total, fragment.count, fragment.timestamp_ns):
            raise ValueError('Inconsistent L2 fragments')
        if fragment.index in entry['parts']:
            if entry['parts'][fragment.index] != fragment.payload:
                raise ValueError('Conflicting L2 duplicate')
            self.duplicates += 1
        entry['parts'][fragment.index] = fragment.payload
        if len(entry['parts']) != entry['count']:
            return None
        payload = b''.join(entry['parts'][i] for i in range(entry['count']))
        self.bytes -= entry['total']
        del self.pending[key]
        return payload
