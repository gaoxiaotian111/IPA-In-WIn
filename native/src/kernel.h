// Darwin kernel layer for route B (real system libraries in the guest).
//
// The guest enters the kernel with `svc #0x80`: x16 > 0 is a BSD syscall,
// x16 < 0 a Mach trap. Only what has been implemented and checked against
// xnu-10002 is handled; everything else fails explicitly (Cpu::CallSVC).
//
// Mach IPC model (per-task name space, shared port queues):
//   - a port name maps to an Entry holding rights on a Port: receive,
//     send references, send-once references, or a port set;
//   - Ports keep a FIFO message queue; receivers block with a timeout and
//     wake on send or process exit;
//   - messages to kernel-object ports (task, host, thread) are handled as
//     MIG requests on the host (mig.cpp) and the reply is queued on the
//     reply port, as xnu's ipc_kobject_server does.
#pragma once

#include <array>
#include <atomic>
#include <condition_variable>
#include <chrono>
#include <cstdint>
#include <deque>
#include <functional>
#include <list>
#include <map>
#include <memory>
#include <mutex>
#include <optional>
#include <set>
#include <string>
#include <thread>
#include <vector>
#include "guest_memory.h"
#include "launchd_domain.h"
#include "wait_set.h"
#include "kqueue.h"
#include "exception_action.h"
#include "surface_memory.h"
#include "../guest/shim/pointer_bridge.h"

