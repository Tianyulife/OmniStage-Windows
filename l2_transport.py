"""Thunderbolt-only raw Ethernet discovery, lease, RTT and fragmented records."""
from collections import deque
import json
import queue
import threading
import time
import uuid
from sender_latency import LatencyStats

from l2_pcap import Pcap
from l2_protocol import (DISCOVER, OFFER, START, DATA, PING, PONG, STOP,
    BROADCAST, ZERO_SESSION, Reassembler, frames, parse_frame, control, mac_bytes, mac_text)


class RawSession:
    def __init__(self, adapter, peer, session, receive_data=False):
        self.adapter, self.peer, self.session = adapter, peer, session
        self.local = mac_bytes(adapter.interface['mac'])
        self.receive_data = receive_data
        self.stop = threading.Event()
        self.error = None
        self.last_peer = time.perf_counter_ns()
        self.records = deque()
        self.record_bytes = 0
        self.condition = threading.Condition()
        self.reassembler = Reassembler()
        self.highest = -1
        self.rtt = LatencyStats()
        self.values = dict(l2_received_frames=0, l2_invalid_frames=0, l2_queue_drops=0,
                           l2_sequence_gaps=0, l2_rtt_ms=None, l2_rtt_samples=0)
        self.thread = threading.Thread(target=self._receive, name='OST L2 control/receive', daemon=True)
        self.thread.start()

    def send_control(self, kind, value):
        for frame in frames(self.peer, self.local, kind, self.session, 0, control(value)):
            self.adapter.send(frame)

    def _receive(self):
        pending_ping = {}
        next_ping = 0
        try:
            while not self.stop.is_set():
                now = time.perf_counter_ns()
                self.reassembler.expire(now)
                if now >= next_ping:
                    pending_ping = {k: v for k, v in pending_ping.items() if now - v < 3_000_000_000}
                    pending_ping[str(now)] = now
                    self.send_control(PING, {'echo_ns': str(now)})
                    next_ping = now + 250_000_000
                raw = self.adapter.receive(0.01)
                if raw is None:
                    continue
                try:
                    fragment = parse_frame(raw)
                    if (fragment.source != self.peer or fragment.destination != self.local or
                            fragment.session != self.session):
                        continue
                    self.values['l2_received_frames'] += 1
                    if fragment.kind == DATA:
                        if not self.receive_data or fragment.sequence <= self.highest:
                            continue
                        record = self.reassembler.add(fragment)
                        if record is not None:
                            with self.condition:
                                self.values['l2_sequence_gaps'] += max(0, fragment.sequence - self.highest - 1)
                                self.highest = fragment.sequence
                                while self.records and (len(self.records) >= 64 or self.record_bytes + len(record) > 8 * 1024 * 1024):
                                    self.record_bytes -= len(self.records.popleft()[1])
                                    self.values['l2_queue_drops'] += 1
                                self.records.append((fragment.sequence, record))
                                self.record_bytes += len(record)
                                self.condition.notify_all()
                    elif fragment.kind in (PING, PONG, STOP):
                        message = json.loads(fragment.payload)
                        if fragment.kind == PING and isinstance(message.get('echo_ns'), str):
                            self.last_peer = time.perf_counter_ns()
                            self.send_control(PONG, {'echo_ns': message['echo_ns']})
                        elif fragment.kind == PONG and message.get('echo_ns') in pending_ping:
                            sent = pending_ping.pop(message['echo_ns'])
                            self.last_peer = time.perf_counter_ns()
                            self.values['l2_rtt_ms'] = round((self.last_peer - sent) / 1e6, 4)
                            self.rtt.add('round_trip_ms', (self.last_peer - sent) / 1e6)
                            self.values['l2_rtt_samples'] += 1
                        elif fragment.kind == STOP:
                            raise ConnectionError('L2 receiver stopped the session')
                except (ValueError, KeyError, TypeError):
                    self.values['l2_invalid_frames'] += 1
        except Exception as error:
            self.error = error
            with self.condition:
                self.condition.notify_all()

    def check(self):
        if self.error:
            raise OSError(str(self.error)) from self.error
        if time.perf_counter_ns() - self.last_peer > 3_000_000_000:
            raise ConnectionError('Thunderbolt L2 peer has not responded for 3 seconds')

    def send_record(self, packet, sequence, deadline_ns):
        count = size = 0
        for frame in frames(self.peer, self.local, DATA, self.session, sequence, packet):
            self.check()
            if time.perf_counter_ns() >= deadline_ns:
                return count, size, False
            self.adapter.send(frame)
            count += 1
            size += len(frame)
        return count, size, True

    def receive_record(self, timeout=1):
        deadline = time.monotonic() + timeout
        with self.condition:
            while not self.records:
                self.check()
                remaining = deadline - time.monotonic()
                if remaining <= 0:
                    raise queue.Empty
                self.condition.wait(min(remaining, 0.05))
            sequence, record = self.records.popleft()
            self.record_bytes -= len(record)
            return sequence, record

    def snapshot(self):
        return dict(self.values, l2_reassembly_expired=self.reassembler.expired,
                    l2_reassembly_evicted=self.reassembler.evicted,
                    l2_peer=mac_text(self.peer), l2_local=mac_text(self.local),
                    l2_backend=self.adapter.backend, l2_rtt_statistics=self.rtt.summary())

    def close(self):
        self.stop.set()
        self.thread.join(1)
        if self.thread.is_alive():
            raise TimeoutError('L2 receive thread did not stop')


