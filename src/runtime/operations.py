"""NSOperationQueue block operations on the cooperative guest executor."""


class OperationsBridge:
    def __init__(self, runtime):
        self.runtime = runtime
        self.queues = {}
        self.current = 0
        self.main = 0

    def initialize(self, receiver, main=False):
        if receiver not in self.queues:
            dispatch = self.runtime.dispatch_queues
            queue = dispatch.create("operation:main" if main else "operation:" + hex(receiver))
            dispatch.queues[queue]["invoke"] = lambda block: self.invoke(receiver, block)
            if main:
                dispatch.queues[queue]["target"] = dispatch.main
            self.queues[receiver] = {"queue": queue, "name": "NSOperationQueue Main Queue" if main else None,
                                     "limit": 1 if main else -1, "underlying": dispatch.main if main else 0,
                                     "count": 0, "main": main, "suspended": False}
        return self.queues[receiver]

    def main_queue(self):
        if not self.main:
            self.main = self.runtime.new_object(self.runtime.native_class("NSOperationQueue"))
            self.initialize(self.main, main=True)
        return self.main

    def invoke(self, receiver, block):
        previous = self.current
        self.current = receiver
        try:
            return self.runtime.call(self.runtime.read64(block + 16), (block,))
        finally:
            self.queues[receiver]["count"] -= 1
            self.current = previous

    def handle(self, receiver, name, selector, args, is_class):
        if name != "NSOperationQueue":
            return False
        runtime = self.runtime
        dispatch = runtime.dispatch_queues
        result = 0
        if is_class:
            if selector == "mainQueue":
                result = self.main_queue()
            elif selector == "currentQueue":
                result = self.current or (self.main_queue() if dispatch.current == dispatch.main else 0)
            else:
                return False
        else:
            queue = self.initialize(receiver)
            if selector == "init":
                result = receiver
            elif selector == "name":
                result = runtime.string_object(queue["name"]) if queue["name"] is not None else 0
            elif selector == "setName:":
                queue["name"] = runtime.string(args[2]) if args[2] else None
            elif selector == "maxConcurrentOperationCount":
                result = queue["limit"]
            elif selector == "setMaxConcurrentOperationCount:":
                limit = args[2] if args[2] < (1 << 63) else args[2] - (1 << 64)
                if limit < -1:
                    raise RuntimeError("NSOperationQueue concurrency must be positive or -1")
                if queue["main"] and limit != 1:
                    raise RuntimeError("The main NSOperationQueue concurrency is fixed at one")
                # This is an upper bound; the current executor runs one guest
                # block at a time. Recording it does not claim parallel CPUs.
                queue["limit"] = limit
                dispatch.set_suspended(queue["queue"], queue["suspended"] or limit == 0)
            elif selector == "isSuspended":
                result = queue["suspended"]
            elif selector == "setSuspended:":
                queue["suspended"] = bool(args[2])
                dispatch.set_suspended(queue["queue"], queue["suspended"] or queue["limit"] == 0)
            elif selector == "underlyingQueue":
                result = queue["underlying"]
            elif selector == "setUnderlyingQueue:":
                underlying = args[2]
                if queue["count"]:
                    raise RuntimeError("Cannot change NSOperationQueue underlyingQueue while operations are pending")
                if queue["main"]:
                    raise RuntimeError("The main NSOperationQueue underlyingQueue cannot be changed")
                if underlying and underlying not in dispatch.queues:
                    raise RuntimeError("Unknown NSOperationQueue underlying dispatch queue")
                target, visited = underlying, {queue["queue"]}
                while target:
                    if target in visited:
                        raise RuntimeError("NSOperationQueue underlying dispatch queue cycle")
                    visited.add(target)
                    target = dispatch.queues[target].get("target", 0)
                old = queue["underlying"]
                if old:
                    dispatch.queues[old]["refs"] -= 1
                if underlying:
                    dispatch.queues[underlying]["refs"] += 1
                queue["underlying"] = underlying
                dispatch.queues[queue["queue"]]["target"] = underlying
            elif selector == "operationCount":
                result = queue["count"]
            elif selector == "addOperationWithBlock:":
                if not args[2]:
                    raise RuntimeError("NSOperationQueue cannot enqueue a nil block")

                def submit():
                    block = runtime.blocks.copy(args[2])
                    queue["count"] += 1
                    dispatch.enqueue(queue["queue"], block)
                    return 0

                runtime.deferred = submit
                runtime.uc.emu_stop()
                return True
            else:
                return False
        runtime.return_integer(result)
        return True