namespace ipa {

class Cpu;
class GuestThread;
class GuestMemory;
struct MemoryEntryBacking;
class Kernel;
struct Process;

enum class PortKind { Task, Host, Thread, Receive, Reply, Clock, Semaphore, Bootstrap, Voucher, Timer, MainDevice, IOIterator, IOSurfaceRoot, IOSurfaceConnection, BackBoardDisplay, TaskName, MemoryEntry, TaskIdentityToken, IOSurfaceSendRight };

// xnu-10002.81.5 kern/task_ident.c: proc_ident is a value snapshot; an
// identity token deliberately does not retain the task or BSD process.
struct TaskIdentity { uint64_t unique_id; uint32_t pid, pid_version; };

// 21D61 IOSurface is shared by IOSurfaceClient mappings and independent
// IOSurfaceSendRight wrappers. No object field is a pointer into one task.
struct SurfaceObject {
    std::shared_ptr<SurfaceStorage> storage;
    std::array<uint8_t, 0xa68> description{};
    uint32_t id = 0, seed = 0, write_unlocks = 0;
    uint32_t device_map_cache_attribute = 0, purgeable = 0, ledger_owner = 0;
    std::optional<TaskIdentity> ledger_owner_identity;
    int32_t ledger_tag = 0;
    bool no_footprint = false;
    std::string name;
    uint32_t attachment_generation = 0;
    struct Attachment {
        std::vector<uint8_t> bytes;
        std::vector<size_t> references;
        size_t object_count;
    };
    std::map<std::string, Attachment> attachments;
    uint32_t attachments_size = 8;
};

struct SurfaceSendRight {
    std::shared_ptr<SurfaceObject> surface;
    bool holds_use = false;
    ~SurfaceSendRight();
};

struct Port;
struct SendPossibleRequest {
    uint32_t name;
    std::shared_ptr<Port> notify;
    bool armed;
    bool dead_name_uref = false;
};
// xnu-10002.81.5 bank/bank_types.h: immutable proc_persona_info captured at
// bank_task_alloc_init. Objects retained in a message outlive the sender.
struct BankTask {
    uint64_t unique_pid;
    int32_t pid;
    uint32_t flags, pid_version, persona_id, uid, gid;
    std::array<uint8_t, 16> uuid;
};
static_assert(sizeof(BankTask) == 48);
using BankTaskRef = std::shared_ptr<const BankTask>;
struct BankValue {
    // No holder = BANK_DEFAULT_TASK_VALUE; a single task in all five roles
    // represents BANK_TASK. Other tuples identify a BANK_ACCOUNT.
    BankTaskRef holder, merchant, originator, proximate, group;
    bool operator==(const BankValue&) const = default;
    bool is_task() const {
        return holder && holder == merchant && holder == originator && holder == proximate && holder == group;
    }
};
// A managed receive right belongs to the check-in reply while in transit,
// then to its name in the guest space. Discarding either ends the check-in.
struct ServiceCheckin {};
struct MigCall;
struct MachMessage {
    // xnu-10002.81.5 ipc_kmsg_init_trailer(TASK_NULL), mach/message.h
    // KERNEL_{AUDIT,SECURITY}_TOKEN_VALUE. User sends replace both on copyin.
    std::array<uint32_t, 8> audit{};
    std::array<uint32_t, 2> security{0, 1};
    struct PortDescriptor { size_t offset; std::shared_ptr<Port> port; };
    std::vector<PortDescriptor> rights;
    std::shared_ptr<Port> header_reply; // ordinary user message, right in transit
    // Normal send rights in a user message live until copyout or disposal.
    bool holds_destination_send = false, holds_reply_send = false;
    std::shared_ptr<Port> voucher;
    std::shared_ptr<Port> service_right; // descriptor at offset 28 in a launchd reply or kernel PD notification
    std::shared_ptr<ServiceCheckin> service_checkin;
    std::vector<uint8_t> bytes;  // header (receiver view) + body; msgh_size = bytes.size()
    std::vector<uint8_t> aux; // ipc_kmsg auxiliary header and opaque payload
    struct Ool {
        size_t descriptor_offset;  // descriptor whose address is set on receive
        std::vector<uint8_t> data;
    };
    std::vector<Ool> ool;
};

struct Port {
    Kernel* receiver = nullptr; // ipc_port.ip_receiver, under the domain lock
    uint32_t receiver_name = 0;
    std::optional<std::weak_ptr<Port>> destroyed_notify; // ip_pdrequest send-once right
    std::weak_ptr<Port> in_transit_to; // ip_destination of an in-transit receive right
    uint64_t receiver_generation = 0; // invalidates existing receive waits on ipc_mqueue_changed
    bool active = true;
    bool special_reply = false;
    uint32_t service_job_pid = 0; // launchd's declared owner of this service
    std::shared_ptr<std::vector<uint8_t>> launchd_bootstrap;
    bool system_domain = false;   // the owner is a daemon of the system domain
    bool host_service_port() const { return service_job_pid || kind == PortKind::BackBoardDisplay; }
    std::weak_ptr<ServiceCheckin> service_checkin;
    PortKind kind = PortKind::Receive;
    bool counts_send_rights() const {
        return kind == PortKind::Receive || kind == PortKind::Reply ||
               kind == PortKind::MemoryEntry || kind == PortKind::TaskIdentityToken || kind == PortKind::Semaphore ||
               kind == PortKind::IOSurfaceSendRight || kind == PortKind::IOSurfaceConnection;
    }
    std::optional<TaskIdentity> task_identity;
    std::shared_ptr<Port> io_iterator_match;
    bool io_iterator_consumed = false, io_connection_closed = false;
    struct IOSurfaceListener { std::shared_ptr<Port> wake_port; uint64_t callback; };
    std::map<uint64_t, IOSurfaceListener> io_surface_listeners; // keyed by callback refcon
    struct Surface : SurfaceMemory {
        Surface() = default;
        Surface(const SurfaceMemory& memory, std::shared_ptr<SurfaceObject> value)
            : SurfaceMemory(memory), object(std::move(value)) {}
        Surface(const Surface&) = delete;
        Surface& operator=(const Surface&) = delete;
        Surface(Surface&&) noexcept = default;
        Surface& operator=(Surface&&) noexcept;
        ~Surface();
        std::shared_ptr<SurfaceObject> object;
        uint32_t readers = 0, writers = 0;
        bool released = false;
        std::array<uint32_t, 2> uses{};
    };
    uint32_t io_owner_pid = 0;
    std::map<uint32_t, Surface> surfaces;
    std::map<uint32_t, std::deque<Surface>> retired_surfaces;
    std::shared_ptr<SurfaceSendRight> surface_send_right;
    std::unique_ptr<BankValue> bank;
    uint64_t object = 0;  // kernel object (thread: pthread_t)
    uint64_t memory_size = 0; uint32_t memory_prot = 0; // vm_named_entry extent and protection
    uint64_t memory_data_offset = 0;
    std::shared_ptr<MemoryEntryBacking> memory_backing; // survives source unmap and address reuse
    std::weak_ptr<GuestThread> thread_object; // retains identity across IPC transfers and pthread address reuse
    std::deque<MachMessage> queue;
    std::list<std::weak_ptr<SendPossibleRequest>> send_possible_requests;
    // xnu-10002.81.5 osfmk/mach/port.h and ipc/ipc_mqueue.c.
    static constexpr uint32_t default_limit = 5, max_limit = 1024, kernel_limit = 65534;
    uint32_t queue_limit = default_limit, reserved_slots = 0;
    struct Sender { GuestThread& thread; bool granted = false; };
    std::list<Sender*> send_waiters;
    uint32_t seqno = 0;
    uint32_t send_rights = 0, make_send_count = 0; // ipc_port.ip_{srights,mscount}
    std::optional<std::weak_ptr<Port>> no_senders_notify;
    uint64_t context = 0;
    bool guarded = false, strict_guard = false, immovable_receive = false;
    uint32_t construct_flags = 0;
    std::set<uint32_t> port_sets; // waitq links in this receiver's IPC space
    int64_t sem_count = 0;     // semaphore value
    bool sem_active = true, sem_lifo = false;
    std::optional<TaskIdentity> sem_owner;
    std::list<bool*> sem_waiters; // pending grants; waiter owns its flag under mutex_
};

struct PortEntry {
    uint32_t right_types() const;
    std::shared_ptr<SendPossibleRequest> send_possible;
    std::shared_ptr<Port> port;  // null for port sets
    std::shared_ptr<ServiceCheckin> service_checkin;
    bool receive = false;
    uint32_t send_refs = 0;
    uint32_t send_once = 0;
    bool is_pset = false;
    std::set<uint32_t> members;  // port set: member receive-right names
    std::vector<uint32_t> ready_members; // ordered preposts in this set
    void unlink_member(uint32_t name) {
        members.erase(name);
        std::erase(ready_members, name);
    }
};

struct IpcDomain {
    // IOPMrootDomain::initializeBootSessionUUID: one identity for this virtual
    // boot, shared by every task. Lazy initialization is guarded by mutex.
    std::optional<std::array<char, 37>> boot_session_uuid;
    std::optional<std::array<char, 13>> sandbox_sentinel; // 21D61 boot-scoped .sb-%08x namespace
    std::optional<std::array<uint8_t, 64>> sandbox_signing_key; // protected by mutex, virtual boot lifetime
    struct NamedSemaphore { uint32_t mode; std::shared_ptr<Port> object; };
    std::mutex named_semaphore_mutex; // separate from the Mach lock while allocating an fd
    std::map<std::string, NamedSemaphore> named_semaphores;
    std::mutex mutex;
    WaitSet changed;
    std::map<std::string, std::shared_ptr<Port>> services;
    // Jobs this runner launched (it plays launchd), by PID: what launchd's
    // job attributes (routine 712) report for them.
    struct Job { std::string label, bundle_id, program; std::array<uint32_t, 8> audit_token{}; };
    std::map<uint32_t, Job> jobs;
    // itk_task_ports[TASK_FLAVOR_NAME] per task (object = pid), created on
    // first task_name_for_pid.
    std::map<uint32_t, std::shared_ptr<Port>> task_names;
    std::shared_ptr<Port> bootstrap;
    std::shared_ptr<Port> main_device;
    std::shared_ptr<Port> surface_root;
    std::optional<LaunchdLibraryTree> library_tree;
    struct ServiceInstance {
        std::shared_ptr<Port> listener = std::make_shared<Port>();
        bool preparing = true;
        std::string error;
    };
    using ServiceKey = std::pair<std::string, std::optional<std::array<uint8_t, 16>>>;
    std::map<std::string, LaunchdServiceBundle> system_bundles;
    std::map<ServiceKey, ServiceInstance> system_instances;
    // Called outside the Mach lock. Maps a discovered service in a separate
    // task and starts its initial thread with the supplied check-in port.
    std::function<std::string(Process&, const LaunchdServiceBundle&, const std::shared_ptr<Port>&)> start_service;
    std::vector<std::weak_ptr<Port>> surface_connections;
    std::vector<std::weak_ptr<SurfaceObject>> surface_objects; // includes port-only objects
    uint32_t next_surface_id = 1;
    std::vector<std::weak_ptr<Port>> bank_vouchers; // ipc_voucher.c iv_dedup, shared across tasks
    std::atomic<uint32_t> next_task{0};
    std::map<uint32_t, Process*> live_tasks; // protected by the IPC domain mutex
    uint64_t retired_zero_fills = 0, retired_purges = 0;
    struct HostStatisticsCache {
        std::chrono::steady_clock::time_point window;
        unsigned requests = 0, limit = 0;
        std::array<uint32_t, 38> words{};
        bool valid = false;
    };
    std::array<HostStatisticsCache, 5> vm_stats_cache;
    HostStatisticsCache cpu_stats_cache; // HOST_CPU_LOAD_INFO, shared by host_statistics and host_statistics64
    bool count_vm(std::array<uint64_t, 15>& counts, uint64_t& external) const; // caller holds the IPC domain mutex
    uint64_t next_activity_id = 1;
    // host_notify.c owns one send-once reservation per request, including
    // duplicate registrations. Drop reservations immediately on port death.
    std::array<std::list<std::shared_ptr<Port>>, 2> calendar_requests;
    std::set<Kernel*> continuous_timer_owners; // guarded by mutex, removed during process teardown
    std::shared_ptr<class HostCalendarListener> calendar_listener;
};

// kern_sig.c siginit/setsigvec; sys/signalvar.h sigprop.
bool signal_ignored(unsigned signal, uint64_t handler);

class Kernel {
public:
    Kernel(Process& process, std::shared_ptr<IpcDomain> domain);
    ~Kernel();
    std::optional<uint32_t> resident_pid_version(uint64_t pid);
    bool terminate_space();
    void attach_service(const LaunchdServiceBundle&, const std::shared_ptr<Port>&,
                        const std::array<uint32_t, 8>& creator);
    bool subscribe_pointer(uint32_t port);
    void post_pointer(const IPAPointerEvent& event);
    bool next_pointer(IPAPointerEvent& event);
    // Returns true if the trap/syscall was handled (registers updated).
    bool handle(Cpu& cpu, int64_t number);

