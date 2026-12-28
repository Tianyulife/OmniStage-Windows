"""Bounded real-time raw Ethernet writer. No audio ACK, retries or TCP fallback."""
from collections import deque
import hashlib
import threading
import time

from ost_protocol import QUANTUM, HELLO, END, RecordCodec


class RawRecordWriter:
    def __init__(self, connection, codec, latency, scheduling_factory=None):
        self.connection, self.latency = connection, latency
        self.codec = RecordCodec(compress=False)
        self.scheduling_factory = scheduling_factory
        self.condition = threading.Condition()
        self.items = deque()
        self.pending = self.pending_pcm = self.sequence = 0
        self.closing = threading.Event()
        self.failed = threading.Event()
        self.error = None
        self.digest = hashlib.sha256()
        self.values = dict(network_bytes=0, quanta=0, object_blocks=0, pcm_bytes=0,
            l2_sent_frames=0, l2_dropped_records=0, l2_partial_records=0,
            outbound_high_water=0, outbound_pcm_high_water=0)
        self.thread = threading.Thread(target=self._send, name='OST raw Ethernet writer', daemon=True)
        self.thread.start()

    def check(self):
        if self.failed.is_set():
            raise OSError(str(self.error)) from self.error
        self.connection.check()

    def submit(self, kind, metadata, pcm=b'', capture_ns=None, render_ns=None,
               ready_ns=None, wait_for_capacity=False):
        now = time.perf_counter_ns()
        base = ready_ns if ready_ns is not None else now
        deadline = base + (50_000_000 if kind == QUANTUM else 500_000_000)
        if capture_ns is not None:
            deadline = min(deadline, capture_ns + 250_000_000)
        with self.condition:
            self.check()
            if self.closing.is_set():
                raise OSError('Raw writer is closed')
            sequence = self.sequence
            self.sequence += 1
            if kind == QUANTUM and now >= deadline:
                self.values['l2_dropped_records'] += 1
                return
            if len(pcm) > 8 * 1024 * 1024:
                raise BufferError('Raw PCM exceeds bounded capacity')
            while self.pending >= 8 or self.pending_pcm + len(pcm) > 8 * 1024 * 1024:
                stale = next((x for x in self.items if x[0] == QUANTUM), None)
                if stale is None:
                    if kind == QUANTUM:
                        self.values['l2_dropped_records'] += 1
                        return
                    raise BufferError('Raw control queue is full')
                self.items.remove(stale)
                self.pending -= 1
                self.pending_pcm -= len(stale[3])
                self.values['l2_dropped_records'] += 1
            self.items.append((kind, sequence, dict(metadata), pcm, deadline, capture_ns, render_ns, now))
            self.pending += 1
            self.pending_pcm += len(pcm)
            self.values['outbound_high_water'] = max(self.values['outbound_high_water'], self.pending)
            self.values['outbound_pcm_high_water'] = max(self.values['outbound_pcm_high_water'], self.pending_pcm)
            self.condition.notify_all()

    def _send(self):
        scheduling = None
        try:
            scheduling = self.scheduling_factory() if self.scheduling_factory else None
            while True:
                with self.condition:
                    while not self.items:
                        if self.closing.is_set():
                            return
                        self.condition.wait(0.01)
                        self.check()
                    item = self.items.popleft()
                kind, sequence, metadata, pcm, deadline, capture, render, submitted = item
                before = time.perf_counter_ns()
                count = size = 0
                complete = False
                if before < deadline:
                    packet = self.codec.encode(kind, sequence, metadata, pcm)
                    encoded = time.perf_counter_ns()
                    self.latency.add('encode_ms', (encoded - before) / 1e6)
                    count, size, complete = self.connection.send_record(packet, sequence, deadline)
                    # Repeat only bootstrap/end metadata; audio DATA records are never retried.
                    if complete and kind in (HELLO, END):
                        for _ in range(2):
                            n, b, _ = self.connection.send_record(packet, sequence, deadline)
                            count += n; size += b
                completed = time.perf_counter_ns()
                with self.condition:
                    self.values['network_bytes'] += size
                    self.values['l2_sent_frames'] += count
                    if not complete:
                        self.values['l2_dropped_records'] += 1
                        self.values['l2_partial_records'] += count > 0
                        if kind != QUANTUM:
                            raise TimeoutError('Raw control record missed its deadline')
                    elif kind == QUANTUM:
                        self.digest.update(pcm)
                        self.values['quanta'] += 1
                        self.values['pcm_bytes'] += len(pcm)
                        self.values['object_blocks'] += len(metadata.get('objects', []))
                        self.latency.add('driver_send_ms', (completed - before) / 1e6)
                        self.latency.add('capture_to_inject_ms', (completed - (capture or submitted)) / 1e6)
                        self.latency.add('render_to_inject_ms', (completed - (render or submitted)) / 1e6)
                    self.pending -= 1
                    self.pending_pcm -= len(pcm)
                    self.condition.notify_all()
        except Exception as error:
            self.error = error
            self.failed.set()
            with self.condition:
                self.condition.notify_all()
        finally:
            if scheduling:
                scheduling.close()

    def heartbeat(self):
        with self.condition:
            return {k:self.values[k] for k in ('quanta','pcm_bytes')}

    def snapshot(self):
        with self.condition:
            snapshot = dict(self.values, outbound_pending=self.pending, outbound_pending_pcm=self.pending_pcm,
                            pcm_sha256=self.digest.hexdigest(), l2_error=str(self.error) if self.error else None)
        snapshot.update(self.connection.snapshot())
        return snapshot

    def flush(self, timeout=1):
        deadline = time.monotonic() + timeout
        with self.condition:
            while self.pending:
                self.check()
                remaining = deadline - time.monotonic()
                if remaining <= 0:
                    raise TimeoutError('Raw injection queue did not drain')
                self.condition.wait(min(remaining, 0.01))
            self.check()

    def close(self):
        self.closing.set()
        with self.condition:
            self.condition.notify_all()
        self.thread.join(1)
        if self.thread.is_alive():
            raise TimeoutError('Npcap injection did not return within shutdown limit')
        self.check()
