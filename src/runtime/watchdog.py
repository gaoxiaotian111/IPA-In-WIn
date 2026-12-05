"""One sleeping deadline monitor shared by active guest execution calls.

Cancellation synchronizes with emu_stop under the same lock, so an expired
deadline cannot stop the next call. Idle runtimes retain no thread or token.
"""
from dataclasses import dataclass
import threading
import time


@dataclass(eq=False)
class Deadline:
    cpu: object
    expires: float
    fired: bool = False


class DeadlineMonitor:
    def __init__(self):
        self.condition = threading.Condition()
        self.active = set()
        self.thread = None

    def arm(self, cpu, seconds):
        deadline = Deadline(cpu, time.monotonic() + max(0, seconds))
        with self.condition:
            self.active.add(deadline)
            if self.thread is None:
                self.thread = threading.Thread(target=self.run, name="IPA deadline monitor", daemon=True)
                self.thread.start()
            self.condition.notify()
        return deadline

    def disarm(self, deadline):
        with self.condition:
            self.active.discard(deadline)
            deadline.cpu = None
            self.condition.notify()
            return deadline.fired

    def run(self):
        with self.condition:
            while True:
                if not self.active:
                    self.condition.wait()
                    continue
                deadline = min(self.active, key=lambda item: item.expires)
                remaining = deadline.expires - time.monotonic()
                if remaining > 0:
                    self.condition.wait(remaining)
                    continue
                self.active.remove(deadline)
                deadline.fired = True
                # Hold the lock until stop is delivered. disarm() cannot return
                # and a later execution cannot start while this stop is pending.
                deadline.cpu.emu_stop()
                deadline.cpu = None


MONITOR = DeadlineMonitor()