    // BSD syscalls (bsd.cpp); called without the Mach lock held.
    bool bsd(Cpu& cpu, int64_t number);
    void interrupt_waits();
    void file_events_changed(Cpu&);
    void network_events_changed();
    void stop_timer_service();
    void retire_calendar_ports();
    // ipc_thread_terminate releases one send right per registered exception.
    // Called outside the IPC and Process::threads_mutex_ locks; idempotent.
    void release_thread_exception_ports(GuestThread&);

    // Thread port name for a guest thread (one send right), creating it once.
    uint32_t thread_port(uint64_t pthread) {
        std::lock_guard lock(mutex_);
        ensure_task();
        return thread_port_for(pthread);
    }

    // Registered by libpthread (bsdthread_register).
    struct PthreadRegistration {
        uint64_t threadstart = 0, wqthread = 0;
        uint32_t pthread_size = 0, tsd_offset = 0, dispatch_queue_offset = 0;
        uint32_t return_to_kernel_offset = 0, mach_thread_self_offset = 0;
        bool registered = false;
    } pthread_reg;
    uint64_t dispatch_serial_offset = 0, dispatch_label_offset = 0;
    bool workqueue_open = false;

    struct SigAction {
        uint64_t handler = 0, tramp = 0;
        uint32_t mask = 0;
        int32_t flags = 0;
    };
    SigAction sigactions[32];
    std::mutex bsd_mutex;
    // proc_dirtycontrol state for this task, guarded by the IPC domain mutex.
    bool activity_tracked = false, activity_dirty = false, launch_in_progress = false;
    // A signal that the calling thread raises on itself, after the result of its
    // system call is set. false: it would stay pending or stop the process.
    struct MemoryException { uint64_t address; uint32_t syndrome; };
    bool raise_signal(Cpu&, unsigned signal, const MemoryException* = nullptr);
    // BSD fallback for EXC_BAD_ACCESS, after JIT has restored the faulting PC.
    // Unhandled faults retain a diagnostic report. Mach handlers are explicit
    // unsupported interfaces until exception message delivery is implemented.
    bool memory_exception(Cpu&, uint64_t address, uint32_t code, uint32_t syndrome);
    uint64_t next_thread_id = 0x1000;

