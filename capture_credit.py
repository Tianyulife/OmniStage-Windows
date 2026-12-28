"""Send agent IPC credits outside Frida's incoming-message callback."""
import threading
import time


class CaptureCredits:
    def __init__(self, post, latency, scheduling_factory=None):
        self.post, self.latency = post, latency
        self.scheduling_factory = scheduling_factory
        self.condition = threading.Condition()
        self.pending = self.active = self.acknowledged = 0
        self.closing = False
        self.error = None
        self.thread = threading.Thread(target=self._run, name='OST capture credits', daemon=True)
        self.thread.start()

    def retained(self):
        with self.condition:
            if self.error or self.closing:
                raise OSError('Capture credit worker is unavailable')
            self.pending += 1
            self.condition.notify()

    def _run(self):
        scheduling = None
        try:
            scheduling = self.scheduling_factory() if self.scheduling_factory else None
            while True:
                with self.condition:
                    while not self.pending and not self.closing:
                        self.condition.wait()
                    if not self.pending:
                        return
                    count, self.pending = self.pending, 0
                    self.active = count
                before = time.perf_counter_ns()
                self.post({'type': 'ack', 'count': count})
                self.latency.add('capture_ack_post_ms', (time.perf_counter_ns() - before) / 1e6)
                with self.condition:
                    self.acknowledged += count
                    self.active = 0
        except Exception as error:
            with self.condition:
                self.error = error
        finally:
            if scheduling:
                scheduling.close()

    def check(self):
        with self.condition:
            if self.error:
                raise OSError('Capture credit worker failed: ' + str(self.error)) from self.error

    def snapshot(self):
        with self.condition:
            return {'capture_acknowledgements': self.acknowledged,
                    'capture_credits_pending': self.pending + self.active,
                    'capture_ack_error': str(self.error) if self.error else None}

    def close(self):
        with self.condition:
            self.closing = True
            self.condition.notify()
        self.thread.join(1)
        if self.thread.is_alive():
            raise TimeoutError('Capture credit worker did not stop')
        self.check()