class RawServer:
    def __init__(self, device):
        self.adapter = Pcap(device)
        self.local = mac_bytes(self.adapter.interface['mac'])
        self.session = None

    def accept(self, stop, stop_path):
        pending = {}
        while not stop.is_set() and not stop_path.exists():
            raw = self.adapter.receive(0.02)
            if raw is None:
                continue
            try:
                fragment = parse_frame(raw)
                if fragment.source == self.local or fragment.destination not in (self.local, BROADCAST):
                    continue
                value = json.loads(fragment.payload)
                now = time.monotonic()
                pending = {key: item for key, item in pending.items() if now - item[2] < 2}
                if fragment.kind == DISCOVER and fragment.session == ZERO_SESSION:
                    nonce = value.get('nonce')
                    if value.get('protocol') != 'OST-L2/1' or value.get('transport') != 'thunderbolt' or not isinstance(nonce, str) or len(nonce) != 32:
                        continue
                    session = uuid.uuid4().bytes
                    if len(pending) >= 8:
                        pending.pop(next(iter(pending)))
                    pending[fragment.source] = (session, nonce, now)
                    offer = control(dict(protocol='OST-L2/1', transport='thunderbolt', nonce=nonce,
                                         pcm='float32-le', compression='raw', record_protocol='OST/2'))
                    for frame in frames(fragment.source, self.local, OFFER, session, 0, offer):
                        self.adapter.send(frame)
                elif fragment.kind == START and fragment.source in pending:
                    session, nonce, _ = pending[fragment.source]
                    if fragment.session == session and value.get('nonce') == nonce:
                        self.session = RawSession(self.adapter, fragment.source, session)
                        return self.session, (mac_text(fragment.source), 0)
            except (ValueError, KeyError, TypeError):
                continue
        return None, None

    def close(self):
        if self.session:
            self.session.close()
        self.adapter.close()


def connect(device, timeout=30, peer_mac=None):
    adapter = Pcap(device)
    local = mac_bytes(adapter.interface['mac'])
    nonce = uuid.uuid4().hex
    target = mac_bytes(peer_mac) if peer_mac else None
    deadline, next_discovery = time.monotonic() + timeout, 0
    try:
        while time.monotonic() < deadline:
            now = time.monotonic()
            if now >= next_discovery:
                payload = control(dict(protocol='OST-L2/1', transport='thunderbolt', nonce=nonce))
                for frame in frames(target or BROADCAST, local, DISCOVER, ZERO_SESSION, 0, payload):
                    adapter.send(frame)
                next_discovery = now + 0.5
            raw = adapter.receive(0.01)
            if raw is None:
                continue
            try:
                fragment = parse_frame(raw)
                value = json.loads(fragment.payload)
                if (fragment.kind != OFFER or fragment.destination != local or fragment.source == local or
                    (target and fragment.source != target) or value.get('nonce') != nonce or
                    value.get('protocol') != 'OST-L2/1' or value.get('transport') != 'thunderbolt'):
                    continue
                # START is a connection-control request, not an audio ACK.
                for _ in range(3):
                    for frame in frames(fragment.source, local, START, fragment.session, 0, control({'nonce': nonce})):
                        adapter.send(frame)
                return RawSession(adapter, fragment.source, fragment.session, receive_data=True)
            except (ValueError, KeyError, TypeError):
                continue
        raise TimeoutError('No OST-L2 sender found on Thunderbolt')
    except Exception:
        adapter.close()
        raise