    uint32_t task_port() const { return task_port_; }
    uint32_t host_port() const { return host_port_; }
    void install_bootstrap_endpoint(const std::vector<std::string>& mach_services, const std::vector<std::string>& system_services = {});
    // A system service that IPAShim provides inside its client process.
    void declare_shim_service(const std::string& name);
    void register_job(const std::string& program);
    // xnu task fields reported by TASK_DYLD_INFO, populated by exec from
    // dyld's real __all_image_info section (kern_exec.c / mach_loader.c).
    uint64_t dyld_info_address = 0, dyld_info_size = 0;
    bool dyld_info_final = false;
    bool shared_region_detached = false;
    std::atomic<bool> disallow_map_with_linking{false};

private:
    Process& process_;
    bool sandbox_query(Cpu&);
    static void queue_message(Port& port, MachMessage message);
    PortEntry* ready_receiver(uint32_t name, uint32_t& member, bool rotate = false);
    uint64_t copy_message(Port& src, uint32_t receive_name, uint64_t buffer, uint64_t options, uint64_t aux_addr = 0);
    uint64_t receive_error(Port&, uint32_t member, uint64_t buf, uint32_t capacity, uint64_t options, uint64_t aux_addr);
    std::array<uint32_t, 32> signal_posts_{}; // kern_sig.c NOTE_SIGNAL occurrences per process
    bool refresh_event_notes(Kqueue& q);
    int change_note(Cpu&, Kqueue&, Kevent&, uint64_t id, bool dynamic, bool automatic,
                    std::shared_ptr<Kqueue::SyncWait>& wait);
    int apply_changes(Cpu&, const std::shared_ptr<Kqueue>&, uint64_t id, bool dynamic, bool workq,
                      uint64_t changes, int nchanges, uint64_t outputs, int capacity, int& count,
                      std::unique_lock<std::mutex>* wait_lock = nullptr);
    void service_timers();
    AlarmClock timer_cv_;
    std::thread timer_service_;
    bool timers_stopping_ = false;
    std::map<std::weak_ptr<Kqueue>, uint64_t, std::owner_less<>> timer_queues_;
    // xnu-10002.81.5 kern/mk_timer.c: one armed deadline per timer port.
    struct MkTimer { bool armed = false; uint64_t deadline = 0; };
    std::map<std::weak_ptr<Port>, MkTimer, std::owner_less<>> mk_timers_;
    uint64_t mk_timer_call(Cpu& cpu, int64_t number);
    bool fire_mk_timers(uint64_t now, std::optional<uint64_t>& next); // holds mutex_
    struct EventData { uint64_t address = 0, remaining = 0; bool stack = false; };
    int collect_events(Kqueue&, Kevent*, int capacity, EventData&, unsigned bucket = 0);
    void notify_event_queues(Cpu&);
    bool notify_event_queues();
    bool deliver_port_event(Kevent&, EventData&);
    friend struct MigCall;
    bool workqueue_call(Cpu&, int64_t syscall);
    bool thread_switch(Cpu&);
    bool scheduler_yield(Cpu&, bool depress);
    bool add_workqueue_worker(Process&); // holds mutex_
    int workq_stack_events(const std::shared_ptr<Kqueue>&, uint64_t id, unsigned bucket,
                           uint64_t user, Cpu* returning, uint64_t& sp, int& count);
    uint32_t workqueue_workers_ = 0, workqueue_busy_ = 0;
    uint32_t workqueue_constrained_ = 0;
    std::array<unsigned, 5> cooperative_scheduled_{};
    bool cooperative_allowed(unsigned tier) const; // holds mutex_
    int set_self_qos(Cpu&, uint32_t priority);
    int unbind_workqueue_event(Cpu&);
    int set_self_voucher(Cpu&, uint32_t name);
    int change_explicit_qos(Cpu&, bool start);
    int dispatch_qos_override(Cpu&, bool reset);
    int workloop_ctl(Cpu&);
    // xnu thread_policy.c task_get_default_manager_qos for a UI-interactive
    // app, encoded by _pthread_priority_make_from_thread_qos(qos, 0, 0).
    uint32_t event_manager_priority_ = 0x20ff;
    struct WorkRequest { uint32_t priority; uint64_t workloop = 0; unsigned bucket = 0; bool cooperative = false; };
    std::deque<WorkRequest> workqueue_requests_;
    std::deque<WorkRequest>::iterator next_workqueue_request();
    bool redrive_workloop(Process&, uint64_t, Kqueue&, unsigned bucket = 0);
    bool redrive_workq();
    bool ulock(Cpu&, int64_t syscall);
    bool kevent(Cpu&, bool dynamic, bool legacy = false);
    std::map<uint64_t, std::shared_ptr<Kqueue>> workloops_;
    std::shared_ptr<Kqueue> workq_events_;
    struct LockWaiter { GuestThread& thread; bool ready; };
    struct UserLock {
        uint32_t opcode = 0;
        uint64_t owner = 0;
        std::deque<LockWaiter*> waiters;
    };
    std::map<uint64_t, UserLock> user_locks_;
    bool psynch_mutex(Cpu&, bool drop);
    void drop_mutex_locked(uint64_t address, uint32_t next, bool firstfit);
    bool psynch_condition(Cpu&, int64_t syscall);
    struct ConditionQueue {
        struct Entry {
            uint32_t sequence;
            bool* awakened; // non-null while a guest thread is blocked here
            unsigned preposts; // zero for a broadcast marker
            uint64_t thread = 0;
        };
        std::list<Entry> entries;
        uint32_t latest = 0, served = 0;
        void update(uint32_t l, uint32_t s, bool fresh);
        uint32_t finish(uint32_t increment);
        uint32_t broadcast(uint32_t upto);
        uint32_t signal(uint32_t first, uint32_t upto, uint64_t thread);
        std::list<Entry>::iterator position(uint32_t sequence);
    };
    std::map<uint64_t, std::shared_ptr<ConditionQueue>> conditions_;
    struct MutexWaiter { uint32_t sequence, result = 0; };
    struct MutexQueue {
        std::deque<MutexWaiter*> waiters;
        uint32_t preposts = 0, expected = 0;
    };
    std::map<uint64_t, MutexQueue> mutex_queues_;
    bool psynch_rwlock(Cpu&, int64_t syscall);
    struct RwQueue {
        struct Waiter { uint32_t sequence; bool writer; uint32_t grant = 0; };
        std::list<Waiter*> waiters; // ordered by guest generation
        std::chrono::steady_clock::time_point last_used{};
        bool init_seen = false, overlap = false;
        uint32_t previous_unlock = 0x80, last_state = 1, next_state = 1;
        uint32_t missing = 0, prepost_limit = 0, prepost_state = 1;
        uint32_t grant(uint32_t state);
    };
    std::map<uint64_t, RwQueue> rw_queues_;
    std::chrono::steady_clock::time_point next_rw_cleanup_{};

