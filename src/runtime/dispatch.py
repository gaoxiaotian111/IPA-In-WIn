"""Cooperative serial dispatch queues for the single guest CPU thread."""
from collections import deque
import time

from .semaphores import SemaphoreBridge


class DispatchBridge:
    def __init__(self, runtime):
        self.runtime = runtime
        self.queues = {}
        self.pending = deque()
        self.main = self.create("main")
        self.current = self.main
        self.global_queues = {}
        self.active = []
        self.on_pending = None
        self.submitted = 0
        self.completed = 0
        self.semaphores = SemaphoreBridge(runtime)

    def create(self, label):
        handle = self.runtime.allocate(64)
        self.queues[handle] = {"label": label, "refs": 1}
        return handle

    def invoke(self, queue, block):
        previous = self.current
        self.current = queue
        self.active.append(queue)
        try:
            adapter = self.queues[queue].get("invoke")
            if adapter:
                return adapter(block)
            return self.runtime.call(self.runtime.read64(block + 16), (block,))
        finally:
            self.active.pop()
            self.current = previous

    def serial_domains(self, queue):
        """Serial target queues constrain work submitted through their children."""
        result = set()
        while queue:
            info = self.queues[queue]
            if not info.get("concurrent"):
                result.add(queue)
            queue = info.get("target", 0)
        return result

    def finish(self, queue, block):
        try:
            self.invoke(queue, block)
            self.completed += 1
        finally:
            self.runtime.blocks.release(block)

    def ready(self, queue):
        """A suspended queue or target keeps its submitted blocks pending."""
        while queue:
            info = self.queues[queue]
            if info.get("suspended"):
                return False
            queue = info.get("target", 0)
        return True

    def has_ready(self):
        return any(self.ready(queue) for queue, _ in self.pending)

    def set_suspended(self, queue, suspended):
        # Blocking work cannot create a ready transition; avoid scanning a
        # large suspended backlog when repeatedly setting suspension.
        was_ready = True if suspended else self.has_ready()
        self.queues[queue]["suspended"] = suspended
        if not was_ready and self.has_ready() and self.on_pending:
            self.on_pending()

    def enqueue(self, queue, block):
        queue_ready = self.ready(queue)
        # A paused producer may accumulate many jobs. It needs no wakeup and
        # must not scan the entire paused backlog on each submission.
        was_ready = self.has_ready() if queue_ready else True
        self.submitted += 1
        self.pending.append((queue, block))
        if not was_ready and queue_ready and self.on_pending:
            self.on_pending()

    def drain(self, limit=32, time_budget=0.004):
        """Run a bounded cooperative batch; a guest callback is not preempted."""
        count = 0
        deadline = time.monotonic() + time_budget
        while self.pending and count < limit:
            item = next((item for item in self.pending if self.ready(item[0])), None)
            if item is None:
                break
            self.pending.remove(item)
            queue, block = item
            self.finish(queue, block)
            count += 1
            if time.monotonic() >= deadline:
                break
        return count

    def wait_step(self):
        """Run one eligible producer while a semaphore blocks the current queue."""
        occupied = set().union(*(self.serial_domains(queue) for queue in self.active))
        item = next((item for item in self.pending
                     if self.ready(item[0]) and not self.serial_domains(item[0]) & occupied), None)
        if item is None:
            return False
        self.pending.remove(item)
        self.finish(*item)
        return True

    def run_sync(self, queue, block, barrier=False):
        if not self.ready(queue):
            raise RuntimeError("dispatch_sync onto a suspended queue or target would block")
        domains = self.serial_domains(queue)
        # Root UIApplication callbacks also occupy the main queue. Preserve that
        # waiting context across nested synchronous calls and earlier queued jobs.
        root_wait = not self.active
        if root_wait:
            self.active.append(self.current)
        try:
            for active in self.active:
                if domains & self.serial_domains(active):
                    raise RuntimeError("dispatch_sync onto an active serial queue or target would deadlock")
            # Earlier work on this queue (or its serial targets) must finish
            # before the synchronous submission. Unrelated queues need not run.
            earlier = [item for item in self.pending
                       if self.ready(item[0]) and (domains & self.serial_domains(item[0]) or (barrier and item[0] == queue))]
            for item in earlier:
                self.pending.remove(item)
                self.finish(*item)
            self.invoke(queue, block)
            self.completed += 1
        finally:
            if root_wait:
                self.active.pop()

    def handle(self, name, args):
        runtime = self.runtime
        if self.semaphores.handle(name, args):
            return True
        result = 0
        if name == "_dispatch_queue_create":
            if args[1]:
                raise RuntimeError("Concurrent/custom dispatch queue attributes are not yet supported")
            result = self.create(runtime.cstring(args[0]) if args[0] else "")
        elif name == "_dispatch_get_main_queue":
            result = self.main
        elif name == "_dispatch_get_current_queue":
            result = self.current
        elif name == "_dispatch_set_target_queue":
            if args[0] not in self.queues or (args[1] and args[1] not in self.queues):
                raise RuntimeError("Unknown target dispatch queue")
            target = args[1]
            seen = {args[0]}
            while target:
                if target in seen:
                    raise RuntimeError("Dispatch target queue cycle")
                seen.add(target)
                target = self.queues[target].get("target", 0)
            self.queues[args[0]]["target"] = args[1]
        elif name == "_dispatch_get_global_queue":
            if args[1]:
                result = 0
            else:
                if args[0] not in self.global_queues:
                    queue = self.create("global:" + str(args[0]))
                    self.queues[queue]["concurrent"] = True
                    self.global_queues[args[0]] = queue
                result = self.global_queues[args[0]]
        elif name in ("_dispatch_async", "_dispatch_sync", "_dispatch_barrier_async", "_dispatch_barrier_sync"):
            if args[0] not in self.queues:
                raise RuntimeError("Unknown dispatch queue")
            synchronous = name.endswith("sync") and not name.endswith("async")
            def submit():
                block = runtime.blocks.copy(args[1])
                if synchronous:
                    self.submitted += 1
                    try:
                        self.run_sync(args[0], block, barrier="barrier" in name)
                    finally:
                        runtime.blocks.release(block)
                else:
                    self.enqueue(args[0], block)
                return 0
            runtime.deferred = submit
            runtime.uc.emu_stop()
            return True
        elif name in ("_dispatch_retain", "_dispatch_release"):
            if args[0] not in self.queues:
                return False
            self.queues[args[0]]["refs"] += 1 if name.endswith("retain") else -1
        else:
            return False
        runtime.return_integer(result)
        return True
