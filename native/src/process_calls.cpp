#include "kernel.h"
#include "cpu.h"
#include "guest_process.h"
#include <algorithm>
#include <array>

// System calls about the identity and the relations of a process. One app runs
// as mobile (501), in the process group and session of its launcher, without
// children. xnu-10002.81.5 bsd/kern/kern_prot.c, kern_resource.c, kern_time.c,
// kern_fork.c, kern_exit.c, mach_process.c.
namespace ipa {
bool Kernel::process_call(Cpu& c, int64_t number) {
    constexpr uint32_t mobile = 501;
    const auto done = [&](uint64_t value = 0) {
        c.set_x(0, value);
        c.set_pstate(c.pstate() & ~(1u << 29));
        return true;
    };
    const auto fail = [&](int error) {
        c.set_x(0, uint64_t(error));
        c.set_pstate(c.pstate() | 1u << 29);
        return true;
    };
    const auto stop = [&](const std::string& what) { return c.fault(what + " is not implemented", c.pc() - 4, 0), true; };
    const uint32_t first = uint32_t(c.x(0)), second = uint32_t(c.x(1));
    const bool own = !first || first == c.proc.pid;
    switch (number) {
    // The sandbox of an app denies process-fork and process-exec.
    case 2: case 59: case 66: case 244: case 380: return fail(1);
    case 7: case 400: case 173: case 416: return fail(10); // ECHILD
    case 23: case 181: case 182: case 183: return first == mobile ? done() : fail(1); // setuid, setgid, setegid, seteuid
    case 126: case 127:                                                             // setreuid, setregid
        return (first == mobile || first == UINT32_MAX) && (second == mobile || second == UINT32_MAX) ? done() : fail(1);
    case 79: { // getgroups
        if (!first) return done(1);
        return c.proc.mem.store<uint32_t>(c.x(1), mobile) ? done(1) : fail(14);
    }
    case 80: return fail(1);        // setgroups
    case 81: return done(0);        // getpgrp
    case 151: case 310: return own ? done(0) : fail(3); // getpgid, getsid
    case 82:                        // setpgid: the first call makes a group of its own
        return own && (!second || second == c.proc.pid) ? stop("setpgid") : fail(own ? 1 : 3);
    case 52: return c.proc.mem.store<uint32_t>(c.x(0), 0) ? done() : fail(14); // sigpending: no signal is held back
    case 83: case 86: { // setitimer, getitimer
        if (first > 2) return fail(22);
        const std::array<int64_t, 4> none{};
        const uint64_t old = c.x(number == 83 ? 2 : 1);
        if (number == 83) {
            std::array<int64_t, 4> value{};
            if (c.x(1) && !c.proc.mem.read(c.x(1), value.data(), sizeof value)) return fail(14);
            if (value[2] || int32_t(value[3])) return stop("setitimer"); // SIGALRM from outside of the thread
        }
        return !old || c.proc.mem.write(old, none.data(), sizeof none) ? done() : fail(14);
    }
    case 89: return done(uint64_t(c.proc.files.descriptor_limit())); // getdtablesize
    case 96: case 100: { // setpriority, getpriority
        const uint32_t who = second;
        if (first > 2) return stop("getpriority class " + std::to_string(first));
        if (who && (first == 0 ? who != c.proc.pid : first == 2 ? who != mobile : true)) return fail(3);
        if (number == 100) return done(uint64_t(int64_t(nice_.load())));
        const int32_t value = std::clamp(int32_t(c.x(2)), -20, 20);
        if (value < nice_) return fail(13); // only root gets more time
        nice_ = value; // kept; the scheduler of the host does not use it
        return done();
    }
    case 26: // ptrace
        if (first == 31) return done(); // PT_DENY_ATTACH: nothing attaches
        return stop("ptrace request " + std::to_string(first));
    case 250: // minherit: there is no child that could inherit
        return second > 2 ? fail(22) : c.proc.mem.check(GuestMemory::page_floor(c.x(0)), GuestMemory::page_ceil(c.x(1)), kProtNone) ? done() : fail(22);
    case 324: case 325: return fail(78); // mlockall, munlockall: ENOSYS
    default: return false;
    }
}
} // namespace ipa