    void ensure_task();
    uint32_t new_name();
    uint32_t insert_port(std::shared_ptr<Port> port, bool receive, uint32_t send_refs);
    PortEntry* entry(uint32_t name);
    uint32_t thread_port_for(uint64_t pthread);
    uint32_t clock_port(uint32_t clock_id);
    uint64_t create_voucher(Cpu& cpu);
    BankTaskRef bank_task_;
    // sync_sema.c: the owning task's semaphore_list does not own a ref.
    std::vector<std::weak_ptr<Port>> owned_semaphores_;
    void deactivate_semaphore(Port&);
    BankTaskRef bank_task();
    std::shared_ptr<Port> bank_port(std::optional<BankValue> value);
    std::shared_ptr<Port> send_bank_voucher(Cpu&, BankValue value);
    uint32_t receive_bank_voucher(BankValue value);
    uint32_t lookup_semaphore(uint32_t name, std::shared_ptr<Port>& result);
    bool named_semaphore_call(Cpu&, int64_t number);
    uint64_t wait_on_semaphore(Cpu&, std::unique_lock<std::mutex>&, const std::shared_ptr<Port>&,
                               const std::shared_ptr<Port>& signal, bool timed, uint32_t sec, uint32_t nsec,
                               bool cancellable, bool* blocked);
    uint64_t semaphore_wait(Cpu& cpu, std::unique_lock<std::mutex>& lock, uint32_t wait_name,
                            std::optional<uint32_t> signal_name, bool timed, uint32_t sec, uint32_t nsec,
                            bool cancellable = false, bool* blocked = nullptr);
    uint64_t post_semaphore(Port& s, bool all);
    uint64_t semaphore_signal(uint32_t name, bool all);

