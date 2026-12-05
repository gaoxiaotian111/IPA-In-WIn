#include "kernel.h"
#include "cpu.h"
#include "guest_process.h"
#include <cstddef>
#include <cstdio>
#include <cstring>
#include <random>

// xnu-10002.81.5 bsd/kern/kern_sig.c postsig_locked and bsd/dev/arm/unix_signal.c
// sendsig/sigreturn, for signals that a thread raises on itself: kill, raise,
// pthread_kill and SIGPIPE, and the BSD fallback for synchronous data aborts.
namespace ipa {
namespace {
struct Frame {
    struct {
        int32_t signal = 0, error = 0, code = 0, pid = 0;
        uint32_t uid = 0;
        int32_t status = 0;
        uint64_t address = 0, value = 0, band = 0, pad[7]{};
    } info;
    struct {
        int32_t on_stack = 0;
        uint32_t mask = 0;
        uint64_t stack = 0, stack_size = 0;
        uint32_t stack_flags = 0, pad = 0;
        uint64_t link = 0, context_size = 0, context = 0;
    } user;
    struct {
        uint64_t address = 0;
        uint32_t syndrome = 0, exception = 0;
        ArmThreadState64 registers{};
        VectorState vectors{};
    } machine;
};
static_assert(sizeof(Frame::info) == 104 && sizeof(Frame::user) == 56 && sizeof(Frame::machine) == 816 && sizeof(Frame) == 976);

constexpr uint32_t kCannotMask = 1u << (9 - 1) | 1u << (17 - 1);
// sys/signal.h SA_ONSTACK, SA_RESETHAND, SA_NODEFER, SA_SIGINFO
constexpr int32_t kOnStack = 1, kReset = 4, kNoDefer = 0x10, kSigInfo = 0x40;

uint64_t token_of(GuestThread& thread, uint64_t context) {
    if (!thread.signal_token) {
        std::random_device random;
        thread.signal_token = uint64_t(random()) << 32 | random();
    }
    return context ^ thread.signal_token;
}
} // namespace

bool signal_ignored(unsigned signal, uint64_t handler) {
    if (handler == 1) return signal != 19; // SIG_IGN, except SIGCONT
    return !handler && (signal == 16 || signal == 20 || signal == 23 || signal == 28 || signal == 29);
}

bool Kernel::memory_exception(Cpu& c, uint64_t address, uint32_t code, uint32_t syndrome) {
    // uxkern/ux_exception.c ux_exception: EXC_BAD_ACCESS maps INVALID_ADDRESS
    // to SIGSEGV, all other VM errors to SIGBUS. The user signal path supplies
    // FAR and BUS_ADRALN / SEGV_ACCERR (arm/unix_signal.c sendsig).
    const unsigned signal = code == 1 ? 11 : 10;
    bool mach_handler = false;
    bool thread_handler = false;
    {
        std::scoped_lock lock(mutex_, bsd_mutex);
        // kern/exception.c exception_triage_thread checks the thread before
        // the task. A registered thread handler must not bypass Mach delivery
        // and accidentally enter the BSD signal fallback.
        if (c.thread.exception_actions) {
            const auto& action = (*c.thread.exception_actions)[1];
            thread_handler = action.port && action.port->active;
        }
        mach_handler = thread_handler || (exception_actions_[1].port && exception_actions_[1].port->active);
        const auto& action = sigactions[signal];
        if (!mach_handler && (action.handler <= 1 || (c.thread.sigmask & (1u << (signal - 1))))) return false;
    }
    if (mach_handler) {
        std::fprintf(stderr, "[exec] EXC_BAD_ACCESS delivery to a Mach exception port is not implemented\n");
        c.fault(std::string("EXC_BAD_ACCESS delivery to a Mach exception port is not implemented (") +
            (thread_handler ? "thread)" : "task)"), c.pc(), address);
        return false;
    }
    const MemoryException exception{address, syndrome};
    return raise_signal(c, signal, &exception);
}

bool Kernel::raise_signal(Cpu& c, unsigned signal, const MemoryException* exception) {
    SigAction action;
    {
        std::scoped_lock lock(mutex_, bsd_mutex);
        // psignal_internal posts NOTE_SIGNAL before checking p_sigignore.
        ++signal_posts_[signal];
        notify_event_queues(c);
        action = sigactions[signal];
    }
    const uint32_t bit = 1u << (signal - 1);
    if (signal_ignored(signal, action.handler)) return true;
    if (c.thread.sigmask & bit) return false; // stays pending
    if (signal == 9 || !action.handler) {
        constexpr uint32_t stops = 1u << 17 | 1u << 18 | 1u << 21 | 1u << 22; // SIGSTOP, SIGTSTP, SIGTTIN, SIGTTOU
        if (stops >> signal & 1) return false;
        // postsig_locked -> exit_with_reason(W_EXITCODE(0, sig)): no return
        // to the caller. The host status is 128 + sig, as a shell shows it.
        std::fprintf(stderr, "[exec] process ended itself with signal %u\n  lr=%s\n", signal, c.proc.describe(c.x(30)).c_str());
        c.proc.request_exit(128 + int(signal));
        c.stop(Stop::Exit);
        return true;
    }

    auto& thread = c.thread;
    const uint32_t restored = thread.sigsuspend_oldmask.value_or(thread.sigmask);
    thread.sigsuspend_oldmask.reset();
    thread.sigmask |= action.mask & ~kCannotMask;
    if (!(action.flags & kNoDefer)) thread.sigmask |= bit;
    if ((action.flags & kReset) && signal != 4 && signal != 5) {
        std::lock_guard lock(bsd_mutex);
        sigactions[signal].handler = 0;
        sigactions[signal].flags &= ~(kSigInfo | kNoDefer);
    }

    Frame frame;
    frame.machine.registers = c.register_state();
    frame.machine.vectors = c.vector_state();
    uint64_t sp = c.sp(), stack_size = 0;
    const bool on_stack = thread.signal_stack.flags & 1;
    if (!(thread.signal_stack.flags & 4) && !on_stack && (action.flags & kOnStack)) {
        sp = thread.signal_stack.address + thread.signal_stack.size;
        stack_size = thread.signal_stack.size;
        thread.signal_stack.flags |= 1;
    }
    sp = (sp - sizeof(Frame) - 128) & ~uint64_t(15);
    const uint64_t info = sp, context = sp + offsetof(Frame, user);
    frame.user.on_stack = on_stack;
    frame.user.mask = restored;
    frame.user.stack = sp;
    frame.user.stack_size = stack_size;
    frame.user.stack_flags = on_stack;
    frame.user.context_size = sizeof frame.machine;
    frame.user.context = sp + offsetof(Frame, machine);
    frame.info.signal = int32_t(signal);
    frame.info.address = frame.machine.registers.pc;
    frame.info.pid = int32_t(c.proc.pid);
    frame.info.uid = 501;
    if (exception) {
        frame.info.code = signal == 10 ? 1 : 2; // BUS_ADRALN / SEGV_ACCERR
        frame.info.address = exception->address;
        frame.info.pid = 0;
        frame.info.uid = 0;
        frame.machine.address = exception->address;
        frame.machine.syndrome = exception->syndrome;
        // arm64 exception_asm.h SPILL_REGISTERS saves FAR/ESR, while the
        // legacy exception-number member remains zero in the saved PCB.
    }
    if (!c.proc.mem.write(sp, &frame, sizeof frame)) {
        std::fprintf(stderr, "[exec] process ended: no stack for a signal handler\n");
        c.proc.request_exit(128 + 4); // sendsig: SIGILL without a handler
        c.stop(Stop::Exit);
        return true;
    }
    c.set_x(0, action.handler);
    c.set_x(1, action.flags & kSigInfo ? 0x1e : 1); // UC_FLAVOR, UC_TRAD
    c.set_x(2, signal);
    c.set_x(3, info);
    c.set_x(4, context);
    c.set_x(5, token_of(thread, context));
    c.set_pstate(0);
    c.set_sp(sp);
    c.set_pc(action.tramp);
    return true;
}

bool Kernel::signal_return(Cpu& c) {
    // sigreturn(uctx, infostyle, token)
    const uint64_t address = c.x(0);
    const auto fail = [&](int error) {
        c.set_x(0, uint64_t(error));
        c.set_pstate(c.pstate() | 1u << 29);
        return true;
    };
    decltype(Frame::user) user;
    decltype(Frame::machine) machine;
    if (!c.proc.mem.read(address, &user, sizeof user)) return fail(14);
    if (user.context_size != sizeof machine) return fail(22);
    if (!c.proc.mem.read(user.context, &machine, sizeof machine)) return fail(14);
    if (c.x(2) != token_of(c.thread, address)) return fail(22);
    c.thread.signal_stack.flags = user.on_stack & 1 ? c.thread.signal_stack.flags | 1u : c.thread.signal_stack.flags & ~1u;
    c.thread.sigmask = user.mask & ~kCannotMask;
    c.set_state(machine.registers, machine.vectors);
    return true;
}
}
