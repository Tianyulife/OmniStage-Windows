"""Thread-safe bounded latency statistics, audio scheduling and async status I/O."""
from collections import deque
import copy
import json
import queue
import threading
import time


class AudioScheduling:
    """Use Windows multimedia scheduling while sending, restoring it on stop."""
    def __init__(self, raise_process=True):
        import ctypes as c
        from ctypes import wintypes as w
        self.kernel = c.WinDLL('kernel32', use_last_error=True)
        self.kernel.GetCurrentProcess.restype = w.HANDLE
        self.kernel.GetPriorityClass.argtypes = [w.HANDLE]
        self.kernel.GetPriorityClass.restype = w.DWORD
        self.kernel.SetPriorityClass.argtypes = [w.HANDLE, w.DWORD]
        self.process = self.kernel.GetCurrentProcess()
        self.original_priority = self.kernel.GetPriorityClass(self.process)
        self.raised = bool(raise_process and self.kernel.SetPriorityClass(self.process, 0x8000))
        self.avrt = c.WinDLL('avrt', use_last_error=True)
        self.avrt.AvSetMmThreadCharacteristicsW.argtypes = [w.LPCWSTR, c.POINTER(w.DWORD)]
        self.avrt.AvSetMmThreadCharacteristicsW.restype = w.HANDLE
        self.avrt.AvSetMmThreadPriority.argtypes = [w.HANDLE, c.c_int]
        self.avrt.AvRevertMmThreadCharacteristics.argtypes = [w.HANDLE]
        task = w.DWORD()
        self.handle = self.avrt.AvSetMmThreadCharacteristicsW('Audio', c.byref(task))
        self.mmcss_priority = bool(self.handle and self.avrt.AvSetMmThreadPriority(self.handle, 1))
        self.info = {'process_above_normal': self.raised, 'mmcss_audio': bool(self.handle),
                     'mmcss_high': self.mmcss_priority}

    def close(self):
        if self.handle:
            self.avrt.AvRevertMmThreadCharacteristics(self.handle)
            self.handle = None
        if self.raised and self.original_priority:
            self.kernel.SetPriorityClass(self.process, self.original_priority)
            self.raised = False


class StatusWriter:
    """Keep status-file I/O outside the audio/network thread; retain the latest snapshot."""
    def __init__(self, callback=None):
        self.callback = callback
        self.pending = queue.Queue(maxsize=1)
        self.error = None
        self.last_latency = {}
        self.thread = threading.Thread(target=self.write, name='OST status and statistics', daemon=True)
        self.thread.start()

    def submit(self, path, status, latency=None, transport=None):
        item = (path, copy.deepcopy(status), latency, transport)
        try:
            self.pending.put_nowait(item)
        except queue.Full:
            try:
                self.pending.get_nowait()
            except queue.Empty:
                pass
            self.pending.put_nowait(item)

    def write(self):
        while True:
            item = self.pending.get()
            if item is None:
                return
            path, status, latency, transport = item
            try:
                if transport is not None:
                    status.update(transport.snapshot())
                if latency is not None:
                    self.last_latency = status['latency_ms'] = latency.summary()
                temporary = path.with_suffix('.tmp')
                temporary.write_text(json.dumps(status, indent=2), encoding='utf-8')
                temporary.replace(path)
                if self.callback is not None:
                    self.callback(status)
            except Exception as error:
                self.error = error

    def close(self):
        self.pending.put(None)
        self.thread.join(5)
        if self.thread.is_alive():
            raise TimeoutError('Status-file writer did not stop')
        if self.error is not None:
            raise OSError('Status-file update failed') from self.error


class LatencyStats:
    def __init__(self):
        self.samples = {}
        self.lock = threading.Lock()

    def add(self, name, milliseconds):
        with self.lock:
            if name not in self.samples:
                self.samples[name] = deque(maxlen=4096)
            self.samples[name].append(max(0.0, milliseconds))

    def summary(self):
        result = {}
        with self.lock:
            names = tuple(self.samples)
        for name in names:
            with self.lock:
                ordered = list(self.samples[name])
            ordered.sort()
            result[name] = {'samples': len(ordered), 'mean': round(sum(ordered) / len(ordered), 3),
                            'p95': round(ordered[int((len(ordered) - 1) * 0.95)], 3),
                            'max': round(ordered[-1], 3)}
            # Allow other Python threads to run between independent metrics.
            time.sleep(0)
        return result


def qpc_clock():
    """Calibrate perf_counter_ns to raw Windows QPC once, outside audio callbacks."""
    import ctypes as c
    from ctypes import wintypes as w
    kernel = c.WinDLL('kernel32', use_last_error=True)
    kernel.QueryPerformanceCounter.argtypes = [c.POINTER(c.c_longlong)]
    kernel.QueryPerformanceCounter.restype = w.BOOL
    kernel.QueryPerformanceFrequency.argtypes = [c.POINTER(c.c_longlong)]
    frequency = c.c_longlong()
    kernel.QueryPerformanceFrequency(c.byref(frequency))
    candidates = []
    for _ in range(8):
        counter = c.c_longlong()
        before = time.perf_counter_ns()
        kernel.QueryPerformanceCounter(c.byref(counter))
        after = time.perf_counter_ns()
        offset = (before + after) / 2 - counter.value * 1_000_000_000 / frequency.value
        candidates.append((after - before, offset))
    offset = min(candidates)[1]
    return lambda ticks: int(ticks) * 1_000_000_000 / frequency.value + offset


