#include "guest_process.h"
#include "layout.h"
#include <algorithm>
#include <bit>
#include <numeric>

namespace ipa {
namespace {
// libpthread-519 kern/kern_support.c workq_kevent, WQ_KEVENT_LIST_LEN.
constexpr int stack_event_slots = 16;
unsigned cooperative_bucket(unsigned tier) {
    // xnu-10002.81.5 pthread_workqueue.c::_wq_bucket folds maintenance
    // and background together. Default through interactive have distinct slots.
    return std::max(tier, 2u) - 2;
}
uint32_t qos_class(uint32_t priority) {
    // xnu-10002.81.5 bsd/pthread/priority_private.h _pthread_priority_thread_qos.
    const uint32_t classes = (priority >> 8) & 63;
    return classes && !(priority & 0x22000000) ? std::countr_zero(classes) + 1 : 0;
}
// xnu-10002.81.5 bsd/sys/signal.h workq_threadmask,
// pthread_workqueue.c workq_thread_return and kern_fork.c uthread_alloc.
constexpr uint32_t worker_sigmask() {
    uint32_t allowed = 0;
    for (unsigned sig : {4,5,7,8,9,10,11,12,13,17,27}) allowed |= 1u << (sig - 1);
    return ~allowed;
}
}

// xnu-10002.81.5 kern_event.c kqworkloop_update_threads_qos /
// kqueue_threadreq_{bind,unbind}: one outstanding thread request per loop.
// Coalesce changes while the callback owns it and redrive on return.
unsigned Kqueue::bucket_for(uint32_t priority) {
    // xnu-10002.81.5 kern_event.c knote_reset_priority: unspecified on
    // a workqueue selects the manager bucket (KQWQ_QOS_MANAGER).
    const unsigned qos = qos_class(priority);
    return qos ? qos : 7;
}

bool Kernel::redrive_workq() {
    if (!workq_events_) return true;
    for (unsigned bucket = 1; bucket < workq_events_->bound_buckets.size(); ++bucket)
        if (!redrive_workloop(process_, 0, *workq_events_, bucket)) return false;
    return true;
}

bool Kernel::cooperative_allowed(unsigned tier) const {
    // pthread_workqueue.c::workq_cooperative_allowance, default pool width is
    // ml_wait_max_cpus(). At saturation a vacant bucket still admits a worker.
    const auto bucket = cooperative_bucket(tier);
    const auto at_or_above = std::accumulate(cooperative_scheduled_.begin() + bucket,
                                             cooperative_scheduled_.end(), 0u);
    return !cooperative_scheduled_[bucket] || at_or_above < std::clamp(std::thread::hardware_concurrency(), 1u, 8u);
}

std::deque<Kernel::WorkRequest>::iterator Kernel::next_workqueue_request() {
    // pthread_workqueue.c workq_select_threadreq_or_park_and_unlock. The
    // virtual pool limits constrained parallelism to its logical CPU count.
    const unsigned limit = std::clamp(std::thread::hardware_concurrency(), 1u, 8u);
    auto best = workqueue_requests_.end();
    for (auto it = workqueue_requests_.begin(); it != workqueue_requests_.end(); ++it) {
        if (it->cooperative) {
            if (!cooperative_allowed(qos_class(it->priority))) continue;
        } else if (!(it->priority & 0x80000000) && it->bucket != 7 && workqueue_constrained_ >= limit) continue;
        if (best == workqueue_requests_.end() || qos_class(it->priority) > qos_class(best->priority)) best = it;
    }
    return best;
}

// xnu-10002.81.5 osfmk/kern/thread_policy.c: calculate_requested_qos_override
// takes the highest resource tier. thread_policy_update_internal applies it
// only to a thread that has opted into QoS and clears the relative priority
// when the effective tier differs from the requested tier.
uint32_t GuestThread::effective_priority() const {
    if (time_constraint) return 97; // xnu-10002.81.5 kern/sched.h BASEPRI_RTQUEUES
    const uint32_t requested = qos_class(pthread_priority);
    uint32_t tier = requested;
    if (requested) for (const auto& [_, record] : explicit_qos) tier = std::max(tier, record.tier);
    if (requested) for (const auto& [_, override_tier] : workloop_qos) tier = std::max(tier, override_tier);
    // pthread_workqueue.c workq_pri_override: a workqueue thread's dispatch
    // override raises its effective bucket.
    if (workqueue_thread) tier = std::max(tier, dispatch_qos_override);
    // xnu-10002.81.5 kern/thread_policy.c::thread_recompute_priority and
    // thread_qos_scaled_relative_priority. iOS clamps ordinary user tasks
    // to [MAXPRI_THROTTLE, MAXPRI_USER] (kern/sched.h).
    if (!tier) return std::clamp(int64_t{31} + importance, int64_t{4}, int64_t{63});
    constexpr int base[] = {0, 4, 4, 20, 31, 37, 46};
    const int lower = tier <= 2 ? 0 : base[tier - 1];
    const int relative = tier > requested ? 0 : int(int8_t(pthread_priority & 255)) + 1;
    return std::max(4, base[tier] - ((base[tier] - lower) * std::max(0, -relative) >> 4));
}

int Kernel::change_explicit_qos(Cpu& c, bool start) {
    // xnu-10002.81.5 bsd/pthread/pthread_workqueue.c::bsdthread_ctl,
    // bsdthread_{add,remove}_explicit_override and osfmk/kern/thread_policy.c
    // proc_thread_qos_{add,remove}_override_internal. The default fine-grained
    // mode coalesces mutex overrides only; explicit overrides retain their keys.
    const uint32_t tier = qos_class(uint32_t(c.x(2)));
    if ((start && !tier) || (!start && c.x(3))) return 22;
    std::lock_guard lock(mutex_);
    auto* right = entry(uint32_t(c.x(1)));
    if (!right || !right->send_refs || !right->port || !right->port->active ||
        right->port->kind != PortKind::Thread) return 3;
    auto target = right->port->thread_object.lock();
    if (!target || target != c.proc.find_thread(right->port->object)) return 3;
    const uint64_t resource = start ? c.x(3) : c.x(2);
    auto& records = target->explicit_qos;
    if (start) {
        auto& record = records[resource];
        ++record.references;
        record.tier = std::max(record.tier, tier);
    } else {
        // A wildcard decrements every matching explicit record once. An
        // exhausted record disappears; removing an absent record succeeds.
        for (auto it = records.begin(); it != records.end();) {
            if (resource != UINT64_MAX && it->first != resource) { ++it; continue; }
            if (--it->second.references == 0) it = records.erase(it); else ++it;
            if (resource != UINT64_MAX) break;
        }
    }
    return 0;
}

int Kernel::dispatch_qos_override(Cpu& c, bool reset) {
    // xnu-10002.81.5 bsd/pthread/pthread_workqueue.c
    // workq_thread_add_dispatch_override (BSDTHREAD_CTL_QOS_OVERRIDE_DISPATCH,
    // thread port, priority, ulock address) and
    // workq_thread_reset_dispatch_override (BSDTHREAD_CTL_QOS_OVERRIDE_RESET,
    // current thread). Only workqueue threads carry this override.
    std::lock_guard lock(mutex_);
    if (reset) {
        if (!c.thread.workqueue_thread) return 1; // EPERM
        c.thread.dispatch_qos_override = 0;
        return 0;
    }
    const uint32_t tier = qos_class(uint32_t(c.x(2)));
    if (!tier) return 22; // EINVAL
    const uint32_t name = uint32_t(c.x(1));
    auto* right = entry(name);
    if (!right || !right->send_refs || !right->port || !right->port->active ||
        right->port->kind != PortKind::Thread) return 3; // ESRCH
    auto target = right->port->thread_object.lock();
    if (!target || target != c.proc.find_thread(right->port->object)) return 3;
    if (!target->workqueue_thread) return 1; // EPERM
    if (const uint64_t ulock = c.x(3)) {
        // sys/ulock.h ulock_owner_value_to_port_name: the low two bits are
        // flags. A drainer that no longer owns the lock is left unchanged;
        // a failed copyin applies the override.
        uint32_t value = 0;
        if (c.proc.mem.read(ulock, &value, sizeof value) && (value | 3u) != name) return 0;
    }
    target->dispatch_qos_override = std::max(target->dispatch_qos_override, tier);
    return 0;
}

int Kernel::workloop_ctl(Cpu& c) {
    // xnu-10002.81.5 bsd/kern/kern_event.c kqueue_workloop_ctl(_internal),
    // bsd/pthread/workqueue_syscalls.h struct kqueue_workloop_params (packed,
    // 32 bytes). The version must equal sz; KQ_WORKLOOP_CREATE validates the
    // requested scheduling (pri 1..63, TIMESHARE/RR/FIFO = 1/2/4, cpu percent
    // 1..100 with refill 1..0xffffff) and creates a workloop that must not
    // exist; KQ_WORKLOOP_DESTROY drops the creation reference once. Other
    // commands fall through the switch and return 0. The scheduling
    // parameters are recorded; the host scheduler does not apply them.
    const uint64_t cmd = c.x(0), addr = c.x(2), sz = c.x(3);
    if (sz < 4) return 22;
    uint8_t raw[32]{};
    if (!c.proc.mem.read(addr, raw, std::min<uint64_t>(sz, sizeof raw))) return 14;
    int32_t version, flags, pri, pol, percent, refill;
    uint64_t id;
    std::memcpy(&version, raw, 4); std::memcpy(&flags, raw + 4, 4); std::memcpy(&id, raw + 8, 8);
    std::memcpy(&pri, raw + 16, 4); std::memcpy(&pol, raw + 20, 4);
    std::memcpy(&percent, raw + 24, 4); std::memcpy(&refill, raw + 28, 4);
    if (uint64_t(int64_t(version)) != sz) return 22;
    std::lock_guard lock(mutex_);
    if (cmd == 1) {
        if (!flags) return 22;
        if ((flags & 1) && (pri < 1 || pri > 63)) return 22;
        if ((flags & 2) && pol != 1 && pol != 2 && pol != 4) return 22;
        if ((flags & 4) && (percent <= 0 || percent > 100 || refill <= 0 || refill > 0x00ffffff)) return 22;
        if (workloops_.contains(id)) return 17; // KEVENT_FLAG_DYNAMIC_KQ_MUST_NOT_EXIST
        auto q = std::make_shared<Kqueue>();
        q->params = Kqueue::Params{flags, pri, pol, percent, refill};
        workloops_[id] = std::move(q);
        return 0;
    }
    if (cmd == 2) {
        auto it = workloops_.find(id);
        if (it == workloops_.end()) return 2; // MUST_EXIST: ENOENT
        auto& q = *it->second;
        if (!q.params_live()) return 22;
        q.params->released = true;
        if (q.notes.empty() && !q.bound_thread) workloops_.erase(it);
        return 0;
    }
    return 0;
}

int Kernel::set_self_voucher(Cpu& c, uint32_t name) {
    // xnu-10002.81.5 kern/thread.c thread_set_voucher_name and
    // ipc/ipc_voucher.c convert_port_name_to_voucher. In bsdthread_set_self
    // any lookup failure maps to ENOENT, preserving the previous voucher.
    std::lock_guard lock(mutex_);
    if (!name) { c.thread.voucher.reset(); return 0; }
    auto e = entry(name);
    if (!e || !e->send_refs || !e->port || !e->port->active || e->port->kind != PortKind::Voucher)
        return 2; // ENOENT
    c.thread.voucher = e->port;
    return 0;
}

int Kernel::unbind_workqueue_event(Cpu& c) {
    // xnu-10002.81.5 pthread_workqueue.c::bsdthread_set_self and
    // kern_event.c::kqueue_threadreq_unbind. Only a non-manager kqworkq
    // servicer may unbind here; dynamic workloops use their return path.
    std::lock_guard lock(mutex_);
    auto& th = c.thread;
    if (!th.workqueue_thread || th.bound_bucket == 7) return 22;
    if (!th.bound_bucket && !th.bound_workloop) return 37;
    if (th.bound_workloop) return 22;
    const auto bucket = th.bound_bucket;
    if (!workq_events_ || workq_events_->bound_buckets[bucket] != th.bound_event_thread) {
        c.fault("workqueue event binding ownership mismatch", c.pc()-4, 0);
        return 22;
    }
    workq_events_->bound_buckets[bucket] = th.bound_bucket = 0;
    th.bound_event_thread = 0;
    refresh_event_notes(*workq_events_);
    if (!redrive_workq()) c.fault("workqueue event unbind could not redrive pending events", c.pc()-4, 0);
    return 0;
}

int Kernel::set_self_qos(Cpu& c, uint32_t priority) {
    // xnu-10002.81.5 bsd/pthread/pthread_workqueue.c bsdthread_set_self,
    // _pthread_priority_to_policy and bsd/pthread/priority_private.h.
    const auto tier = qos_class(priority);
    const int relative = int8_t(priority) + 1;
    const bool has_override = (priority & 0x00800000) && (priority & 0x003fc000);
    if (!tier || relative > 0 || relative < -15 || has_override) return 22;
    std::lock_guard lock(mutex_);
    auto& th = c.thread;
    if (!th.workqueue_thread && !qos_class(th.pthread_priority)) return 1; // EPERM, opted out
    if (th.workqueue_thread) {
        // bsdthread_set_self permits cooperative -> cooperative only.
        if (th.bound_bucket == 7 || bool(priority & 0x08000000) != th.workqueue_cooperative) return 22;
        const bool overcommit = (priority & 0x80000000) != 0;
        if (th.workqueue_cooperative) {
            --cooperative_scheduled_[cooperative_bucket(qos_class(th.pthread_priority))];
            ++cooperative_scheduled_[cooperative_bucket(tier)];
            cv_.notify_all();
        } else if (overcommit != th.workqueue_overcommit) {
            if (overcommit) --workqueue_constrained_; else ++workqueue_constrained_;
            th.workqueue_overcommit = overcommit;
            if (overcommit && workqueue_busy_ == workqueue_workers_ &&
                workqueue_workers_ < Process::kMaxCpus - 1 && next_workqueue_request() != workqueue_requests_.end())
                add_workqueue_worker(c.proc);
            cv_.notify_all();
        }
    }
    // Canonical requested policy feeds the Mach and ulock waiter ordering.
    th.pthread_priority = (1u << (tier + 7)) | (priority & 0xff);
    return 0;
}

bool Kernel::redrive_workloop(Process& p, uint64_t id, Kqueue& q, unsigned bucket) {
    if (!bucket && q.owner) {
        // kern_event.c::kqworkloop_override / kqworkloop_update_threads_qos:
        // an owner receives the maximum request and pending knote tier.
        // An unbound owned loop does not provision another servicer.
        uint32_t tier = 0;
        for (const auto& note : q.notes) {
            const bool thread_request_note = note.event.filter == -17 && (note.event.fflags & 1);
            if (thread_request_note || (note.active && !note.disabled))
                tier = std::max(tier, qos_class(uint32_t(note.event.qos)));
        }
        if (tier) q.owner->workloop_qos[id] = tier;
        else q.owner->workloop_qos.erase(id);
        std::erase_if(workqueue_requests_, [id](const WorkRequest& r) { return r.workloop == id && !r.bucket; });
        return true;
    }
    if (bucket ? q.bound_buckets[bucket] : q.bound_thread) return true;
    uint32_t priority = 0;
    for (const auto& note : q.notes) {
        if (!note.active || note.disabled || (bucket && Kqueue::bucket_for(note.event.qos) != bucket)) continue;
        // kern_event.c kqworkq_alloc: non-manager bucket requests overcommit.
        uint32_t pri = uint32_t(note.event.qos);
        if (bucket == 7) pri = event_manager_priority_;
        else if (bucket) pri |= 0x80000000;
        priority = std::max(priority, pri);
    }
    auto it = std::find_if(workqueue_requests_.begin(), workqueue_requests_.end(),
                           [&](const WorkRequest& r) { return r.workloop == id && r.bucket == bucket; });
    if (!priority) {
        if (it != workqueue_requests_.end()) workqueue_requests_.erase(it);
        return true;
    }
    if (!workqueue_open) return false;
    if (it != workqueue_requests_.end()) it->priority = priority;
    else {
        if (workqueue_workers_ < workqueue_busy_ + workqueue_requests_.size() + 1 &&
            workqueue_workers_ < Process::kMaxCpus - 1 && !add_workqueue_worker(p) && !workqueue_workers_)
            return false;
        workqueue_requests_.push_back({priority, id, bucket});
    }
    cv_.notify_all();
    return true;
}

int Kernel::workq_stack_events(const std::shared_ptr<Kqueue>& q, uint64_t id, unsigned bucket,
                              uint64_t user, Cpu* returning, uint64_t& sp, int& count) {
    // libpthread-519 kern/kern_support.c workq_kevent and xnu-10002.81.5
    // kern_event.c kevent_internal: stack data grows down, just below
    // the output array and (for a workloop) its kqueue_id_t.
    std::array<Kevent, stack_event_slots> batch{};
    const auto events = user - sizeof(batch);
    EventData data{events - 32768, 32768 - (id ? sizeof(id) : 0), true};
    if (id && !process_.mem.store<uint64_t>(events - sizeof(id), id)) return 14;
    count = 0;
    if (returning) {
        int err = apply_changes(*returning, q, id, bool(id), bool(bucket), returning->x(1),
                                int32_t(returning->x(2)), events, stack_event_slots, count);
        if (err) return err;
    }
    // kern_event.c::kqworkloop_begin_processing: a parking servicer
    // yields the loop while another thread owns it.
    if (!count && !(returning && id && q->owner)) {
        count = collect_events(*q, batch.data(), stack_event_slots, data, bucket);
        if (count && !process_.mem.write(events, batch.data(), size_t(count) * sizeof(Kevent))) return 14;
    }
    sp = (data.address + data.remaining) & ~uint64_t(15);
    return 0;
}

bool Kernel::add_workqueue_worker(Process& p) {
    // libpthread-519 kern/kern_support.c workq_create_threadstack,
    // workq_thread_allocsize, workq_thread_get_addrs and workq_setup_thread.
    constexpr uint64_t guard = GuestMemory::kPage, stack = 512 * 1024, offset = 12 * 1024;
    const auto size = guard + stack + GuestMemory::page_ceil(offset + pthread_reg.pthread_size);
    const auto base = p.mem.map_anywhere(size, layout::kStackBase, GuestMemory::kPage, GuestMemory::kAddressLimit,
                                         kProtRead | kProtWrite, "workqueue stack");
    if (!base) return false;
    const auto low = *base + guard, user = low + stack + offset;
    if (!p.mem.protect(*base, guard, kProtNone)) { p.mem.unmap(*base, size); return false; }
    auto child = p.attach_pthread(user);
    if (!child) { p.mem.unmap(*base, size); return false; }
    const uint32_t port = thread_port_for(child->pthread_self());
    child->workqueue_thread = true;
    child->tpidrro_el0 = pthread_reg.tsd_offset ? user + pthread_reg.tsd_offset : 0;
    ++workqueue_workers_;
    try {
        std::thread([this, child, user, low, port, base = *base, size] {
            auto& proc = child->proc;
#ifdef _WIN32
            std::optional<ProcessClock::Execution> executing(std::in_place, proc.cpu_clock);
#endif
            bool reuse = false;
            GuestThread::current = child.get();
            std::unique_lock lock(mutex_);
            while (!proc.exiting) {
                auto it = workqueue_requests_.end();
                cv_.wait_any(lock, &workqueue_requests_, [&] {
                    return proc.exiting || (it = next_workqueue_request()) != workqueue_requests_.end();
                });
                if (proc.exiting) { cv_.notify_all(); break; }
                // pthread_workqueue.c workq_select_threadreq_or_park_and_unlock,
                // workq_thread_setup_and_run. New and reused workers enter the
                // registered trampoline with a freshly initialized register state.
                const auto [priority, loop_id, bucket, cooperative] = *it;
                workqueue_requests_.erase(it);
                if (!workqueue_requests_.empty()) cv_.notify_all(); // the next idle worker
                ++workqueue_busy_;
                child->workqueue_overcommit = (priority & 0x80000000) != 0;
                child->workqueue_cooperative = cooperative;
                if (cooperative) ++cooperative_scheduled_[cooperative_bucket(qos_class(priority))];
                else if (bucket != 7 && !child->workqueue_overcommit) ++workqueue_constrained_;
                uint32_t flags = 0x44000 | qos_class(priority); // NEWSPI | PRIO_QOS
                if (reuse) flags |= 0x20000;
                if (!reuse && pthread_reg.tsd_offset) flags |= 0x200000;
                if (priority & 0x80000000) flags |= 0x10000;
                if (cooperative) flags |= 0x01000000; // workqueue_syscalls.h WQ_FLAG_THREAD_COOPERATIVE
                uint64_t events = 0, sp = user;
                int count = 0;
                std::shared_ptr<Kqueue> loop;
                if (loop_id || bucket) {
                    // libpthread-519 kern/kern_support.c workq_kevent:
                    // WQ_KEVENT_LIST_LEN slots immediately below pthread_t.
                    // kern_event.c kevent_internal stores kqueue_id_t before them.
                    loop = bucket ? workq_events_ : workloops_.at(loop_id);
                    if (bucket) loop->bound_buckets[bucket] = user;
                    else loop->bound_thread = user;
                    child->bound_bucket = bucket;
                    child->bound_workloop = loop_id;
                    child->bound_event_thread = user;
                    events = user - stack_event_slots * sizeof(Kevent);
                    if (workq_stack_events(loop, loop_id, bucket, user, nullptr, sp, count))
                        child->fault = Fault{"workloop event buffer copyout failed", events};
                    flags |= loop_id ? 0x480000 : 0x80000; // WORKLOOP | KEVENT or KEVENT
                    if (bucket == 7) flags |= 0x100000; // WQ_FLAG_THREAD_EVENT_MANAGER
                }
                child->pthread_priority = priority & 0xffffff;
                child->workqueue_returned = false;
                child->sigmask = worker_sigmask();
                lock.unlock();
                try {
                    while (!child->fault && !proc.exiting) {
                        child->workqueue_event_count = 0;
                        child->start(pthread_reg.wqthread, sp, {user, port, low, events, flags, uint64_t(count)});
                        count = child->workqueue_event_count;
                        if (!count) break;
                        // workq_thread_return: kevent returned output, and the
                        // same thread keeps ownership, port and pthread_t.
                        sp = child->workqueue_event_sp;
                        flags = (flags & ~0x200000u) | 0x20000u; // TSD already set, REUSE
                        if (bucket == 7) flags = 0x40000 | 0x20000 | 0x80000 | 0x100000;
                    }
                } catch (const std::exception& e) { child->fault = Fault{e.what(), pthread_reg.wqthread}; }
                if (child->fault) {
                    proc.record_fault(*child->fault);
                    proc.request_exit(134);
                }
                lock.lock();
                --workqueue_busy_;
                if (cooperative) --cooperative_scheduled_[cooperative_bucket(qos_class(child->pthread_priority))];
                else if (bucket != 7 && !child->workqueue_overcommit) --workqueue_constrained_;
                cv_.notify_all();
                if (bucket) {
                    // SET_SELF may have unbound this worker and scheduled a
                    // successor already. The old return must not clear it.
                    if (loop->bound_buckets[bucket] == user) loop->bound_buckets[bucket] = 0;
                    child->bound_bucket = 0;
                    child->bound_event_thread = 0;
                    refresh_event_notes(*loop);
                    if (!proc.exiting) redrive_workq();
                } else if (loop) {
                    loop->bound_thread = child->bound_workloop = 0;
                    child->bound_event_thread = 0;
                    if (loop->notes.empty() && !loop->params_live()) workloops_.erase(loop_id);
                    else if (!proc.exiting) redrive_workloop(proc, loop_id, *loop);
                }
                if (!child->workqueue_returned) break;
                // pthread_workqueue.c clears ith_voucher on park or before
                // reuse of a worker for a fresh request.
                child->voucher.reset();
                reuse = true;
            }
            --workqueue_workers_;
            port_deallocate(task_port_, port);
            lock.unlock();
            proc.mem.unmap(base, size);
#ifdef _WIN32
            executing.reset();
#endif
            proc.forget_thread(child->pthread_self());
            GuestThread::current = nullptr;
        }).detach();
    } catch (const std::system_error&) {
        --workqueue_workers_;
        port_deallocate(task_port_, port);
        // The caller owns the IPC lock. forget_thread now releases the
        // thread's exception-action rights, after dropping threads_mutex_.
        // Restore this caller-owned lock even if retirement throws.
        mutex_.unlock();
        {
            struct Relock { std::mutex& mutex; ~Relock() { mutex.lock(); } } relock{mutex_};
            p.forget_thread(child->pthread_self());
        }
        p.mem.unmap(*base, size);
        return false;
    }
    return true;
}

bool Kernel::workqueue_call(Cpu& c, int64_t syscall) {
    // xnu-10002.81.5 bsd/pthread/pthread_workqueue.c workq_open,
    // workq_kernreturn, workq_reqthreads and workq_thread_return.
    // Operation numbers and packed config: bsd/pthread/workqueue_syscalls.h.
    auto reply = [&](int err) {
        c.set_x(0, err);
        c.set_pstate(err ? c.pstate() | (1u << 29) : c.pstate() & ~(1u << 29));
        return true;
    };
    std::lock_guard lock(mutex_);
    if (!pthread_reg.registered) return reply(22);
    if (syscall == 367) { workqueue_open = true; return reply(0); }
    const uint32_t op = uint32_t(c.x(0));
    if (op == 0x80) { // pthread_workqueue.c WQOPS_SET_EVENT_MANAGER_PRIORITY
        if (!workqueue_open) return reply(22);
        uint32_t priority = uint32_t(c.x(2));
        // priority_private.h: scheduler priorities take precedence over QoS.
        // thread_policy_private.h: THREAD_QOS_MIN_TIER_IMPORTANCE is -15.
        if (priority & 0x20000000) priority &= 0x2000ffff;
        else {
            const int relative = int8_t(priority) + 1;
            if (!qos_class(priority) || relative > 0 || relative < -15) return reply(22);
            priority &= 0x00ffffff;
        }
        event_manager_priority_ = std::max(event_manager_priority_, priority);
        return reply(0);
    }
    if (op == 0x400) {
        struct { uint32_t version, flags; uint64_t serial, label; } cfg{};
        const size_t n = std::min<uint64_t>(sizeof cfg, uint64_t(int32_t(c.x(2))));
        if (n && !c.proc.mem.read(c.x(1), &cfg, n)) return reply(14);
        if (!cfg.version || cfg.flags) return reply(45);
        dispatch_serial_offset = cfg.serial;
        if (cfg.version >= 2) dispatch_label_offset = cfg.label;
        return reply(0);
    }
    if (op == 0x10) {
        dispatch_serial_offset = uint64_t(int32_t(c.x(2)));
        return reply(0);
    }
    if (op == 4 || op == 0x40 || op == 0x100) {
        if (!c.thread.workqueue_thread) return reply(22);
        const auto id = c.thread.bound_workloop;
        const auto bucket = c.thread.bound_bucket;
        if (!id && !bucket && c.x(1) && int32_t(c.x(2))) return reply(22);
        c.thread.sigmask = worker_sigmask();
        if (id || bucket) {
            auto q = bucket ? workq_events_ : workloops_.at(id);
            const uint64_t user = bucket ? q->bound_buckets[bucket] : q->bound_thread;
            int err = workq_stack_events(q, id, bucket, user, &c,
                                         c.thread.workqueue_event_sp, c.thread.workqueue_event_count);
            if (err < 0) return true; // the filter reported a fault
            if (err) return reply(err);
        }
        c.thread.workqueue_returned = !c.thread.workqueue_event_count;
        c.stop(Stop::ThreadExit);
        return true;
    }
    if (op == 0x20 || op == 0x30) {
        const auto priority = uint32_t(c.x(3)), count = uint32_t(c.x(2));
        if (!workqueue_open || !count || count > UINT16_MAX || !qos_class(priority)) return reply(22);
        if (op == 0x30 && count > 1) return reply(45);
        if (op == 0x30 && (priority & 0x80000000)) return reply(22);
        const bool cooperative = op == 0x30;
        const auto max_cpus = std::clamp(std::thread::hardware_concurrency(), 1u, 8u);
        const auto remaining = max_cpus - std::min(workqueue_constrained_, max_cpus);
        const auto limit = (cooperative || (priority & 0x80000000)) ? Process::kMaxCpus - 1 :
                           std::min<size_t>(Process::kMaxCpus - 1, workqueue_busy_ + remaining);
        const auto demand = workqueue_busy_ + workqueue_requests_.size() + count;
        if (!cooperative || cooperative_allowed(qos_class(priority))) {
            while (workqueue_workers_ < std::min<size_t>(demand, limit)) {
                if (add_workqueue_worker(c.proc)) continue;
                if (!workqueue_workers_) return reply(12);
                break;
            }
        }
        workqueue_requests_.insert(workqueue_requests_.end(), count, WorkRequest{priority, 0, 0, cooperative});
        cv_.notify_all();
        return reply(0);
    }
    c.fault("workq_kernreturn operation " + std::to_string(op) + " is not implemented", c.pc() - 4, 0);
    return true;
}
}
