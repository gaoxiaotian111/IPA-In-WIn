"""Synchronous guest signal dispositions; never changes host signal handlers."""
from dataclasses import dataclass
import struct

from unicorn import UcError


IMPORTS = frozenset("""
_signal _sigaction _sigprocmask _pthread_sigmask _sigpending
_sigemptyset _sigfillset _sigaddset _sigdelset _sigismember _raise _kill
""".split())

VALID_MASK = (1 << 31) - 1
UNBLOCKABLE = (1 << (9 - 1)) | (1 << (17 - 1))  # Darwin SIGKILL/SIGSTOP.
SUPPORTED_FLAGS = 0x2 | 0x4 | 0x10  # SA_RESTART, SA_RESETHAND, SA_NODEFER.
USER_FLAGS = 0x7F


class SignalError(Exception):
    def __init__(self, number):
        self.number = number


@dataclass(frozen=True)
class Action:
    handler: int = 0
    mask: int = 0
    flags: int = 0


class SignalBridge:
    def __init__(self, runtime):
        self.runtime = runtime
        self.actions = {}
        self.mask = 0
        self.pending = 0
        self.delivered = 0

    @staticmethod
    def signed32(value):
        value &= 0xFFFFFFFF
        return value - (1 << 32) if value & (1 << 31) else value

    @staticmethod
    def number(value):
        number = SignalBridge.signed32(value)
        if not 1 <= number < 32:
            raise SignalError(22)
        return number

    @staticmethod
    def blockable(mask):
        return mask & VALID_MASK & ~UNBLOCKABLE

    def read_set(self, address):
        if not address:
            raise SignalError(14)
        return struct.unpack("<I", self.runtime.uc.mem_read(address, 4))[0]

    def write_set(self, address, value):
        if not address:
            raise SignalError(14)
        self.runtime.uc.mem_write(address, struct.pack("<I", value & 0xFFFFFFFF))

    def action(self, number):
        return self.actions.get(number, Action())

    def validate_action(self, number, action):
        if UNBLOCKABLE & (1 << (number - 1)) or action.handler == (1 << 64) - 1:
            raise SignalError(22)
        if action.handler == 5:  # SIG_HOLD belongs to unsupported legacy sigset().
            raise SignalError(45)
        if action.flags & ~USER_FLAGS:
            raise SignalError(22)
        if action.flags & ~SUPPORTED_FLAGS:
            raise SignalError(45)

    def install(self, number, action):
        self.actions[number] = Action(action.handler, self.blockable(action.mask), action.flags)
        if action.handler == 1:  # POSIX discards a pending signal when ignored.
            self.pending &= ~(1 << (number - 1))

    def deliver_pending(self):
        while self.pending & ~self.mask:
            ready = self.pending & ~self.mask
            bit = ready & -ready
            number = bit.bit_length()
            self.pending &= ~bit
            action = self.action(number)
            if action.handler == 1:
                continue
            if action.handler == 0:
                raise RuntimeError("Guest default signal action is not implemented for signal " + str(number))
            previous = self.mask
            self.mask = self.blockable(previous | action.mask | (0 if action.flags & 0x10 else bit))
            if action.flags & 0x4:
                self.actions[number] = Action()
            try:
                self.runtime.call(action.handler, (number,))
                self.delivered += 1
            finally:
                self.mask = previous
        return 0

    def queue(self, number):
        if self.action(number).handler != 1:
            self.pending |= 1 << (number - 1)

    def defer_if_pending(self):
        if self.pending & ~self.mask:
            self.runtime.deferred = self.deliver_pending
            self.runtime.uc.emu_stop()
            return True
        return False

    def handle(self, name, args):
        if name not in IMPORTS:
            return False
        runtime = self.runtime
        result = 0
        try:
            if name == "_signal":
                number = self.number(args[0])
                action = Action(args[1], 0, 0x2)
                self.validate_action(number, action)
                result = self.action(number).handler
                self.install(number, action)
            elif name == "_sigaction":
                number = self.number(args[0])
                action = None
                if args[1]:
                    action = Action(*struct.unpack("<QII", runtime.uc.mem_read(args[1], 16)))
                    self.validate_action(number, action)
                previous = self.action(number)
                if args[2]:
                    runtime.uc.mem_write(args[2], struct.pack("<QII", previous.handler, previous.mask, previous.flags))
                if action is not None:
                    self.install(number, action)
            elif name in ("_sigprocmask", "_pthread_sigmask"):
                next_mask = None
                if args[1]:
                    how = self.signed32(args[0])
                    if how not in (1, 2, 3):
                        raise SignalError(22)
                    requested = self.read_set(args[1])
                    next_mask = self.blockable(self.mask | requested if how == 1 else
                                               self.mask & ~requested if how == 2 else requested)
                if args[2]:
                    self.write_set(args[2], self.mask)
                if next_mask is not None:
                    self.mask = next_mask
                    if self.defer_if_pending():
                        return True
            elif name == "_sigpending":
                self.write_set(args[0], self.pending)
            elif name in ("_sigemptyset", "_sigfillset"):
                self.write_set(args[0], 0 if name == "_sigemptyset" else 0xFFFFFFFF)
            elif name in ("_sigaddset", "_sigdelset", "_sigismember"):
                number = self.number(args[1])
                current = self.read_set(args[0])
                bit = 1 << (number - 1)
                if name == "_sigismember":
                    result = bool(current & bit)
                else:
                    self.write_set(args[0], current | bit if name == "_sigaddset" else current & ~bit)
            elif name in ("_raise", "_kill"):
                if name == "_kill":
                    number = self.signed32(args[1])
                    if not 0 <= number < 32:
                        raise SignalError(22)
                    pid = self.signed32(args[0])
                    if pid <= 0:
                        raise SignalError(45)  # Process groups are not emulated.
                    if pid != runtime.posix.pid:
                        raise SignalError(3)
                    if number == 0:
                        runtime.return_integer(0)
                        return True
                else:
                    number = self.number(args[0])
                self.queue(number)
                if self.defer_if_pending():
                    return True
        except (SignalError, UcError) as exc:
            code = exc.number if isinstance(exc, SignalError) else 14
            if name == "_pthread_sigmask":
                result = code
            else:
                runtime.posix.errno(code)
                result = -1
        runtime.return_integer(result)
        return True

    def report(self):
        return {"registered": len(self.actions), "blocked_mask": self.mask,
                "pending_mask": self.pending, "delivered": self.delivered,
                "scope": "synchronous raise/self-pid kill; no host signals or asynchronous POSIX threads"}