    uint64_t vm_allocate(Cpu& cpu, uint64_t target, uint64_t address_ptr, uint64_t size, uint32_t flags);
    uint64_t vm_map(Cpu& cpu, uint64_t target, uint64_t address_ptr, uint64_t size, uint64_t mask, uint64_t flags,
                    uint64_t prot);
    uint64_t map_anonymous(Cpu&, uint64_t& address, uint64_t size, uint64_t mask, uint32_t flags,
                           unsigned current, unsigned maximum);
    uint64_t port_allocate(Cpu& cpu, uint32_t task, uint32_t right, uint64_t name_ptr);
    uint64_t port_construct(Cpu& cpu, uint32_t task, uint64_t options_ptr, uint64_t context, uint64_t name_ptr);
    uint64_t port_destruct(Cpu& cpu, uint32_t task, uint32_t name, int32_t srdelta, uint64_t guard);
    uint64_t port_destroy(Cpu& cpu, uint32_t name);
    uint64_t port_guard(Cpu& cpu, uint32_t task, uint32_t name, uint64_t guard, bool strict, bool remove);
    uint32_t port_context(Cpu& cpu, uint32_t name, bool set, uint64_t& context);
    void clear_receiver(uint32_t name, PortEntry& entry);
    void clear_port_set(uint32_t name, PortEntry& entry);
    std::weak_ptr<Port> pointer_port_;
    std::deque<IPAPointerEvent> pointer_events_;
    uint64_t request_notification(Cpu&);
    uint32_t request_no_senders(Cpu&, uint32_t name, uint32_t sync, const std::shared_ptr<Port>& notify,
                                uint32_t& previous);
    void set_named_sends(PortEntry&, uint32_t count);
    void release_send(Port&);
    void release_message_sends(Port& dest, MachMessage&);
    uint32_t request_send_possible(uint32_t name, bool immediate, const std::shared_ptr<Port>& notify,
                                   uint32_t& previous);
    void send_name_notification(const std::shared_ptr<Port>& notify, uint32_t id, uint32_t name);
    bool register_calendar_notification(Cpu&, const std::shared_ptr<Port>&, unsigned type);
    bool ensure_calendar_listener();
    static void send_calendar_notifications(IpcDomain&, bool clock_set);
    void fire_name_requests(Port&, bool dying);
    void delete_name_request(PortEntry&);
    bool release_receive(uint32_t name, PortEntry& entry);
    bool destroy_receive(const std::shared_ptr<Port>& port);
    void destroy_message_rights(MachMessage&);
    void discard_port(Port&);
    uint64_t port_deallocate(uint32_t task, uint32_t name);
    uint64_t port_mod_refs(Cpu& cpu, uint32_t task, uint32_t name, uint32_t right, int32_t delta);
    uint64_t port_insert_right(Cpu& cpu, uint32_t task, uint32_t name, uint32_t poly, uint32_t disposition);
    bool check_receive_move(Cpu& cpu, uint32_t name, bool ordinary_descriptor = false);
    uint64_t port_member(uint32_t task, uint32_t name, uint32_t pset, int op);

