#include <cstring>
#include "guest_process.h"
#include <algorithm>
#include <bit>
#include <cstdio>

namespace ipa {
namespace {
// xnu-10002.81.5 bsd/sys/event_private.h user64_kevent; kern_event.c
// kevent_legacy_copyin/copyout translate this LP64 record at the syscall
// boundary. File queues share the same internal notes and readiness logic.
struct LegacyEvent {
    uint64_t ident;
    int16_t filter;
    uint16_t flags;
    uint32_t fflags;
    int64_t data;
    uint64_t udata;
};
static_assert(sizeof(LegacyEvent) == 32);

bool write_event(GuestMemory& mem, uint64_t address, const Kevent& ev, bool legacy) {
    if (!legacy) return mem.write(address, &ev, sizeof(ev));
    const LegacyEvent compact{ev.ident,ev.filter,ev.flags,ev.fflags,ev.data,ev.udata};
    return mem.write(address, &compact, sizeof(compact));
}
// xnu-10002.81.5 bsd/sys/event.h; bsd/kern/kern_event.c
// kevent_register, filt_userattach/touch/process.
constexpr uint16_t add = 1, remove_note = 2, enable = 4, disable = 8, once = 16,
                   clear = 32, receipt = 64, dispatch = 128, specific = 256, ev_error = 0x4000;
constexpr uint32_t trigger = 0x01000000;
// xnu-10002.81.5 bsd/sys/event_private.h: EVFILT_MEMORYSTATUS_ALL_MASK
// includes six VM/limit notification bits and NOTE_MEMORYSTATUS_MSL_STATUS.
constexpr int16_t user_filter = -10, memory_filter = -14, filesystem_filter = -9;
constexpr uint32_t pressure_mask = 0x3f, msl_mask = 0xf0000000;
constexpr int unsupported = -1;
constexpr int16_t mach_port_filter = -8;
constexpr int16_t signal_filter = -6; // xnu-10002.81.5 bsd/sys/event.h EVFILT_SIGNAL
constexpr int16_t read_filter = -1; // EVFILT_READ
constexpr int16_t write_filter = -2; // EVFILT_WRITE
constexpr int16_t socket_filter = -13; // bsd/sys/event_private.h EVFILT_SOCK
constexpr int16_t vnode_filter = -4; // bsd/sys/event.h EVFILT_VNODE
constexpr uint16_t vanish = 0x200, eof = 0x8000;
// xnu-10002.81.5 bsd/sys/event.h, EVFILT_TIMER and NOTE_*.
constexpr int16_t timer_filter = -7;
constexpr uint32_t timer_absolute = 8, timer_leeway = 16, timer_critical = 0x20,
                   timer_background = 0x40, timer_continuous = 0x80, timer_mach = 0x100;

uint64_t ns_to_ticks(uint64_t ns) {
    // osfmk/arm/rtclock.c nanoseconds_to_absolutetime, 24 MHz virtual CNTVCT.
    return (ns / 125) * 3 + (ns % 125) * 3 / 125;
}

// uipc_socket.c filt_sockev_common. Winsock sockets are never suspended, and
// nothing here denies an interface or runs an adaptive timeout.
uint32_t socket_notes(const HostSocket::State& s) {
    uint32_t notes = 0x80;                  // NOTE_RESUME
    if (s.error == 54) notes |= 1;          // NOTE_CONNRESET
    if (s.read_closed) notes |= 2;          // NOTE_READCLOSED
    if (s.write_closed) notes |= 4;         // NOTE_WRITECLOSED
    if (s.error == 60) notes |= 8;          // NOTE_TIMEOUT
    if (s.error == 49) notes |= 0x10;       // NOTE_NOSRCADDR
    if (s.connected) notes |= 0x800;        // NOTE_CONNECTED
    if (s.disconnected) notes |= 0x1000;    // NOTE_DISCONNECTED
    return notes;
}

int absolute_timer(const Kevent& ev, uint64_t& deadline, uint64_t& leeway) {
    // bsd/kern/kern_event.c filt_timervalidate: absolute calendar values are
    // converted ONCE at attach/touch. Changes to wall time do not rebase them.
    const auto units = ev.fflags & (timer_mach | 7u);
    if (std::popcount(units) > 1) return 22; // EINVAL
    if (!(ev.fflags & timer_absolute) ||
        (ev.fflags & ~(timer_absolute | timer_leeway | timer_critical | timer_background |
                       timer_continuous | timer_mach | 7u)))
        return unsupported;
    deadline = uint64_t(ev.data);
    leeway = ev.fflags & timer_leeway ? ev.ext[1] : 0;
    if (units == timer_mach) return 0;
    const uint64_t multiplier = units == 1 ? 1000000000 : units == 2 ? 1000 : units == 4 ? 1 : 1000000;
    if (deadline > UINT64_MAX / multiplier || leeway > UINT64_MAX / multiplier) return 34; // ERANGE
    leeway = ns_to_ticks(leeway * multiplier);
    const auto wall = std::chrono::duration_cast<std::chrono::nanoseconds>(
        std::chrono::system_clock::now().time_since_epoch()).count();
    const uint64_t ns = deadline * multiplier;
    deadline = ns > uint64_t(wall) ? Cpu::counter_ticks() + ns_to_ticks(ns - uint64_t(wall)) : 0;
    return 0;
}
// xnu-10002.81.5 bsd/sys/event_private.h: EVFILT_WORKLOOP, NOTE_WL_*.
constexpr int16_t workloop_filter = -17;
constexpr uint32_t thread_request = 1, update_qos = 0x10, end_ownership = 0x20, ignore_stale = 0x100;
constexpr uint32_t sync_wait = 4, sync_wake = 8, sync_ipc = 0x80000000;
}

int Kernel::change_note(Cpu& c, Kqueue& q, Kevent& ev, uint64_t id, bool dynamic, bool automatic_delivery,
                        std::shared_ptr<Kqueue::SyncWait>& wait) {
    const bool soft_delete = dynamic && (ev.flags & (add | remove_note)) == (add | remove_note);
    if (ev.filter >= 0 || ev.filter < -17) return 22;
    if ((ev.flags & vanish) && (ev.flags & (add | dispatch | specific)) != (add | dispatch | specific)) return 22;
    if ((ev.filter != user_filter && ev.filter != memory_filter && ev.filter != mach_port_filter &&
         ev.filter != timer_filter && ev.filter != workloop_filter && ev.filter != signal_filter &&
         ev.filter != filesystem_filter && ev.filter != read_filter && ev.filter != write_filter && ev.filter != vnode_filter && ev.filter != socket_filter) ||
        (ev.flags & ~(0x1ff | (ev.filter == mach_port_filter || ev.filter == read_filter ||
                              ev.filter == write_filter || ev.filter == vnode_filter || ev.filter == socket_filter ? vanish : 0))))
        return unsupported;
    if (ev.flags & remove_note) ev.flags &= ~add;
    if (ev.flags & disable) ev.flags &= ~enable;
    if (ev.filter == read_filter || ev.filter == write_filter || ev.filter == vnode_filter || ev.filter == socket_filter) refresh_event_notes(q);
    auto it = std::find_if(q.notes.begin(), q.notes.end(), [&](const auto& note) {
        const auto& old = note.event;
        return old.filter == ev.filter && old.ident == ev.ident && ((old.flags ^ ev.flags) & specific) == 0 &&
               (!(ev.flags & specific) || old.udata == ev.udata);
    });
    if (dynamic && !(ev.flags & (disable | remove_note))) {
        const auto pri = uint32_t(it == q.notes.end() ? ev.qos : it->event.qos);
        if (!(pri & 0x3f00) || (pri & 0x22000000)) return 34; // ERANGE
    }
    if (ev.filter == workloop_filter) {
        // kern_event.c filt_wlattach/validate_kev_flags/touch/allow_drop.
        constexpr uint32_t discover_owner = 0x80; // event_private.h NOTE_WL_DISCOVER_OWNER
        if (!dynamic) return 45; // ENOTSUP
        const auto command = ev.fflags & 0x8000000f; // NOTE_WL_COMMANDS_MASK
        if (command == sync_ipc) {
            // kern_event.c NOTE_WL_SYNC_IPC: filt_wlvalidate_kev_flags (attach
            // needs EV_DISABLE and no UPDATE_QOS/DISCOVER_OWNER; touch keeps
            // the command and cannot EV_ENABLE), filt_wlupdate_sync_ipc (the
            // ESTALE debounce on EV_EXTIDX_WL_ADDR/VALUE/MASK) and
            // filt_wlattach_sync_ipc. The knote only redirects a turnstile
            // push; it never delivers an event. The push itself (priority
            // inheritance) is not modeled by this scheduler.
            constexpr uint32_t discover_owner = 0x80;
            const bool exists = it != q.notes.end();
            if ((ev.fflags & ~(sync_ipc | ignore_stale | update_qos | discover_owner)) ||
                (ev.flags & ~(add | enable | disable | remove_note | receipt))) return unsupported;
            if (!exists && !(ev.flags & add)) return soft_delete ? 0 : 2;
            if (exists && !it->sync_ipc) return 22;
            if (!exists && (!(ev.flags & disable) || (ev.fflags & (update_qos | discover_owner)))) return 22;
            if ((ev.flags & (enable | remove_note)) == enable) return 22;
            if (const auto address = ev.ext[1]) {
                if (address >= GuestMemory::kAddressLimit || address < GuestMemory::kPage) return 14;
                if (address & 7) return 22;
                const auto observed = process_.mem.read_atomic(address, 8);
                if (!observed) return 14;
                const bool stale = ((ev.ext[3] ^ *observed) & ev.ext[2]) != 0;
                ev.ext[3] = *observed;
                if (stale && !(ev.flags & remove_note)) return ev.fflags & ignore_stale ? 0 : 70;
            }
            if (ev.flags & remove_note) { // filt_wldetach_sync_ipc
                q.notes.erase(it);
                return 0;
            }
            if (!exists) {
                // filt_wlattach_sync_ipc: the ident names a receive right that
                // is not a special reply port, or a send-once right to a special
                // reply port; anything else is ENOENT. A port with no sync link
                // (PORT_SYNC_LINK_ANY) cannot start a chain: ENOENT. A receive
                // right is linked while a workloop EVFILT_MACHPORT knote
                // (PORT_SYNC_LINK_WORKLOOP_KNOTE) watches it; a special reply
                // port is linked by the sync send that used it.
                auto* right = entry(uint32_t(ev.ident));
                if (!right || !right->port) return 2;
                bool linked = false;
                if (right->receive && !right->port->special_reply) {
                    for (const auto& [_, loop] : workloops_)
                        for (const auto& note : loop->notes)
                            if (note.event.filter == mach_port_filter && note.event.ident == ev.ident) linked = true;
                } else if (right->send_once && right->port->special_reply) {
                    linked = true;
                }
                if (!linked) return 2; // ENOENT
                it = q.notes.insert(q.notes.end(), {ev, false, true});
                it->sync_ipc = true;
            }
            it->event.fflags = ev.fflags;
            std::copy_n(ev.ext, 4, it->event.ext);
            return 0;
        }
        const bool sync = command == sync_wait || command == sync_wake;
        if ((!sync && command != thread_request) ||
            (ev.fflags & ~(thread_request | sync_wait | sync_wake | update_qos | end_ownership | discover_owner | ignore_stale)) ||
            (ev.flags & ~(add | enable | disable | remove_note | receipt | clear))) return unsupported;
        const bool exists = it != q.notes.end();
        if (!exists && !(ev.flags & add)) return soft_delete ? 0 : 2;
        if ((ev.flags & remove_note) && (ev.fflags & discover_owner)) return 22;
        if ((sync ? ev.ident == id : ev.ident != id) || (exists && sync != bool(it->sync)) ||
            ((ev.flags & remove_note) && (ev.fflags & update_qos))) return 22;
        if (sync && ((!exists && !(ev.flags & disable)) ||
            ((ev.flags & enable) && !(ev.flags & remove_note)) || (ev.fflags & update_qos) ||
            ((ev.fflags & end_ownership) && (!exists || command == sync_wait)))) return 22;
        if (!sync && (!exists || (ev.fflags & update_qos)) &&
            (!(uint32_t(ev.qos) & 0x3f00) || (uint32_t(ev.qos) & 0x22000000))) return 34;

        // filt_wlupdate: EV_EXTIDX_WL_ADDR, MASK, VALUE. arm64/copyio.c
        // copyin_atomic64 uses an aligned 8-byte load, with EINVAL/EFAULT.
        // kevent_register snapshots kn_ext before calling filt_wlattach.
        const uint64_t register_value = ev.ext[3];
        const auto address = ev.ext[1];
        auto new_owner = q.owner;
        bool stale = false;
        if (address) {
            if (address >= GuestMemory::kAddressLimit || address < GuestMemory::kPage) return 14;
            if (address & 7) return 22;
            const auto observed = process_.mem.read_atomic(address, 8);
            if (!observed) return 14;
            const auto expected = ev.ext[3];
            ev.ext[3] = *observed;
            if (exists) std::copy_n(ev.ext, 4, it->event.ext);
            stale = ((expected ^ *observed) & ev.ext[2]) != 0;
            // kern_event.c::filt_wlupdate, ipc_entry.h::ipc_entry_name_mask.
            // A zero owner field leaves the current owner in place.
            const uint32_t name = uint32_t(*observed) & ~3u;
            if (!stale && name && (ev.fflags & discover_owner)) {
                auto* right = entry(name | 3u);
                if (!right || !right->send_refs || !right->port || !right->port->active ||
                    right->port->kind != PortKind::Thread) return 105; // EOWNERDEAD
                new_owner = right->port->thread_object.lock();
                if (!new_owner || new_owner != c.proc.find_thread(right->port->object)) return 105;
            }
        }
        // filt_wlupdate applies END even on ESTALE, and excludes a bound
        // servicer from explicit ownership.
        if ((new_owner.get() == &c.thread && (ev.fflags & end_ownership)) ||
            (new_owner && new_owner->pthread_self() == q.bound_thread)) new_owner.reset();
        if (q.owner != new_owner) {
            if (q.owner) q.owner->workloop_qos.erase(id);
            q.owner = std::move(new_owner);
        }
        if (stale) return ev.fflags & ignore_stale ? 0 : 70;
        if (ev.flags & remove_note) {
            if (sync) it->sync->woken = true; // filt_wlupdate(FILT_WLDROP)
            q.notes.erase(it);
            return 0;
        }
        if (sync) {
            // filt_wlattach/touch: a disabled sync knote never becomes a
            // deliverable event. A wake may arrive before or after the wait.
            if (!exists) {
                it = q.notes.insert(q.notes.end(), {ev, false, true});
                it->sync = std::make_shared<Kqueue::SyncWait>();
            }
            if (command == sync_wake) it->sync->woken = true;
            else if (!it->sync->woken) {
                if (it->sync->waiting) return 18; // kevent_register_wait_prepare: EXDEV
                wait = it->sync;
            }
            return 0;
        }
        if (!exists) {
            it = q.notes.insert(q.notes.end(), {ev, true, false});
            it->event.flags |= clear; // filt_wlattach: consume each thread request once
        }
        auto& saved = it->event;
        if (ev.fflags & update_qos) saved.qos = ev.qos;
        saved.fflags = ev.fflags;
        saved.udata = ev.udata;
        saved.xflags = 0;
        saved.data = 0; // filt_wlprocess: knote_fill_kevent(kn, kev, 0)
        std::copy_n(ev.ext, 4, saved.ext);
        if (!exists) saved.ext[3] = register_value;
        it->active = true;
        it->disabled = (ev.flags & disable) || (it->disabled && !(ev.flags & enable));
        return 0;
    }
    if (ev.flags & remove_note) {
        if (it == q.notes.end()) return soft_delete ? 0 : 2;
        // kern_event.c kevent_register: a disabled EV_DISPATCH2 note
        // produces one delete event when re-enabled (EINPROGRESS now).
        if ((it->event.flags & (dispatch | specific)) == (dispatch | specific) &&
            it->disabled && !(ev.flags & enable)) {
            it->deferred_delete = true;
            return 36;
        }
        q.notes.erase(it);
        return 0;
    }
    if (it == q.notes.end() && !(ev.flags & add)) return 2;
    if (it != q.notes.end() && (it->deferred_delete || it->vanished)) {
        if (ev.flags & enable) {
            it->active = true;
            it->disabled = false;
        }
        return 0;
    }
    if (ev.filter == vnode_filter) {
        // bsd/vfs/vfs_vnops.c::filt_vntouch. The modeled namespace posts
        // DELETE, ATTRIB, LINK and RENAME; no supported syscall revokes a vnode.
        if (ev.fflags & ~0x79u) return unsupported;
        std::shared_ptr<VnodeWatch> watch = it == q.notes.end() ? nullptr : it->vnode_watch;
        int error = c.proc.files.watch_vnode(ev.ident, ev.fflags, watch);
        if (error) return error;
        if (it == q.notes.end()) {
            it = q.notes.insert(q.notes.end(), {ev, false, false});
            it->event.fflags = it->event.xflags = it->event.data = 0;
            if (!automatic_delivery) it->event.qos = 0;
            it->vnode_watch = std::move(watch);
        }
        it->event.udata = ev.udata;
        it->active = it->vnode_watch->pending != 0;
        it->disabled = (ev.flags & disable) || (it->disabled && !(ev.flags & enable));
        return 0;
    }
    if (ev.filter == socket_filter) {
        // uipc_socket.c filt_sockattach/socktouch.
        std::shared_ptr<uint8_t> token;
        const auto error = c.proc.files.get_socket_token(ev.ident, token);
        if (error > 0) return error;
        if (!token) return 22;
        if (!c.proc.files.socket_state(ev.ident, token)) return unsupported; // a local socket
        if (it == q.notes.end()) {
            it = q.notes.insert(q.notes.end(), {ev, false, false});
            it->event.fflags = it->event.xflags = 0;
            if (!automatic_delivery) it->event.qos = 0;
        } else it->socket_states &= ~(uint32_t(it->socket_watermark) ^ it->socket_states);
        it->socket_token = token;
        it->socket_watermark = ev.fflags;
        it->event.udata = ev.udata;
        it->disabled = (ev.flags & disable) || (it->disabled && !(ev.flags & enable));
        refresh_event_notes(q);
        return 0;
    }
    if (ev.filter == read_filter || ev.filter == write_filter) {
        std::shared_ptr<uint8_t> socket_token;
        const auto socket_error = c.proc.files.get_socket_token(ev.ident, socket_token);
        if (socket_error > 0) return socket_error;
        if (socket_token) {
            // uipc_socket.c filt_soread/filt_sowrite. Unknown notes remain explicit.
            if (ev.fflags & ~1u) return unsupported;
            // Winsock does not expose XNU's remaining send-buffer space.
            // Do not fabricate EVFILT_WRITE's data field. poll/select provide
            // actual write readiness until guest send-buffer accounting exists.
            if (ev.filter == write_filter && !c.proc.files.socket_event(ev.ident, socket_token, true, 1)) return unsupported;
            if (it == q.notes.end()) it = q.notes.insert(q.notes.end(), {ev, false, false});
            it->socket_token = socket_token;
            it->socket_watermark = ev.fflags & 1 ? ev.data : 0;
            it->event.fflags = it->event.xflags = 0;
            if (!automatic_delivery) it->event.qos = 0;
            it->event.udata = ev.udata;
            it->disabled = (ev.flags & disable) || (it->disabled && !(ev.flags & enable));
            it->socket_delivered.reset();
            refresh_event_notes(q);
            return 0;
        }
        std::shared_ptr<uint8_t> token;
        const auto error = c.proc.files.get_pipe_token(ev.ident, token);
        if (error > 0) return error;
        if (token) {
            if (it == q.notes.end()) {
                it = q.notes.insert(q.notes.end(), {ev, false, false});
                it->event.fflags = it->event.xflags = 0;
                if (!automatic_delivery) it->event.qos = 0;
            }
            it->pipe_token = token;
            it->pipe_watermark = ev.fflags & 1 ? ev.data : 0; // bsd/sys/event.h NOTE_LOWAT
            it->event.udata = ev.udata;
            it->disabled = (ev.flags & disable) || (it->disabled && !(ev.flags & enable));
            it->pipe_delivered.reset();
            refresh_event_notes(q);
            return 0;
        }
        if (ev.filter == write_filter) return unsupported;
    }
    if (ev.filter == read_filter) {
        // xnu-10002.81.5 necp_client.c::necpop_kqfilter/necp_fd_knrtouch:
        // poll on attach and touch. On an ordinary fd only unread clients
        // qualify. Saved input NOTE_LOWAT/data are not the outgoing payload.
        std::shared_ptr<NecpReadSource> source;
        const int error = c.proc.files.get_necp_read_source(ev.ident, source);
        if (error) return error;
        if (it == q.notes.end()) {
            it = q.notes.insert(q.notes.end(), {ev, false, false});
            it->read_source = source;
            it->event.fflags = it->event.data = it->event.xflags = 0;
            if (!automatic_delivery) it->event.qos = 0;
        }
        it->event.udata = ev.udata;
        it->active = source->file->unread_count != 0;
        it->disabled = (ev.flags & disable) || (it->disabled && !(ev.flags & enable));
        return 0;
    }
    if (ev.filter == signal_filter) {
        // xnu-10002.81.5 bsd/kern/kern_sig.c filt_sigattach/signaltouch:
        // only future posts count. Touch preserves the count, even while disabled.
        if (it == q.notes.end()) {
            it = q.notes.insert(q.notes.end(), {ev, false, false});
            it->event.flags |= clear;
            it->event.data = it->event.fflags = it->event.xflags = 0;
            if (!automatic_delivery) it->event.qos = 0;
            if (ev.ident < signal_posts_.size()) it->signal_seen = signal_posts_[ev.ident];
        }
        it->event.udata = ev.udata;
        it->disabled = (ev.flags & disable) || (it->disabled && !(ev.flags & enable));
        return 0;
    }
    if (ev.filter == timer_filter) {
        // kern_event.c filt_timervalidate/attach/touch. Absolute Mach deadlines
        // and leeway are already in CNTVCT units. Firing at the deadline is
        // within the allowed coalescing window.
        const bool exists = it != q.notes.end();
        if (exists && ((ev.fflags ^ it->event.fflags) & timer_absolute)) return 22;
        uint64_t deadline, leeway;
        if (auto error = absolute_timer(ev, deadline, leeway)) return error;
        if (dynamic && ev.qos && (!(ev.qos & 0x3f00) || (ev.qos & 0x22000000))) return 34;
        if (ev.fflags & timer_continuous) {
            if (!ensure_calendar_listener()) return unsupported;
            domain_->continuous_timer_owners.insert(this);
        }
        if (!timer_service_.joinable()) {
            try { timer_service_ = std::thread(&Kernel::service_timers, this); }
            catch (const std::system_error&) { return 12; }
        }
        if (!exists) {
            it = q.notes.insert(q.notes.end(), {ev, false, false});
            it->event.flags |= once | clear;
            it->event.xflags = 0;
            if (!automatic_delivery) it->event.qos = 0;
        }
        auto& saved = it->event;
        if (dynamic && ev.qos) saved.qos = ev.qos;
        saved.data = int64_t(deadline);
        saved.udata = ev.udata;
        saved.fflags = ev.fflags;
        saved.ext[1] = leeway;
        it->disabled = (ev.flags & disable) || (it->disabled && !(ev.flags & enable));
        it->active = deadline <= Cpu::counter_ticks();
        return 0;
    }
    if (ev.filter == mach_port_filter) {
        // xnu-10002.81.5 osfmk/ipc/ipc_pset.c filt_machportattach/touch.
        if (it == q.notes.end()) {
            const auto* e = entry(uint32_t(ev.ident));
            if (!e) return 2;
            if (!e->is_pset && (!e->receive || e->port->special_reply)) return 45;
        } else if ((it->event.fflags ^ ev.fflags) & 0x8002) return 22; // RCV_MSG / SYNC_PEEK
        // filt_machportprocess forwards MACH_MSG_STRICT_REPLY (0x200).
        // ipc_kmsg_copyout_header links a reply context only with a live voucher.
        if (ev.fflags & ~(0x0f000000u | 0x800u | 0x200u | 0x0eu)) return unsupported;
    }
    if (ev.filter == memory_filter) {
        // kern_memorystatus_notify.c memorystatus_knote_register rejects
        // unknown bits on attach. filt_memorystatustouch masks them on update.
        if (it == q.notes.end() && (ev.fflags & ~(pressure_mask | msl_mask))) return 45; // ENOTSUP
        // memorystatus_knote_register (kern_memorystatus_notify.c:395) attaches any
        // note within EVFILT_MEMORYSTATUS_ALL_MASK on iOS. Events come only from
        // memorystatus level transitions (memorystatus_warn/critical, ledger
        // limits). This kernel models no memory pressure yet, so pressure and
        // limit notes stay registered and never fire. Host pressure
        // (e.g. Windows memory resource notifications) is a later addition.
        ev.fflags &= pressure_mask | msl_mask;
    }
    bool active = (ev.filter == user_filter && (ev.fflags & trigger)) || (it != q.notes.end() && it->active);
    bool disabled = (ev.flags & disable) || (!(ev.flags & enable) && it != q.notes.end() && it->disabled);
    if (it == q.notes.end()) {
        Kevent saved = ev;
        if (!automatic_delivery) saved.qos = 0; // knote_reset_priority: kqfile -> unspecified
        saved.xflags = 0;
        if (ev.filter == memory_filter || ev.filter == filesystem_filter) {
            // xnu-10002.81.5 vfs/vfs_subr.c filt_fsattach forces EV_CLEAR,
            // ignores input data and monitors only future vfs_event_signal
            // calls. This guest has static read-only mounts for its lifetime.
            // filt_memorystatusattach: force EV_CLEAR and ignore input data/ext.
            // In xnu-10002.81.5 the targeted MSL sender is the privileged
            // DEBUG/DEVELOPMENT sysctl; registration alone posts no event.
            saved.flags |= clear;
            saved.data = 0;
            std::fill(std::begin(saved.ext), std::end(saved.ext), 0);
        }
        q.notes.push_back({saved, active, disabled});
        return 0;
    }
    auto& old = it->event;
    // vfs_subr.c filt_fstouch replaces the subscription mask.
    if (ev.filter == memory_filter || ev.filter == filesystem_filter) old.fflags = ev.fflags;
    else if (ev.filter == mach_port_filter) {
        old.fflags = ev.fflags;
        old.ext[0] = ev.ext[0];
        old.ext[1] = ev.ext[1];
    }
    else {
        const auto bits = ev.fflags & 0x00ffffff;
        switch (ev.fflags >> 30) {
        case 1: old.fflags &= bits; break;
        case 2: old.fflags |= bits; break;
        case 3: old.fflags = bits; break;
        }
        old.data = ev.data;
    }
    old.udata = ev.udata;
    it->active = active;
    it->disabled = disabled;
    return 0;
}

void Kernel::stop_timer_service() {
    {
        std::lock_guard lock(mutex_);
        timers_stopping_ = true;
        timer_cv_.notify_one();
    }
    if (timer_service_.joinable()) timer_service_.join();
}

// kern/mk_timer.c mk_timer_expire: send one mk_timer_expire_msg_t per arm
// (header + uint64 unused[3] = 48 bytes, COPY_SEND to the timer port,
// msgh_id 0) and disarm. Receiver view: local = PORT_SEND, no reply port.
bool Kernel::fire_mk_timers(uint64_t now, std::optional<uint64_t>& next) {
    bool fired = false;
    for (auto it = mk_timers_.begin(); it != mk_timers_.end();) {
        auto port = it->first.lock();
        if (!port || !port->active) { it = mk_timers_.erase(it); continue; }
        auto& timer = it->second;
        if (timer.armed && timer.deadline <= now) {
            timer.armed = false;
            MachMessage msg;
            msg.bytes.assign(48, 0);
            const uint32_t bits = 17u << 8, size = 48; // MACH_MSG_TYPE_PORT_SEND as local
            std::memcpy(msg.bytes.data(), &bits, 4);
            std::memcpy(msg.bytes.data() + 4, &size, 4);
            const uint32_t local = port->receiver_name;
            std::memcpy(msg.bytes.data() + 12, &local, 4);
            queue_message(*port, std::move(msg));
            if (port->receiver) port->receiver->notify_event_queues();
            fired = true;
        } else if (timer.armed && (!next || timer.deadline < *next)) {
            next = timer.deadline;
        }
        ++it;
    }
    if (fired) cv_.notify_all();
    return fired;
}

void Kernel::service_timers() {
    // kern_event.c filt_timerarm/expire/detach. Discover the current arm
    // under the queue lock after every wake, including a rearm or deletion.
    std::unique_lock lock(mutex_);
    while (!timers_stopping_ && !process_.exiting) {
        std::optional<uint64_t> next;
        const uint64_t now = Cpu::counter_ticks();
        fire_mk_timers(now, next);
        for (auto it = timer_queues_.begin(); it != timer_queues_.end();) {
            auto q = it->first.lock();
            bool armed = false, fired = false;
            if (q && !q->draining) {
                for (auto& note : q->notes) {
                    if (note.event.filter != timer_filter || note.active || note.deferred_delete) continue;
                    const auto deadline = uint64_t(note.event.data);
                    if (deadline <= now) {
                        note.active = fired = true;
                    } else {
                        armed = true;
                        // XNU filt_timerarm gives NOTE_CRITICAL precedence over
                        // NOTE_BACKGROUND. timer_call_enter_internal records a
                        // soft deadline and a saturating hard deadline. For
                        // background timers use the caller's explicit leeway:
                        // another wake may service it after its soft deadline.
                        const auto urgency = note.event.fflags & (timer_critical | timer_background);
                        const uint64_t slack = urgency == timer_background ? note.event.ext[1] : 0;
                        const auto wake = deadline + std::min(slack, UINT64_MAX - deadline);
                        if (!next || wake < *next) next = wake;
                    }
                }
                if (fired) {
                    const auto id = it->second;
                    const bool scheduled = q == workq_events_ ? redrive_workq() :
                        !id || redrive_workloop(process_, id, *q);
                    cv_.notify_all();
                    if (!scheduled && !process_.exiting) {
                        lock.unlock();
                        process_.record_fault(Fault{"EVFILT_TIMER could not schedule event worker"});
                        process_.request_exit(134);
                        return;
                    }
                }
            }
            if (armed) ++it;
            else it = timer_queues_.erase(it);
        }
        if (!next) {
            timer_cv_.wait(lock, nullptr);
        } else {
            const auto current = Cpu::counter_ticks();
            if (*next <= current) continue;
            // 24 MHz, 125/3 ns per tick. Bound the host wait to avoid
            // duration overflow for distant unsigned Mach deadlines.
            const auto ticks = std::min<uint64_t>(*next - current, 86400ull * 24000000);
            const auto wake = std::chrono::steady_clock::now() + std::chrono::nanoseconds((ticks * 125 + 2) / 3);
            timer_cv_.wait(lock, &wake);
        }
    }
}

bool Kernel::refresh_event_notes(Kqueue& q) {
    bool changed = false;
    for (auto it = q.notes.begin(); it != q.notes.end();) {
        auto current = it++;
        auto& note = *current;
        if ((note.event.filter == read_filter || note.event.filter == write_filter ||
             note.event.filter == vnode_filter || note.event.filter == socket_filter) && !note.deferred_delete) {
            // necp_fd_knrprocess rechecks POLLIN before delivery. Ordinary
            // client ADD primes its own result without posting to this fd.
            if (const auto state = note.event.filter == socket_filter ?
                    process_.files.socket_state(note.event.ident, note.socket_token->lock()) : std::nullopt) {
                const uint32_t notes = socket_notes(*state) & uint32_t(note.socket_watermark);
                const bool ready = (notes & ~note.socket_states) || (state->error && note.socket_delivered != state->write_sequence);
                changed |= ready != note.active;
                note.active = ready;
                note.event.fflags = notes;
                note.event.data = state->error ? state->error : (state->connected ? 1 : 0) | (state->disconnected ? 2 : 0);
                if (state->error) note.event.flags |= eof;
            } else if (const auto socket = note.socket_token && note.event.filter != socket_filter ? process_.files.socket_event(note.event.ident,
                    note.socket_token->lock(), note.event.filter == write_filter, note.socket_watermark) : std::nullopt) {
                const bool ready = socket->ready && note.socket_delivered != socket->sequence;
                changed |= ready != note.active;
                note.active = ready;
                note.event.data = socket->bytes;
                note.event.fflags = socket->error;
                if (socket->eof) note.event.flags |= eof;
            } else if (note.vnode_watch && !note.vnode_watch->descriptor.expired()) {
                bool ready = note.vnode_watch->pending != 0;
                changed |= ready != note.active;
                note.active = ready;
            } else if (const auto pipe = note.pipe_token ? process_.files.pipe_event(note.event.ident,
                       note.pipe_token->lock(), note.event.filter == write_filter, note.pipe_watermark) : std::nullopt) {
                const bool ready = pipe->ready && note.pipe_delivered != pipe->sequence;
                changed |= ready != note.active;
                note.active = ready;
                note.event.data = pipe->bytes;
                if (pipe->eof) note.event.flags |= eof;
            } else if (auto source = note.read_source.lock()) {
                if (note.active && !source->file->unread_count) { note.active = false; changed = true; }
            } else if (note.event.flags & vanish) {
                changed |= !note.active;
                note.active = note.vanished = true;
            } else {
                q.notes.erase(current); // kern_event.c::knote_fdclose, no KN_REQVANISH
                changed = true;
            }
            continue;
        }
        if (note.event.filter == signal_filter && !note.deferred_delete && note.event.ident < signal_posts_.size()) {
            // kern_sig.c filt_signal: kn_hook32 increments for every matching post.
            const bool ready = note.signal_seen != signal_posts_[note.event.ident];
            changed |= ready != note.active;
            note.active = ready;
        }
        if (note.event.filter != mach_port_filter || note.deferred_delete) continue;
        const auto name = uint32_t(note.event.ident);
        const auto* e = entry(name);
        bool dead = !e || (!e->is_pset && (!e->receive || !e->port->active));
        if (dead) {
            // xnu bsd/kern/kern_event.c knote_vanish: requested VANISHED
            // produces a terminal dispatch2 event; legacy listeners see EOF.
            if (note.event.flags & vanish) note.vanished = true;
            else note.event.flags |= eof | once;
        }
        uint32_t member = 0;
        bool ready = dead || ready_receiver(name, member);
        changed |= ready != note.active;
        note.active = ready;
    }
    return changed;
}

void Kernel::notify_event_queues(Cpu& cpu) {
    if (!notify_event_queues())
        cpu.fault("kevent could not schedule event worker", cpu.pc() - 4, 0);
}

void Kernel::file_events_changed(Cpu& cpu) {
    std::lock_guard lock(mutex_);
    notify_event_queues(cpu);
}

void Kernel::network_events_changed() {
    bool failed;
    {
        std::lock_guard lock(mutex_);
        failed = !process_.exiting && !notify_event_queues();
    }
    if (failed) {
        process_.record_fault({"network kevent could not schedule event worker", 0, 0});
        process_.request_exit(134);
    }
}

bool Kernel::notify_event_queues() {
    bool scheduled = true;
    for (auto& [id, q] : workloops_) {
        if (refresh_event_notes(*q) && !redrive_workloop(process_, id, *q))
            scheduled = false;
    }
    if (workq_events_ && refresh_event_notes(*workq_events_) && !redrive_workq())
        scheduled = false;
    cv_.notify_all(); // file queues check current membership and readiness on wake
    return scheduled;
}

// kern_event.c kevent_process, filt_userprocess: consume each deliverable
// note once in this scan, applying its removal, clear or dispatch disposition.
int Kernel::collect_events(Kqueue& queue, Kevent* out, int capacity, EventData& data, unsigned bucket) {
    auto& notes = queue.notes;
    refresh_event_notes(queue);
    int count = 0;
    for (auto it = notes.begin(); it != notes.end() && count < capacity;) {
        auto current = it++;
        if (current->disabled || !current->active) continue;
        if (bucket && Kqueue::bucket_for(current->event.qos) != bucket) continue;
        const bool dispatch2 = (current->event.flags & (dispatch | specific)) == (dispatch | specific);
        if (current->deferred_delete || current->vanished) {
            // kern_event.c knote_process: the terminal event has no payload.
            Kevent ev{};
            ev.ident = current->event.ident;
            ev.filter = current->event.filter;
            ev.udata = current->event.udata;
            ev.qos = current->event.qos;
            ev.flags = dispatch | specific | once | (current->deferred_delete ? remove_note : vanish);
            out[count++] = ev;
            notes.erase(current);
            continue;
        }
        Kevent output = current->event;
        output.flags &= ~vanish; // registration request, only set on the terminal event
        if (output.filter == socket_filter) { // refreshed above
            current->socket_states |= output.fflags;
            current->socket_delivered = process_.files.socket_state(output.ident, current->socket_token->lock()).value_or(HostSocket::State{}).write_sequence;
        } else if (current->socket_token) {
            auto socket = process_.files.socket_event(output.ident, current->socket_token->lock(),
                                                     output.filter == write_filter, current->socket_watermark);
            if (!socket || !socket->ready) continue;
            output.data = socket->bytes;
            output.fflags = socket->error;
            if (socket->eof) output.flags |= eof;
            if (output.flags & clear) current->socket_delivered = socket->sequence;
        } else if (current->pipe_token) {
            auto token = current->pipe_token->lock();
            const auto pipe = process_.files.pipe_event(output.ident, token, output.filter == write_filter,
                                                       current->pipe_watermark);
            if (!pipe || !pipe->ready) continue;
            output.data = pipe->bytes;
            if (pipe->eof) output.flags |= eof;
            if (output.flags & clear) current->pipe_delivered = pipe->sequence;
        } else if (output.filter == vnode_filter) {
            auto& pending = current->vnode_watch->pending;
            output.fflags = (output.flags & clear) ? pending.exchange(0) : pending.load();
        } else if (output.filter == signal_filter) {
            // kern_sig.c filt_signalprocess: read and clear this knote's count.
            const uint32_t posted = signal_posts_[output.ident];
            output.data = uint32_t(posted - current->signal_seen);
            current->signal_seen = posted;
        } else if (output.filter == timer_filter) {
            // kern_event.c filt_timerprocess: one absolute expiration,
            // kn_fflags is zero, the internal deadline is hidden.
            if (process_.opts.trace_kernel)
                std::fprintf(stderr, "[timer] ident=%llu deadline=%llu delivered=%llu\n",
                    (unsigned long long)output.ident, (unsigned long long)output.data,
                    (unsigned long long)Cpu::counter_ticks());
            output.ext[0] = output.fflags = 0;
            output.data = 1;
        } else if (output.filter == mach_port_filter) {
            if (output.flags & eof) { output.fflags = 0; output.data = 0; }
            else if (!deliver_port_event(output, data)) {
                current->active = false;
                continue;
            }
        }
        out[count++] = output;
        if ((current->event.flags & once) && dispatch2) {
            current->deferred_delete = current->disabled = true;
            current->active = false;
        } else if (current->event.flags & once) notes.erase(current);
        else {
            if (current->event.flags & clear) current->active = false;
            if (current->event.flags & dispatch) current->disabled = true;
        }
    }
    return count;
}

// kern_event.c kevent_internal: copy in each change before writing its receipt.
// Parking and ordinary syscalls share the same registration and copyout order.
int Kernel::apply_changes(Cpu& c, const std::shared_ptr<Kqueue>& q, uint64_t id, bool dynamic, bool workq,
                          uint64_t changes, int nchanges, uint64_t outputs, int capacity, int& count,
                          std::unique_lock<std::mutex>* wait_lock) {
    const bool legacy = q->legacy_abi.value_or(false);
    const size_t stride = legacy ? sizeof(LegacyEvent) : sizeof(Kevent);
    for (int i = 0; i < nchanges; ++i) {
        Kevent ev{};
        const auto address = changes + uint64_t(i) * stride;
        if (legacy) {
            const auto rec = c.proc.mem.load<LegacyEvent>(address);
            if (!rec) return 14;
            ev.ident = rec->ident; ev.filter = rec->filter; ev.flags = rec->flags;
            ev.fflags = rec->fflags; ev.data = rec->data; ev.udata = rec->udata;
        } else if (!c.proc.mem.read(address, &ev, sizeof ev)) return 14;
        if (c.proc.opts.trace_kernel)
            std::fprintf(stderr, "[kevent] id=%llx ident=%llx filter=%d flags=%#x fflags=%#x qos=%#x data=%lld\n",
                         (unsigned long long)id, (unsigned long long)ev.ident, int(ev.filter),
                         unsigned(ev.flags), ev.fflags, unsigned(ev.qos), (long long)ev.data);
        ev.flags &= ~0xf000; // kevent_modern_copyin: strip EV_SYSFLAGS
        std::shared_ptr<Kqueue::SyncWait> wait;
        int error = change_note(c, *q, ev, id, dynamic, dynamic || workq, wait);
        if (error == unsupported) {
            c.fault("kevent filter " + std::to_string(ev.filter) + " flags " + std::to_string(ev.flags)
                    + " fflags " + std::to_string(ev.fflags) + " is not implemented", c.pc() - 4, 0);
            return -1;
        }
        refresh_event_notes(*q);
        if (workq && !redrive_workq()) {
            c.fault("kevent_qos could not schedule workqueue worker", c.pc() - 4, 0);
            return -1;
        }
        if (dynamic) {
            // A registered knote retains its workloop; the syscall drops its
            // lookup reference on return. A bare lookup has no lasting ref.
            if (!redrive_workloop(c.proc, id, *q)) {
                c.fault("kevent_id could not provision a bound workloop worker", c.pc() - 4, id);
                return -1;
            }
            if (q->notes.empty() && !q->bound_thread && !q->params_live()) workloops_.erase(id);
            else workloops_[id] = q;
        }
        if (!error && ev.filter == timer_filter) {
            timer_queues_[q] = dynamic ? id : 0;
            timer_cv_.notify_one();
        }
        cv_.notify_all();
        if (wait) {
            // xnu-10002.81.5 kern_event.c kevent_internal, FILTER_REGISTER_WAIT:
            // last change, space for an error receipt, ordinary workloop syscall.
            // Retain the wait state across deletion/re-creation of the same name.
            if (!wait_lock || i + 1 != nchanges || count >= capacity) error = 45;
            else {
                wait->waiting = true;
                cv_.wait(*wait_lock, [&] { return wait->woken || c.proc.exiting; });
                wait->waiting = false;
                if (!wait->woken) error = 4; // filt_wlwait_continue: EINTR
            }
        }
        if (count < capacity && (error || (ev.flags & receipt))) {
            ev.flags |= ev_error;
            ev.data = error;
            if (!write_event(c.proc.mem, outputs + uint64_t(count)*stride, ev, legacy)) return 14;
            ++count;
        } else if (error) return error;
    }
    return 0;
}

bool Kernel::kevent(Cpu& c, bool dynamic, bool legacy) {
    // xnu-10002.81.5 bsd/kern/kern_event.c kevent_qos, kevent_id,
    // kevent_get_kqfile/kqwq, kqworkloop_get_or_create and kevent_internal.
    auto reply = [&](int error, int count = 0) {
        c.set_x(0, error ? error : count);
        c.set_pstate(error ? c.pstate() | (1u << 29) : c.pstate() & ~(1u << 29));
        return true;
    };
    constexpr uint32_t workq = 0x20, workloop = 0x400, must_exist = 0x20000, must_create = 0x40000;
    uint32_t flags = legacy ? 0 : uint32_t(c.x(7)) & (1 | 2 | 8 | workq | workloop | must_exist | must_create);
    const int outputs = int32_t(c.x(4));
    const bool scan = outputs > 0 && !(flags & 2);
    if (dynamic ? (flags & (workq | workloop)) != workloop :
                  (flags & (workloop | must_exist | must_create)) != 0) return reply(22);
    std::optional<std::chrono::steady_clock::time_point> deadline;
    if (legacy && c.x(5)) {
        // kevent_legacy_get_deadline -> kern_time.c::timespec_is_valid.
        // The upper nanosecond bound is inclusive in this XNU release.
        const auto ts = c.proc.mem.load<std::array<int64_t,2>>(c.x(5));
        if (!ts) return reply(14);
        const auto [sec,nsec] = *ts;
        if (sec < 0 || sec > INT32_MAX || nsec < 0 || nsec > 1000000000) return reply(22);
        deadline = std::chrono::steady_clock::now() + std::chrono::seconds(sec) + std::chrono::nanoseconds(nsec);
    }
    EventData data{legacy ? 0 : c.x(5), 0, bool(flags & 8)};
    if (!legacy && c.x(5) && c.x(6)) {
        auto size = c.proc.mem.load<uint64_t>(c.x(6));
        if (!size) return reply(14);
        data.remaining = *size;
    }
    const auto original_size = data.remaining;
    const auto id = c.x(0);
    std::shared_ptr<Kqueue> q;
    if (!dynamic && !(flags & workq)) {
        q = c.proc.files.get_kqueue(int32_t(id));
        if (!q) return reply(9);
    }
    std::unique_lock lock(mutex_);
    if (q) {
        if (q->legacy_abi && *q->legacy_abi != legacy) return reply(22);
        q->legacy_abi = legacy;
    }
    if (dynamic) {
        if (scan && (!c.thread.bound_workloop || c.thread.bound_workloop != id)) return reply(18);
        if (!id || id == UINT64_MAX) return reply(22);
        auto it = workloops_.find(id);
        if (it != workloops_.end() && (flags & must_create)) return reply(17);
        if (it == workloops_.end() && (flags & must_exist)) return reply(2);
        q = it != workloops_.end() ? it->second : std::make_shared<Kqueue>();
    } else if (flags & workq) {
        if (scan && !c.thread.bound_bucket) return reply(22);
        if (!workq_events_) workq_events_ = std::make_shared<Kqueue>();
        q = workq_events_;
    }
    int count = 0;
    const int err = apply_changes(c, q, id, dynamic, flags & workq, c.x(1), int32_t(c.x(2)), c.x(3), outputs, count,
                                  dynamic && (flags & 2) ? &lock : nullptr);
    if (err < 0) return true; // unsupported operation already faulted
    if (err) return reply(err);
    if (!scan || count) return reply(0, count);
    auto ready = [&] {
        refresh_event_notes(*q);
        return q->draining || c.proc.exiting || std::any_of(q->notes.begin(), q->notes.end(),
                                      [](const auto& n) { return n.active && !n.disabled; });
    };
    if (deadline) cv_.wait_self_until(lock, *deadline, ready);
    else if (!(flags & 1)) cv_.wait_self(lock, ready);
    else refresh_event_notes(*q);
    if (q->draining) return reply(9);
    if (c.proc.exiting) return reply(4);
    // Keep an invalid destination from consuming the event. A scan visits
    // at most the current number of notes even for a large user buffer.
    const int capacity = int(std::min<size_t>(outputs, q->notes.size()));
    const size_t available = std::count_if(q->notes.begin(), q->notes.end(),
                              [](const auto& n) { return n.active && !n.disabled; });
    const size_t stride = legacy ? sizeof(LegacyEvent) : sizeof(Kevent);
    const size_t bytes = std::min<size_t>(available, capacity) * stride;
    if (bytes && !c.proc.mem.check(c.x(3), bytes, kProtWrite)) return reply(14);
    std::vector<Kevent> events(std::min<size_t>(available, capacity));
    count = collect_events(*q, events.data(), int(events.size()), data, (flags & workq) ? c.thread.bound_bucket : 0);
    if (legacy) {
        for (int i = 0; i < count; ++i)
            if (!write_event(c.proc.mem, c.x(3) + size_t(i)*stride, events[i], true)) return reply(14);
    } else if (count && !c.proc.mem.write(c.x(3), events.data(), size_t(count) * sizeof(Kevent))) return reply(14);
    if (data.remaining != original_size && !c.proc.mem.store<uint64_t>(c.x(6), data.remaining)) return reply(14);
    return reply(0, count);
}
}
