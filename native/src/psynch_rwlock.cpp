#include "guest_process.h"
#include <algorithm>

namespace ipa {
namespace {
// libpthread-519 kern/synch_internal.h: L/S words share the upper 24-bit count.
constexpr uint32_t step = 0x100, mask = 0xffffff00u;
constexpr uint32_t kernel_bit = 1, exclusive_bit = 2, writer_bit = 4;
constexpr uint32_t overlap_bit = 0x40, reset_bit = 0x80, state_init = 1, saved_writer = 4;

bool earlier(uint32_t a, uint32_t b) {
    a &= mask;
    b &= mask;
    return a < b ? b - a < mask / 2 : a - b > mask / 2;
}
}

// libpthread-519 kern/kern_synch.c kwq_find_rw_lowest / kwq_handle_unlock.
// Readers preceding the first writer receive the same count. libc applies
// that update to its shared sequence word once for the entire group.
uint32_t Kernel::RwQueue::grant(uint32_t state) {
    auto first_writer = std::find_if(waiters.begin(), waiters.end(), [](auto* w) { return w->writer; });
    overlap = first_writer == waiters.end();
    auto end = first_writer;
    uint32_t bits = 0;
    if (first_writer == waiters.begin()) {
        end = std::next(first_writer);
        bits = kernel_bit | exclusive_bit;
        if (std::any_of(end, waiters.end(), [](auto* w) { return w->writer; })) bits |= writer_bit;
    } else if (!overlap) {
        bits = kernel_bit | writer_bit;
    }
    bits += uint32_t(std::distance(waiters.begin(), end)) * step;
    for (auto it = waiters.begin(); it != end; ++it) (*it)->grant = bits;
    waiters.erase(waiters.begin(), end);
    last_state = state;
    previous_unlock = state & mask;
    next_state = previous_unlock + bits;
    missing = 0;
    prepost_state = state_init;
    return bits;
}

// xnu-10002.81.5 bsd/kern/syscalls.master 306..308 and
// bsd/pthread/pthread_shims.c forward these five arguments to libpthread-519
// kern/kern_synch.c __psynch_rw_lock and _psynch_rw_unlock.
bool Kernel::psynch_rwlock(Cpu& c, int64_t syscall) {
    const uint64_t address = c.x(0);
    const uint32_t l = uint32_t(c.x(1)), u = uint32_t(c.x(2)), state = uint32_t(c.x(3));
    if (c.x(4) & 0x10) { // synch_internal.h PTHRW_KERN_PROCESS_SHARED
        c.fault("psynch rwlock shared VM object lookup is not implemented", c.pc() - 4, address);
        return true;
    }
    auto reply = [&](uint32_t value, bool error = false) {
        c.set_x(0, value);
        c.set_pstate(error ? c.pstate() | (1u << 29) : c.pstate() & ~(1u << 29));
        return true;
    };
    std::unique_lock lock(mutex_);
    // kern_synch.c ksyn_wqrelease / psynch_wq_cleanup keep an idle queue for
    // KSYN_CLEANUP_DEADLINE seconds. Reclaim on kernel entry in this process.
    const auto now = std::chrono::steady_clock::now();
    constexpr auto grace = std::chrono::seconds(10);
    if (now >= next_rw_cleanup_) {
        std::erase_if(rw_queues_, [&](const auto& entry) {
            const auto& queue = entry.second;
            return queue.waiters.empty() && !queue.missing && now - queue.last_used >= grace;
        });
        next_rw_cleanup_ = now + grace;
    }
    auto& q = rw_queues_[address];
    q.last_used = now;
    if ((l & reset_bit) && !q.init_seen) { // _ksyn_check_init / CLEAR_REINIT_BITS
        q.init_seen = true;
        q.overlap = false;
        q.previous_unlock = reset_bit;
        q.last_state = q.next_state = q.prepost_state = state_init;
        q.missing = 0;
    }
    const uint32_t sequence = l & mask;
    if (syscall == 308) {
        if (q.previous_unlock != reset_bit && earlier(u, q.previous_unlock)) return reply(0);
        // find_diff / find_seq_till: count waiters whose tickets have arrived.
        const uint32_t released = u & mask;
        const uint32_t needed = (earlier(l, u) ? released - sequence : sequence - released) / step;
        const uint32_t present = uint32_t(std::count_if(q.waiters.begin(), q.waiters.end(),
            [&](auto* w) { return !earlier(sequence, w->sequence); }));
        if (!present || present < needed) {
            if ((q.prepost_state & state_init) || !earlier(state, q.prepost_state)) {
                q.missing = needed - present;
                q.prepost_limit = sequence;
                q.prepost_state = state;
                return reply(l);
            }
            return reply(0);
        }
        if (l & reset_bit) q.init_seen = false;
        const uint32_t update = q.grant(state);
        cv_.notify_all();
        return reply(update);
    }
    const bool writer = syscall == 307;
    // _kwq_handle_overlap admits a reader arriving during an all-reader grant.
    if (!writer && q.overlap && !(state & saved_writer) && !(l & writer_bit) &&
        (!earlier(q.next_state, state) || !earlier(q.last_state, state))) {
        q.next_state += step;
        return reply(step | (q.next_state & ~mask) | overlap_bit);
    }
    RwQueue::Waiter waiter{sequence, writer};
    auto pos = std::find_if(q.waiters.begin(), q.waiters.end(),
        [&](auto* w) { return !earlier(w->sequence, sequence); });
    if (pos != q.waiters.end() && (*pos)->sequence == sequence) return reply(16, true); // ksyn_queue_insert: EBUSY
    q.waiters.insert(pos, &waiter);
    // _kwq_handle_preposted_wakeup: the final missing ticket triggers the
    // stored unlock, including the calling thread in the choice of grantees.
    if (q.missing && !earlier(q.prepost_limit, sequence) && --q.missing == 0) {
        q.init_seen = false;
        q.grant(q.prepost_state);
        cv_.notify_all();
    }
    cv_.wait(lock, [&] { return waiter.grant || c.proc.exiting.load(); });
    if (waiter.grant) return reply(waiter.grant);
    q.waiters.remove(&waiter);
    return reply(4, true); // psynch_rw_{rd,wr}continue: interrupted wait -> EINTR
}
} // namespace ipa