    struct SendHeader {
        uint32_t bits, size, remote, local, voucher;
        int32_t id;
    };
    uint64_t msg_send(Cpu& cpu, const SendHeader& h, uint64_t msg_addr, uint32_t desc_count,
                      std::unique_lock<std::mutex>& lock, uint64_t options, uint32_t timeout,
                      uint64_t aux_addr = 0, uint32_t aux_size = 0);
    void grant_senders(Port&, uint32_t slots);
    uint32_t get_queue_limit(uint32_t name, uint32_t& count, uint32_t& limit);
    void remove_message(Port&, bool delivered = false);
    uint64_t wait_send_slot(Cpu&, Port&, std::unique_lock<std::mutex>&, uint64_t options, uint32_t timeout);
    uint32_t copyout_send_right(const std::shared_ptr<Port>&, uint32_t type);
    uint32_t copyout_receive_right(const std::shared_ptr<Port>&);
    uint64_t bootstrap_request(Cpu&, const SendHeader&, const MachMessage&, const std::shared_ptr<Port>& reply,
                               std::unique_lock<std::mutex>&);
    uint64_t msg_receive(Cpu& cpu, std::unique_lock<std::mutex>& lock, uint32_t rcv_name, uint64_t buf,
                         uint32_t rcv_size, uint64_t options, uint32_t timeout_ms, uint64_t aux_addr = 0,
                         uint32_t aux_size = 0);
    uint64_t mach_msg2(Cpu& cpu, std::unique_lock<std::mutex>& lock);
    uint64_t mach_msg(Cpu& cpu, std::unique_lock<std::mutex>& lock, bool overwrite);
    void enqueue(Cpu&, const std::shared_ptr<Port>& port, MachMessage msg);
    // Kernel-object request; returns false (with cpu fault) when the routine is unknown.
    bool kobject_call(Cpu& cpu, const std::shared_ptr<Port>& port, const std::vector<uint8_t>& request,
                      MachMessage& reply);

