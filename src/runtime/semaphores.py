"""Counting semaphores on the cooperative, single-CPU dispatch executor."""
from collections import deque
from dataclasses import dataclass
import struct
import time


FOREVER = (1 << 64) - 1
WALLTIME_NOW = FOREVER - 1
MAX_TIME = (1 << 63) - 1


@dataclass(eq=False)
class Waiter:
    deadline: int
    signaled: bool = False


class SemaphoreBridge:
    WAIT_BUDGET_SECONDS = 3.0

    def __init__(self, runtime):
        self.runtime = runtime
        self.objects = {}

    @staticmethod
    def signed(value):
        return value - (1 << 64) if value & (1 << 63) else value

    @staticmethod
    def encode(stamp, wall=False):
        if stamp > MAX_TIME:
            return FOREVER
        # Keep zero, -1 and -2 for NOW, FOREVER and WALLTIME_NOW tokens.
        return (-max(3, stamp) if wall else max(1, stamp)) & FOREVER

    def dispatch_time(self, when, delta):
        if when == FOREVER:
            return FOREVER
        if when == WALLTIME_NOW:
            return self.encode(time.time_ns() + delta, wall=True)
        if when & (1 << 63):
            return self.encode(-self.signed(when) + delta, wall=True)
        return self.encode((when or time.monotonic_ns()) + delta)

    def remaining(self, deadline):
        if deadline == FOREVER:
            return float("inf")
        if deadline == 0:
            return 0.0
        if deadline == WALLTIME_NOW:
            return 0.0
        if deadline & (1 << 63):
            return (-self.signed(deadline) - time.time_ns()) / 1_000_000_000
        return (deadline - time.monotonic_ns()) / 1_000_000_000

    def object(self, handle):
        if handle not in self.objects:
            raise RuntimeError("Unknown or released dispatch semaphore")
        return self.objects[handle]

    def wait(self, handle, deadline):
        semaphore = self.object(handle)
        if semaphore["value"]:
            semaphore["value"] -= 1
            return 0
        if self.remaining(deadline) <= 0:
            return 1
        waiter = Waiter(deadline)
        semaphore["waiters"].append(waiter)
        dispatch = self.runtime.dispatch_queues
        root_wait = not dispatch.active
        if root_wait:
            dispatch.active.append(dispatch.current)
        budget = time.monotonic() + self.WAIT_BUDGET_SECONDS
        try:
            while True:
                if waiter.signaled:
                    return 0
                remaining = self.remaining(deadline)
                if remaining <= 0:
                    return 1
                available = budget - time.monotonic()
                if available <= 0:
                    raise RuntimeError("dispatch_semaphore_wait exceeded the cooperative execution budget")
                # Work on another queue can produce a real signal. A queue
                # sharing an active serial target cannot run until we return.
                if dispatch.wait_step():
                    continue
                if deadline == FOREVER:
                    raise RuntimeError("dispatch_semaphore_wait would deadlock: no eligible queued work can signal it")
                # No guest producer can currently run. Honor finite wall time,
                # keeping long waits bounded by an explicit runtime failure.
                time.sleep(min(remaining, available, 0.05))
        finally:
            if waiter in semaphore["waiters"]:
                semaphore["waiters"].remove(waiter)
            if root_wait:
                dispatch.active.pop()

    def signal(self, handle):
        semaphore = self.object(handle)
        while semaphore["waiters"]:
            waiter = semaphore["waiters"].popleft()
            # A cooperative callback can run beyond the sleeping waiter's
            # timeout. Such a late signal remains a permit for a later wait.
            if self.remaining(waiter.deadline) > 0:
                waiter.signaled = True
                return 1
        if semaphore["value"] == MAX_TIME:
            raise RuntimeError("dispatch semaphore value overflow")
        semaphore["value"] += 1
        return 0

    def handle(self, name, args):
        runtime = self.runtime
        result = 0
        if name == "_dispatch_semaphore_create":
            value = self.signed(args[0])
            if value >= 0:
                result = runtime.allocate(64)
                self.objects[result] = {"value": value, "refs": 1, "waiters": deque()}
        elif name == "_dispatch_semaphore_signal":
            result = self.signal(args[0])
        elif name == "_dispatch_semaphore_wait":
            semaphore = self.object(args[0])
            if semaphore["value"]:
                semaphore["value"] -= 1
            elif self.remaining(args[1]) <= 0:
                result = 1
            else:
                runtime.deferred = lambda: self.wait(args[0], args[1])
                runtime.uc.emu_stop()
                return True
        elif name in ("_dispatch_retain", "_dispatch_release") and args[0] in self.objects:
            semaphore = self.object(args[0])
            if name == "_dispatch_retain":
                semaphore["refs"] += 1
            else:
                if semaphore["refs"] == 1 and semaphore["waiters"]:
                    raise RuntimeError("Cannot release a dispatch semaphore with active waiters")
                semaphore["refs"] -= 1
                if not semaphore["refs"]:
                    del self.objects[args[0]]
        elif name == "_dispatch_time":
            result = self.dispatch_time(args[0], self.signed(args[1]))
        elif name == "_dispatch_walltime":
            if args[0]:
                seconds, nanoseconds = struct.unpack("<qq", runtime.uc.mem_read(args[0], 16))
                if not 0 <= nanoseconds < 1_000_000_000:
                    raise RuntimeError("Invalid dispatch_walltime timespec nanoseconds")
                stamp = seconds * 1_000_000_000 + nanoseconds
            else:
                stamp = time.time_ns()
            result = self.encode(stamp + self.signed(args[1]), wall=True)
        else:
            return False
        runtime.return_integer(result)
        return True
