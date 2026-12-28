"""Bounded OST encoder/network pipeline, with resumable nonblocking TCP writes."""
from collections import deque
from dataclasses import dataclass
import hashlib
import queue
import select
import threading
import time

from ost_protocol import QUANTUM

AGE_LIMIT_MS = 250
CAPTURE_TARGET_MS = 750
RECOVERY_LIMIT_MS = 1500
CAPTURE_AGE_LIMIT_MS = 2000
NO_PROGRESS_LIMIT_MS = 1000
MAX_PENDING_RECORDS = 32
MAX_PENDING_PCM = 8 * 1024 * 1024


def write_packet(connection, packet, deadline_ns, progress=None,
                 clock=time.perf_counter_ns, wait=select.select, observe=None,
                 no_progress_ms=NO_PROGRESS_LIMIT_MS):
    """Keep the exact byte cursor across short writes / would-block conditions."""
    view = memoryview(packet)
    offset = 0
    last_progress = clock()
    while offset < len(view):
        now = clock()
        if observe:
            observe(now)
        remaining = (deadline_ns - now) / 1e9
        if remaining <= 0:
            raise TimeoutError('TCP bounded recovery deadline exceeded; '
                               f'partial record {offset}/{len(view)} bytes; reconnect required')
        if now - last_progress >= no_progress_ms * 1e6:
            raise TimeoutError(f'TCP made no write progress for {no_progress_ms} ms; '
                               f'partial record {offset}/{len(view)} bytes; reconnect required')
        try:
            _, writable, exceptional = wait([], [connection], [connection], min(remaining, 0.01))
        except InterruptedError:
            continue
        if exceptional:
            raise ConnectionError('TCP socket failed')
        if not writable:
            continue
        if clock() >= deadline_ns:
            continue
        try:
            count = connection.send(view[offset:offset + 65536])
        except (BlockingIOError, InterruptedError):
            continue
        if count == 0:
            raise ConnectionError('TCP receiver disconnected')
        offset += count
        last_progress = clock()
        if progress:
            progress(count, offset < len(view))
    return offset


@dataclass
class Record:
    kind: int
    sequence: int
    metadata: dict
    pcm: bytes
    submitted_ns: int
    deadline_ns: int
    target_ns: int
    capture_ns: int | None
    render_ns: int | None
    packet: bytes = b''
    encoded_ns: int = 0