    std::shared_ptr<IpcDomain> domain_;
    std::map<std::string, std::shared_ptr<Port>> shim_services_; // of this process, in front of the domain's
    std::mutex& mutex_;
    WaitSet& cv_;
    std::map<uint32_t, PortEntry> space_;
    std::map<uint64_t, uint32_t> thread_ports_;  // pthread -> thread port name
    uint32_t next_index_ = 1;
    uint32_t task_port_ = 0, host_port_ = 0;
    std::map<uint32_t, uint32_t> clock_ports_;  // clock id -> port name
    std::shared_ptr<Port> bootstrap_endpoint_; // receive side owned by the host
    struct UserDomain {
        uint32_t handle, session_uid, job_pid;
    };
    std::optional<UserDomain> foreground_domain_;
    std::optional<LaunchdProcessDomain> process_domain_;
    std::map<std::string, LaunchdServiceBundle> bundled_services_;
    // 21D61 launchd stores the UUID on the child of the service template.
    // A lookup without an instance UUID addresses the ordinary job.
    std::map<IpcDomain::ServiceKey, IpcDomain::ServiceInstance> service_instances_;
    std::map<std::string, std::shared_ptr<std::vector<uint8_t>>> service_bootstraps_;
    std::optional<LaunchdServiceBundle> service_job_;
    std::array<uint32_t, 8> service_creator_{};
    std::shared_ptr<Port> service_listener_;
    std::shared_ptr<Port> debug_control_port_;
    ExceptionActions exception_actions_; // task table exists from ipc_task_init
    bool task_statistics(const std::shared_ptr<Port>&, MigCall&); // false: another flavor
    void task_threads(Cpu&, MigCall&, MachMessage& answer);
    void thread_statistics(const std::shared_ptr<Port>&, MigCall&);
    void exception_ports(const std::shared_ptr<Port>&, int32_t id, MigCall&);
    void registered_ports(Cpu&, int32_t id, MigCall&, MachMessage& answer);
    std::array<std::shared_ptr<Port>, 3> registered_; // mach_ports_register, for children
    bool region_information(Cpu& cpu, uint32_t flavor);
    bool thread_information(Cpu& cpu, uint32_t flavor);
    bool vm_query(Cpu&, int32_t id, MigCall&);
    bool signal_return(Cpu&);
    bool process_call(Cpu&, int64_t number);
    std::atomic<int32_t> nice_{0};
    bool debug_control_dead_ = false;
    // xnu-10002.81.5 osfmk/kern/restartable.h: task_restartable_range_t.
    struct RestartableRange {
        uint64_t location;
        uint16_t length, recovery_offset;
        uint32_t flags;
    };
    static_assert(sizeof(RestartableRange) == 16);
    std::vector<RestartableRange> restartable_ranges_;
    int32_t register_restartable_ranges(Cpu& cpu, const std::vector<uint8_t>& request);
    int32_t synchronize_restartable_ranges(Cpu& cpu);
    bool restartable_sync_in_flight_ = false;
public:
    // Recovery address when pc lies in a registered range (restartable.c _ranges_lookup).
    // The ranges are immutable once registered (single-threaded registration).
    std::optional<uint64_t> restartable_recovery(uint64_t pc) const;
private:
};

}  // namespace ipa
