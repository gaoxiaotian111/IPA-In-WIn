#pragma once
#include <atomic>
#include <array>
#include <cstdint>
#include <list>
#include <memory>
#include <optional>

namespace ipa {
class GuestThread;
struct NecpReadSource;
// The fd table owns the descriptor token. A vnode and its dup'ed opens
// outlive a closed descriptor, while its matching knote must still vanish.
struct VnodeWatch {
    std::weak_ptr<uint8_t> descriptor;
    uint32_t mask = 0; // protected by KernelFiles' mutex
    std::atomic<uint32_t> pending{0};
};
// xnu-10002.81.5 bsd/sys/event_private.h struct kevent_qos_s, arm64.
struct Kevent {
    uint64_t ident;
    int16_t filter;
    uint16_t flags;
    int32_t qos;
    uint64_t udata;
    uint32_t fflags, xflags;
    int64_t data;
    uint64_t ext[4];
};
static_assert(sizeof(Kevent) == 72);

struct Kqueue {
    struct SyncWait { bool woken = false, waiting = false; };
    struct Note {
        Kevent event;
        bool active, disabled;
        bool deferred_delete = false, vanished = false;
        uint32_t signal_seen = 0;
        std::shared_ptr<SyncWait> sync;
        bool sync_ipc = false; // NOTE_WL_SYNC_IPC turnstile-redirect knote, never delivered
        std::weak_ptr<NecpReadSource> read_source;
        std::shared_ptr<VnodeWatch> vnode_watch;
        std::optional<std::weak_ptr<uint8_t>> pipe_token;
        int64_t pipe_watermark = 0;
        std::optional<uint64_t> pipe_delivered;
        std::optional<std::weak_ptr<uint8_t>> socket_token;
        int64_t socket_watermark = 0;
        std::optional<uint64_t> socket_delivered;
        uint32_t socket_states = 0; // EVFILT_SOCK: states already delivered (kn_hook32)
    };
    std::list<Note> notes;
    // kern_event.c::kevent_get_kqfile latches KQ_KEV32 on the first kevent()
    // call, or KQ_KEV_QOS on the first kevent_qos() call, for the fd lifetime.
    std::optional<bool> legacy_abi;
    // kqueue_workloop_ctl(KQ_WORKLOOP_CREATE) parameters (kqwl_params): the
    // creation holds a live reference until KQ_WORKLOOP_DESTROY releases it.
    struct Params { int flags = 0, sched_pri = 0, sched_pol = 0, cpu_percent = 0, cpu_refillms = 0; bool released = false; };
    std::optional<Params> params;
    bool params_live() const { return params && !params->released; }
    std::atomic<bool> draining{false};
    uint64_t bound_thread = 0;
    std::shared_ptr<GuestThread> owner;
    std::array<uint64_t, 8> bound_buckets{};
    static unsigned bucket_for(uint32_t priority);
};
}