class TcpRecordWriter:
    def __init__(self, connection, codec, latency, scheduling_factory=None):
        self.connection, self.codec, self.latency = connection, codec, latency
        self.scheduling_factory = scheduling_factory
        self.condition = threading.Condition()
        self.raw = queue.Queue(maxsize=MAX_PENDING_RECORDS)
        self.encoded = queue.Queue(maxsize=MAX_PENDING_RECORDS)
        self.closing = threading.Event()
        self.failed = threading.Event()
        self.encoder_done = threading.Event()
        self.error = None
        self.sequence = 0
        self.pending = self.pending_pcm = 0
        self.oldest = deque()
        self.digest = hashlib.sha256()
        self.values = {'network_bytes': 0, 'quanta': 0, 'object_blocks': 0, 'pcm_bytes': 0,
                       'outbound_high_water': 0, 'outbound_pcm_high_water': 0,
                       'tcp_slow_records': 0, 'tcp_partial_writes': 0,
                       'tcp_recovery_episodes': 0, 'tcp_recovery_completed': 0,
                       'tcp_late_records': 0, 'tcp_recovery_max_ms': 0,
                       'tcp_failed_write_ms': 0}
        self.recovery_since_ns = None
        self.active_write_ns = None
        connection.setblocking(False)
        self.encoder = threading.Thread(target=self._encode, name='OST encoder', daemon=True)
        self.network = threading.Thread(target=self._network, name='OST TCP writer', daemon=True)
        self.encoder.start()
        self.network.start()

    def check(self):
        if self.failed.is_set():
            raise OSError(str(self.error)) from self.error

    def submit(self, kind, metadata, pcm=b'', capture_ns=None, render_ns=None, ready_ns=None,
               wait_for_capacity=False):
        now = time.perf_counter_ns()
        if kind == QUANTUM:
            capture_ns = now if capture_ns is None else capture_ns
            render_ns = capture_ns if render_ns is None else render_ns
        base = ready_ns if ready_ns is not None else capture_ns if capture_ns is not None else now
        target = int(base + AGE_LIMIT_MS * 1e6)
        deadline = int(base + RECOVERY_LIMIT_MS * 1e6)
        if capture_ns is not None:
            deadline = min(deadline, int(capture_ns + CAPTURE_AGE_LIMIT_MS * 1e6))
            target = min(target, int(capture_ns + CAPTURE_TARGET_MS * 1e6))
        if now >= deadline:
            raise TimeoutError('Audio deadline exceeded before enqueue')
        with self.condition:
            self.check()
            if self.closing.is_set():
                raise OSError('TCP writer is closed')
            while self.pending >= MAX_PENDING_RECORDS or self.pending_pcm + len(pcm) > MAX_PENDING_PCM:
                self.check()
                self._observe_locked(time.perf_counter_ns())
                if self.closing.is_set():
                    raise OSError('TCP writer is closed')
                if not wait_for_capacity:
                    raise BufferError('Bounded TCP outbound queue full; receiver/network cannot keep up')
                remaining = (deadline - time.perf_counter_ns()) / 1e9
                if remaining <= 0:
                    raise TimeoutError('TCP outbound capacity did not recover within audio deadline')
                self.condition.wait(min(remaining, 0.01))
            item = Record(kind, self.sequence, dict(metadata), pcm, now, deadline, target, capture_ns, render_ns)
            self.raw.put_nowait(item)
            self.sequence += 1
            self.pending += 1
            self.pending_pcm += len(pcm)
            self.oldest.append((capture_ns if capture_ns is not None else now,
                                ready_ns if ready_ns is not None else now))
            self.values['outbound_high_water'] = max(self.values['outbound_high_water'], self.pending)
            self.values['outbound_pcm_high_water'] = max(self.values['outbound_pcm_high_water'], self.pending_pcm)

    def _observe_locked(self, now):
        if self.failed.is_set():
            return
        capture_age = (now - self.oldest[0][0]) / 1e6 if self.oldest else 0
        host_age = (now - self.oldest[0][1]) / 1e6 if self.oldest else 0
        late = host_age >= AGE_LIMIT_MS or capture_age >= CAPTURE_TARGET_MS
        if late and self.recovery_since_ns is None:
            self.recovery_since_ns = now
            self.values['tcp_recovery_episodes'] += 1
        if self.recovery_since_ns is not None:
            elapsed = (now - self.recovery_since_ns) / 1e6
            self.values['tcp_recovery_max_ms'] = round(max(self.values['tcp_recovery_max_ms'], elapsed), 3)
            if self.pending <= 2 and host_age <= 50 and capture_age <= 200:
                self.values['tcp_recovery_completed'] += 1
                self.recovery_since_ns = None

    def _observe(self, now):
        with self.condition:
            self._observe_locked(now)

    def _fail(self, error):
        with self.condition:
            if not self.failed.is_set():
                self.error = error
                self.failed.set()
            self.condition.notify_all()
        # A partial frame cannot be followed by ERROR/END. Close the stream.
        try:
            self.connection.shutdown(2)
        except OSError:
            pass

    def _schedule(self):
        return self.scheduling_factory() if self.scheduling_factory else None

    def _encode(self):
        scheduling = None
        try:
            scheduling = self._schedule()
            while not self.failed.is_set():
                try:
                    item = self.raw.get(timeout=0.01)
                except queue.Empty:
                    if self.closing.is_set() and self.raw.empty():
                        break
                    continue
                before = time.perf_counter_ns()
                if before >= item.deadline_ns:
                    raise TimeoutError('Audio encode queue exceeded bounded recovery deadline')
                self._observe(before)
                if item.capture_ns is not None:
                    item.metadata['sender_queue_age_ms'] = round((before - item.capture_ns) / 1e6, 3)
                item.packet = self.codec.encode(item.kind, item.sequence, item.metadata, item.pcm)
                item.encoded_ns = time.perf_counter_ns()
                if item.kind == QUANTUM:
                    self.latency.add('encode_ms', (item.encoded_ns - before) / 1e6)
                    self.latency.add('encoder_queue_ms', (before - item.submitted_ns) / 1e6)
                self.encoded.put_nowait(item)
        except Exception as error:
            self._fail(error)
        finally:
            self.encoder_done.set()
            if scheduling:
                scheduling.close()

    def _progress(self, count, partial):
        with self.condition:
            self.values['network_bytes'] += count
            self.values['tcp_partial_writes'] += partial

    def _network(self):
        scheduling = None
        try:
            scheduling = self._schedule()
            while not self.failed.is_set():
                try:
                    item = self.encoded.get(timeout=0.01)
                except queue.Empty:
                    if self.encoder_done.is_set() and self.encoded.empty():
                        break
                    continue
                started = time.perf_counter_ns()
                with self.condition:
                    self.active_write_ns = started
                write_packet(self.connection, item.packet, item.deadline_ns, self._progress,
                             observe=self._observe)
                completed = time.perf_counter_ns()
                if item.kind == QUANTUM:
                    self.latency.add('network_queue_ms', (started - item.encoded_ns) / 1e6)
                    self.latency.add('socket_send_ms', (completed - started) / 1e6)
                    self.latency.add('capture_to_socket_ms', (completed - item.capture_ns) / 1e6)
                    self.latency.add('render_to_socket_ms', (completed - item.render_ns) / 1e6)
                with self.condition:
                    self.values['tcp_slow_records'] += completed - started >= 50_000_000
                    if item.kind == QUANTUM:
                        self.values['tcp_late_records'] += completed >= item.target_ns
                        self.digest.update(item.pcm)
                        self.values['quanta'] += 1
                        self.values['object_blocks'] += len(item.metadata['objects'])
                        self.values['pcm_bytes'] += len(item.pcm)
                    self.active_write_ns = None
                    self.pending -= 1
                    self.pending_pcm -= len(item.pcm)
                    self.oldest.popleft()
                    self._observe_locked(completed)
                    self.condition.notify_all()
        except Exception as error:
            with self.condition:
                if self.active_write_ns is not None:
                    self.values['tcp_failed_write_ms'] = round((time.perf_counter_ns() - self.active_write_ns) / 1e6, 3)
            self._fail(error)
        finally:
            with self.condition:
                self.active_write_ns = None
            if scheduling:
                scheduling.close()

    def snapshot(self):
        with self.condition:
            now = time.perf_counter_ns()
            self._observe_locked(now)
            return dict(self.values, outbound_pending=self.pending, outbound_pending_pcm=self.pending_pcm,
                        tcp_recovery_state='failed' if self.failed.is_set() else 'recovering' if self.recovery_since_ns is not None else 'normal',
                        outbound_oldest_age_ms=round(max(0, (now - self.oldest[0][0]) / 1e6), 3) if self.oldest else 0,
                        outbound_host_age_ms=round(max(0, (now - self.oldest[0][1]) / 1e6), 3) if self.oldest else 0,
                        tcp_active_write_ms=round((now - self.active_write_ns) / 1e6, 3) if self.active_write_ns else 0,
                        pcm_sha256=self.digest.hexdigest(), tcp_error=str(self.error) if self.error else None)

    def flush(self, timeout=3):
        deadline = time.monotonic() + timeout
        with self.condition:
            while self.pending:
                self.check()
                remaining = deadline - time.monotonic()
                if remaining <= 0:
                    raise TimeoutError('TCP pipeline did not drain')
                self.condition.wait(min(remaining, 0.02))
            self.check()

    def close(self):
        self.closing.set()
        self.encoder.join(3)
        self.network.join(3)
        if self.encoder.is_alive() or self.network.is_alive():
            self._fail(TimeoutError('TCP pipeline did not stop'))
            self.encoder.join(1)
            self.network.join(1)
        with self.condition:
            unfinished = self.pending
        if unfinished and not self.failed.is_set():
            self._fail(RuntimeError('TCP pipeline stopped with unfinished records'))
        self.check()
