#include "guest_process.h"
#include <algorithm>
#include <chrono>

namespace ipa {

// xnu-10002.81.5 bsd/pthread/pthread_shims.c psynch_mutexwait/drop forward
// to libpthread-519 kern/kern_synch.c _psynch_mutexwait/_psynch_mutexdrop_internal.
// Sequence arithmetic and the K/E bits are defined in kern/synch_internal.h.
void Kernel::drop_mutex_locked(uint64_t address, uint32_t next, bool firstfit) {
    auto& q = mutex_queues_[address];
    auto it = std::find_if(q.waiters.begin(), q.waiters.end(),
                           [&](auto* w) { return firstfit || w->sequence == next; });
    if (it == q.waiters.end()) {
        if (firstfit || !q.preposts) {
            ++q.preposts;
            q.expected = next;
        }
        return;
    }
    auto high = q.waiters.front()->sequence;
    for (auto* w : q.waiters)
        if (int32_t(w->sequence - high) > 0) high = w->sequence;
    (*it)->result = high | 3;
    q.waiters.erase(it);
    cv_.notify_all();
    if (!q.preposts && q.waiters.empty()) mutex_queues_.erase(address);
}

bool Kernel::psynch_mutex(Cpu& c, bool drop) {
    const uint64_t address = c.x(0);
    const auto sequence = uint32_t(c.x(1)) & 0xffffff00u;
    const auto next = uint32_t(c.x(2)) + 0x100u;
    const auto flags = uint32_t(c.x(4));
    if ((flags & 0x30) == 0x10) {
        c.fault("psynch mutex shared VM object lookup is not implemented", c.pc() - 4, address);
        return true;
    }
    const bool firstfit = (flags & 0x1c0) == 0x80;
    auto reply = [&](uint32_t value, bool error = false) {
        c.set_x(0, value);
        c.set_pstate(error ? c.pstate() | (1u << 29) : c.pstate() & ~(1u << 29));
        return true;
    };
    std::unique_lock lock(mutex_);
    if (drop) {
        drop_mutex_locked(address, next, firstfit);
        return reply(0);
    }
    auto& q = mutex_queues_[address];
    auto high = q.waiters.empty() ? sequence : q.waiters.front()->sequence;
    for (auto* w : q.waiters) {
        // is_seqhigher considers wraparound on the 24-bit sequence counter.
        if (int32_t(w->sequence - high) > 0) high = w->sequence;
    }
    if (q.preposts && (firstfit || sequence == q.expected)) {
        --q.preposts;
        if (!q.preposts && q.waiters.empty()) mutex_queues_.erase(address);
        return reply(high | 3);
    }
    if (!firstfit && std::any_of(q.waiters.begin(), q.waiters.end(),
                                 [&](auto* w) { return w->sequence == sequence; })) return reply(16, true);
    MutexWaiter waiter{sequence};
    q.waiters.push_back(&waiter);
    cv_.wait(lock, [&] { return waiter.result || c.proc.exiting.load(); });
    if (waiter.result) return reply(waiter.result);
    std::erase(q.waiters, &waiter);
    if (!q.preposts && q.waiters.empty()) mutex_queues_.erase(address);
    return reply(4, true);
}

// xnu-10002.81.5 bsd/kern/sys_ulock.c sys_ulock_wait[2], ulock_wait_cleanup,
// ulock_resolve_owner and ulock_wake. Opcode/flag values: bsd/sys/ulock.h.
bool Kernel::ulock(Cpu& c, int64_t syscall) {
    const uint32_t operation = uint32_t(c.x(0)), op = operation & 255, flags = operation & ~255u;
    const uint64_t addr = c.x(1), value = c.x(2);
    const bool wake = syscall == 516;
    // sys_ulock_wait2 calls __pthread_testcancel(1) before flag validation
    // and before ULF_NO_ERRNO conversion; the raw presyscall error has carry.
    const bool cancel_point = !wake && (flags & 0x20000); // bsd/sys/ulock.h ULF_WAIT_CANCEL_POINT
    if (cancel_point && c.thread.cancellation_requested()) {
        c.set_x(0, 4);
        c.set_pstate(c.pstate() | (1u << 29));
        return true;
    }
    constexpr uint32_t no_errno = 0x01000000, wake_all = 0x100, wake_thread = 0x200, non_owner = 0x400;
    auto reply = [&](int error, uint32_t remaining = 0) {
        // xnu bsd/dev/arm/systemcalls.c: int and uint32 results are zero extended.
        const bool carry = error && !(flags & no_errno);
        c.set_x(0, !error ? remaining : carry ? uint32_t(error) : uint32_t(-error));
        c.set_pstate(carry ? c.pstate() | (1u << 29) : c.pstate() & ~(1u << 29));
        return true;
    };
    if (!addr || (flags & ~(no_errno | (wake ? 0x700u : 0x70000u)))) return reply(22);
    if (op == 3 || op == 6) {
        c.fault("ulock shared VM object lookup is not implemented", c.pc() - 4, addr);
        return true;
    }
    if (op != 1 && op != 2 && op != 5) return reply(22);
    const bool unfair = op == 2;
    const size_t width = op == 5 ? 8 : 4;
    if (!wake && (addr & (width - 1))) return reply(22);
    std::unique_lock lock(mutex_);
    auto& queues = user_locks_;
    auto found = queues.find(addr);
    const uint64_t self = c.thread.pthread_self();
    auto resolve = [&](uint32_t name) -> uint64_t {
        auto* right = entry(name);
        if (!right || !right->send_refs || !right->port || !right->port->active ||
            right->port->kind != PortKind::Thread || right->port->object == self) return 0;
        return right->port->object;
    };
    if (wake) {
        if (((flags & wake_thread) && (unfair || (flags & wake_all))) ||
            ((flags & non_owner) && !unfair)) return reply(22);
        const auto target = (flags & wake_thread) ? resolve(uint32_t(value)) : 0;
        if ((flags & wake_thread) && !target) return reply(3); // ESRCH
        if (found == queues.end()) return reply(2); // ENOENT
        auto& queue = found->second;
        if (queue.opcode != op) return reply(33); // EDOM
        if (unfair && !(flags & non_owner) && queue.owner != self) return reply(0);
        LockWaiter* selected = nullptr;
        for (auto* w : queue.waiters) {
            if (w->ready || (target && target != w->thread.pthread_self())) continue;
            if (flags & wake_all) w->ready = true;
            else if (!selected || w->thread.effective_priority() > selected->thread.effective_priority()) selected = w;
        }
        if (target && !selected) return reply(37); // EALREADY
        if (selected) selected->ready = true;
        if (unfair) queue.owner = selected ? selected->thread.pthread_self() : 0;
        cv_.notify_all();
        return reply(0);
    }
    if (found != queues.end() && found->second.opcode != op) return reply(33);
    const auto current = c.proc.mem.read_atomic(addr, width);
    if (!current) return reply(14);
    if (*current != value) return reply(0, found == queues.end() ? 0 : uint32_t(found->second.waiters.size()));
    const uint32_t owner_name = uint32_t(value) | 3;
    const auto owner = unfair ? resolve(owner_name) : 0;
    if (unfair && !owner && owner_name != UINT32_MAX) return reply(105); // EOWNERDEAD

    auto& queue = queues[addr];
    queue.opcode = op;
    queue.owner = owner;
    LockWaiter waiter{c.thread, false};
    queue.waiters.push_back(&waiter);
    auto interrupted = [&] { return cancel_point && c.thread.cancellation_requested(); };
    auto ready = [&] { return waiter.ready || c.proc.exiting.load() || interrupted(); };
    uint64_t ns = syscall == 515 ? uint64_t(uint32_t(c.x(3))) * 1000 : c.x(3);
    int error = 0;
    if (ns) {
        using namespace std::chrono;
        const auto now = steady_clock::now();
        const auto limit = duration_cast<nanoseconds>(steady_clock::time_point::max() - now).count();
        if (!cv_.wait_until(lock, now + nanoseconds(std::min<uint64_t>(ns, limit)), ready)) error = 60;
    } else {
        cv_.wait(lock, ready);
    }
    if (c.proc.exiting || (!waiter.ready && interrupted())) error = 4; // EINTR
    std::erase(queue.waiters, &waiter);
    const auto remaining = uint32_t(queue.waiters.size());
    if (!remaining) queues.erase(addr);
    return reply(error, remaining);
}
}
