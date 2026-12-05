#include "guest_process.h"
#include <algorithm>
#include <chrono>

namespace ipa {
namespace {
// libpthread-519 kern/synch_internal.h: PTHRW_COUNT_MASK, PTHRW_INC,
// PTH_RWS_CV_CBIT/PBIT and is_seqlower, including sequence wraparound.
constexpr uint32_t mask = 0xffffff00, step = 0x100, cleared = 1, preposted = 2;
bool before(uint32_t a, uint32_t b) {
    a &= mask;
    b &= mask;
    return a < b ? b - a < mask / 2 : a - b > mask / 2;
}
}

auto Kernel::ConditionQueue::position(uint32_t sequence) -> std::list<Entry>::iterator {
    return std::find_if(entries.begin(), entries.end(), [&](const Entry& e) { return !before(e.sequence, sequence); });
}

// libpthread-519 kern/kern_synch.c: UPDATE_CVKWQ and ksyn_cvupdate_fixup.
void Kernel::ConditionQueue::update(uint32_t l, uint32_t s, bool fresh) {
    if (fresh || before(latest, l)) latest = l & mask;
    if (fresh || ((s & cleared) && before(served, s))) served = s & mask;
}

uint32_t Kernel::ConditionQueue::finish(uint32_t increment) {
    served += increment;
    if (served == latest) {
        entries.remove_if([&](const Entry& e) { return !e.awakened && !before(latest, e.sequence); });
        return increment | cleared;
    }
    if (!entries.empty() && std::none_of(entries.begin(), entries.end(), [](auto& e) { return e.awakened; }))
        return increment | preposted;
    return increment;
}

// ksyn_handle_cvbroad retains a broadcast marker for threads which incremented
// their L generation in userspace but have yet to enter the syscall.
uint32_t Kernel::ConditionQueue::broadcast(uint32_t upto) {
    uint32_t count = 0;
    auto it = entries.begin();
    while (it != entries.end() && !before(upto, it->sequence)) {
        if (it->awakened) {
            *it->awakened = true;
            count += step;
        }
        it = entries.erase(it);
    }
    if (latest != served) entries.insert(it, Entry{upto, nullptr, 0});
    return count;
}

// ksyn_queue_find_signalseq and _ksyn_cvsignal_any prefer an exact or later
// eligible waiter. Waking an older generation converts the signal to a broadcast.
uint32_t Kernel::ConditionQueue::signal(uint32_t first, uint32_t upto, uint64_t thread) {
    if (latest == served) return 0;
    if (thread) {
        // _ksyn_cvsignal_thread broadens the signal if the targeted waiter
        // already moved off this condition, or its generation is out of range.
        auto match = std::find_if(entries.begin(), entries.end(), [&](const Entry& e) { return e.thread == thread; });
        if (match == entries.end()) return broadcast(upto);
        const auto seq = match->sequence;
        *match->awakened = true;
        entries.erase(match);
        if (before(seq, first) || before(upto, seq)) return broadcast(upto);
        return step;
    }
    bool older = false;
    auto it = entries.begin();
    for (; it != entries.end(); ++it) {
        if (!it->awakened) {
            if (before(it->sequence, upto)) continue;
            if (it->sequence == upto || !it->preposts) {
                if (it->preposts) ++it->preposts;
                return 0;
            }
            break;
        }
        if (before(upto, it->sequence)) break;
        if (before(it->sequence, first)) { older = true; continue; }
        *it->awakened = true;
        entries.erase(it);
        return step;
    }
    if (older) return broadcast(upto);
    entries.insert(it, Entry{upto, nullptr, 1});
    return 0;
}

bool Kernel::psynch_condition(Cpu& c, int64_t number) {
    // xnu-10002.81.5 bsd/kern/syscalls.master 303-305 and 312;
    // bsd/pthread/pthread_shims.c delegates to libpthread-519 kern/kern_synch.c
    // _psynch_cv{wait,signal,broad,clrprepost}. All state below is process-private.
    const bool wait = number == 305, broad = number == 303, clear = number == 312;
    const auto flags = uint32_t(c.x(wait ? 5 : broad ? 3 : clear ? 6 : 7));
    auto reply = [&](uint32_t value, bool error = false) {
        c.set_x(0, value);
        c.set_pstate(error ? c.pstate() | (1u << 29) : c.pstate() & ~(1u << 29));
        return true;
    };
    const auto addr = c.x(0);
    if ((flags & 0x30) == 0x10) {
        c.fault("psynch condition shared VM object lookup is not implemented", c.pc() - 4, addr);
        return true;
    }
    std::unique_lock lock(mutex_);
    if (clear) {
        // _psynch_cvclrprepost is also used by first-fit pthread mutex destroy.
        if (flags & 0x2000) {
            auto it = mutex_queues_.find(addr);
            if (it != mutex_queues_.end() && (flags & 0x1c0) == 0x80 && !before(uint32_t(c.x(1)), it->second.expected)) {
                it->second.preposts = 0;
                if (it->second.waiters.empty()) mutex_queues_.erase(it);
            }
        } else {
            auto it = conditions_.find(addr);
            if (it != conditions_.end()) {
                it->second->entries.remove_if([&](const auto& e) { return !e.awakened && !before(uint32_t(c.x(5)), e.sequence); });
                if (it->second->entries.empty() && it->second->latest == it->second->served) conditions_.erase(it);
            }
        }
        return reply(0);
    }
    const uint32_t l = uint32_t(c.x(1)) & mask, s = uint32_t(c.x(1) >> 32);
    const uint32_t first = (uint32_t(broad ? c.x(2) >> 32 : c.x(2)) & mask) + step;
    if (broad && (uint32_t(c.x(2)) >> 8) > Process::kMaxCpus) return reply(16, true); // task thread limit
    const auto target = number == 304 ? uint32_t(c.x(3)) : 0;
    uint64_t target_thread = 0;
    if (wait ? !before(s, l) : (before(l, s) || (!target && before(l, first)))) return reply(22, true);
    if (target) {
        auto* t = entry(target);
        if (!t || !t->send_refs || !t->port || !t->port->active || t->port->kind != PortKind::Thread) return reply(3, true);
        target_thread = t->port->object;
    }
    auto [it, fresh] = conditions_.try_emplace(addr);
    if (fresh) it->second = std::make_shared<ConditionQueue>();
    auto q = it->second;
    q->update(l, s, fresh);
    auto finish = [&](uint32_t increment, uint32_t error = 0) {
        const auto result = q->finish(increment);
        if ((result & cleared) && q->entries.empty()) conditions_.erase(addr);
        cv_.notify_all();
        // psynch_cvcontinue reports timeout/interruption plus ECVCLEARED or
        // ECVPREPOST (libpthread-519 kern/kern_internal.h) in errno.
        return error ? reply(error | ((result & (cleared | preposted)) << 8), true) : reply(result);
    };
    if (!wait) return finish(broad ? q->broadcast(l) : q->signal(first, l, target_thread));
    if (c.x(3)) {
        const auto next = uint32_t(c.x(4) >> 32) + step;
        drop_mutex_locked(c.x(3), next, (flags & 0x1c0) == 0x80);
    }
    auto pos = q->position(l);
    if (pos != q->entries.end() && !pos->awakened) {
        uint32_t granted = step;
        if (pos->preposts) {
            if (pos->sequence != l) granted += q->broadcast(pos->sequence);
            else if (--pos->preposts == 0) q->entries.erase(pos);
        }
        return finish(granted);
    }
    if (pos != q->entries.end() && pos->sequence == l) return reply(16, true);
    bool awakened = false;
    const auto token = q->entries.insert(pos, ConditionQueue::Entry{l, &awakened, 0, c.thread.pthread_self()});
    // _psynch_cvwait calls __pthread_testcancel(0). An interrupted wait goes
    // through psynch_cvcontinue, which advances S before returning EINTR.
    auto interrupted = [&] { return c.thread.cancellation_requested() || c.proc.exiting.load(); };
    auto ready = [&] { return awakened || interrupted(); };
    const uint64_t seconds = c.x(6), nanos = uint32_t(c.x(7)) & 0x3fffffff;
    if (seconds || nanos) {
        using namespace std::chrono;
        const auto now = steady_clock::now();
        const uint64_t max = duration_cast<nanoseconds>(steady_clock::time_point::max() - now).count();
        const auto interval = seconds > (max - nanos) / 1000000000 ? max : seconds * 1000000000 + nanos;
        cv_.wait_until(lock, now + nanoseconds(interval), ready);
    } else cv_.wait(lock, ready);
    if (awakened) return reply(0); // signal/broadcast owns the S-word increment
    q->entries.erase(token);
    return finish(step, interrupted() ? 4 : 60); // EINTR / ETIMEDOUT, bsd/sys/errno.h
}
}
