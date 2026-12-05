#include "kernel.h"

#include <algorithm>
#include <chrono>
#include <cstring>

#include "cpu.h"
#include "guest_process.h"
#include "layout.h"
#include "iosurface.h"

namespace ipa {

namespace {

const char* port_kind_name(PortKind kind) {
    switch (kind) {
    case PortKind::Task: return "task";
    case PortKind::Host: return "host";
    case PortKind::Thread: return "thread";
    case PortKind::Receive: return "receive";
    case PortKind::Reply: return "reply";
    case PortKind::Clock: return "clock";
    case PortKind::Semaphore: return "semaphore";
    case PortKind::Bootstrap: return "bootstrap";
    case PortKind::Voucher: return "voucher";
    case PortKind::Timer: return "timer";
    case PortKind::MainDevice: return "main device";
    case PortKind::IOIterator: return "IOKit iterator";
    case PortKind::IOSurfaceRoot: return "IOSurface root";
    case PortKind::IOSurfaceConnection: return "IOSurface connection";
    case PortKind::BackBoardDisplay: return "BackBoard display";
    case PortKind::TaskName: return "task name";
    case PortKind::MemoryEntry: return "memory entry";
    case PortKind::TaskIdentityToken: return "task identity token";
    case PortKind::IOSurfaceSendRight: return "IOSurface send-right identity";
    }
    return "unknown";
}

// xnu osfmk/mach/syscall_sw.h trap numbers (negated in x16).
enum : int64_t {
    kVmAllocateTrap = -10,
    kVmPurgableControlTrap = -11,
    kVmDeallocateTrap = -12,
    kVmProtectTrap = -14,
    kVmMapTrap = -15,
    kPortAllocateTrap = -16,       // (task, right, *name)
    kPortDeallocateTrap = -18,     // (task, name)
    kPortModRefsTrap = -19,        // (task, name, right, delta)
    kPortMoveMemberTrap = -20,     // (task, member, after)
    kPortInsertRightTrap = -21,    // (task, name, poly, polyPoly)
    kPortInsertMemberTrap = -22,   // (task, name, pset)
    kPortExtractMemberTrap = -23,  // (task, name, pset)
    kPortConstructTrap = -24,      // (task, *options, context, *name)
    kPortDestructTrap = -25,       // (task, name, srdelta, guard)
    kMachReplyPort = -26,
    kThreadGetSpecialReplyPort = -50, // xnu-10002.81.5 kern/syscall_sw.c
    kThreadSelfTrap = -27,
    kTaskSelfTrap = -28,
    kHostSelfTrap = -29,
    kMachMsgTrap = -31,
    kMachMsgOverwriteTrap = -32,
    kSemaphoreSignalTrap = -33,             // (signal_name)
    kSemaphoreSignalAllTrap = -34,          // (signal_name)
    kSemaphoreSignalThreadTrap = -35,       // (signal_name, thread_name)
    kSemaphoreWaitTrap = -36,               // (wait_name)
    kSemaphoreWaitSignalTrap = -37,         // (wait_name, signal_name)
    kSemaphoreTimedwaitTrap = -38,          // (wait_name, sec, nsec)
    kSemaphoreTimedwaitSignalTrap = -39,    // (wait_name, signal_name, sec, nsec)
    kPortGetAttributesTrap = -40, // xnu-10002.81.5 kern/syscall_sw.c
    kPortGuardTrap = -41, kPortUnguardTrap = -42, // xnu-10002.81.5 osfmk/kern/syscall_sw.c
    kMachMsg2Trap = -47,
    kPortTypeTrap = -76, kPortRequestNotificationTrap = -77, // xnu-10002.81.5 kern/syscall_sw.c
    kTimebaseInfoTrap = -89,
};

// kern_return_t / mach_msg_return_t (mach/kern_return.h, mach/message.h).
constexpr uint64_t KERN_SUCCESS = 0, KERN_INVALID_ADDRESS = 1, KERN_NO_SPACE = 3, KERN_INVALID_ARGUMENT = 4,
                   KERN_INVALID_NAME = 15, KERN_INVALID_TASK = 16, KERN_INVALID_RIGHT = 17, KERN_INVALID_VALUE = 18,
                   KERN_UREFS_OVERFLOW = 19;
constexpr uint64_t MACH_SEND_INVALID_DATA = 0x10000002, MACH_SEND_INVALID_DEST = 0x10000003,
                   MACH_SEND_MSG_TOO_SMALL = 0x10000008, MACH_SEND_INVALID_REPLY = 0x10000009,
                   MACH_SEND_INVALID_RIGHT = 0x1000000a, MACH_SEND_INVALID_HEADER = 0x10000010,
                   MACH_SEND_INVALID_OPTIONS = 0x10000013, MACH_RCV_INVALID_NAME = 0x10004002,
                   MACH_RCV_TIMED_OUT = 0x10004003, MACH_RCV_TOO_LARGE = 0x10004004,
                   MACH_RCV_INTERRUPTED = 0x10004005, MACH_RCV_INVALID_DATA = 0x10004008;

constexpr uint64_t MACH_SEND_MSG = 0x1, MACH_RCV_MSG = 0x2, MACH_RCV_LARGE = 0x4, MACH_RCV_TIMEOUT = 0x100;
constexpr uint64_t MACH64_MSG_VECTOR = 0x0000000100000000ull;
// xnu-10002.81.5 mach/message.h, ipc/mach_msg.c ipc_kmsg_max_{body,aux_data}_space.
constexpr uint64_t kKobjectCall = 2ull << 32, kMqCall = 4ull << 32, kCfiOptions = 30ull << 32;
constexpr uint32_t kMaxBody = 48 * 1024 * 1024 - 68, kMaxAux = 1024;
constexpr uint32_t MACH_RCV_INVALID_ARGUMENTS = 0x10004013;
struct MsgVector { uint64_t data, receive; uint32_t send_size, receive_size; };
static_assert(sizeof(MsgVector) == 24);

// Dispositions / received right types.
enum : uint32_t {
    MOVE_RECEIVE = 16, MOVE_SEND = 17, MOVE_SEND_ONCE = 18, COPY_SEND = 19, MAKE_SEND = 20, MAKE_SEND_ONCE = 21,
    PORT_RECEIVE = 16, PORT_SEND = 17, PORT_SEND_ONCE = 18,
};
constexpr uint32_t MACH_MSGH_BITS_COMPLEX = 0x80000000u;

// mach_port_right_t
enum : uint32_t { RIGHT_SEND = 0, RIGHT_RECEIVE = 1, RIGHT_SEND_ONCE = 2, RIGHT_PORT_SET = 3, RIGHT_DEAD_NAME = 4 };

// xnu-10002.81.5 mach/vm_statistics.h
constexpr uint32_t VM_FLAGS_ANYWHERE = 0x1, VM_FLAGS_PURGABLE = 0x2, VM_FLAGS_PERMANENT = 0x80,
                   VM_FLAGS_OVERWRITE = 0x4000;

// xnu-10002.81.5 mach/port.h, ipc/mach_port.c mach_port_guard_exception,
// mach_port_guard_ast, kern/task.c task_set_exc_guard_ctrl_port_default.
enum class GuardReason : uint32_t {
    Destroy = 1, ModRefs = 2, InvalidOptions = 3, SetContext = 4, Unguarded = 8, IncorrectGuard = 16,
    Immovable = 32, InvalidRight = 256, InvalidName = 512, InvalidValue = 1024, InvalidArgument = 2048,
    KernFailure = 1u << 14, SendInvalidVoucher = 1u << 17
};

uint32_t port_violation(Cpu& cpu, uint32_t name, uint64_t context, GuardReason reason, uint32_t error) {
    const uint32_t flavor = static_cast<uint32_t>(reason);
    if (flavor > 128 && !cpu.proc.static_trust.value_or(false)) {
        // The third-party bits of the stock iOS task_exc_guard_default are zero.
        // Runtime CMS platform classification isn't available for external signers.
        if (cpu.proc.executable_signature && cpu.proc.executable_signature->cms_signed)
            cpu.fault("EXC_GUARD task platform classification is not implemented for this CMS signer", cpu.pc() - 4, 0);
        return error;
    }
    // kern/exc_guard.h EXC_GUARD_ENCODE_*; the subcode is the port's context.
    const uint64_t code = (1ull << 61) | (uint64_t(flavor) << 32) | name;
    char detail[144];
    std::snprintf(detail, sizeof detail, "EXC_GUARD MACH_PORT flavor=%u code=%#llx subcode=%#llx",
                  flavor, (unsigned long long)code, (unsigned long long)context);
    cpu.fault(detail, cpu.pc() - 4, 0);
    return error;
}

int guest_prot(uint64_t vm_prot) {
    int p = kProtNone;
    if (vm_prot & 1) p |= kProtRead;
    if (vm_prot & 2) p |= kProtWrite;
    if (vm_prot & 4) p |= kProtExec;
    return p;
}

// Right type the receiver holds for a transferred disposition.
uint32_t received_type(uint32_t disposition) {
    switch (disposition) {
    case MOVE_RECEIVE: return PORT_RECEIVE;
    case MOVE_SEND: case COPY_SEND: case MAKE_SEND: return PORT_SEND;
    case MOVE_SEND_ONCE: case MAKE_SEND_ONCE: return PORT_SEND_ONCE;
    default: return 0;
    }
}

template <typename T>
void put(std::vector<uint8_t>& b, size_t at, T v) {
    std::memcpy(b.data() + at, &v, sizeof(T));
}
template <typename T>
T get(const std::vector<uint8_t>& b, size_t at) {
    T v;
    std::memcpy(&v, b.data() + at, sizeof(T));
    return v;
}

uint32_t trailer_size(uint64_t options) {
    switch ((options >> 24) & 0xf) {  // MACH_RCV_TRAILER_ELEMENTS
    case 0: return 8;    // mach_msg_trailer_t
    case 1: return 12;   // seqno
    case 2: return 20;   // security
    case 3: return 52;   // audit
    case 4: return 60;   // context
    case 7: return 64;   // av (msgh_ad)
    default: return 68;  // labels = mach_msg_mac_trailer_t = MAX_TRAILER_SIZE
    }
}

}  // namespace

// --- port name space ---------------------------------------------------------

uint32_t Kernel::new_name() {
    // Mach port names: (table index << 8) | generation; generation 3 like the
    // first names xnu hands out (e.g. 0x103).
    return (next_index_++ << 8) | 3;
}

// xnu-10002.81.5 osfmk/kern/mk_timer.c and mach/mach_traps.h:
//   91 create() -> receive right name (MACH_PORT_NULL on failure)
//   92 destroy(name)                 ipc_right_destroy of the receive right
//   93 arm(name, expire_time)        deadline in mach_absolute_time units
//   94 cancel(name, *result_time)    previous armed deadline or 0
//   95 arm_leeway(name, flags, expire_time, leeway)
// ipc_port_translate_receive: unknown name KERN_INVALID_NAME, no receive
// right KERN_INVALID_RIGHT; not a timer port KERN_INVALID_ARGUMENT. A deadline
// already in the past fires immediately (thread_call_enter1). Leeway only
// widens coalescing, so firing at the deadline is within contract.
uint64_t Kernel::mk_timer_call(Cpu& cpu, int64_t number) {
    if (number == -91) {
        auto p = std::make_shared<Port>();
        p->kind = PortKind::Timer;
        const uint32_t name = insert_port(p, true, 0);
        mk_timers_[p] = {};
        if (!timer_service_.joinable()) {
            try { timer_service_ = std::thread(&Kernel::service_timers, this); }
            catch (const std::system_error&) { space_.erase(name); mk_timers_.erase(p); return 0; }
        }
        return name;
    }
    const uint32_t name = uint32_t(cpu.x(0));
    PortEntry* e = entry(name);
    if (!e) return KERN_INVALID_NAME;
    if (!e->receive || !e->port) return KERN_INVALID_RIGHT;
    if (e->port->kind != PortKind::Timer) return KERN_INVALID_ARGUMENT;
    auto timer = mk_timers_.find(e->port);
    if (timer == mk_timers_.end()) return KERN_INVALID_ARGUMENT;
    switch (number) {
    case -92:
        mk_timers_.erase(timer);
        clear_receiver(name, *e);
        discard_port(*e->port);
        space_.erase(name);
        return KERN_SUCCESS;
    case -93:
    case -95:
        timer->second.armed = true;
        timer->second.deadline = number == -93 ? cpu.x(1) : cpu.x(2);
        timer_cv_.notify_one();
        return KERN_SUCCESS;
    case -94: {
        const uint64_t armed = timer->second.armed ? timer->second.deadline : 0;
        timer->second.armed = false;
        if (cpu.x(1) && !cpu.proc.mem.store<uint64_t>(cpu.x(1), armed)) return 5; // KERN_FAILURE (copyout)
        return KERN_SUCCESS;
    }
    }
    return KERN_INVALID_ARGUMENT;
}

uint32_t Kernel::insert_port(std::shared_ptr<Port> port, bool receive, uint32_t send_refs) {
    const uint32_t name = new_name();
    PortEntry& e = space_[name];
    e.port = std::move(port);
    e.receive = receive;
    if (receive) {
        e.port->receiver = this;
        e.port->receiver_name = name;
    }
    set_named_sends(e, send_refs);
    return name;
}

// xnu-10002.81.5 ipc/mach_port.c mach_port_names_helper and mach_port_type:
// a dead send right reports a dead name. Live entries also expose requests.
uint32_t PortEntry::right_types() const {
    if (port && !port->active) return 1u << 20;
    uint32_t type = 0;
    if (send_refs) type |= 1u << 16;
    if (receive) type |= 1u << 17;
    if (send_once) type |= 1u << 18;
    if (is_pset) type |= 1u << 19;
    if (send_possible && send_possible->notify)
        type |= 0xc0000000u | (send_possible->armed ? 0 : 0x20000000u);
    return type;
}

PortEntry* Kernel::entry(uint32_t name) {
    auto it = space_.find(name);
    if (it == space_.end()) return nullptr;
    auto& e = it->second;
    // xnu-10002.81.5 ipc_right.c ipc_right_check: convert a dead send-once
    // to one dead-name uref and account for the notification exactly once.
    if (e.port && !e.port->active) {
        if (e.send_once) { e.send_refs += e.send_once; e.send_once = 0; }
        if (e.send_possible && e.send_possible->dead_name_uref) {
            if (e.send_refs < 65535) ++e.send_refs;
            e.send_possible.reset();
        }
    }
    return &e;
}

uint32_t Kernel::thread_port_for(uint64_t pthread) {
    auto it = thread_ports_.find(pthread);
    if (it != thread_ports_.end()) {
        ++space_[it->second].send_refs;
        return it->second;
    }
    auto p = std::make_shared<Port>();
    p->kind = PortKind::Thread;
    p->object = pthread;
    p->thread_object = process_.find_thread(pthread);
    const uint32_t name = insert_port(p, false, 1);
    thread_ports_[pthread] = name;
    return name;
}

uint32_t Kernel::clock_port(uint32_t clock_id) {
    auto it = clock_ports_.find(clock_id);
    if (it != clock_ports_.end()) {
        ++space_[it->second].send_refs;
        return it->second;
    }
    auto p = std::make_shared<Port>();
    p->kind = PortKind::Clock;
    p->object = clock_id;
    const uint32_t name = insert_port(p, false, 1);
    clock_ports_[clock_id] = name;
    return name;
}

uint64_t Kernel::create_voucher(Cpu& cpu) {
    // xnu-10002.81.5 osfmk/ipc/mach_kernelrpc.c host_create_mach_voucher_trap,
    // bsd/libkern/copyio.h and osfmk/ipc/ipc_voucher.c ipc_create_mach_voucher:
    // copy the entire user recipe, validate item sizes, copy out a send name.
    auto* host = entry(uint32_t(cpu.x(0)));
    if (!host || !host->send_refs || host->port->kind != PortKind::Host) return MACH_SEND_INVALID_DEST;
    const int32_t size = int32_t(cpu.x(2));
    if (size < 0) return KERN_INVALID_ARGUMENT;
    if (size > 5120) return uint32_t(-307); // mach/{mach_voucher_types,mig_errors}.h
    std::vector<uint8_t> recipes(size);
    if (size && !cpu.proc.mem.read(cpu.x(1), recipes.data(), size)) return 10; // KERN_MEMORY_ERROR
    uint32_t name = 0;
    std::optional<BankValue> bank;
    for (size_t at = 0; at < recipes.size();) {
        if (recipes.size() - at < 16) return KERN_INVALID_ARGUMENT;
        const uint32_t key = get<uint32_t>(recipes, at), cmd = get<uint32_t>(recipes, at + 4);
        const uint32_t length = get<uint32_t>(recipes, at + 12);
        if (length > recipes.size() - at - 16) return KERN_INVALID_ARGUMENT;
        const auto previous = get<uint32_t>(recipes, at + 8);
        std::shared_ptr<Port> previous_port;
        if (previous) {
            const auto* e = entry(previous);
            if (!e || !e->send_refs || !e->port || e->port->kind != PortKind::Voucher)
                return 20; // KERN_INVALID_CAPABILITY, including a non-voucher send right
            previous_port = e->port;
        }
        // ipc_voucher.c ipc_execute_voucher_recipe_command: COPY validates
        // content before its null-previous no-op. A real empty previous voucher
        // clears the attribute instead. Embedded ipc_voucher.h has three keys;
        // the other two are absent in the vouchers this kernel can create.
        if (cmd == 1 /* MACH_VOUCHER_ATTR_COPY, mach_voucher_types.h */) {
            if (length) return KERN_INVALID_ARGUMENT;
            if (previous_port) {
                if (key != UINT32_MAX && (key == 0 || key > 3)) return KERN_INVALID_ARGUMENT;
                if (key == 3 || key == UINT32_MAX)
                    bank = previous_port->bank ? std::optional<BankValue>(*previous_port->bank) : std::nullopt;
            }
        } else if (key == 3 && cmd == 610) {
            // bank_get_value(BANK_CREATE) ignores content and previous values
            // and supplies the persistent BANK_DEFAULT_TASK_VALUE.
            bank = BankValue{};
        } else {
            cpu.fault("voucher recipe key " + std::to_string(key) + " command " + std::to_string(cmd) +
                      " is not implemented", cpu.pc() - 4, cpu.x(1) + at);
            return KERN_INVALID_ARGUMENT;
        }
        at += 16 + length;
    }
    // Only a zero-length recipe returns IV_NULL. An empty attribute table is a
    // real, deduplicated voucher, distinct from BANK_DEFAULT_TASK_VALUE.
    if (size) name = copyout_send_right(bank_port(std::move(bank)), PORT_SEND);
    return cpu.proc.mem.store<uint32_t>(cpu.x(3), name) ? KERN_SUCCESS : 10;
}

BankTaskRef Kernel::bank_task() {
    // bank.c bank_task_alloc_init; bsd/kern/kern_persona.c persona_get_id
    // and persona_is_adoption_allowed. These exec launches attach no persona.
    if (!bank_task_) {
        bank_task_ = std::make_shared<BankTask>(BankTask{process_.unique_id, int32_t(process_.pid), 0,
            process_.pid_version, UINT32_MAX, process_.audit_token[3], process_.audit_token[4], process_.executable_uuid});
    }
    return bank_task_;
}

std::shared_ptr<Port> Kernel::bank_port(std::optional<BankValue> value) {
    // ipc_voucher.c iv_dedup and bank.c bank_account_alloc_init coalesce
    // equivalent live values. Keep the domain table independent of port names.
    auto& ports = domain_->bank_vouchers;
    std::erase_if(ports, [](const auto& weak) { return weak.expired(); });
    for (const auto& weak : ports)
        if (auto p = weak.lock(); p && bool(p->bank) == value.has_value() &&
            (!value || *p->bank == *value)) return p;
    auto p = std::make_shared<Port>();
    p->kind = PortKind::Voucher;
    if (value) p->bank = std::make_unique<BankValue>(std::move(*value));
    ports.push_back(p);
    return p;
}

std::shared_ptr<Port> Kernel::send_bank_voucher(Cpu& cpu, BankValue value) {
    // ipc_voucher_send_preprocessing; bank_get_value(SEND_PREPROCESS):
    // resolve DEFAULT_TASK at send time, always replace the proximate process.
    auto self = bank_task();
    if (!value.holder) return bank_port(BankValue{self, self, self, self, self});
    value.merchant = value.proximate = self;
    if (value.originator != self) {
        // bank_task_is_propagate_entitled: platform binary by default, unless
        // com.apple.private.personas.no.propagate. CMS platform policy outside
        // the device static cache has not been established.
        const auto& sig = process_.executable_signature;
        const bool platform = process_.static_trust.value_or(false);
        if (!platform && sig && sig->cms_signed) {
            cpu.fault("bank voucher CMS platform classification is not implemented", cpu.pc() - 4, 0);
            return {};
        }
        if (!platform) value.originator = self;
        else {
            auto denied = signed_boolean_entitlement(*sig, "com.apple.private.personas.no.propagate");
            if (!denied) {
                cpu.fault("bank voucher cannot decode no.propagate entitlement", cpu.pc() - 4, 0);
                return {};
            }
            if (*denied) value.originator = self;
        }
    }
    return bank_port(std::move(value));
}

uint32_t Kernel::receive_bank_voucher(BankValue value) {
    // ipc_voucher_receive_postprocessing; bank_get_value(AUTO_REDEEM).
    // Bundled jobs are launched with App policy. Each launched task has
    // its own coalition group. The holder and both attribution identities
    // survive redemption; the receiver becomes the merchant.
    value.merchant = bank_task();
    if (process_.bundle) value.group = value.merchant;
    if (value.is_task()) value = {};
    return copyout_send_right(bank_port(std::move(value)), PORT_SEND);
}

// --- semaphores --------------------------------------------------------------------

uint32_t Kernel::lookup_semaphore(uint32_t name, std::shared_ptr<Port>& result) {
    // xnu-10002.81.5 kern/sync_sema.c port_name_to_semaphore, ipc_port_translate_send.
    PortEntry* e = entry(name);
    if (!e) return KERN_INVALID_NAME;
    if (!e->send_refs || !e->port || !e->port->active) return KERN_INVALID_RIGHT;
    if (e->port->kind != PortKind::Semaphore) return 20; // KERN_INVALID_CAPABILITY
    result = e->port;
    return KERN_SUCCESS;
}

uint64_t Kernel::semaphore_signal(uint32_t name, bool all) {
    std::shared_ptr<Port> s;
    const auto kr = lookup_semaphore(name, s);
    return kr ? kr : post_semaphore(*s, all);
}

uint64_t Kernel::post_semaphore(Port& s, bool all) {
    // xnu-10002.81.5 kern/sync_sema.c semaphore_signal_internal and
    // semaphore_signal{,_all}_trap. Only the single-signal call preposts.
    if (!s.sem_active) return 37; // KERN_TERMINATED
    if (s.sem_waiters.empty()) {
        if (!all) ++s.sem_count;
        return KERN_SUCCESS;
    }
    do {
        *s.sem_waiters.front() = true;
        s.sem_waiters.pop_front();
    } while (all && !s.sem_waiters.empty());
    cv_.notify_all();
    return KERN_SUCCESS;
}

void Kernel::deactivate_semaphore(Port& s) {
    // xnu-10002.81.5 sync_sema.c semaphore_destroy_internal: detach the
    // owner and wake waits with THREAD_RESTART, preserving other send rights.
    s.sem_owner.reset();
    s.sem_active = false;
    s.sem_count = 0;
    cv_.notify_all();
}

uint64_t Kernel::semaphore_wait(Cpu& cpu, std::unique_lock<std::mutex>& lock, uint32_t wait_name,
                                std::optional<uint32_t> signal_name, bool timed, uint32_t sec, uint32_t nsec,
                                bool cancellable, bool* blocked) {
    // xnu-10002.81.5 kern/sync_sema.c semaphore_{timedwait,wait}_signal_trap_internal:
    // check the timespec, translate both names, decide the wait, then post the signal.
    if (timed && nsec >= 1000000000) return KERN_INVALID_VALUE; // BAD_MACH_TIMESPEC
    std::shared_ptr<Port> s, signal;
    if (signal_name) {
        if (auto kr = lookup_semaphore(*signal_name, signal)) return kr;
    }
    if (auto kr = lookup_semaphore(wait_name, s)) return kr;
    if (cpu.proc.opts.trace_kernel)
        std::fprintf(stderr, "[semaphore] wait=%#x signal=%#x timed=%d interval=%u.%09u\n",
                     wait_name, signal_name.value_or(0), int(timed), sec, nsec);
    return wait_on_semaphore(cpu, lock, s, signal, timed, sec, nsec, cancellable, blocked);
}

uint64_t Kernel::wait_on_semaphore(Cpu& cpu, std::unique_lock<std::mutex>& lock, const std::shared_ptr<Port>& s,
                                   const std::shared_ptr<Port>& signal, bool timed, uint32_t sec, uint32_t nsec,
                                   bool cancellable, bool* blocked) {
    constexpr uint64_t KERN_OPERATION_TIMED_OUT = 49, KERN_ABORTED = 14;
    bool granted = false, waiting = false;
    uint64_t result = KERN_SUCCESS;
    if (!s->sem_active) result = 37;
    else if (s->sem_count > 0) --s->sem_count;
    else if (timed && !sec && !nsec) result = KERN_OPERATION_TIMED_OUT;
    else {
        waiting = true;
        if (s->sem_lifo) s->sem_waiters.push_front(&granted);
        else s->sem_waiters.push_back(&granted);
    }
    if (signal) {
        const auto signal_result = post_semaphore(*signal, false);
        if (signal_result && waiting && !granted) {
            s->sem_waiters.remove(&granted);
            return signal_result;
        }
    }
    if (!waiting) return result;
    if (blocked) *blocked = true;
    const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(sec) + std::chrono::nanoseconds(nsec);
    auto ready = [&] { return granted || !s->sem_active || cpu.proc.exiting ||
                              (cancellable && cpu.thread.cancellation_requested()); };
    if (timed) cv_.wait_until(lock, deadline, ready);
    else cv_.wait(lock, ready);
    if (!granted) {
        s->sem_waiters.remove(&granted);
        if (!s->sem_active) return 37;
        if (cpu.proc.exiting || (cancellable && cpu.thread.cancellation_requested())) return KERN_ABORTED;
        return KERN_OPERATION_TIMED_OUT;
    }
    return KERN_SUCCESS;
}

// --- VM ------------------------------------------------------------------------

uint64_t Kernel::vm_allocate(Cpu& cpu, uint64_t target, uint64_t address_ptr, uint64_t size, uint32_t flags) {
    // xnu-10002.81.5 ipc/mach_kernelrpc.c::_kernelrpc_mach_vm_allocate_trap
    // and vm/vm_user.c::mach_vm_allocate_kernel. ANYWHERE ignores *address;
    // mach_vm_map, in contrast, accepts a caller-supplied search hint.
    if (!task_port_ || target != task_port_) return MACH_SEND_INVALID_DEST;
    auto& mem = cpu.proc.mem;
    auto input = mem.load<uint64_t>(address_ptr);
    if (!input) return 10; // KERN_MEMORY_ERROR (mach_copyin)
    constexpr uint32_t user_allocate = 0xff07509f; // mach/vm_statistics.h
    if (flags & ~user_allocate) return KERN_INVALID_ARGUMENT;
    uint64_t address = 0;
    if (size) {
        if (!(flags & VM_FLAGS_ANYWHERE)) address = GuestMemory::page_floor(*input);
        auto kr = map_anonymous(cpu, address, size, 0, flags, 3, 7);
        if (kr) return kr;
    }
    return mem.store<uint64_t>(address_ptr, address) ? KERN_SUCCESS : 10;
}

uint64_t Kernel::vm_map(Cpu& cpu, uint64_t target, uint64_t address_ptr, uint64_t size, uint64_t mask,
                        uint64_t flags, uint64_t prot) {
    if (target != task_port_ || !task_port_) return KERN_INVALID_ARGUMENT;
    GuestMemory& mem = cpu.proc.mem;
    auto addr = mem.load<uint64_t>(address_ptr);
    if (!addr || size == 0) return KERN_INVALID_ARGUMENT;
    if (flags & VM_FLAGS_PERMANENT) {
        auto kr = map_anonymous(cpu, *addr, size, mask, uint32_t(flags), uint32_t(prot), 7);
        if (!kr && !mem.store<uint64_t>(address_ptr, *addr)) return 10; // mach_copyout
        return kr;
    }
    const bool purgeable = (flags & VM_FLAGS_PURGABLE) != 0;
    if (purgeable) {
        // xnu-10002.81.5 vm/vm_map.c::vm_map_enter and mach/vm_param.h:
        // anonymous purgeable objects have at most ANON_MAX_PAGES pages.
        if (size > 0xffffffffull * GuestMemory::kPage) return KERN_INVALID_ARGUMENT;
        if (uint32_t(flags) & ~(VM_FLAGS_ANYWHERE | VM_FLAGS_PURGABLE | VM_FLAGS_OVERWRITE | 0xff000000u)) {
            cpu.fault("VM_FLAGS_PURGABLE with unsupported allocation flags " + std::to_string(uint32_t(flags)),
                      cpu.pc() - 4, *addr);
            return KERN_INVALID_ARGUMENT;
        }
    }
    const uint64_t bytes = GuestMemory::page_ceil(size);
    const uint64_t align = std::max<uint64_t>(GuestMemory::kPage, GuestMemory::page_ceil(mask + 1));
    // mach/vm_statistics.h VM_GET_FLAGS_ALIAS: high byte records the VM tag.
    int error;
    uint64_t at;
    if (flags & VM_FLAGS_ANYWHERE) {
        const auto f = mem.map_anywhere(bytes, std::max<uint64_t>(*addr, layout::kMmapBase), align,
                                        cpu.proc.map_limit(),
                                        guest_prot(prot), "vm_map", 7, uint8_t(flags >> 24), purgeable, false, &error);
        if (!f) return error;
        mem.store<uint64_t>(address_ptr, *f);
        return KERN_SUCCESS;
    } else {
        at = *addr;
        if (at >= cpu.proc.map_limit() || bytes > cpu.proc.map_limit() - at) return KERN_NO_SPACE;
        if (at & (GuestMemory::kPage - 1)) return KERN_INVALID_ARGUMENT;
        if (!(flags & VM_FLAGS_OVERWRITE) && mem.region_at(at)) return KERN_NO_SPACE;
    }
    if (!mem.map(at, bytes, guest_prot(prot), "vm_map", (flags & VM_FLAGS_OVERWRITE) != 0, 7,
                 uint8_t(flags >> 24), purgeable, false, &error)) return error;
    mem.store<uint64_t>(address_ptr, at);
    return KERN_SUCCESS;
}

uint64_t Kernel::map_anonymous(Cpu& cpu, uint64_t& address, uint64_t size, uint64_t mask, uint32_t flags,
                               unsigned current, unsigned maximum) {
    // xnu-10002.81.5 vm_user.c::mach_vm_map_external, vm_map.c::
    // vm_map_enter_mem_object_helper: a null object gives zero-filled pages;
    // the offset and copy argument are discarded. Round address and size separately.
    constexpr uint32_t user_flags = 0xff97509f; // VM_FLAGS_USER_MAP, mach/vm_statistics.h
    if ((flags & ~user_flags) || !size || size > UINT64_MAX - (GuestMemory::kPage - 1)) return KERN_INVALID_ARGUMENT;
    current &= ~0x40u; // VM_PROT_IS_MASK; no named entry to intersect with
    maximum &= ~0x40u;
    if ((current | maximum) & ~7u) return KERN_INVALID_ARGUMENT;
    if (flags & 0x70000) return KERN_INVALID_ARGUMENT; // vm_map_enter: arm64 has no superpages
    if ((flags & ~(0xff000000u | VM_FLAGS_ANYWHERE | VM_FLAGS_PURGABLE | VM_FLAGS_PERMANENT | VM_FLAGS_OVERWRITE)) ||
        (current & kProtExec) || (current & ~maximum)) {
        cpu.fault("mach_vm_map anonymous flags " + std::to_string(flags) + " protection " +
                  std::to_string(current) + "/" + std::to_string(maximum) + " is not implemented",
                  cpu.pc() - 4, address);
        return KERN_INVALID_ARGUMENT;
    }
    auto& mem = cpu.proc.mem;
    const uint64_t bytes = GuestMemory::page_ceil(size), limit = cpu.proc.map_limit();
    if ((flags & VM_FLAGS_PURGABLE) && bytes > 0xffffffffull * GuestMemory::kPage) return KERN_INVALID_ARGUMENT;
    uint64_t at = GuestMemory::page_floor(address);
    if (flags & VM_FLAGS_ANYWHERE) {
        if (mask >= limit || bytes > limit || at >= limit) return KERN_NO_SPACE;
        if (mask & (mask + 1)) {
            cpu.fault("mach_vm_map noncontiguous anywhere alignment mask", cpu.pc() - 4, address);
            return KERN_INVALID_ARGUMENT;
        }
        int error;
        const auto found = mem.map_anywhere(bytes, std::max(at, layout::kMmapBase), std::max(mask + 1, GuestMemory::kPage),
                                            limit, int(current), "vm_map", int(maximum), uint8_t(flags >> 24),
                                            flags & VM_FLAGS_PURGABLE, flags & VM_FLAGS_PERMANENT, &error);
        if (!found) return error;
        address = *found;
        return KERN_SUCCESS;
    } else {
        if (at & mask) return KERN_NO_SPACE;
        if (at < (cpu.proc.native_exec ? layout::kMainImage : GuestMemory::kPage) ||
            at >= limit || bytes > limit - at) return KERN_INVALID_ADDRESS;
    }
    const bool replace = !(flags & VM_FLAGS_ANYWHERE) && (flags & VM_FLAGS_OVERWRITE);
    if (replace) {
        // Replacing executable pages requires cross-thread JIT cache eviction.
        for (const auto& r : mem.regions(at, at + bytes)) {
            if (r.prot & kProtExec) {
                cpu.fault("mach_vm_map replacement of executable pages", cpu.pc() - 4, at);
                return KERN_INVALID_ARGUMENT;
            }
        }
    }
    int error;
    if (!mem.map(at, bytes, int(current), "vm_map", replace, int(maximum), uint8_t(flags >> 24),
                 flags & VM_FLAGS_PURGABLE, flags & VM_FLAGS_PERMANENT, &error)) return error;
    address = at;
    return KERN_SUCCESS;
}

// --- port traps -------------------------------------------------------------------

uint64_t Kernel::port_allocate(Cpu& cpu, uint32_t task, uint32_t right, uint64_t name_ptr) {
    if (task != task_port_) return KERN_INVALID_TASK;
    uint32_t name;
    if (right == RIGHT_RECEIVE) {
        name = insert_port(std::make_shared<Port>(), true, 0);
    } else if (right == RIGHT_PORT_SET) {
        name = new_name();
        space_[name].is_pset = true;
    } else {
        return KERN_INVALID_VALUE;
    }
    if (!cpu.proc.mem.store<uint32_t>(name_ptr, name)) {
        space_.erase(name);
        return KERN_INVALID_ADDRESS;
    }
    return KERN_SUCCESS;
}

uint64_t Kernel::port_construct(Cpu& cpu, uint32_t task, uint64_t options_ptr, uint64_t context, uint64_t name_ptr) {
    if (task != task_port_) return KERN_INVALID_TASK;
    // mach_port_options_t: { uint32 flags; mach_port_limits_t mpl; ... }
    auto flags = cpu.proc.mem.load<uint32_t>(options_ptr);
    if (!flags) return KERN_INVALID_ADDRESS;
    // xnu-10002.81.5 ipc/mach_port.c mach_port_construct, mach/port.h.
    constexpr uint32_t MPO_CONTEXT_AS_GUARD = 1, MPO_QLIMIT = 2, MPO_INSERT_SEND_RIGHT = 0x10,
                       MPO_STRICT = 0x20, MPO_IMMOVABLE_RECEIVE = 0x80, MPO_SERVICE_PORT = 0x400,
                       MPO_CONNECTION_PORT = 0x800, MPO_TG_BLOCK_TRACKING = 0x200;
    const auto exclusive = *flags & (MPO_SERVICE_PORT | MPO_CONNECTION_PORT | MPO_TG_BLOCK_TRACKING);
    if (exclusive & (exclusive - 1)) return KERN_INVALID_ARGUMENT;
    if (*flags & MPO_CONNECTION_PORT) {
        // mach_port.c mach_port_construct, ipc/ipc_service_port.c
        // ipc_service_port_derive_sblabel: the union at +8 holds service_port_name.
        auto service = cpu.proc.mem.load<uint32_t>(options_ptr + 8);
        if (!service) return KERN_INVALID_ADDRESS;
        if (!*service) return KERN_INVALID_ARGUMENT;
        if (*service == UINT32_MAX) return KERN_INVALID_NAME;
        const auto* provider = entry(*service);
        if (!provider || (!provider->is_pset && (!provider->port || !provider->port->active)))
            return KERN_INVALID_NAME;
        if (!provider->send_refs) return KERN_INVALID_RIGHT;
        // ipc_object_translate / ipc_service_port_derive_sblabel require
        // a send right to a service port. Host-declared MachServices have
        // no Seatbelt label payload; this is the ispl_sblabel == NULL path.
        // mach_port_construct applies derived movement policy only when
        // port_splabel != NULL. Keep the caller's own guard/limit options.
        if (!provider->port->host_service_port())
            return 20; // mach/kern_return.h KERN_INVALID_CAPABILITY
    }
    auto p = std::make_shared<Port>();
    p->construct_flags = *flags;
    p->make_send_count = (*flags & MPO_INSERT_SEND_RIGHT) ? 1 : 0; // ipc_port_init
    if (*flags & MPO_QLIMIT) {
        auto limit = cpu.proc.mem.load<uint32_t>(options_ptr + 4);
        if (!limit) return KERN_INVALID_ADDRESS;
        if (*limit > Port::max_limit) return KERN_INVALID_VALUE;
        p->queue_limit = *limit;
    }
    p->context = context;
    p->guarded = (*flags & MPO_CONTEXT_AS_GUARD) != 0;
    p->strict_guard = p->guarded && (*flags & MPO_STRICT);
    p->immovable_receive = p->guarded && (*flags & MPO_IMMOVABLE_RECEIVE);
    const uint32_t name = insert_port(p, true, (*flags & MPO_INSERT_SEND_RIGHT) ? 1 : 0);
    if (cpu.proc.opts.trace_kernel)
        std::fprintf(stderr, "[port-construct] pid=%u name=%#x flags=%#x\n", process_.pid, name, *flags);
    if (!cpu.proc.mem.store<uint32_t>(name_ptr, name)) {
        space_.erase(name);
        return KERN_INVALID_ADDRESS;
    }
    return KERN_SUCCESS;
}

void Kernel::clear_receiver(uint32_t name, PortEntry& e) {
    // xnu-10002.81.5 ipc_port_destroy/clear_receiver: the PORT_DESTROYED
    // backup preserves the queue, detaches the port set and clears sequence
    // and context. 21D61 launchd 0x100048aac clears the checked-in bit.
    auto& port = *e.port;
    for (uint32_t pset : port.port_sets)
        if (auto* set = entry(pset)) set->unlink_member(name);
    port.port_sets.clear();
    port.seqno = 0;
    port.make_send_count = 0; // ipc_port_clear_receiver
    ++port.receiver_generation;
    port.context = 0;
    port.guarded = port.strict_guard = port.immovable_receive = false;
    e.receive = false;
    e.service_checkin.reset();
    port.receiver = nullptr;
    port.receiver_name = 0;
    cv_.notify_all();
}

void Kernel::send_name_notification(const std::shared_ptr<Port>& notify, uint32_t id, uint32_t name) {
    // xnu-10002.81.5 mach/notify.defs, mach/notify.h: deleted, send-possible
    // and dead-name carry NDR and a port name. The send-once message has no body.
    if (!notify || !notify->active) return;
    MachMessage message;
    message.bytes.resize(id == 71 ? 24 : 36);
    put<uint32_t>(message.bytes, 0, PORT_SEND_ONCE << 8);
    put<uint32_t>(message.bytes, 4, uint32_t(message.bytes.size()));
    put<uint32_t>(message.bytes, 20, id);
    if (id != 71) { message.bytes[28] = 1; put<uint32_t>(message.bytes, 32, name); }
    queue_message(*notify, std::move(message));
    cv_.notify_all();
    if (notify->receiver && !notify->receiver->process_.exiting && !notify->receiver->notify_event_queues())
        process_.record_fault(Fault{"port name notification could not schedule receiver"});
}

void Kernel::delete_name_request(PortEntry& e) {
    // ipc_right.c ipc_right_dealloc/destruct: the name is deleted before the
    // notification fires. A request belongs to this task/name, not all senders.
    if (auto request = std::move(e.send_possible))
        send_name_notification(request->notify, 65, request->name);
}

void Kernel::fire_name_requests(Port& port, bool dying) {
    // ipc_port.c ipc_port_spnotify / ipc_port_dnnotify: claim the send-once
    // right before delivering. A request slot persists until its owner releases it.
    for (auto it = port.send_possible_requests.begin(); it != port.send_possible_requests.end();) {
        auto request = it->lock();
        auto notify = request ? request->notify : nullptr;
        if (request && notify && !dying && !request->armed) { ++it; continue; }
        it = port.send_possible_requests.erase(it);
        if (!notify) continue;
        request->notify.reset();
        // The extra dead-name uref is materialized by the owner on lookup.
        request->dead_name_uref = dying;
        send_name_notification(notify, dying ? 72 : 66, request->name);
    }
}

void Kernel::release_send(Port& port) {
    // xnu-10002.81.5 ipc_port_release_send_and_unlock: send-once rights
    // do not count. sync gates immediate registration only, not last release.
    if (!port.active) return;
    if (!port.send_rights) {
        process_.record_fault(Fault{"Mach send right reference count underflow"});
        return;
    }
    if (--port.send_rights) return;
    if (port.kind == PortKind::IOSurfaceConnection) {
        const auto owner = domain_->live_tasks.find(port.io_owner_pid);
        if (!port.io_connection_closed && owner != domain_->live_tasks.end() &&
            !close_surface_connection(owner->second->mem, port)) {
            process_.record_fault(Fault{"IOSurface final connection release of modified guest mapping"});
        }
        port.active = false;
        return;
    }
    if (port.kind == PortKind::IOSurfaceSendRight) {
        // IOUserClient.cpp noMoreSendersForObject removes the IOMachPort
        // and releases its unique wrapper, including its automatic use hold.
        port.surface_send_right.reset();
        port.active = false;
        return;
    }
    if (port.kind == PortKind::Semaphore) {
        // sync_sema.c semaphore_no_senders drops the send-right group's
        // object ref. The space/message drops its shared_ptr immediately
        // after this call. In-flight waits retain their own shared_ptr and
        // must not be deactivated merely because no send rights remain.
        return;
    }
    if (port.kind == PortKind::TaskIdentityToken) {
        // kern/task_ident.c task_id_token_no_senders -> tidt_release:
        // the final named or in-transit send right destroys the token.
        port.task_identity.reset();
        port.active = false;
        return;
    }
    if (port.kind == PortKind::MemoryEntry) {
        // xnu-10002.81.5 vm_user.c mach_memory_entry_no_senders: the last
        // space or in-transit send right releases the named entry. Existing
        // VM mappings retain their own object references.
        port.memory_backing.reset();
        port.active = false;
        return;
    }
    if (!port.no_senders_notify) return;
    auto notify = port.no_senders_notify->lock();
    port.no_senders_notify.reset();
    send_name_notification(notify, 70, port.make_send_count);
}

void Kernel::set_named_sends(PortEntry& e, uint32_t count) {
    // ipc_right.c ipc_right_copyout / ipc_right_dealloc: any number of
    // urefs in one space entry represents one port send right.
    const auto old = e.send_refs;
    e.send_refs = count;
    if (!e.port || !e.port->active || !e.port->counts_send_rights()) return;
    if (!old && count) ++e.port->send_rights;
    if (old && !count) release_send(*e.port);
}

uint32_t Kernel::request_no_senders(Cpu& cpu, uint32_t name, uint32_t sync,
                                    const std::shared_ptr<Port>& notify, uint32_t& previous) {
    // xnu-10002.81.5 mach_port_request_notification / ipc_port_nsrequest.
    if (!name || name == UINT32_MAX) return KERN_INVALID_RIGHT;
    auto* e = entry(name);
    if (!e) return KERN_INVALID_NAME;
    if (!e->receive || !e->port) return KERN_INVALID_RIGHT;
    auto& port = *e->port;
    if (port.construct_flags & 0x1000) // MPO_REPLY_PORT
        return port_violation(cpu, name, 0, GuardReason::InvalidRight, KERN_INVALID_RIGHT);
    if (port.kind != PortKind::Receive && port.kind != PortKind::Reply) {
        cpu.fault("MACH_NOTIFY_NO_SENDERS on a kernel object port is not implemented", cpu.pc() - 4, name);
        return KERN_INVALID_RIGHT;
    }
    if (port.no_senders_notify) {
        auto old = port.no_senders_notify->lock();
        previous = old ? copyout_send_right(old, PORT_SEND_ONCE) : UINT32_MAX;
    } else previous = 0;
    port.no_senders_notify.reset();
    if (notify && !port.send_rights && sync <= port.make_send_count)
        send_name_notification(notify, 70, port.make_send_count);
    else if (notify) port.no_senders_notify = notify;
    return KERN_SUCCESS;
}

uint32_t Kernel::request_send_possible(uint32_t name, bool immediate, const std::shared_ptr<Port>& notify,
                                       uint32_t& previous) {
    // ipc/mach_port.c MACH_NOTIFY_SEND_POSSIBLE -> ipc_right.c ipc_right_request_alloc.
    previous = 0;
    if (!name || name == UINT32_MAX) return KERN_INVALID_ARGUMENT;
    auto* e = entry(name);
    if (!e) return KERN_INVALID_NAME;
    if (!e->port) return notify ? KERN_INVALID_RIGHT : KERN_SUCCESS;
    auto& target = *e->port;
    if (!target.active) {
        if (notify) {
            if (e->send_refs < 65535) ++e->send_refs;
            send_name_notification(notify, 72, name);
        }
        return KERN_SUCCESS;
    }
    if (auto old = std::move(e->send_possible)) {
        if (old->notify) previous = copyout_send_right(old->notify, PORT_SEND_ONCE);
    }
    if (!notify) return KERN_SUCCESS;
    const bool kernel_object = target.kind != PortKind::Receive && target.kind != PortKind::Reply;
    if (immediate && (e->send_once || kernel_object || target.queue.size()+target.reserved_slots < target.queue_limit)) {
        send_name_notification(notify, 66, name);
    } else {
        target.send_possible_requests.remove_if([](const auto& slot) { return slot.expired(); });
        e->send_possible = std::make_shared<SendPossibleRequest>(SendPossibleRequest{name, notify, immediate});
        target.send_possible_requests.push_back(e->send_possible);
    }
    return KERN_SUCCESS;
}

uint64_t Kernel::request_notification(Cpu& cpu) {
    // xnu-10002.81.5 ipc/mach_kernelrpc.c _kernelrpc_mach_port_request_notification_trap.
    const uint32_t name = uint32_t(cpu.x(1)), id = uint32_t(cpu.x(2)), notify = uint32_t(cpu.x(4));
    const uint32_t disposition = uint32_t(cpu.x(5));
    if (cpu.x(0) != task_port_ || received_type(disposition) != PORT_SEND_ONCE ||
        !notify || notify == UINT32_MAX) return MACH_SEND_INVALID_DEST;
    if (id != 69 && id != 66 && id != 70) {
        cpu.fault("mach_port_request_notification id " + std::to_string(id) + " is not implemented", cpu.pc() - 4, name);
        return KERN_INVALID_VALUE;
    }
    auto* n = entry(notify);
    if (!n) return KERN_INVALID_NAME;
    if (!n->port || !n->port->active || (disposition == MAKE_SEND_ONCE ? !n->receive : !n->send_once))
        return KERN_INVALID_RIGHT;
    auto backup = n->port;
    if (disposition == MOVE_SEND_ONCE) {
        if (!--n->send_once && !n->send_refs && !n->receive) {
            delete_name_request(*n);
            space_.erase(notify);
        }
    }
    // mach_port.c mach_port_request_notification, MACH_NOTIFY_PORT_DESTROYED:
    // registering twice is a guard violation. An unused send-once right is
    // destroyed on failure (ipc_notify.c ipc_notify_send_once_and_unlock).
    auto fail = [&](uint64_t error) {
        MachMessage unused;
        unused.bytes.resize(24);
        put<uint32_t>(unused.bytes, 0, PORT_SEND_ONCE << 8);
        put<uint32_t>(unused.bytes, 4, 24);
        put<uint32_t>(unused.bytes, 20, 71); // mach/notify.h MACH_NOTIFY_SEND_ONCE
        enqueue(cpu, backup, std::move(unused));
        return error;
    };
    if (id == 66 || id == 70) {
        uint32_t previous = 0;
        auto result = id == 70 ? request_no_senders(cpu, name, uint32_t(cpu.x(3)), backup, previous)
                               : request_send_possible(name, cpu.x(3) != 0, backup, previous);
        if (result) return fail(result);
        return cpu.proc.mem.store<uint32_t>(cpu.x(6), previous) ? KERN_SUCCESS : 10;
    }
    if (uint32_t(cpu.x(3))) return fail(KERN_INVALID_VALUE);
    if (!name || name == UINT32_MAX) return fail(KERN_INVALID_RIGHT);
    auto* e = entry(name);
    if (!e) return fail(KERN_INVALID_NAME);
    if (!e->receive || !e->port) return fail(KERN_INVALID_RIGHT);
    auto& port = *e->port;
    if (port.special_reply)
        return fail(port_violation(cpu, name, 0, GuardReason::InvalidRight, KERN_INVALID_RIGHT));
    if (port.destroyed_notify || e->service_checkin)
        return fail(port_violation(cpu, name, 0, GuardReason::KernFailure, 5)); // KERN_FAILURE
    port.destroyed_notify = backup;
    if (cpu.proc.opts.trace_kernel)
        std::fprintf(stderr, "[port-notify] pid=%u destroyed name=%#x notify=%#x\n", process_.pid, name, notify);
    return cpu.proc.mem.store<uint32_t>(cpu.x(6), 0) ? KERN_SUCCESS : 10; // mach_copyout: KERN_MEMORY_ERROR
}

void Kernel::discard_port(Port& port) {
    port.active = false;
    for (auto& requests : domain_->calendar_requests)
        requests.remove_if([&port](const auto& receiver) { return receiver.get() == &port; });
    // ipc_port_destroy consumes the unused notification right on port death.
    if (port.no_senders_notify) send_name_notification(port.no_senders_notify->lock(), 71, 0);
    port.no_senders_notify.reset();
    fire_name_requests(port, true);
    port.receiver = nullptr;
    port.receiver_name = 0;
    port.in_transit_to.reset();
    while (!port.queue.empty()) remove_message(port);
    cv_.notify_all();
}

bool Kernel::release_receive(uint32_t name, PortEntry& e) {
    auto right = e.port;
    const bool managed = bool(e.service_checkin);
    if (!e.send_refs) delete_name_request(e);
    // ipc_port_clear_receiver removes set membership, seqno, context and guard.
    clear_receiver(name, e);
    return managed || destroy_receive(right);
}

bool Kernel::destroy_receive(const std::shared_ptr<Port>& right) {
    // ipc_port_destroy accepts receivers in limbo when ipc_kmsg_clean_body
    // destroys an undelivered descriptor. Its PD request is still effective.
    right->in_transit_to.reset();
    auto notify = right->destroyed_notify ? right->destroyed_notify->lock() : nullptr;
    right->destroyed_notify.reset();
    if (notify && notify->active) {
        // ipc_port_check_circularity; ipc_kmsg_send drops circular messages.
        for (auto dest = notify; dest; dest = dest->in_transit_to.lock()) {
            if (dest == right) {
                discard_port(*right);
                return true;
            }
        }
        // mach/notify.h mach_port_destroyed_notification_t, notify.defs 0105.
        MachMessage message;
        message.bytes.resize(40);
        put<uint32_t>(message.bytes, 0, MACH_MSGH_BITS_COMPLEX | (PORT_SEND_ONCE << 8));
        put<uint32_t>(message.bytes, 4, 40);
        put<uint32_t>(message.bytes, 20, 69);
        put<uint32_t>(message.bytes, 24, 1);
        message.bytes[38] = PORT_RECEIVE;
        right->in_transit_to = notify;
        message.service_right = right;
        queue_message(*notify, std::move(message));
        cv_.notify_all();
        return !notify->receiver || notify->receiver->process_.exiting || notify->receiver->notify_event_queues();
    }
    discard_port(*right);
    return true;
}

uint64_t Kernel::port_guard(Cpu& cpu, uint32_t task, uint32_t name, uint64_t guard, bool strict, bool remove) {
    // xnu-10002.81.5 ipc/mach_kernelrpc.c current-task fast traps, ipc/mach_port.c
    // mach_port_{guard,unguard} and their _locked helpers. Guard value zero is legal.
    if (task != task_port_) return MACH_SEND_INVALID_DEST;
    if (!name || name == UINT32_MAX) return KERN_INVALID_NAME;
    const auto* e = entry(name);
    if (!e) return port_violation(cpu, name, 0, GuardReason::InvalidName, KERN_INVALID_NAME);
    if (!e->receive) return port_violation(cpu, name, 0, GuardReason::InvalidRight, KERN_INVALID_RIGHT);
    Port& p = *e->port;
    if (remove) {
        if (!p.guarded) return port_violation(cpu, name, 0, GuardReason::Unguarded, KERN_INVALID_ARGUMENT);
        if (p.context != guard)
            return port_violation(cpu, name, p.context, GuardReason::IncorrectGuard, KERN_INVALID_ARGUMENT);
        p.context = 0;
        p.guarded = p.strict_guard = false;
    } else {
        if (p.context) return port_violation(cpu, name, 0, GuardReason::InvalidArgument, KERN_INVALID_ARGUMENT);
        p.context = guard;
        p.guarded = true;
        p.strict_guard = strict;
    }
    return KERN_SUCCESS;
}

uint32_t Kernel::port_context(Cpu& cpu, uint32_t name, bool set, uint64_t& value) {
    // xnu-10002.81.5 ipc/mach_port.c mach_port_get_context and mach_port_set_context.
    if (!name || name == UINT32_MAX) return KERN_INVALID_RIGHT;
    const auto* e = entry(name);
    if (!e) return KERN_INVALID_NAME;
    if (!e->receive) return KERN_INVALID_RIGHT;
    Port& p = *e->port;
    if (set && p.strict_guard)
        return port_violation(cpu, name, p.context, GuardReason::SetContext, KERN_INVALID_ARGUMENT);
    if (set) p.context = value;
    else value = p.strict_guard ? 0 : p.context;
    return KERN_SUCCESS;
}

uint64_t Kernel::port_destruct(Cpu& cpu, uint32_t task, uint32_t name, int32_t srdelta, uint64_t guard) {
    if (task != task_port_) return MACH_SEND_INVALID_DEST;
    if (!name || name == UINT32_MAX) return KERN_INVALID_NAME;
    PortEntry* e = entry(name);
    if (!e) return port_violation(cpu, name, 0, GuardReason::InvalidName, KERN_INVALID_NAME);
    if (!e->receive) return KERN_INVALID_RIGHT;
    // xnu-10002.81.5 ipc_right_destruct: apply a nonpositive send uref
    // delta before destroying the receive right.
    if (srdelta && !e->send_refs) return port_violation(cpu, name, 0, GuardReason::InvalidRight, KERN_INVALID_RIGHT);
    if (srdelta > 0) return port_violation(cpu, name, 0, GuardReason::InvalidValue, KERN_INVALID_VALUE);
    if (e->port->guarded && e->port->context != guard)
        return port_violation(cpu, name, e->port->context, GuardReason::Destroy, KERN_INVALID_ARGUMENT);
    if (-int64_t(srdelta) > e->send_refs) return port_violation(cpu, name, 0, GuardReason::InvalidValue, KERN_INVALID_VALUE);
    // ipc_right.c ipc_right_destruct retains remaining send urefs as dead names.
    set_named_sends(*e, e->send_refs - uint32_t(-int64_t(srdelta)));
    if (!release_receive(name, *e))
        cpu.fault("port-destroyed notification could not schedule receiver", cpu.pc() - 4, name);
    if (!e->send_refs) space_.erase(name);
    return KERN_SUCCESS;
}

void Kernel::clear_port_set(uint32_t name, PortEntry& set) {
    // ipc_right.c::ipc_right_dealloc/delta -> ipc_pset_destroy unlinks the
    // waitq set without consuming messages or other sets' memberships.
    for (uint32_t member : set.members)
        if (auto* receiver = entry(member)) receiver->port->port_sets.erase(name);
    set.members.clear();
    set.ready_members.clear();
    set.is_pset = false;
    cv_.notify_all();
}

uint64_t Kernel::port_destroy(Cpu& cpu, uint32_t name) {
    // xnu-10002.81.5 ipc/mach_port.c::mach_port_destroy and
    // ipc/ipc_right.c::ipc_right_destroy: delete the entire name, rather than
    // a single uref or just its receive right. NULL and DEAD are no-ops.
    if (!name || name == UINT32_MAX) return KERN_SUCCESS;
    auto* e = entry(name);
    if (!e) return port_violation(cpu, name, 0, GuardReason::InvalidName, KERN_INVALID_NAME);
    const auto right = e->port;
    if (right && right->active && !e->is_pset) {
        // Kernel-object names can carry pinned rights or object-specific
        // teardown. Until those lifetimes are modeled, leave every right and
        // cached self name intact and identify the missing destroy operation.
        const char* unsupported = nullptr;
        switch (right->kind) {
        case PortKind::Receive: case PortKind::Reply: case PortKind::MemoryEntry:
        case PortKind::TaskIdentityToken: case PortKind::Semaphore: case PortKind::IOSurfaceSendRight: break;
        case PortKind::Task: unsupported = "task control port"; break;
        case PortKind::Host: unsupported = "host port"; break;
        case PortKind::Thread: unsupported = "thread port"; break;
        case PortKind::Clock: unsupported = "clock port"; break;
        case PortKind::Bootstrap: unsupported = "bootstrap port"; break;
        case PortKind::Voucher: unsupported = "voucher port"; break;
        case PortKind::Timer: unsupported = "timer port"; break;
        case PortKind::MainDevice: unsupported = "main device port"; break;
        case PortKind::IOIterator: unsupported = "IOKit iterator port"; break;
        case PortKind::IOSurfaceRoot: unsupported = "IOSurface root port"; break;
        case PortKind::IOSurfaceConnection: unsupported = "IOSurface connection port"; break;
        case PortKind::BackBoardDisplay: unsupported = "BackBoard display port"; break;
        case PortKind::TaskName: unsupported = "task name port"; break;
        }
        if (unsupported) {
            cpu.fault(std::string("mach_port_destroy ") + unsupported + " is not implemented", cpu.pc() - 4, name);
            return KERN_INVALID_RIGHT;
        }
    }
    if (e->receive && right && right->guarded && right->context)
        return port_violation(cpu, name, right->context, GuardReason::Destroy, KERN_INVALID_RIGHT);

    // Cancel this name's request before destroying the receive right. It gets
    // PORT_DELETED, not DEAD_NAME; requests belonging to other names survive.
    auto request = std::move(e->send_possible);
    auto deleted = request ? std::move(request->notify) : nullptr;
    const bool send_once = right && right->active && e->send_once;
    e->send_once = 0;
    set_named_sends(*e, 0);
    if (e->is_pset) clear_port_set(name, *e);
    if (e->receive && !release_receive(name, *e))
        cpu.fault("mach_port_destroy notification could not schedule receiver", cpu.pc() - 4, name);
    space_.erase(name);
    std::erase_if(thread_ports_, [name](const auto& item) { return item.second == name; });
    std::erase_if(clock_ports_, [name](const auto& item) { return item.second == name; });
    if (send_once) send_name_notification(right, 71, 0);
    if (deleted) send_name_notification(deleted, 65, name);
    return KERN_SUCCESS;
}

uint64_t Kernel::port_deallocate(uint32_t task, uint32_t name) {
    if (task != task_port_) return KERN_INVALID_TASK;
    if (name == 0 || name == ~0u) return KERN_SUCCESS;
    PortEntry* e = entry(name);
    if (!e) return KERN_INVALID_NAME;
    if (e->send_refs) set_named_sends(*e, e->send_refs - 1);
    else if (e->send_once) {
        --e->send_once;
        // ipc_right.c ipc_right_dealloc consumes the unused send-once right.
        send_name_notification(e->port, 71, 0);
    }
    else if (e->is_pset) clear_port_set(name, *e);
    else if (!e->receive) return KERN_INVALID_RIGHT;
    // The task's own task/host ports stay in the space like xnu's cached names.
    if (!e->receive && !e->is_pset && !e->send_refs && !e->send_once && name != task_port_ && name != host_port_) {
        for (auto it = thread_ports_.begin(); it != thread_ports_.end(); ++it)
            if (it->second == name) {
                thread_ports_.erase(it);
                break;
            }
        delete_name_request(*e);
        space_.erase(name);
    }
    return KERN_SUCCESS;
}

uint64_t Kernel::port_mod_refs(Cpu& cpu, uint32_t task, uint32_t name, uint32_t right, int32_t delta) {
    if (task != task_port_) return KERN_INVALID_TASK;
    PortEntry* e = entry(name);
    if (!e) return KERN_INVALID_NAME;
    auto adjust = [&](uint32_t& v, uint32_t max) -> uint64_t {
        if (delta < 0 && uint32_t(-delta) > v) return KERN_INVALID_VALUE;
        if (delta > 0 && v + uint32_t(delta) > max) return KERN_UREFS_OVERFLOW;
        v = uint32_t(int64_t(v) + delta);
        return KERN_SUCCESS;
    };
    uint64_t r = KERN_SUCCESS;
    switch (right) {
    case RIGHT_SEND: {
        if (!e->port || !e->port->active || !e->send_refs) return KERN_INVALID_RIGHT;
        auto count = e->send_refs;
        r = adjust(count, 0xFFFFFFFE);
        if (r == KERN_SUCCESS) set_named_sends(*e, count);
        break;
    }
    case RIGHT_DEAD_NAME:
        if (!e->port || e->port->active) return KERN_INVALID_RIGHT;
        r = adjust(e->send_refs, 65535);
        break;
    case RIGHT_SEND_ONCE: r = adjust(e->send_once, 1); break;
    case RIGHT_RECEIVE:
        if (!e->receive) return KERN_INVALID_RIGHT;
        // xnu-10002.81.5 ipc/ipc_right.c ipc_right_delta, guard_failure.
        if (delta == -1 && e->port->guarded)
            return port_violation(cpu, name, e->port->context, GuardReason::ModRefs, KERN_INVALID_RIGHT);
        if (delta == -1) {
            if (!release_receive(name, *e))
                cpu.fault("port-destroyed notification could not schedule receiver", cpu.pc() - 4, name);
        }
        else if (delta != 0) return KERN_INVALID_VALUE;
        break;
    case RIGHT_PORT_SET:
        if (!e->is_pset) return KERN_INVALID_RIGHT;
        if (delta == -1) clear_port_set(name, *e);
        else if (delta != 0) return KERN_INVALID_VALUE;
        break;
    default: return KERN_INVALID_VALUE;
    }
    if (r == KERN_SUCCESS && !e->receive && !e->is_pset && !e->send_refs && !e->send_once) {
        delete_name_request(*e);
        space_.erase(name);
    }
    return r;
}

bool Kernel::check_receive_move(Cpu& cpu, uint32_t name, bool ordinary_descriptor) {
    // xnu-10002.81.5 ipc/ipc_right.c ipc_right_copyin, MOVE_RECEIVE.
    const auto* e = entry(name);
    if (!e || !e->receive) return false;
    // mach/port.h MPO_SERVICE_PORT, MPO_CONNECTION_PORT, MPO_REPLY_PORT.
    // Labelled services and connections have additional movement policy.
    if (e->service_checkin || (e->port->construct_flags & 0x400)) {
        cpu.fault("Mach labeled service or connection receive-right transfer is not implemented", cpu.pc() - 4, name);
        return false;
    }
    if (e->port->immovable_receive || e->port->special_reply || (e->port->construct_flags & 0x1000)) {
        port_violation(cpu, name, 0, GuardReason::Immovable, KERN_INVALID_RIGHT);
        return false;
    }
    // ipc_kmsg_copyin_port_descriptor passes NULL guard_flags even when
    // the source port is guarded. ipc_right_copyin skips the guard comparison.
    if (e->port->guarded && !ordinary_descriptor) {
        cpu.fault("transfer of a guarded receive right is not implemented", cpu.pc() - 4, 0);
        return false;
    }
    return true;
}

uint64_t Kernel::port_insert_right(Cpu& cpu, uint32_t task, uint32_t name, uint32_t poly, uint32_t disposition) {
    if (task != task_port_) return KERN_INVALID_TASK;
    // One task: the right is inserted under the same name it already has.
    PortEntry* e = entry(poly);
    if (!e || name != poly) return KERN_INVALID_NAME;
    switch (disposition) {
    case MAKE_SEND:
        if (!e->receive) return KERN_INVALID_RIGHT;
        ++e->port->make_send_count;
        set_named_sends(*e, e->send_refs + 1);
        return KERN_SUCCESS;
    case COPY_SEND:
        if (!e->send_refs) return KERN_INVALID_RIGHT;
        ++e->send_refs;
        return KERN_SUCCESS;
    case MAKE_SEND_ONCE:
        if (!e->receive) return KERN_INVALID_RIGHT;
        ++e->send_once;
        return KERN_SUCCESS;
    case MOVE_RECEIVE:
        return check_receive_move(cpu, poly) ? KERN_SUCCESS : KERN_INVALID_RIGHT;
    case MOVE_SEND: case MOVE_SEND_ONCE:
        return KERN_SUCCESS;  // moved into the same name
    default: return KERN_INVALID_VALUE;
    }
}

// op: 0 insert, 1 extract, 2 move (pset 0 = remove from any set)
uint64_t Kernel::port_member(uint32_t task, uint32_t name, uint32_t pset, int op) {
    // xnu-10002.81.5 ipc/mach_port.c::mach_port_{insert,extract,move}_member,
    // ipc_mqueue_add_locked and kern/waitq.c::waitq_link_locked. A receive
    // right can be in multiple sets; a move preserves only the target.
    constexpr uint64_t already_in_set = 11, not_in_set = 12; // mach/kern_return.h
    if (task != task_port_) return KERN_INVALID_TASK;
    if (!name || name == UINT32_MAX || pset == UINT32_MAX || (!pset && op != 2))
        return KERN_INVALID_RIGHT;
    PortEntry* m = entry(name);
    PortEntry* s = pset ? entry(pset) : nullptr;
    if (!m || (pset && !s)) return KERN_INVALID_NAME;
    if (!m->receive || !m->port || (s && !s->is_pset)) return KERN_INVALID_RIGHT;
    auto& sets = m->port->port_sets;
    if (op == 1) {
        if (!sets.erase(pset)) return not_in_set;
        s->unlink_member(name);
    } else {
        if (op == 2) {
            if (!s && sets.empty()) return not_in_set;
            for (auto it = sets.begin(); it != sets.end();) {
                if (*it == pset) { ++it; continue; }
                entry(*it)->unlink_member(name);
                it = sets.erase(it);
            }
        }
        if (s) {
            if (sets.insert(pset).second) {
                s->members.insert(name);
                if (!m->port->queue.empty()) s->ready_members.push_back(name);
            } else if (op != 2) return already_in_set;
        }
    }
    cv_.notify_all();
    return KERN_SUCCESS;
}

// --- messages ------------------------------------------------------------------------

void Kernel::queue_message(Port& port, MachMessage message) {
    port.queue.push_back(std::move(message));
    if (port.queue.size() == 1)
        for (auto set : port.port_sets)
            port.receiver->entry(set)->ready_members.push_back(port.receiver_name);
}

void Kernel::enqueue(Cpu& cpu, const std::shared_ptr<Port>& port, MachMessage msg) {
    queue_message(*port, std::move(msg));
    // xnu-10002.81.5 ipc_mqueue.c ipc_mqueue_post: signal the destination's
    // receive waitq and its attached knotes, including another task's workloop.
    if (port->receiver) port->receiver->notify_event_queues(cpu);
    else cv_.notify_all(); // a declared service may still be awaiting check-in
}

uint32_t Kernel::get_queue_limit(uint32_t name, uint32_t& count, uint32_t& limit) {
    // ipc/mach_port.c mach_port_get_attributes, MACH_PORT_LIMITS_INFO.
    if (!count) return 5; // KERN_FAILURE
    if (!name || name == UINT32_MAX) { count = 0; return KERN_SUCCESS; }
    const auto* e = entry(name);
    if (!e) return KERN_INVALID_NAME;
    if (!e->receive || !e->port || !e->port->active) return KERN_INVALID_RIGHT;
    count = 1;
    limit = e->port->queue_limit;
    return KERN_SUCCESS;
}

void Kernel::grant_senders(Port& port, uint32_t slots) {
    // ipc_mqueue_set_qlimit_locked / ipc_mqueue_release_msgcount: each
    // granted slot counts immediately, before the chosen sender runs.
    while (slots-- && !port.send_waiters.empty()) {
        auto next = std::max_element(port.send_waiters.begin(), port.send_waiters.end(),
            [](auto* a, auto* b) { return a->thread.effective_priority() < b->thread.effective_priority(); });
        (*next)->granted = true;
        port.send_waiters.erase(next);
        ++port.reserved_slots;
    }
    cv_.notify_all();
}

void Kernel::release_message_sends(Port& dest, MachMessage& msg) {
    if (msg.holds_destination_send) release_send(dest);
    if (msg.holds_reply_send) release_send(*msg.header_reply);
    for (const auto& d : msg.rights) {
        if (msg.bytes[d.offset + 10] == PORT_SEND && d.port->counts_send_rights()) release_send(*d.port);
    }
    if (msg.service_right && msg.bytes[38] == PORT_SEND && msg.service_right->kind == PortKind::Receive)
        release_send(*msg.service_right);
}

void Kernel::remove_message(Port& port, bool delivered) {
    // ipc_kmsg_clean_body: discarding an undelivered PD notification
    // destroys the receive right in its descriptor.
    auto msg = std::move(port.queue.front());
    port.queue.pop_front();
    if (port.queue.empty())
        for (auto set : port.port_sets)
            std::erase(port.receiver->entry(set)->ready_members, port.receiver_name);
    release_message_sends(port, msg);
    if (!delivered) destroy_message_rights(msg);
    if (!port.send_waiters.empty() && port.queue.size() + port.reserved_slots < port.queue_limit)
        grant_senders(port, 1);
}

void Kernel::destroy_message_rights(MachMessage& msg) {
    auto destroy = [&](const std::shared_ptr<Port>& right) {
        if (!destroy_receive(right))
            process_.record_fault(Fault{"port-destroyed notification could not schedule receiver"});
    };
    if (msg.service_right && !msg.service_checkin && msg.bytes[38] == PORT_RECEIVE)
        destroy(msg.service_right);
    for (const auto& right : msg.rights)
        if (msg.bytes[right.offset + 10] == PORT_RECEIVE) destroy(right.port);
}

uint64_t Kernel::wait_send_slot(Cpu& cpu, Port& port, std::unique_lock<std::mutex>& lock,
                                uint64_t options, uint32_t timeout) {
    // xnu-10002.81.5 ipc/ipc_mqueue.c ipc_mqueue_send_locked and
    // mach/message.h. Caller has already copied in the message.
    constexpr uint32_t timed = 0x10, timed_out = 0x10000004, interrupted = 0x10000007, no_buffer = 0x1000000d;
    if ((options & timed) && !timeout) return timed_out;
    if (port.queue.size() + port.reserved_slots >= Port::kernel_limit) return no_buffer;
    Port::Sender sender{cpu.thread};
    auto queued = port.send_waiters.insert(port.send_waiters.end(), &sender);
    if (cpu.proc.opts.trace_kernel) std::fprintf(stderr, "[mach-port] waiting for send slot qlimit=%u timeout=%u\n",
                                                port.queue_limit, timeout);
    auto ready = [&] { return sender.granted || !port.active || cpu.proc.exiting; };
    if (options & timed) cv_.wait_for(lock, std::chrono::milliseconds(timeout), ready);
    else cv_.wait(lock, ready);
    if (sender.granted) --port.reserved_slots;
    else port.send_waiters.erase(queued);
    if (!port.active) return MACH_SEND_INVALID_DEST;
    if (cpu.proc.exiting) return interrupted;
    return sender.granted ? KERN_SUCCESS : timed_out;
}

uint32_t Kernel::copyout_send_right(const std::shared_ptr<Port>& port, uint32_t type) {
    // xnu-10002.81.5 ipc/ipc_object.c ipc_object_copyout and
    // ipc/ipc_right.c ipc_right_copyout: send rights coalesce, send-once
    // rights always acquire a separate name.
    if (!port->active) return UINT32_MAX;
    if (type == PORT_SEND_ONCE) {
        auto name = insert_port(port, false, 0);
        entry(name)->send_once = 1;
        return name;
    }
    for (auto& [name, e] : space_) {
        if (e.port == port && (e.receive || e.send_refs)) { set_named_sends(e, e.send_refs + 1); return name; }
    }
    return insert_port(port, false, 1);
}

uint32_t Kernel::copyout_receive_right(const std::shared_ptr<Port>& port) {
    // xnu-10002.81.5 ipc_right_copyout, MACH_MSG_TYPE_PORT_RECEIVE.
    // Coalesce with an existing send name without adding a send uref.
    port->in_transit_to.reset();
    port->receiver = this;
    for (auto& [name, e] : space_) {
        if (e.port == port && e.send_refs) {
            e.receive = true;
            port->receiver_name = name;
            return name;
        }
    }
    return insert_port(port, true, 0);
}

uint64_t Kernel::msg_send(Cpu& cpu, const SendHeader& h, uint64_t msg_addr, uint32_t desc_count,
                          std::unique_lock<std::mutex>& lock, uint64_t options, uint32_t timeout,
                          uint64_t aux_addr, uint32_t aux_size) {
    GuestMemory& mem = cpu.proc.mem;
    if (h.size < 24 || (h.size & 3)) return MACH_SEND_MSG_TOO_SMALL;
    if (h.size > kMaxBody) return 0x1000000e; // mach_msg_trap_send: MACH_SEND_TOO_LARGE
    const uint32_t rdisp = h.bits & 0x1f, ldisp = (h.bits >> 8) & 0x1f;
    PortEntry* dest = entry(h.remote);
    if (!dest || !dest->port || !dest->port->active) return MACH_SEND_INVALID_DEST;
    switch (rdisp) {
    case COPY_SEND: case MOVE_SEND: if (!dest->send_refs) return MACH_SEND_INVALID_DEST; break;
    case MAKE_SEND: case MAKE_SEND_ONCE: if (!dest->receive) return MACH_SEND_INVALID_DEST; break;
    case MOVE_SEND_ONCE: if (!dest->send_once) return MACH_SEND_INVALID_DEST; break;
    default: return MACH_SEND_INVALID_HEADER;
    }
    std::shared_ptr<Port> dest_port = dest->port;
    if ((options & MACH64_MSG_VECTOR) && (!(options & kMqCall) ||
        (dest_port->kind != PortKind::Receive && dest_port->kind != PortKind::Reply &&
         dest_port->kind != PortKind::Bootstrap && dest_port->kind != PortKind::BackBoardDisplay)))
        return port_violation(cpu, 0, 0, GuardReason::InvalidOptions, MACH_SEND_INVALID_OPTIONS);
    std::shared_ptr<Port> reply_port;
    if (h.local) {
        PortEntry* r = entry(h.local);
        if (!r || !r->port) return MACH_SEND_INVALID_REPLY;
        switch (ldisp) {
        case MAKE_SEND: case MAKE_SEND_ONCE: if (!r->receive) return MACH_SEND_INVALID_REPLY; break;
        case COPY_SEND: case MOVE_SEND: if (!r->send_refs) return MACH_SEND_INVALID_REPLY; break;
        case MOVE_SEND_ONCE: if (!r->send_once) return MACH_SEND_INVALID_REPLY; break;
        default: return MACH_SEND_INVALID_HEADER;
        }
        reply_port = r->port;
    }

    MachMessage msg;
    // ipc_kmsg.c ipc_kmsg_copyin_from_user initializes the trailer from
    // current_task at send time, before the destination dequeues the message.
    msg.audit = cpu.proc.audit_token;
    msg.security = {msg.audit[1], msg.audit[2]};
    msg.bytes.resize(h.size);
    if (h.size > 24 && !mem.read(msg_addr + 24, msg.bytes.data() + 24, h.size - 24)) return MACH_SEND_INVALID_DATA;
    if (aux_size) {
        // ipc_kmsg_get_from_user: kernel supplies both header words. Only
        // the opaque bytes following mach_msg_aux_header_t are copied in.
        msg.aux.resize(aux_size);
        put<uint32_t>(msg.aux, 0, aux_size);
        if (aux_size > 8 && !mem.read(aux_addr + 8, msg.aux.data() + 8, aux_size - 8))
            return MACH_SEND_INVALID_DATA;
    }
    const bool complex = (h.bits & MACH_MSGH_BITS_COMPLEX) != 0;
    // xnu-10002.81.5 ipc_kmsg.c ikm_check_descriptors, during
    // ipc_kmsg_get_from_user, before ipc_kmsg_copyin_header consumes rights.
    if (complex) {
        if (h.size < 28) return MACH_SEND_MSG_TOO_SMALL;
        size_t end = 28;
        for (uint32_t i = 0; i < desc_count; ++i) {
            if (end + 12 > msg.bytes.size()) return MACH_SEND_MSG_TOO_SMALL;
            const auto type = msg.bytes[end + 11];
            if (type > 4) return 0x1000000f; // mach/message.h MACH_SEND_INVALID_TYPE
            end += type == 0 ? 12 : 16;
            if (end > msg.bytes.size()) return MACH_SEND_MSG_TOO_SMALL;
        }
    }
    const bool user_queue = dest_port->kind == PortKind::Receive || dest_port->kind == PortKind::Reply;
    // xnu-10002.81.5 ipc_kmsg_copyin_header validates the voucher send
    // right first. ipc_kmsg_send preprocesses its bank attribute for transit.
    const auto vdisp = (h.bits >> 16) & 0x1fu;
    if (vdisp) {
        const auto* v = entry(h.voucher);
        if ((vdisp != MOVE_SEND && vdisp != COPY_SEND) ||
            (h.voucher && (!v || !v->send_refs || !v->port || v->port->kind != PortKind::Voucher)))
            return port_violation(cpu, h.voucher, 0, GuardReason::SendInvalidVoucher, 0x10000005);
        if (h.voucher) {
            // xnu-10002.81.5 ipc/ipc_kmsg.c: the additional strict-reply
            // checks in ipc_kmsg_copyin_header are gated by ipc_strict_reply
            // (TUNABLE default false). Our kern.bootargs is empty. The
            // ordinary header-right checks above and bank processing apply.
            // Empty tables need no preprocessing (ipc_voucher.c
            // ipc_voucher_prepare_processing_recipe skips default indices).
            msg.voucher = v->port->bank ? send_bank_voucher(cpu, *v->port->bank) : v->port;
            if (!msg.voucher) return MACH_SEND_INVALID_DATA;
            if (cpu.proc.opts.trace_kernel && msg.voucher->bank) std::fprintf(stderr, "[bank] preprocess pid=%u holder=%d origin=%d proximate=%d\n",
                process_.pid, msg.voucher->bank->holder->pid, msg.voucher->bank->originator->pid, msg.voucher->bank->proximate->pid);
        }
    }
    const auto fill = dest_port->queue.size() + dest_port->reserved_slots;
    const bool full = user_queue && (fill >= Port::kernel_limit ||
        (fill >= dest_port->queue_limit && received_type(rdisp) != PORT_SEND_ONCE));
    // ipc_kmsg.c ipc_kmsg_copyin_header arms a delayed request on a full
    // user queue for MACH_SEND_NOTIFY when copying a regular send right.
    if (full && (options & 0x80) && received_type(rdisp) != PORT_SEND_ONCE && dest->send_possible)
        dest->send_possible->armed = true;
    if (full && (complex || h.voucher || (reply_port && reply_port->special_reply))) {
        cpu.fault("full Mach queue: descriptor, voucher or special-reply pseudo-copyout is not implemented", cpu.pc() - 4, 0);
        return MACH_SEND_INVALID_DATA;
    }
    std::map<uint32_t, uint32_t> moved_send, moved_once;
    if (rdisp == MOVE_SEND) ++moved_send[h.remote];
    if (rdisp == MOVE_SEND_ONCE) ++moved_once[h.remote];
    if (reply_port && ldisp == MOVE_SEND) ++moved_send[h.local];
    if (reply_port && ldisp == MOVE_SEND_ONCE) ++moved_once[h.local];
    if (msg.voucher && vdisp == MOVE_SEND && ++moved_send[h.voucher] > entry(h.voucher)->send_refs)
        return MACH_SEND_INVALID_RIGHT;
    if (reply_port == dest_port && (moved_send[h.remote] > dest->send_refs ||
                                    moved_once[h.remote] > dest->send_once)) return MACH_SEND_INVALID_REPLY;
    auto release_name = [&](uint32_t name) {
        auto* e = entry(name);
        if (e && !e->receive && !e->send_refs && !e->send_once && !e->is_pset &&
            (e->port->counts_send_rights() || e->port->kind == PortKind::Voucher)) {
            delete_name_request(*e);
            space_.erase(name);
        }
    };
    // ipc_kmsg_copyin_from_user: copy in header rights before the body.
    if (user_queue) {
        // ipc_kmsg_copyin_header takes references before consuming the name.
        // A sender blocked by a full queue still holds those references.
        msg.header_reply = reply_port;
        msg.holds_destination_send = received_type(rdisp) == PORT_SEND;
        msg.holds_reply_send = reply_port && received_type(ldisp) == PORT_SEND && reply_port->counts_send_rights();
        if (msg.holds_destination_send) ++dest_port->send_rights;
        if (msg.holds_reply_send) ++reply_port->send_rights;
        if (rdisp == MAKE_SEND) ++dest_port->make_send_count;
        if (reply_port && ldisp == MAKE_SEND) ++reply_port->make_send_count;
        for (auto [name, count] : moved_send) {
            auto* e = entry(name);
            set_named_sends(*e, e->send_refs - count);
        }
        for (auto [name, count] : moved_once) entry(name)->send_once -= count;
        for (auto [name, count] : moved_send) release_name(name);
        for (auto [name, count] : moved_once) release_name(name);
    }
    bool circular = false;
    std::vector<std::pair<uint32_t, uint8_t>> copied_kernel_rights;
    auto copy_body = [&]() -> uint64_t {
        put<uint32_t>(msg.bytes, 24, desc_count);
        size_t at = 28;
        for (uint32_t i = 0; i < desc_count; ++i) {
            if (at + 12 > msg.bytes.size()) return MACH_SEND_MSG_TOO_SMALL;
            const uint8_t type = msg.bytes[at + 11];
            if (type == 0) {  // port descriptor (12 bytes): name, pad, word{pad:16, disposition:8, type:8}
                const uint32_t pname = get<uint32_t>(msg.bytes, at);
                const uint8_t disp = msg.bytes[at + 10];
                if (pname && pname != ~0u) {
                    PortEntry* pe = entry(pname);
                    // xnu-10002.81.5 osfmk/ipc/ipc_right.c ipc_right_copyin:
                    // a copied/moved send right must exist, a made right
                    // requires the receive right.
                    if (!pe || !pe->port || !received_type(disp) ||
                        ((disp == COPY_SEND || disp == MOVE_SEND) && !pe->send_refs) ||
                        ((disp == MAKE_SEND || disp == MAKE_SEND_ONCE || disp == MOVE_RECEIVE) && !pe->receive) ||
                        (disp == MOVE_SEND_ONCE && !pe->send_once)) return MACH_SEND_INVALID_RIGHT;
                    if (disp == MOVE_RECEIVE && !check_receive_move(cpu, pname, user_queue)) return MACH_SEND_INVALID_RIGHT;
                    if (user_queue) {
                        // ipc_kmsg_copyin_port_descriptor holds the object in
                        // transit until ipc_kmsg_copyout_port_descriptor.
                        if (!pe->port->counts_send_rights()) {
                            cpu.fault(std::string("Mach descriptor transfer of ") + port_kind_name(pe->port->kind) +
                                " port is not implemented (pid=" + std::to_string(process_.pid) +
                                ", message=" + std::to_string(h.id) + ", descriptor=" + std::to_string(i) +
                                ", name=" + std::to_string(pname) + ", disposition=" + std::to_string(disp) + ")",
                                cpu.pc() - 4, pname);
                            return MACH_SEND_INVALID_RIGHT;
                        }
                        msg.rights.push_back({at, pe->port});
                        if (received_type(disp) == PORT_SEND) ++pe->port->send_rights;
                        if (disp == MAKE_SEND) ++pe->port->make_send_count;
                        if (disp == MOVE_RECEIVE) {
                            clear_receiver(pname, *pe);
                            // ipc_port_check_circularity tests the destination chain before linking.
                            auto ancestor = dest_port;
                            while (ancestor && ancestor != pe->port) ancestor = ancestor->in_transit_to.lock();
                            if (ancestor) circular = true;
                            else pe->port->in_transit_to = dest_port;
                            notify_event_queues(cpu);
                        } else if (disp == MOVE_SEND) set_named_sends(*pe, pe->send_refs - 1);
                        else if (disp == MOVE_SEND_ONCE) --pe->send_once;
                        release_name(pname);
                    } else {
                        if (disp == MOVE_RECEIVE) {
                            cpu.fault("Mach receive-right descriptor to kernel service is not implemented", cpu.pc() - 4, pname);
                            return MACH_SEND_INVALID_RIGHT;
                        }
                        if (disp == MAKE_SEND) ++pe->port->make_send_count;
                        if (disp == COPY_SEND || disp == MAKE_SEND) set_named_sends(*pe, pe->send_refs + 1);
                        if (disp == MAKE_SEND_ONCE) ++pe->send_once;
                        copied_kernel_rights.emplace_back(pname, uint8_t(received_type(disp)));
                    }
                }
                msg.bytes[at + 10] = uint8_t(received_type(disp));
                at += 12;
            } else if (type == 1 || type == 3) {  // OOL (64-bit, 16 bytes): address, word{dealloc, copy, pad, type}, size
                if (at + 16 > msg.bytes.size()) return MACH_SEND_MSG_TOO_SMALL;
                const uint64_t addr = get<uint64_t>(msg.bytes, at);
                const uint32_t size = get<uint32_t>(msg.bytes, at + 12);
                MachMessage::Ool o{at, std::vector<uint8_t>(size)};
                if (size && !mem.read(addr, o.data.data(), size)) return MACH_SEND_INVALID_DATA;
                if (msg.bytes[at + 8] && size && !(addr & (GuestMemory::kPage - 1)))
                    mem.unmap(addr, GuestMemory::page_ceil(size));  // deallocate after copy
                msg.ool.push_back(std::move(o));
                at += 16;
            } else if (type == 2) {  // OOL ports: address, word{dealloc, copy, disposition, type}, count
                if (at + 16 > msg.bytes.size()) return MACH_SEND_MSG_TOO_SMALL;
                const uint64_t addr = get<uint64_t>(msg.bytes, at);
                const uint32_t count = get<uint32_t>(msg.bytes, at + 12);
                if (user_queue && count) {
                    cpu.fault("Mach OOL port array copyin is not implemented", cpu.pc() - 4, addr);
                    return MACH_SEND_INVALID_RIGHT;
                }
                MachMessage::Ool o{at, std::vector<uint8_t>(size_t(count) * 4)};
                if (count && !mem.read(addr, o.data.data(), o.data.size())) return MACH_SEND_INVALID_DATA;
                if (msg.bytes[at + 10] == MOVE_RECEIVE) {
                    for (size_t offset = 0; offset < o.data.size(); offset += 4) {
                        const auto pname = get<uint32_t>(o.data, offset);
                        if (pname && pname != UINT32_MAX && !check_receive_move(cpu, pname))
                            return MACH_SEND_INVALID_RIGHT;
                    }
                }
                msg.bytes[at + 10] = uint8_t(received_type(msg.bytes[at + 10]));
                msg.ool.push_back(std::move(o));
                at += 16;
            } else if (type == 4) {  // guarded port (16 bytes): context, word{flags:16, disposition:8, type:8}, name
                if (at + 16 > msg.bytes.size()) return MACH_SEND_MSG_TOO_SMALL;
                cpu.fault("Mach guarded port descriptor transfer is not implemented", cpu.pc() - 4, 0);
                return MACH_SEND_INVALID_DATA;
            } else {
                return MACH_SEND_INVALID_DATA;
            }
        }
        return KERN_SUCCESS;
    };
    if (complex) {
        auto result = copy_body();
        if (result || circular) {
            // ipc_kmsg_clean_partial on failed copyin; ipc_kmsg_send destroys
            // a circular message with MACH_MSG_SUCCESS, without enqueuing it.
            release_message_sends(*dest_port, msg);
            destroy_message_rights(msg);
            // ipc_kmsg_clean_partial also consumes successfully copied-in
            // kernel request descriptors preceding the invalid descriptor.
            for (auto [name, type] : copied_kernel_rights) {
                if (type == PORT_SEND) port_deallocate(task_port_, name);
                else if (type == PORT_SEND_ONCE) {
                    auto* e = entry(name);
                    auto right = e ? e->port : nullptr;
                    port_mod_refs(cpu, task_port_, name, RIGHT_SEND_ONCE, -1);
                    if (right) send_name_notification(right, 71, 0);
                }
            }
            return result;
        }
    }

    // ipc_kmsg_send holds the destination send right while a kernel-object
    // request runs. Keep it alive before consuming a MOVE_SEND name, then
    // release it on every dispatch exit (including an unsupported routine).
    const auto release_kernel_send = [this](Port* p) { if (p) release_send(*p); };
    std::unique_ptr<Port, decltype(release_kernel_send)> kernel_send(nullptr, release_kernel_send);
    if (!user_queue && received_type(rdisp) == PORT_SEND && dest_port->counts_send_rights()) {
        ++dest_port->send_rights;
        kernel_send.reset(dest_port.get());
    }
    // Consume moved rights.
    if (!user_queue) {
        if (rdisp == MOVE_SEND) set_named_sends(*dest, dest->send_refs - 1);
        if (rdisp == MOVE_SEND_ONCE) --dest->send_once;
        if (rdisp == MOVE_SEND || rdisp == MOVE_SEND_ONCE) release_name(h.remote);
        // ipc_kobject.c ipc_kobject_server consumes the input voucher.
        // The bootstrap lookup handlers authorize by sender audit token;
        // their incoming voucher reference expires with this request.
        if (msg.voucher && vdisp == MOVE_SEND) port_deallocate(task_port_, h.voucher);
    }

    if (dest_port->kind == PortKind::Bootstrap) {
        const auto result = bootstrap_request(cpu, h, msg, reply_port, lock);
        if (!result) ++process_.task_events.messages_sent;
        return result;
    }
    if (dest_port->kind == PortKind::BackBoardDisplay) {
        // 21D61 BackBoardServices _BKSDisplayGetMainScreenInfo, 0x18fe7a920,
        // and backboardd MIG routine 0x10009e350. The raw request is just the
        // header. A wrong size or complex bit gets MIG_BAD_ARGUMENTS.
        if (h.id != 0x5b9173) {
            cpu.fault("BackBoard display service request " + std::to_string(h.id) + " is not implemented", cpu.pc() - 4, 0);
            return MACH_SEND_INVALID_DEST;
        }
        ++process_.task_events.messages_sent;
        if (reply_port) {
            const auto display = cpu.proc.opts.panel_display();
            const bool valid = !complex && h.size == 24;
            MachMessage answer;
            answer.bytes.resize(valid ? 60 : 36);
            put<uint32_t>(answer.bytes, 0, received_type(ldisp) << 8);
            put<uint32_t>(answer.bytes, 4, uint32_t(answer.bytes.size()));
            put<uint32_t>(answer.bytes, 12, h.local);
            put<int32_t>(answer.bytes, 20, h.id + 100);
            answer.bytes[28] = 1; // mach/arm/ndr_def.h, little-endian NDR_record
            put<int32_t>(answer.bytes, 32, valid ? 0 : -304);
            if (valid) {
                // Server 0x1000223f0..0x100022484 reads size, scale, nativeRotation
                // and isExternal. 0x100023380 tests absence of the main display.
                // Our built-in screen has a native raster aligned to the configured
                // axes, zero panel rotation, and is connected and internal.
                put<float>(answer.bytes, 36, float(display.width_points * display.scale));
                put<float>(answer.bytes, 40, float(display.height_points * display.scale));
                put<float>(answer.bytes, 44, float(display.scale));
                put<float>(answer.bytes, 48, 0.0f);
            }
            enqueue(cpu, reply_port, std::move(answer));
        }
        return KERN_SUCCESS;
    }
    if (dest_port->kind == PortKind::Task || dest_port->kind == PortKind::Host || dest_port->kind == PortKind::Thread ||
        dest_port->kind == PortKind::Voucher ||
        dest_port->kind == PortKind::Clock || dest_port->kind == PortKind::Semaphore ||
        dest_port->kind == PortKind::MainDevice || dest_port->kind == PortKind::IOIterator ||
        dest_port->kind == PortKind::IOSurfaceRoot || dest_port->kind == PortKind::IOSurfaceConnection ||
        dest_port->kind == PortKind::TaskName || dest_port->kind == PortKind::MemoryEntry ||
        dest_port->kind == PortKind::TaskIdentityToken || dest_port->kind == PortKind::IOSurfaceSendRight) {
        // Request as the kernel object sees it.
        put<uint32_t>(msg.bytes, 0, h.bits);
        put<uint32_t>(msg.bytes, 4, h.size);
        put<uint32_t>(msg.bytes, 8, h.remote);
        put<uint32_t>(msg.bytes, 12, h.local);
        put<uint32_t>(msg.bytes, 16, 0);
        put<int32_t>(msg.bytes, 20, h.id);
        MachMessage out;
        auto& reply = out.bytes;
        // xnu-10002.81.5 ipc_kmsg.c ipc_kmsg_send counts a request
        // dispatched to a kernel object before serving it.
        ++process_.task_events.messages_sent;
        if (!kobject_call(cpu, dest_port, msg.bytes, out)) return MACH_SEND_INVALID_DEST;  // cpu faulted
        const bool user_reply = reply_port && reply_port->active &&
            (reply_port->kind == PortKind::Receive || reply_port->kind == PortKind::Reply ||
             reply_port->kind == PortKind::Bootstrap || reply_port->kind == PortKind::BackBoardDisplay);
        if (!reply.empty() && user_reply) {
            put<uint32_t>(reply, 0, (reply[3] & 0x80 ? MACH_MSGH_BITS_COMPLEX : 0) | (PORT_SEND_ONCE << 8));
            put<uint32_t>(reply, 4, uint32_t(reply.size()));
            put<uint32_t>(reply, 8, 0);
            put<uint32_t>(reply, 12, h.local);
            put<uint32_t>(reply, 16, 0);
            put<int32_t>(reply, 20, h.id + 100);
            enqueue(cpu, reply_port, std::move(out));
        } else {
            // ipc_kobject.c ipc_kobject_server discards a response with no
            // valid reply right, including replies to another kernel object.
            release_message_sends(*dest_port, out);
            destroy_message_rights(out);
        }
        return KERN_SUCCESS;
    }

    // Receiver view of the header.
    if (full) {
        const auto result = wait_send_slot(cpu, *dest_port, lock, options, timeout);
        // ipc_kmsg.c ipc_kmsg_send destroys a copied-in message and succeeds
        // if the destination died while the sender was waiting.
        if (result == MACH_SEND_INVALID_DEST) {
            release_message_sends(*dest_port, msg);
            return KERN_SUCCESS;
        }
        if (result) {
            // mach_msg.c mach_msg_trap_send and ipc_kmsg_copyout_pseudo:
            // return the original body with normalized right types/names.
            const uint32_t bits = received_type(rdisp) | (received_type(ldisp) << 8);
            put<uint32_t>(msg.bytes, 0, bits);
            put<uint32_t>(msg.bytes, 4, h.size);
            put<uint32_t>(msg.bytes, 8, copyout_send_right(dest_port, received_type(rdisp)));
            put<uint32_t>(msg.bytes, 12, reply_port ? copyout_send_right(reply_port, received_type(ldisp)) : h.local);
            put<uint32_t>(msg.bytes, 20, uint32_t(h.id));
            if (msg.aux.empty() || mem.write(aux_addr, msg.aux.data(), msg.aux.size()))
                mem.write(msg_addr, msg.bytes.data(), msg.bytes.size()); // mach_msg_trap_send ignores put_to_user's result
            release_message_sends(*dest_port, msg);
            return result;
        }
    }
    const uint32_t bits = (h.bits & MACH_MSGH_BITS_COMPLEX) | received_type(ldisp) | (received_type(rdisp) << 8)
                        | (vdisp ? MOVE_SEND << 16 : 0);
    put<uint32_t>(msg.bytes, 0, bits);
    put<uint32_t>(msg.bytes, 4, h.size);
    put<uint32_t>(msg.bytes, 8, h.local);
    put<uint32_t>(msg.bytes, 12, h.remote);
    put<uint32_t>(msg.bytes, 16, vdisp ? 0 : h.voucher);
    put<int32_t>(msg.bytes, 20, h.id);
    // ipc_mqueue.c ipc_mqueue_post counts queued user sends.
    ++process_.task_events.messages_sent;
    enqueue(cpu, dest_port, std::move(msg));
    return KERN_SUCCESS;
}

uint64_t Kernel::bootstrap_request(Cpu& cpu, const SendHeader& h, const MachMessage& msg,
                                  const std::shared_ptr<Port>& reply_port, std::unique_lock<std::mutex>& lock) {
    // User-space bootstrap service. 21D61 libxpc bootstrap_look_up3+0x90
    // sends operation 207 as a version-5 inline XPC dictionary. The actual
    // wire fields come from its serialized lookup request, not a MIG .defs.
    auto unsupported = [&](const std::string& reason) {
        cpu.fault("bootstrap service " + reason + " is not implemented", cpu.pc() - 4, 0);
        return MACH_SEND_INVALID_DATA;
    };
    // 21D61 bootstrap_register2 (0x1f1f3de54) sends routine 204 with
    // one Mach send descriptor and a "port" XPC object. bootstrap_look_up3
    // consumes that same object type in its lookup reply at 0x1f1f3e08c.
    const bool registration = h.id == 0x400000cc;
    const bool sessions = h.id == 0x40000388;
    // 21D61 libxpc 0x1f1f2a4d8 builds the dictionary for connection
    // service lookup (804). launchd 0x10002e944 dispatches to 0x1000329fc.
    const bool connection_lookup = h.id == 0x40000324;
    const bool bootstrap_lookup = h.id == 0x400000cf;
    // 21D61 libxpc 0x1f1f2a7dc and launchd's 805 dispatch at 0x10002e958.
    const bool check_in = h.id == 0x40000325;
    // 21D61 libxpc _xpc_connection_copy_attrs (0x1f1f33aec) sends 712 for
    // xpc_connection_copy_bundle_id; launchd 0x100020648 dispatches it to
    // 0x100027c3c.
    const bool job_attributes = h.id == 0x400002c8;
    const bool bootstrap_info = h.id == 0x400002c7;
    const bool set_bootstrap = h.id == 0x400002c6;
    const bool service_configuration = h.id == 0x400002ce;
    const bool initialize_domain = h.id == 0x40000322;
    const bool bootstrap_paths = h.id == 0x40000320;
    const bool activate_domain = h.id == 0x40000323;
    const bool signal_service = h.id == 0x4000032c;
    if (!registration && !sessions && !connection_lookup && !check_in && !bootstrap_lookup && !job_attributes &&
        !initialize_domain && !bootstrap_paths && !activate_domain && !service_configuration && !bootstrap_info && !set_bootstrap && !signal_service)
        return unsupported("message " + std::to_string(h.id));
    const auto& b = msg.bytes;
    const bool complex = h.bits & MACH_MSGH_BITS_COMPLEX;
    const size_t body = complex ? 40 : 24;
    // libxpc sends large dictionaries in a page-rounded Mach OOL buffer.
    // The serialized length excludes the unused tail of the last page.
    const bool ool_dictionary = complex && (initialize_domain || bootstrap_paths || set_bootstrap) &&
        b.size() == 44 && get<uint32_t>(b, 24) == 1 && b[39] == 1 &&
        msg.ool.size() == 1 && msg.ool.front().descriptor_offset == 28;
    const auto& wire = ool_dictionary ? msg.ool.front().data : b;
    const size_t wire_start = ool_dictionary ? 0 : body;
    if (wire.size() < wire_start + 20) return unsupported("truncated XPC envelope");
    const size_t payload_size = get<uint32_t>(wire, wire_start + 12);
    const size_t wire_end = wire_start + 16 + payload_size;
    if (!reply_port || (complex && !registration && !job_attributes && !ool_dictionary) ||
        ((h.bits >> 8) & 0xff) != MAKE_SEND_ONCE || payload_size < 4 ||
        get<uint32_t>(wire, wire_start) != 0x40585043 || get<uint32_t>(wire, wire_start+4) != 5 ||
        get<uint32_t>(wire, wire_start+8) != 0xf000 || wire_end > wire.size() ||
        (wire_end != wire.size() && (!ool_dictionary || GuestMemory::page_ceil(wire_end) != wire.size())))
        return unsupported("XPC envelope");
    // xnu-10002.81.5 osfmk/mach/message.h mach_msg_header_t (and one
    // mach_msg_port_descriptor_t for a port reply). 21D61 libxpc
    // xpc_pipe_routine tests reply id 0x20000000 at 0x1f1f4c48c.
    auto reply_message = [&](bool with_port, uint32_t fields, size_t payload) {
        MachMessage reply;
        reply.audit = {uint32_t(-1), 0, 0, 0, 0, 1, 0, 1};
        reply.security = {0, 0};
        const size_t start = with_port ? 40 : 24;
        auto& out = reply.bytes;
        out.resize(start + 20 + payload);
        put<uint32_t>(out, 0, (PORT_SEND_ONCE << 8) | (with_port ? MACH_MSGH_BITS_COMPLEX : 0));
        put<uint32_t>(out, 4, uint32_t(out.size()));
        put<uint32_t>(out, 12, h.local);
        put<uint32_t>(out, 20, 0x20000000);
        put<uint32_t>(out, start, 0x40585043);
        put<uint32_t>(out, start+4, 5);
        put<uint32_t>(out, start+8, 0xf000);
        put<uint32_t>(out, start+12, uint32_t(out.size() - start - 16));
        put<uint32_t>(out, start+16, fields);
        return reply;
    };
    if (signal_service) {
        // 21D61 launchd dispatch table at 0x10002ebf8, routine 812 ->
        // 0x10003365c. The handler requires a name and signal 1..31,
        // resolves a local job then its parent, returns 113 for no job and
        // ESRCH (3) for a job with no live PID (0x100033818..0x100033828).
        std::string error;
        auto request = LaunchdSignalRequest::decode(std::span(wire).subspan(wire_start+12,4+payload_size), error);
        if (!request) return unsupported(error);
        if (request->type != 5 || request->handle != msg.audit[5] ||
            msg.audit[5] != process_.pid || msg.audit[7] != process_.pid_version)
            return unsupported("signal target domain");
        int result = 0;
        const int32_t signal = int32_t(request->signal); // launchd validates the low 32 bits
        if (!request->has_name || signal < 1 || signal > 31) result = 22;
        else {
            auto local = bundled_services_.find(request->name);
            auto system = domain_->system_bundles.find(request->name);
            auto registered = domain_->services.find(request->name);
            bool found = local != bundled_services_.end() || system != domain_->system_bundles.end() ||
                         registered != domain_->services.end() || shim_services_.contains(request->name);
            uint32_t target_pid = 0;
            // 21D61 xpc_connection_kill (0x1f1f34830..0x1f1f348ac)
            // addresses an instance as "%s.%s": service name plus its UUID.
            // Resolve that job exactly; neither miss it nor signal siblings.
            auto instance_matches = [&](const IpcDomain::ServiceKey& key) {
                if (!key.second) return key.first == request->name;
                std::string name = key.first + ".";
                constexpr char hex[] = "0123456789abcdef";
                for (unsigned i=0; i<16; ++i) {
                    if (i==4 || i==6 || i==8 || i==10) name += '-';
                    name += hex[(*key.second)[i] >> 4];
                    name += hex[(*key.second)[i] & 15];
                }
                if (name.size() != request->name.size() || !request->name.starts_with(key.first + ".")) return false;
                for (size_t i=key.first.size()+1; i<name.size(); ++i) {
                    char ch = request->name[i];
                    if (ch >= 'A' && ch <= 'F') ch += 'a'-'A';
                    if (ch != name[i]) return false;
                }
                return true;
            };
            for (const auto* instances : {&service_instances_, &domain_->system_instances})
                for (const auto& [key, instance] : *instances) {
                    if (!instance_matches(key)) continue;
                    found = true;
                    target_pid = instance.listener->service_job_pid;
                }
            if (!found) result = 113;
            else {
                uint32_t pid = target_pid;
                if (!pid && registered != domain_->services.end()) pid = registered->second->service_job_pid;
                if (auto shim = shim_services_.find(request->name); shim != shim_services_.end())
                    pid = shim->second->service_job_pid;
                if (registered != domain_->services.end() && !pid)
                    return unsupported("signal to registered service without a job " + request->name);
                result = 3;
                if (const auto live = domain_->live_tasks.find(pid); live != domain_->live_tasks.end()) {
                    if (signal != 9)
                        return unsupported("signal " + std::to_string(signal) + " to live service " + request->name);
                    // xnu-10002.81.5 bsd/kern/kern_sig.c psignal_internal:
                    // SIGKILL is unmaskable, posts NOTE_SIGNAL and aborts a
                    // sleeping thread; postsig_locked exits with signal status.
                    // ApplicationServices retains each Process until launcher
                    // shutdown. Drop the domain lock before request_exit,
                    // which wakes waits using that same lock. The service's
                    // executor then performs normal IPC-space teardown.
                    Process* target = live->second;
                    {
                        std::lock_guard signal_lock(target->kernel.bsd_mutex);
                        ++target->kernel.signal_posts_[signal];
                    }
                    if (!target->kernel.notify_event_queues())
                        return unsupported("service signal event notification");
                    lock.unlock();
                    target->request_exit(128 + signal);
                    lock.lock();
                    std::fprintf(stderr, "[service-signal] pid=%u signal=%d name=%s\n",
                                 pid, signal, request->name.c_str());
                    result = 0;
                }
            }
        }
        auto answer = reply_message(false, 1, 20);
        std::memcpy(answer.bytes.data()+44,"error",6);
        put<uint32_t>(answer.bytes,52,0x3000);
        put<int64_t>(answer.bytes,56,result);
        enqueue(cpu,reply_port,std::move(answer));
        return KERN_SUCCESS;
    }
    if (set_bootstrap) {
        // 21D61 launchd 0x1000264e4 selects a job, then 0x100027a68
        // requires an application service domain (125 otherwise) and its
        // creator PID (EPERM otherwise). 0x100027ad4 retains "bootstrap";
        // omission clears the previous value. The template owns this value,
        // and 711 reads it through the instance's parent at 0x100027bac.
        std::string error;
        auto request = LaunchdBootstrapRequest::decode(std::span(wire).subspan(wire_start+12,4+payload_size),error);
        if (!request) return unsupported(error);
        int result = 0;
        std::shared_ptr<std::vector<uint8_t>> storage;
        if (request->self) {
            if (!service_job_ || service_job_->system) result = 125;
            else if (service_creator_[5] != msg.audit[5]) result = 1;
            else storage = service_listener_->launchd_bootstrap;
        } else {
            if (request->type != 5 || request->handle != msg.audit[5] ||
                msg.audit[5] != process_.pid || msg.audit[7] != process_.pid_version)
                return unsupported("bootstrap update target domain");
            if (!bundled_services_.contains(request->name))
                result = domain_->system_bundles.contains(request->name) ? 125 : 113;
            else {
                auto& current = service_bootstraps_[request->name];
                if (!current) current = std::make_shared<std::vector<uint8_t>>();
                storage = current;
            }
        }
        if (!result) {
            if (!storage) return unsupported("bootstrap update storage for service job");
            *storage = std::move(request->bootstrap);
        }
        auto answer = reply_message(false,result ? 1 : 0,result ? 20 : 0);
        if (result) {
            std::memcpy(answer.bytes.data()+44,"error",6);
            put<uint32_t>(answer.bytes,52,0x3000);
            put<int64_t>(answer.bytes,56,result);
        }
        enqueue(cpu,reply_port,std::move(answer));
        return KERN_SUCCESS;
    }
    if (service_configuration || bootstrap_info) {
        // 21D61 libxpc _xpc_main+0x92c sends type=6, self=true. launchd
        // 0x1000281ac checks the owner PID and 0x100028204..0x100028248
        // returns the stored XPCService dictionary and its bundle identifier.
        // Jobs started without a service definition get an empty dictionary.
        const unsigned field_count = bootstrap_info ? 3 : 2;
        if (complex || msg.audit[5] != process_.pid || msg.audit[7] != process_.pid_version ||
            get<uint32_t>(b, body+16) != field_count || b.size() != body+20+(bootstrap_info ? 56 : 36))
            return unsupported("service configuration for an unknown job");
        size_t pos = body+20;
        bool self = false, job = false, handle = false;
        for (unsigned i = 0; i < field_count; ++i) {
            if (pos+16 > b.size()) return unsupported("truncated service configuration request");
            if (!self && !std::memcmp(b.data()+pos,"self\0",5) && get<uint32_t>(b,pos+8)==0x2000 &&
                get<uint32_t>(b,pos+12)==1) { self = true; pos += 16; }
            else if (!job && pos+20 <= b.size() && !std::memcmp(b.data()+pos,"type\0",5) &&
                     get<uint32_t>(b,pos+8)==0x4000 && get<uint64_t>(b,pos+12)==(bootstrap_info ? 5 : 6)) { job = true; pos += 20; }
            else if (bootstrap_info && !handle && pos+20 <= b.size() && !std::memcmp(b.data()+pos,"handle\0",7) &&
                     get<uint32_t>(b,pos+8)==0x4000 && get<uint64_t>(b,pos+12)==msg.audit[5]) { handle = true; pos += 20; }
            else return unsupported("service configuration request fields");
        }
        if (bootstrap_info) {
            // libxpc 21D61 0x1f1f39038 sends {type=5, handle=getpid(), self=true}.
            // launchd 0x100027b40 returns 125 for a job outside an application
            // service domain. Otherwise it copies the domain creator's audit
            // token and includes "bootstrap" only if the job was given one.
            if (!service_job_ || service_job_->system) {
                auto answer = reply_message(false, 1, 20);
                std::memcpy(answer.bytes.data()+44, "error", 6);
                put<uint32_t>(answer.bytes,52,0x3000);
                put<int64_t>(answer.bytes,56,125);
                enqueue(cpu,reply_port,std::move(answer));
            } else {
                // _xpc_data_serialize 0x1f1f38080 encodes short data inline.
                const auto& saved = service_listener_->launchd_bootstrap;
                const size_t extra = saved && !saved->empty() ? 12 + saved->size() : 0;
                auto answer = reply_message(false, extra ? 2 : 1, 16 + sizeof(service_creator_) + extra);
                std::memcpy(answer.bytes.data()+44, "creator", 8);
                put<uint32_t>(answer.bytes,52,0x8000);
                put<uint32_t>(answer.bytes,56,sizeof(service_creator_));
                std::memcpy(answer.bytes.data()+60,service_creator_.data(),sizeof(service_creator_));
                if (extra) {
                    std::memcpy(answer.bytes.data()+92,"bootstrap",10);
                    std::memcpy(answer.bytes.data()+104,saved->data(),saved->size());
                }
                enqueue(cpu,reply_port,std::move(answer));
            }
            return KERN_SUCCESS;
        }
        if (!service_job_) {
            enqueue(cpu,reply_port,reply_message(false,0,0));
            return KERN_SUCCESS;
        }
        std::vector<uint8_t> fields;
        auto word = [&](uint32_t value) {
            const auto at = fields.size();
            fields.resize(at + 4);
            put<uint32_t>(fields,at,value);
        };
        auto string = [&](const std::string& value) {
            const auto at = fields.size();
            fields.resize(at + ((value.size()+4) & ~size_t(3)));
            std::memcpy(fields.data()+at,value.c_str(),value.size()+1);
        };
        auto string_field = [&](const std::string& key, const std::string& value) {
            string(key); word(0x9000); word(uint32_t(value.size()+1)); string(value);
        };
        string_field("identifier", service_job_->identifier);
        string("xpcservice-dict"); word(0xf000);
        const auto count_at = fields.size();
        word(0); word(uint32_t(service_job_->configuration.size()));
        for (const auto& [key, property] : service_job_->configuration) {
            if (const auto* text = std::get_if<std::string>(&property)) string_field(key,*text);
            else {
                string(key); word(0x2000); word(std::get<bool>(property) ? 1 : 0);
            }
        }
        put<uint32_t>(fields,count_at,uint32_t(fields.size()-count_at-4));
        auto answer = reply_message(false,2,fields.size());
        std::memcpy(answer.bytes.data()+44,fields.data(),fields.size());
        enqueue(cpu, reply_port, std::move(answer));
        return KERN_SUCCESS;
    }
    if (initialize_domain || bootstrap_paths || activate_domain) {
        // 21D61 libxpc 0x1f1f42a6c..0x1f1f42b04 sends domain type 5
        // and its own PID. launchd 0x1000327ac checks the creator audit PID
        // and exec generation before installing the environment and paths.
        auto request = LaunchdProcessDomain::decode(std::span(wire).subspan(wire_start + 12, 4 + payload_size), initialize_domain);
        if (!request) return unsupported("invalid or unsupported process-domain configuration");
        if (request->type != 5 || request->handle != msg.audit[5] ||
            msg.audit[5] != process_.audit_token[5] || msg.audit[7] != process_.audit_token[7])
            return unsupported("process-domain configuration for a different job");
        auto reply_error = [&](int error) {
            auto answer = reply_message(false, error ? 1 : 0, error ? 20 : 0);
            if (error) {
                std::memcpy(answer.bytes.data() + 44, "error", 6);
                put<uint32_t>(answer.bytes, 52, 0x3000);
                put<int64_t>(answer.bytes, 56, error);
            }
            enqueue(cpu, reply_port, std::move(answer));
            return KERN_SUCCESS;
        };
        if (activate_domain || (bootstrap_paths && request->has_paths)) {
            // 21D61 0x10003597c consumes the paths saved by 802 once.
            // 800 triggers this before its explicit scan, and 803 accepts
            // EALREADY on a subsequent call. Initial path errors are asynchronous.
            if (process_domain_ && process_domain_->has_paths) {
                std::map<std::string, int64_t> initial_errors;
                auto missing = discover_launchd_services(cpu.proc, process_domain_->paths,
                    domain_->library_tree, bundled_services_, domain_->system_bundles, initial_errors);
                if (!missing.empty()) return unsupported(missing);
                process_domain_->paths.clear();
                process_domain_->has_paths = false;
            }
            if (activate_domain) return reply_error(process_domain_ ? 0 : 131);
        }
        if (bootstrap_paths) {
            // 21D61 launchd 0x1000323cc returns an empty reply when the
            // caller omitted paths. A supplied dictionary runs a bundle scan.
            if (!request->has_paths) {
                enqueue(cpu, reply_port, reply_message(false, 0, 0));
                return KERN_SUCCESS;
            }
            std::map<std::string, int64_t> errors;
            auto missing = discover_launchd_services(cpu.proc, request->paths, domain_->library_tree, bundled_services_,
                                                    domain_->system_bundles, errors);
            if (!missing.empty()) return unsupported(missing);
            // launchd 0x1000175ac..75e4 replies with a signed bootstrap-error
            // and a dictionary of per-path errors, including for an empty scan.
            // 0x100018818 records one signed error per failed path for an
            // unrestricted sender; multiple failed paths produce error 133.
            // This guest has no Seatbelt credential label (bsd.cpp sandbox_query).
            size_t error_bytes = 0;
            for (const auto& [path, error] : errors) error_bytes += ((path.size()+4) & ~size_t(3)) + 12;
            auto answer = reply_message(false, 2, 48 + error_bytes);
            auto& out = answer.bytes;
            std::memcpy(out.data() + 44, "bootstrap-error", 16);
            put<uint32_t>(out, 60, 0x3000);
            put<int64_t>(out, 64, errors.empty() ? 0 : errors.size() == 1 ? errors.begin()->second : 133);
            std::memcpy(out.data() + 72, "errors", 7);
            put<uint32_t>(out, 80, 0xf000);
            put<uint32_t>(out, 84, uint32_t(4 + error_bytes));
            put<uint32_t>(out, 88, uint32_t(errors.size()));
            size_t pos = 92;
            for (const auto& [path, error] : errors) {
                std::memcpy(out.data() + pos, path.c_str(), path.size() + 1);
                pos += (path.size()+4) & ~size_t(3);
                put<uint32_t>(out, pos, 0x3000);
                put<int64_t>(out, pos + 4, error);
                pos += 12;
            }
            enqueue(cpu, reply_port, std::move(answer));
            return KERN_SUCCESS;
        }
        const bool exists = process_domain_.has_value();
        if (!exists) process_domain_ = std::move(request);
        if (cpu.proc.opts.trace_kernel)
            std::fprintf(stderr, "[bootstrap] process domain pid=%u paths=%zu environment=%zu error=%d\n",
                         msg.audit[5], process_domain_->paths.size(), process_domain_->environment.size(), exists ? 37 : 0);
        return reply_error(exists ? 37 : 0);
    }
    if (sessions) {
        // 21D61 launchd (UUID 4240A0CE-AD4F-3AB9-A25A-C210C8E3E55D)
        // 0x10003cf00 dispatches 904 to 0x10003d134. The daemon sets
        // enabled=true. With no foreground user domain it retains (uid_t)-101;
        // when there is no per-pid or current session object it returns uid 0.
        if (b.size() != body + 20 || get<uint32_t>(b, body+16))
            return unsupported("user sessions query with additional fields");
        auto answer = reply_message(false, 3, 68);
        auto& out = answer.bytes;
        size_t pos = body + 20;
        auto key = [&](const char* name, uint32_t type) {
            size_t n = std::strlen(name) + 1;
            std::memcpy(out.data() + pos, name, n);
            pos += (n + 3) & ~size_t(3);
            put<uint32_t>(out, pos, type);
            pos += 4;
        };
        // 21D61 libxpc _xpc_bool_serialize 0x1f1f306bc and
        // _xpc_user_sessions_info_routine 0x1f1f39578..0x1f1f395b0.
        key("enabled", 0x2000);
        put<uint32_t>(out, pos, 1);
        pos += 4;
        key("foreground_uid", 0x4000);
        // launchd 0x10002984c checks the real uid against the user-domain
        // handle for operation 6. 0x10003d198 looks up the job by sender pid.
        // Audit word indices: xnu-10002.81.5 bsd/kern/kern_prot.c set_security_token.
        const auto& sender = process_.audit_token;
        uint32_t foreground_uid = uint32_t(-101), session_uid = 0;
        if (foreground_domain_) {
            if (foreground_domain_->handle == sender[3]) foreground_uid = foreground_domain_->handle;
            if (foreground_domain_->job_pid == sender[5]) session_uid = foreground_domain_->session_uid;
        }
        put<uint64_t>(out, pos, foreground_uid);
        pos += 8;
        key("session_uid", 0x4000);
        put<uint64_t>(out, pos, session_uid);
        if (cpu.proc.opts.trace_kernel) std::fprintf(stderr, "[bootstrap] user sessions: foreground=%u session=%u\n",
                                                    foreground_uid, session_uid);
        enqueue(cpu, reply_port, std::move(answer));
        return KERN_SUCCESS;
    }
    if (job_attributes) {
        // The request names the target by "service-port", "pid" or
        // type/handle/name (0x1f1f33b20..0x1f1f33be0). A peer connection
        // carries the peer's audit PID: {"pid": int64}. A named connection
        // carries its service port: {"service-port": mach_send}, one copied
        // send right; launchd answers for the job that declared that endpoint.
        int64_t pid = 0;
        if (complex) {
            if (get<uint32_t>(b, 24) != 1 || b[39] != 0 || b[38] != PORT_SEND || b.size() != body + 20 + 20 ||
                get<uint32_t>(b, body+16) != 1 || std::memcmp(b.data() + body + 20, "service-port\0", 13) ||
                get<uint32_t>(b, body+36) != 0xd000)
                return unsupported("job attributes request descriptor");
            const uint32_t name = get<uint32_t>(b, 28);
            auto* e = entry(name);
            if (!e || !e->port) return MACH_SEND_INVALID_RIGHT;
            pid = e->port->service_job_pid;
            // The kernel copy of the send right ends with this request.
            port_deallocate(task_port_, name);
        } else {
            if (b.size() != body + 20 + 16 || get<uint32_t>(b, body+16) != 1 ||
                std::memcmp(b.data() + body + 20, "pid\0", 4) || get<uint32_t>(b, body+24) != 0x3000)
                return unsupported("job attributes request other than by pid or service port");
            pid = get<int64_t>(b, body+28);
        }
        auto job = pid > 0 ? domain_->jobs.find(uint32_t(pid)) : domain_->jobs.end();
        // xpc_object serialization (dyld/libxpc wire format used throughout
        // this function): key, 4-byte aligned; type; payload.
        std::vector<uint8_t> attrs;
        auto key = [&](const char* name, uint32_t type) {
            const size_t n = std::strlen(name) + 1, at = attrs.size();
            attrs.resize(at + ((n + 3) & ~size_t(3)) + 4);
            std::memcpy(attrs.data() + at, name, n);
            put<uint32_t>(attrs, attrs.size() - 4, type);
        };
        auto string = [&](const char* name, const std::string& value) {
            key(name, 0x9000);
            const size_t n = value.size() + 1, at = attrs.size();
            attrs.resize(at + 4 + ((n + 3) & ~size_t(3)));
            put<uint32_t>(attrs, at, uint32_t(n));
            std::memcpy(attrs.data() + at + 4, value.c_str(), n);
        };
        uint32_t count = 0;
        if (job != domain_->jobs.end()) {
            // launchd 0x1000222f0 builds the attributes. This job model
            // carries bundle-id (job+0x240, only when set), path (absolute
            // program, job+0x170), label and program; the remaining
            // attributes (launch flags, priorities, additional properties)
            // have no source in the runner and are omitted, not invented.
            if (!job->second.bundle_id.empty()) { string("bundle-id", job->second.bundle_id); ++count; }
            if (job->second.program.starts_with('/')) { string("path", job->second.program); ++count; }
            string("label", job->second.label); ++count;
            string("program", job->second.program); ++count;
        }
        if (cpu.proc.opts.trace_kernel)
            std::fprintf(stderr, "[bootstrap] job attributes pid=%lld -> %s\n", (long long)pid,
                         job == domain_->jobs.end() ? "no job" : job->second.label.c_str());
        constexpr size_t rb = 24; // the reply carries no descriptor
        if (job == domain_->jobs.end()) {
            // The dispatcher finds no job for the PID: ESRCH as an int64 error.
            auto answer = reply_message(false, 1, 20);
            std::memcpy(answer.bytes.data() + rb + 20, "error", 6);
            put<uint32_t>(answer.bytes, rb+28, 0x3000);
            put<int64_t>(answer.bytes, rb+32, 3);
            enqueue(cpu, reply_port, std::move(answer));
            return KERN_SUCCESS;
        }
        // 0x100027ca8: xpc_dictionary_set_value(reply, "attrs", attributes).
        auto answer = reply_message(false, 1, 12 + 8 + attrs.size());
        auto& out = answer.bytes;
        std::memcpy(out.data() + rb + 20, "attrs", 6);
        put<uint32_t>(out, rb+28, 0xf000);
        put<uint32_t>(out, rb+32, uint32_t(4 + attrs.size()));
        put<uint32_t>(out, rb+36, count);
        std::memcpy(out.data() + rb + 40, attrs.data(), attrs.size());
        enqueue(cpu, reply_port, std::move(answer));
        return KERN_SUCCESS;
    }
    uint32_t port_name = 0;
    if (complex) {
        if (get<uint32_t>(b, 24) != 1 || b[39] != 0 || b[38] != PORT_SEND) return unsupported("register descriptor");
        port_name = get<uint32_t>(b, 28);
    }
    size_t at = body + 20;
    std::string name;
    std::set<std::string> keys;
    uint64_t flags = 0;
    uint64_t domain_type = 0, domain_handle = 0;
    std::optional<std::array<uint8_t, 16>> instance_id;
    const auto count = get<uint32_t>(b, body+16);
    for (uint32_t i = 0; i < count; ++i) {
        if (at >= b.size()) return unsupported("truncated lookup key");
        const auto end = std::find(b.begin() + at, b.end(), uint8_t(0));
        if (end == b.end()) return unsupported("unterminated lookup key");
        const std::string key(b.begin() + at, end);
        if (!keys.insert(key).second) return unsupported("duplicate XPC field " + key);
        at = (size_t(end - b.begin()) + 4) & ~size_t(3);
        if (at + 4 > b.size()) return unsupported("truncated lookup type");
        const auto type = get<uint32_t>(b, at);
        at += 4;
        if (key == "name" && type == 0x9000) {
            if (at + 4 > b.size()) return unsupported("truncated service name length");
            const size_t size = get<uint32_t>(b, at);
            at += 4;
            if (size < 2 || size > b.size() - at || b[at + size - 1] || !name.empty() ||
                std::memchr(b.data() + at, 0, size - 1)) return unsupported("invalid service name");
            name.assign(reinterpret_cast<const char*>(b.data() + at), size - 1);
            at += (size + 3) & ~size_t(3);
        } else if (((key == "handle" || key == "type" || key == "flags") && type == 0x4000) ||
                   (connection_lookup && key == "lookup-handle" && type == 0x4000) ||
                   (!check_in && !registration && !connection_lookup && key == "targetpid" && type == 0x3000)) {
            if (at + 8 > b.size()) return unsupported("truncated " + key);
            const auto v = get<uint64_t>(b, at);
            if (key == "flags") flags = v;
            else if (key == "type") domain_type = v;
            else if (key == "handle") domain_handle = v;
            else if (v != 0)
                return unsupported("domain field " + key + "=" + std::to_string(v));
            at += 8;
        } else if ((connection_lookup || bootstrap_lookup) && key == "instance" && type == 0xa000) {
            // launchd 804 0x100032b48 reads the 16-byte UUID and passes it to
            // lookup along with the flags. 207 supplies a zero UUID for an ordinary name.
            if (at + 16 > b.size()) return unsupported("truncated service instance");
            std::array<uint8_t, 16> id;
            std::memcpy(id.data(), b.data()+at, id.size());
            if (connection_lookup || std::any_of(id.begin(),id.end(),[](uint8_t v) { return v != 0; }))
                instance_id = id;
            at += 16;
        } else if (registration && complex && key == "port" && type == 0xd000) {
            // This object consumes the next descriptor, with no inline payload.
        } else return unsupported("lookup field " + key);
    }
    if (at != b.size() || name.empty() || !keys.contains("type") || !keys.contains("handle") ||
        !keys.contains("flags") || (connection_lookup && !keys.contains("lookup-handle")) ||
        (complex != keys.contains("port"))) return unsupported("XPC dictionary");
    // 21D61 libxpc 0x1f1f2a538..0x1f1f2a550 sends type and handle.
    // launchd 804 (0x100032a60..0x100032a8c) checks operation 6 on an
    // explicitly selected domain. The iOSUser authorization at 0x10002984c
    // compares the sender real uid (audit word 3) to the domain handle.
    // 21D61 launchd 207 at 0x100038998 checks the same domain operation
    // 6 at 0x100038a04..0x100038a28 before invoking the common lookup.
    const bool current_user_lookup = (connection_lookup || bootstrap_lookup) && domain_type == 2 && foreground_domain_ &&
        domain_handle == foreground_domain_->handle && domain_handle == msg.audit[3];
    // 21D61 launchd 804 resolves the explicitly selected domain before
    // walking its parent chain (0x100032a60, 0x100035d34..0x100035d68).
    // Bind type 5 to the initialized job and its original audit generation.
    const bool own_process_lookup = connection_lookup && domain_type == 5 && process_domain_ &&
        domain_handle == process_domain_->handle && domain_handle == msg.audit[5] &&
        msg.audit[5] == process_.audit_token[5] && msg.audit[7] == process_.audit_token[7];
    // 21D61 launchd 804 (0x100032b48..b68): bit 2 selects a persistent
    // instance, bit 5 a one-shot instance. Both take the 16-byte instance key.
    const bool instance_lookup = own_process_lookup && (flags == 4 || flags == 32);
    if (instance_id && !instance_lookup)
        return unsupported("instance lookup flags " + std::to_string(flags) + " for " + name);
    if (!current_user_lookup && !own_process_lookup && (domain_type != (check_in ? 6 : 7) || domain_handle != 0))
        return unsupported("domain type=" + std::to_string(domain_type) + " handle=" + std::to_string(domain_handle) +
                           " for " + name + " (flags=" + std::to_string(flags) + ")");
    if (check_in) {
        // launchd 0x100036bec: bit 9 suppresses the non-launching attribute check.
        // All configured services here are ordinary, launching Mach endpoints.
        if (flags & ~uint64_t(0x200)) return unsupported("check-in flags " + std::to_string(flags));
    } else if (flags && !instance_lookup && !((connection_lookup || bootstrap_lookup) && flags == 0x200) &&
               !(connection_lookup && (flags & ~uint64_t(0x300)) == 0) && (registration || flags != 8)) {
        return unsupported("flags " + std::to_string(flags) + " for " + name +
                           " (request " + std::to_string(h.id) + ")");
    }

    // Apple launchd src/core.c job_mig_register2/job_mig_look_up2 and
    // liblaunch/bootstrap{,_priv}.h, single job with no Seatbelt label.
    // 21D61 libxpc reads the reply's int64 error at 0x1f1f29ea0 and maps
    // ESRCH-domain error 124 to BOOTSTRAP_UNKNOWN_SERVICE at 0x1f1f3e0f4.
    const auto shim_service = shim_services_.find(name);
    auto service = domain_->services.find(name);
    auto bundled = bundled_services_.find(name);
    const bool local_bundle = (own_process_lookup || (connection_lookup && domain_type == 7 &&
        service == domain_->services.end() && shim_service == shim_services_.end())) && bundled != bundled_services_.end();
    auto system = domain_->system_bundles.find(name);
    const bool system_bundle = (connection_lookup || bootstrap_lookup) && system != domain_->system_bundles.end() &&
        service == domain_->services.end() && shim_service == shim_services_.end();
    if (instance_lookup && !instance_id) {
        // 0x100032c58 returns EINVAL before resolving the name.
        auto answer = reply_message(false, 1, 20);
        std::memcpy(answer.bytes.data()+44,"error",6);
        put<uint32_t>(answer.bytes,52,0x3000);
        put<int64_t>(answer.bytes,56,22);
        enqueue(cpu, reply_port, std::move(answer));
        return KERN_SUCCESS;
    }
    if (own_process_lookup && !local_bundle) {
        // The global registry also contains ports from peer jobs. Only
        // established ancestor (system) endpoints can be resolved here.
        if (service != domain_->services.end() && service->second->active && !service->second->system_domain)
            return unsupported("process-domain owner for registered service " + name);
    }
    // launchd 0x1000362a8..0x1000362dc searches from the selected domain.
    // This registration table predates domain-scoped names. We can resolve
    // absence across all domains. For a live name we need its owning domain.
    const bool in_system_domain = service != domain_->services.end() && service->second->system_domain;
    if (current_user_lookup && service != domain_->services.end() && service->second->active && !in_system_domain)
        return unsupported("user-domain owner for registered service " + name);
    if (service != domain_->services.end() && !service->second->active) {
        if (service->second->service_job_pid) return unsupported("managed service relaunch");
        domain_->services.erase(service);
        service = domain_->services.end();
    }
    int64_t error = 0;
    std::shared_ptr<Port> service_right;
    if (instance_lookup && !local_bundle && (service != domain_->services.end() || shim_service != shim_services_.end())) {
        // The exact job must be resolved before vending any instance port.
        return unsupported("activation of service instance " + name + " in its owning domain");
    } else if (local_bundle || system_bundle) {
        const auto& definition = local_bundle ? bundled->second : system->second;
        if (!definition.supported || (flags && !instance_lookup) || !domain_->start_service)
            return unsupported("activation of bundled service " + name + " at " + definition.executable);
        if (instance_lookup != definition.multiple_instances)
            return unsupported("lookup mode for bundled service " + name + " (flags=" + std::to_string(flags) + ")");
        // 21D61 launchd 0x1000363c0 resolves the UUID within this template;
        // 0x10002b004 creates a separate job if that instance is missing.
        auto& instances = definition.system ? domain_->system_instances : service_instances_;
        auto [it, first] = instances.try_emplace(IpcDomain::ServiceKey{name,instance_id});
        auto& instance = it->second;
        if (first) {
            instance.listener->system_domain = definition.system;
            if (!definition.system) {
                auto& saved = service_bootstraps_[name];
                if (!saved) saved = std::make_shared<std::vector<uint8_t>>();
                instance.listener->launchd_bootstrap = saved;
            }
            instance.listener->send_rights = instance.listener->make_send_count = 1;
            lock.unlock();
            std::string failure;
            try {
                failure = domain_->start_service(process_, definition, instance.listener);
            } catch (const std::exception& e) { failure = e.what(); }
            lock.lock();
            instance.error = std::move(failure);
            instance.preparing = false;
            cv_.notify_all();
        } else {
            cv_.wait(lock,[&] { return !instance.preparing || process_.exiting.load(); });
        }
        if (process_.exiting) return MACH_SEND_INVALID_DEST;
        if (!instance.error.empty()) return unsupported(name + " startup: " + instance.error);
        if (!instance.listener->active) return unsupported("relaunch of application service " + name);
        service_right = instance.listener;
    } else if (check_in && service_job_ && service_job_->identifier == name) {
        if (!service_listener_->service_checkin.expired()) error = 37;
        else service_right = service_listener_;
    } else if (shim_service != shim_services_.end()) {
        // The service belongs to the system domain, so a privileged lookup finds it.
        if (registration) error = 1103; // BOOTSTRAP_SERVICE_ACTIVE
        else if (check_in && !shim_service->second->service_checkin.expired()) error = 37;
        else service_right = shim_service->second;
        if (registration && port_name) port_deallocate(task_port_, port_name);
    } else if (check_in) {
        // 21D61 launchd 0x100036954 resolves the sender by audit PID.
        // Without a declared service and with dynamic registration disabled
        // (flags bit 0 clear), 0x100036b68..0x100036b84 returns EPERM.
        // 0x100036c04 checks the owner, 0x100047a28 returns EALREADY.
        if (service == domain_->services.end()) error = 1;
        else if (!service->second->service_job_pid) return unsupported("check-in of dynamically registered port");
        else if (service->second->service_job_pid != process_.audit_token[5]) error = 1;
        else if (!service->second->service_checkin.expired()) error = 37;
        else service_right = service->second;
    } else if (registration) {
        auto* e = port_name ? entry(port_name) : nullptr;
        if (port_name && (!e || !e->port || !e->port->active || !e->send_refs)) return MACH_SEND_INVALID_RIGHT;
        if (service != domain_->services.end()) error = 1103; // BOOTSTRAP_SERVICE_ACTIVE
        else if (e) {
            domain_->services.emplace(name, e->port);
            ++e->port->send_rights; // bootstrap register retains a send right
        }
        // The descriptor held a send right in transit. The registry retains
        // the port object outside the application's name space.
        if (e) port_deallocate(task_port_, port_name);
    } else if (service == domain_->services.end()) {
        if (!current_user_lookup && (connection_lookup || bootstrap_lookup)) {
            auto bundled = bundled_services_.find(name);
            if (bundled != bundled_services_.end())
                return unsupported("activation of bundled service " + name + " at " + bundled->second.executable);
        }
        // 804: launchd 0x100035ddc returns ESRCH (3) after exhausting the
        // domain chain; 0x100035e84 serializes the error as int64.
        // 207: 0x100038b20 calls 0x100038d1c; ESRCH becomes 1102 at
        // 0x100038d50..0x100038d74, then goes into the signed "error" field.
        error = connection_lookup ? 3 : 1102;
    } else if (bootstrap_lookup && flags == 0x200) {
        return unsupported("bootstrap lookup endpoint attributes for registered service " + name);
    } else if (connection_lookup && (flags & 0x100) &&
               (!service->second->service_job_pid || service->second->service_job_pid != process_.audit_token[5])) {
        // 21D61 launchd 804 bit 8: 0x100036400..0x100036434 resolves the
        // requester's job by audit PID (0x100020e54) and the endpoint's owning
        // job (0x1000483c0); a missing or different job takes 0x10003645c,
        // which reports the denial and returns 1 (EPERM). BoardServices uses
        // this to look up the Mach name its own job vends.
        error = 1;
    } else if ((flags & 8) && !in_system_domain) {
        // 21D61 launchd 0x1000363fc exits on lookup failure before checking
        // bit 3 at 0x100036438. A hit requires its domain's class and policy
        // (0x1000403c4 and 0x100036448), which the global table lacks.
        return unsupported("privileged lookup of a registered service in its owning domain: " + name);
    }
    // 21D61 launchd 0x100036488: 804 bit 9 skips the comparison between
    // bit 7 and the endpoint attribute after successful name lookup.
    // It never creates a service. Bit 3 at 0x100036438 is the privilege check.
    else service_right = service->second;
    const bool with_port = bool(service_right);
    const bool receive_right = check_in && with_port;
    auto answer = reply_message(with_port, with_port ? (receive_right ? 1 : 3) : error ? 1 : 0,
                                with_port ? (receive_right ? 12 : 56) : error ? 20 : 0);
    answer.service_right = std::move(service_right);
    if (with_port && !receive_right && answer.service_right->kind == PortKind::Receive)
        ++answer.service_right->send_rights;
    const size_t start = with_port ? 40 : 24;
    auto& out = answer.bytes;
    if (with_port) {
        put<uint32_t>(out, 24, 1);
        out[38] = receive_right ? PORT_RECEIVE : PORT_SEND;
        std::memcpy(out.data() + start+20, "port", 5);
        // 21D61 _xpc_mach_recv_serialize 0x1f1f4fa28..0x1f1f4fa44
        // emits type 0x15000 and a MOVE_RECEIVE descriptor.
        put<uint32_t>(out, start+28, receive_right ? 0x15000 : 0xd000);
    }
    if (receive_right) {
        answer.service_checkin = std::make_shared<ServiceCheckin>();
        answer.service_right->service_checkin = answer.service_checkin;
    } else if (with_port) {
        // 21D61 libxpc 0x1f1f29f0c..0x1f1f29f64 authenticates the lookup
        // reply's uint64 req_pid/rec_execcnt against the requesting task.
        std::memcpy(out.data() + start+32, "req_pid", 8);
        put<uint32_t>(out, start+40, 0x4000);
        put<uint64_t>(out, start+44, process_.audit_token[5]);
        std::memcpy(out.data() + start+52, "rec_execcnt", 12);
        put<uint32_t>(out, start+64, 0x4000);
        put<uint64_t>(out, start+68, process_.audit_token[7]);
    } else if (error) {
        std::memcpy(out.data() + start+20, "error", 6);
        put<uint32_t>(out, start+28, 0x3000);
        put<int64_t>(out, start+32, error);
    }
    if (cpu.proc.opts.trace_kernel) {
        if (check_in) std::fprintf(stderr, "[bootstrap] check-in %s flags=%#llx error=%lld receive=%d\n",
            name.c_str(), (unsigned long long)flags, (long long)error, int(receive_right));
        else std::fprintf(stderr, "[bootstrap] %s %s -> %s (error=%lld)\n",
            registration ? "register" : connection_lookup ? "connection lookup" : "lookup", name.c_str(),
            error == 3 || error == 124 || error == 1102 ? "unknown service" :
            error == 1103 ? "active service" : error ? "error" : "ok", (long long)error);
    }
    enqueue(cpu, reply_port, std::move(answer));
    return KERN_SUCCESS;
}

PortEntry* Kernel::ready_receiver(uint32_t name, uint32_t& member, bool rotate) {
    PortEntry* e = entry(name);
    if (!e) return nullptr;
    if (e->is_pset) {
        // XNU 10002.81.5 ipc_mqueue_receive_on_thread_and_unlock and
        // waitq_set_first_prepost: receive rotates the ready list, a readiness
        // probe only peeks. Busy timer ports cannot monopolize a port set.
        auto& ready = e->ready_members;
        if (ready.empty()) return nullptr;
        member = ready.front();
        if (rotate) std::rotate(ready.begin(), ready.begin() + 1, ready.end());
        return entry(member);
    } else if (e->receive && e->port->active && !e->port->queue.empty()) {
        member = name;
        return e;
    }
    return nullptr;
}

uint64_t Kernel::msg_receive(Cpu& cpu, std::unique_lock<std::mutex>& lock, uint32_t rcv_name, uint64_t buf,
                             uint32_t rcv_size, uint64_t options, uint32_t timeout_ms, uint64_t aux_addr, uint32_t aux_size) {
    const auto deadline = std::chrono::steady_clock::now() + std::chrono::milliseconds(timeout_ms);
    std::shared_ptr<Port> src;
    std::shared_ptr<Port> waiting_on;
    uint64_t wait_generation = 0;
    uint32_t member = 0;
    for (;;) {
        // ipc_mqueue_changed restarts a direct wait when the receive right moves,
        // even if the right has already returned under the same name.
        if (waiting_on && waiting_on->receiver_generation != wait_generation)
            return 0x10004006; // mach/message.h MACH_RCV_PORT_CHANGED
        PortEntry* e = entry(rcv_name);
        if (!e || (!e->receive && !e->is_pset)) return MACH_RCV_INVALID_NAME;
        if (auto* receiver = ready_receiver(rcv_name, member, true)) src = receiver->port;
        if (src) break;
        if (cpu.proc.exiting) return MACH_RCV_INTERRUPTED;
        if (e->receive) {
            waiting_on = e->port;
            wait_generation = waiting_on->receiver_generation;
        }
        // The same tests as above, without side effects.
        const auto changed = [&] {
            if (waiting_on && waiting_on->receiver_generation != wait_generation) return true;
            uint32_t unused = 0;
            const PortEntry* now = entry(rcv_name);
            return !now || (!now->receive && !now->is_pset) || cpu.proc.exiting || ready_receiver(rcv_name, unused);
        };
        if (options & MACH_RCV_TIMEOUT) {
            if (!cv_.wait_until(lock, deadline, changed)) return MACH_RCV_TIMED_OUT;
        } else cv_.wait_for(lock, std::chrono::milliseconds(500), changed);
    }
    MachMessage& msg = src->queue.front();
    const uint32_t tsize = trailer_size(options);
    const uint64_t needed = msg.bytes.size() + tsize;
    GuestMemory& mem = cpu.proc.mem;
    if (needed > rcv_size || ((options & MACH64_MSG_VECTOR) && msg.aux.size() > aux_size)) {
        if (options & MACH_RCV_LARGE) {
            // mach_msg_receive_results_kevent reports body and auxiliary sizes
            // separately; the requested trailer isn't part of msgh_size.
            bool copied = true;
            if (rcv_size >= 16) {
                if (options & 8) copied = mem.store<uint32_t>(buf + 12, member);
                copied &= mem.store<uint32_t>(buf + 4, uint32_t(msg.bytes.size()));
            }
            if (aux_addr) copied &= mem.store<uint32_t>(aux_addr, uint32_t(msg.aux.size()));
            if (!copied) return MACH_RCV_INVALID_DATA;
            return MACH_RCV_TOO_LARGE;
        }
        return receive_error(*src, member, buf, rcv_size, options, aux_addr);
    }
    return copy_message(*src, member, buf, options, aux_addr);
}

// xnu-10002.81.5 mach_msg.c msg_receive_error, ipc_kmsg_copyout_dest_to_user
// and ipc_kmsg_put_vector_to_user: consume the message, report only its
// destination, minimal kernel trailer and any minimal auxiliary header.
uint64_t Kernel::receive_error(Port& port, uint32_t member, uint64_t buf, uint32_t capacity,
                               uint64_t options, uint64_t aux_addr) {
    const auto& msg = port.queue.front();
    const uint32_t tsize = trailer_size(options);
    std::vector<uint8_t> out(24 + 68);
    put<uint32_t>(out, 0, get<uint32_t>(msg.bytes, 0));
    put<uint32_t>(out, 4, 24);
    put<uint32_t>(out, 12, member);
    put<uint32_t>(out, 20, get<uint32_t>(msg.bytes, 20));
    put<uint32_t>(out, 28, tsize);
    put<uint32_t>(out, 32, port.seqno++);
    put<uint32_t>(out, 40, 1); // mach/message.h KERNEL_SECURITY_TOKEN_VALUE
    put<uint64_t>(out, 76, port.context);
    const uint64_t aux_header = msg.aux.empty() ? 0 : 8;
    ++process_.task_events.messages_received;
    remove_message(port);
    const auto size = std::min(capacity, 24 + tsize);
    auto& mem = process_.mem;
    if (aux_addr && size == 24 + tsize && !mem.store(aux_addr, aux_header)) return MACH_RCV_INVALID_DATA;
    if (size && !mem.write(buf, out.data(), size)) return MACH_RCV_INVALID_DATA;
    return MACH_RCV_TOO_LARGE;
}

// xnu-10002.81.5 ipc/mach_msg.c mach_msg_receive_results_kevent is shared
// by mach_msg and ipc_pset.c filt_machportprocess. Caller holds mutex_.
uint64_t Kernel::copy_message(Port& src, uint32_t receive_name, uint64_t buf, uint64_t options, uint64_t aux_addr) {
    // ipc_kmsg.c ipc_kmsg_copyout_header fires armed requests on reception.
    if (!src.send_possible_requests.empty()) fire_name_requests(src, false);
    auto& mem = process_.mem;
    auto& msg = src.queue.front();
    const uint32_t tsize = trailer_size(options);
    const size_t needed = msg.bytes.size() + tsize;
    std::vector<uint8_t> out = msg.bytes;
    // xnu-10002.81.5 ipc_kmsg_copyout_header: the local port is the
    // receiver's name, including when the sender used a send-once name.
    put<uint32_t>(out, 12, receive_name);
    // ipc_kmsg_copyout_header clears the voucher disposition if the
    // receiver did not request MACH_RCV_VOUCHER. A null voucher has no
    // persona to link even when MACH_MSG_STRICT_REPLY is requested.
    if (!(options & 0x800)) put<uint32_t>(out, 0, get<uint32_t>(out, 0) & ~0x001f0000u);
    // ipc_kmsg_put_vector_to_user writes the auxiliary region first. An
    // empty auxiliary header signals EOF when a second receive vector exists.
    if (aux_addr && !(msg.aux.empty() ? mem.store<uint64_t>(aux_addr, 0) :
                                         mem.write(aux_addr, msg.aux.data(), msg.aux.size()))) {
        ++src.seqno;
        ++process_.task_events.messages_received;
        remove_message(src);
        return MACH_RCV_INVALID_DATA;
    }
    if (!mem.check(buf, needed, kProtWrite)) {
        ++src.seqno;
        ++process_.task_events.messages_received;
        remove_message(src);
        return MACH_RCV_INVALID_DATA;
    }
    if (msg.voucher && (options & 0x800 /* MACH_RCV_VOUCHER */)) {
        // With no attached persona, bank.c returns PERSONA_ID_NONE for
        // this task and its accounts. ipc_kmsg_link_reply_context_locked
        // leaves the strict reply port unlinked in this case.
        put<uint32_t>(out, 16, msg.voucher->bank ? receive_bank_voucher(*msg.voucher->bank) :
            copyout_send_right(msg.voucher, PORT_SEND));
    }
    if (auto right = msg.service_right) {
        // xnu-10002.81.5 osfmk/ipc/ipc_right.c ipc_right_copyout: a
        // same-task send right coalesces with an existing receive/send name.
        uint32_t name = UINT32_MAX; // dead between reply and receive
        if (right->active) {
            auto e = std::find_if(space_.begin(), space_.end(), [&](const auto& item) {
                return item.second.port == right && (item.second.receive || item.second.send_refs);
            });
            const bool receive = out[38] == PORT_RECEIVE;
            // ipc_right_copyout(PORT_RECEIVE) adds the receive bit to an existing
            // send name without changing its urefs, or creates a receive-only name.
            if (e == space_.end()) name = insert_port(right, receive, receive ? 0 : 1);
            else {
                name = e->first;
                if (receive) e->second.receive = true;
                else set_named_sends(e->second, e->second.send_refs + 1);
            }
            if (receive) {
                entry(name)->service_checkin = msg.service_checkin;
                right->receiver = this;
                right->receiver_name = name;
                right->in_transit_to.reset();
            }
        }
        put<uint32_t>(out, 28, name);
    }
    for (auto& o : msg.ool) {  // OOL data lands in fresh pages of the receiver
        uint64_t addr = 0;
        if (!o.data.empty()) {
            const auto at = mem.map_anywhere(GuestMemory::page_ceil(o.data.size()), layout::kMmapBase, GuestMemory::kPage,
                                             GuestMemory::kAddressLimit, kProtRead | kProtWrite, "mach-ool");
            if (!at) return MACH_RCV_INVALID_DATA;
            mem.write(*at, o.data.data(), o.data.size());
            addr = *at;
        }
        put<uint64_t>(out, o.descriptor_offset, addr);
    }
    // mach_msg_mac_trailer_t, truncated to the requested elements.
    if (msg.header_reply)
        put<uint32_t>(out, 8, copyout_send_right(msg.header_reply, get<uint32_t>(out, 0) & 0x1f));
    for (const auto& d : msg.rights) {
        const auto type = out[d.offset + 10];
        const auto name = type == PORT_RECEIVE ? copyout_receive_right(d.port) : copyout_send_right(d.port, type);
        put<uint32_t>(out, d.offset, name);
        if (type == PORT_RECEIVE && process_.opts.trace_kernel)
            std::fprintf(stderr, "[receive-right] copyout pid=%u name=%#x queued=%zu\n",
                         process_.pid, name, d.port->queue.size());
    }
    std::vector<uint8_t> trailer(68, 0);
    put<uint32_t>(trailer, 0, 0);                  // MACH_MSG_TRAILER_FORMAT_0
    put<uint32_t>(trailer, 4, tsize);
    put<uint32_t>(trailer, 8, src.seqno++);        // msgh_seqno
    std::memcpy(trailer.data() + 12, msg.security.data(), sizeof msg.security);
    std::memcpy(trailer.data() + 20, msg.audit.data(), sizeof msg.audit);
    put<uint64_t>(trailer, 52, src.context);       // msgh_context
    out.insert(out.end(), trailer.begin(), trailer.begin() + tsize);
    // ipc_mqueue.c ipc_mqueue_select_on_thread counts dequeued receives,
    // including those whose later copyout fails.
    ++process_.task_events.messages_received;
    remove_message(src, true);
    if (!mem.write(buf, out.data(), out.size())) return MACH_RCV_INVALID_DATA;
    return KERN_SUCCESS;
}

// xnu-10002.81.5 osfmk/ipc/ipc_pset.c filt_machportprocess. Without
// MACH_RCV_MSG only the receiver name is copied out. ext[0..1] supply a
// buffer or select the syscall's residual buffer (stack allocation in workers).
bool Kernel::deliver_port_event(Kevent& ev, EventData& data) {
    uint32_t member = 0;
    auto* receiver = ready_receiver(uint32_t(ev.ident), member, true);
    if (!receiver) return false; // another note may already have drained the port
    const uint32_t options = ev.fflags;
    ev.fflags = 0;
    ev.data = member;
    ev.ext[3] = 0;
    if (!(options & MACH_RCV_MSG)) return true;
    const bool implicit = uint32_t(ev.ext[1]) == 0;
    const auto capacity = implicit ? data.remaining : uint32_t(ev.ext[1]);
    const size_t message_size = receiver->port->queue.front().bytes.size();
    const size_t msg_and_trailer = message_size + trailer_size(options);
    const size_t aux_size = receiver->port->queue.front().aux.size();
    const size_t total = msg_and_trailer + aux_size;
    uint64_t address = implicit ? data.address : ev.ext[0];
    if (implicit && data.stack) address += data.remaining - std::min<uint64_t>(total, data.remaining);
    ev.ext[0] = address;
    ev.data = 0;
    if (total > capacity) {
        ev.fflags = MACH_RCV_TOO_LARGE;
        ev.ext[1] = message_size;
        ev.ext[3] = aux_size;
        if (implicit || (options & 8 /* MACH_RCV_LARGE_IDENTITY */)) ev.data = member;
        // mach_msg.c mach_msg_receive_results_kevent: report size and
        // optional identity in a sufficiently large non-stack header.
        if ((implicit || (options & MACH_RCV_LARGE)) && !(implicit && data.stack) && capacity >= 16) {
            if (((implicit || (options & 8)) && !process_.mem.store<uint32_t>(address + 12, member)) ||
                !process_.mem.store<uint32_t>(address + 4, uint32_t(message_size)))
                ev.fflags = MACH_RCV_INVALID_DATA;
        }
        if (!implicit && !(options & MACH_RCV_LARGE)) {
            ++process_.task_events.messages_received;
            remove_message(*receiver->port);
        }
        return true;
    }
    ev.fflags = uint32_t(copy_message(*receiver->port, member, address, options, aux_size ? address + msg_and_trailer : 0));
    ev.ext[1] = ev.fflags ? 0 : msg_and_trailer;
    ev.ext[3] = ev.fflags ? 0 : aux_size;
    // Messages sent without a QoS override have unspecified priority.
    ev.ext[2] = 0;
    if (implicit && !ev.fflags) {
        data.remaining -= total;
        if (!data.stack) data.address += total;
    }
    return true;
}

uint64_t Kernel::mach_msg2(Cpu& cpu, std::unique_lock<std::mutex>& lock) {
    const uint64_t data = cpu.x(0), options = cpu.x(1);
    const uint64_t mb_ss = cpu.x(2), mr_lp = cpu.x(3), mv_id = cpu.x(4), dc_rn = cpu.x(5), rs_pr = cpu.x(6);
    const uint32_t timeout = uint32_t(cpu.x(7));
    // xnu-10002.81.5 ipc/mach_msg.c mach_msg2_trap: copy both vectors once,
    // then validate each half immediately before its operation. A bad receive
    // buffer cannot undo a successful send in a combined trap.
    const bool vector = options & MACH64_MSG_VECTOR;
    const uint32_t send_count = uint32_t(mb_ss >> 32), rcv_count = uint32_t(rs_pr);
    MsgVector vec[2]{};
    if (vector) {
        if (options & kKobjectCall) return port_violation(cpu, 0, 0, GuardReason::InvalidOptions, MACH_SEND_INVALID_OPTIONS);
        const auto count = std::max(send_count, rcv_count);
        if (!count) return options & MACH_SEND_MSG ? MACH_SEND_MSG_TOO_SMALL : MACH_RCV_INVALID_ARGUMENTS;
        if (count > 2 || !cpu.proc.mem.read(data, vec, count * sizeof(MsgVector)))
            return options & MACH_SEND_MSG ? MACH_SEND_INVALID_DATA : MACH_RCV_INVALID_ARGUMENTS;
    }
    if (options & MACH_SEND_MSG) {
        const auto size = vector ? vec[0].send_size : send_count;
        const auto aux_size = vector && send_count == 2 ? vec[1].send_size : 0;
        if (vector) {
            // mach_msg_validate_data_vectors and mach_msg2_cfi_option_valid.
            if (!send_count) return MACH_SEND_MSG_TOO_SMALL;
            if (!vec[0].data) return MACH_SEND_INVALID_DATA;
            if (size < 24 || (size & 3)) return MACH_SEND_MSG_TOO_SMALL;
            if (size > kMaxBody) return 0x1000000e;
            if (aux_size && !vec[1].data) return MACH_SEND_INVALID_DATA;
            if (aux_size && aux_size < 8) return 0x10000018; // MACH_SEND_AUX_TOO_SMALL
            if (aux_size > kMaxAux) return 0x10000019; // MACH_SEND_AUX_TOO_LARGE
            const auto cfi = options & kCfiOptions;
            if (!cfi || (cfi & (cfi - 1)) || (aux_size && !(options & kMqCall)))
                return port_violation(cpu, 0, 0, GuardReason::InvalidOptions, MACH_SEND_INVALID_OPTIONS);
            if (cpu.proc.opts.trace_kernel) std::fprintf(stderr, "[mach-vector] pid=%u send id=%d bytes=%u aux=%u descriptors=%u\n",
                process_.pid, int32_t(mv_id >> 32), size, aux_size, uint32_t(dc_rn));
        }
        SendHeader h{uint32_t(mb_ss), size, uint32_t(mr_lp), uint32_t(mr_lp >> 32), uint32_t(mv_id),
                     int32_t(mv_id >> 32)};
        if (h.bits & MACH_MSGH_BITS_COMPLEX) {
            if (size < 28 || uint32_t(dc_rn) > (size - 28) / 12) return MACH_SEND_MSG_TOO_SMALL;
        } else if (uint32_t(dc_rn)) return 0x1000000e;
        const uint64_t r = msg_send(cpu, h, vector ? vec[0].data : data, uint32_t(dc_rn), lock, options, timeout,
                                    vec[1].data, aux_size);
        if (r != KERN_SUCCESS) return r;
    }
    if (options & MACH_RCV_MSG) {
        if (!vector) return msg_receive(cpu, lock, uint32_t(dc_rn >> 32), data, rcv_count, options, timeout);
        const auto address = vec[0].receive ? vec[0].receive : vec[0].data;
        const auto aux = rcv_count == 2 ? (vec[1].receive ? vec[1].receive : vec[1].data) : 0;
        if (!rcv_count || (rcv_count == 2 && (!aux || vec[1].receive_size < 8))) return MACH_RCV_INVALID_ARGUMENTS;
        return msg_receive(cpu, lock, uint32_t(dc_rn >> 32), address, vec[0].receive_size, options, timeout,
                           aux, aux ? vec[1].receive_size : 0);
    }
    return KERN_SUCCESS;
}

// mach_msg_trap / mach_msg_overwrite_trap: header read from memory.
uint64_t Kernel::mach_msg(Cpu& cpu, std::unique_lock<std::mutex>& lock, bool overwrite) {
    const uint64_t msg = cpu.x(0), options = cpu.x(1);
    const uint32_t send_size = uint32_t(cpu.x(2)), rcv_size = uint32_t(cpu.x(3)), rcv_name = uint32_t(cpu.x(4));
    const uint32_t timeout = uint32_t(cpu.x(5));
    // mach_msg_trap(msg, option, send_size, rcv_size, rcv_name, timeout, notify);
    // mach_msg_overwrite_trap adds rcv_msg in x7.
    const uint64_t rcv_msg = overwrite && cpu.x(7) ? cpu.x(7) : msg;
    if (options & MACH_SEND_MSG) {
        uint32_t hdr[6];
        if (!cpu.proc.mem.read(msg, hdr, sizeof hdr)) return MACH_SEND_INVALID_DATA;
        uint32_t desc = 0;
        if (hdr[0] & MACH_MSGH_BITS_COMPLEX) desc = cpu.proc.mem.load<uint32_t>(msg + 24).value_or(0);
        SendHeader h{hdr[0], send_size, hdr[2], hdr[3], hdr[4], int32_t(hdr[5])};
        const uint64_t r = msg_send(cpu, h, msg, desc, lock, options, timeout);
        if (r != KERN_SUCCESS) return r;
    }
    if (options & MACH_RCV_MSG) return msg_receive(cpu, lock, rcv_name, rcv_msg, rcv_size, options, timeout);
    return KERN_SUCCESS;
}

// --- dispatch ------------------------------------------------------------------------

void Kernel::register_job(const std::string& program) {
    // The runner is this domain's launchd: each exec'd App or job is one
    // launchd job. Its label is the bundle identifier (the runner's own job
    // naming), or the program path for a bundle-less executable.
    std::lock_guard lock(mutex_);
    const auto& bundle = process_.bundle_identifier;
    std::array<uint32_t, 8> token{};
    std::copy_n(std::begin(process_.audit_token), 8, token.begin());
    domain_->jobs[process_.audit_token[5]] = {bundle.empty() ? program : bundle, bundle, program, token};
}

void Kernel::attach_service(const LaunchdServiceBundle& service, const std::shared_ptr<Port>& listener,
                            const std::array<uint32_t, 8>& creator) {
    std::lock_guard lock(mutex_);
    service_job_ = service;
    service_creator_ = creator;
    service_listener_ = listener;
    listener->service_job_pid = process_.pid;
}

void Kernel::declare_shim_service(const std::string& name) {
    std::lock_guard lock(mutex_);
    auto& port = shim_services_[name];
    if (port) return;
    port = std::make_shared<Port>();
    port->service_job_pid = process_.audit_token[5];
    port->send_rights = port->make_send_count = 1; // the registry's, as below
}

void Kernel::install_bootstrap_endpoint(const std::vector<std::string>& mach_services, const std::vector<std::string>& system_services) {
    // xnu-10002.81.5 osfmk/kern/ipc_tt.c: task_set_special_port_internal
    // installs a send right; ipc_task_init copies it into a child task.
    // The host owns the bootstrap receive endpoint for an exec launch.
    std::lock_guard lock(mutex_);
    if (!bootstrap_endpoint_) {
        if (!domain_->bootstrap) {
            domain_->bootstrap = std::make_shared<Port>();
            domain_->bootstrap->kind = PortKind::Bootstrap;
        }
        bootstrap_endpoint_ = domain_->bootstrap;
        // 21D61 launchd prepares MachServices endpoints before job check-in.
        // The job declaration is supplied by the host at exec, independent
        // of the guest's environment and the name in its later XPC requests.
        const auto declare = [&](const std::string& name, bool system) {
            auto port = std::make_shared<Port>();
            port->service_job_pid = process_.audit_token[5];
            // The host registry holds a send right to its declared endpoint
            // for bootstrap lookups, independently of the job's check-in.
            port->send_rights = port->make_send_count = 1;
            port->system_domain = system;
            domain_->services.emplace(name, std::move(port));
        };
        for (const auto& name : system_services) declare(name, true);
        for (const auto& name : mach_services) declare(name, false);
        if (process_.opts.display.width_points && !domain_->services.contains("com.apple.backboard.display.services")) {
            auto display = std::make_shared<Port>();
            display->kind = PortKind::BackBoardDisplay;
            domain_->services.emplace("com.apple.backboard.display.services", std::move(display));
        }
        // 21D61 launchctl print user/501: launchd's iOSUser domain has
        // handle and session uid 501 and owns ordinary mobile App jobs.
        if (process_.opts.user_session) {
            constexpr uint32_t mobile_uid = 501;
            foreground_domain_ = UserDomain{mobile_uid, mobile_uid, process_.audit_token[5]};
        }
    }
}

void Kernel::interrupt_waits() {
    std::lock_guard lock(mutex_);
    cv_.notify_all();
}

Kernel::Kernel(Process& process, std::shared_ptr<IpcDomain> domain)
    : process_(process), domain_(std::move(domain)), mutex_(domain_->mutex), cv_(domain_->changed) {
    // xnu-10002.81.5 kern_proc.c proc_find / proc_pidversion. Register the
    // identity for the lifetime of this task inside its simulated kernel.
    std::lock_guard lock(mutex_);
    domain_->live_tasks.emplace(process_.pid, &process_);
}

Kernel::~Kernel() {
    std::lock_guard lock(mutex_);
    if (domain_->live_tasks.erase(process_.pid))
        process_.mem.add_vm_events(domain_->retired_zero_fills, domain_->retired_purges);
}

std::optional<uint32_t> Kernel::resident_pid_version(uint64_t pid) {
    if (pid > INT32_MAX) return {};
    std::lock_guard lock(mutex_);
    auto it = domain_->live_tasks.find(uint32_t(pid));
    if (it == domain_->live_tasks.end()) return {};
    return it->second->pid_version;
}

bool Kernel::terminate_space() {
    // xnu-10002.81.5 ipc_space.c ipc_space_terminate, ipc_right.c
    // ipc_right_terminate: destroy the receiver or hand it to its backup.
    std::lock_guard lock(mutex_);
    bool delivered = true;
    // sync_sema.c semaphore_destroy_all runs for the owning task even when
    // another task still has send rights or a blocked wait object ref.
    for (const auto& reference : owned_semaphores_)
        if (auto s = reference.lock(); s && s->sem_owner && s->sem_owner->unique_id == process_.unique_id)
            deactivate_semaphore(*s);
    owned_semaphores_.clear();
    for (const auto& reference : domain_->surface_connections) {
        if (const auto port = reference.lock(); port && port->io_owner_pid == process_.pid &&
            !port->io_connection_closed && !close_surface_connection(process_.mem, *port))
            delivered = false;
    }
    if (domain_->live_tasks.erase(process_.pid))
        process_.mem.add_vm_events(domain_->retired_zero_fills, domain_->retired_purges);
    for (auto& [name, e] : space_) {
        if (!e.receive) continue;
        delete_name_request(e);
        if (!release_receive(name, e)) delivered = false;
    }
    for (auto& [name, e] : space_) {
        delete_name_request(e);
        if (e.send_once && e.port) send_name_notification(e.port, 71, 0);
        e.send_once = 0;
        set_named_sends(e, 0);
    }
    // Empty semaphore entries must not retain object refs after this IPC
    // space exits (sync_sema.c semaphore_no_senders / semaphore_free).
    std::erase_if(space_, [](const auto& item) {
        return item.second.port && item.second.port->kind == PortKind::Semaphore;
    });
    for (auto& action : exception_actions_)
        if (const auto port = std::exchange(action.port, nullptr)) release_send(*port);
    if (service_listener_ && service_listener_->active) discard_port(*service_listener_);
    if (debug_control_port_) {
        release_send(*debug_control_port_);
        debug_control_port_.reset();
    }
    cv_.notify_all();
    return delivered;
}

void Kernel::ensure_task() {
    if (task_port_) return;
    auto t = std::make_shared<Port>();
    t->kind = PortKind::Task;
    t->object = process_.pid;
    task_port_ = insert_port(t, false, 1);
    auto h = std::make_shared<Port>();
    h->kind = PortKind::Host;
    host_port_ = insert_port(h, false, 1);
}

bool Kernel::handle(Cpu& cpu, int64_t number) {
    if (number == kTimebaseInfoTrap) {
        // xnu-10002.81.5 kern/clock.c mach_timebase_info_trap() calls
        // arm/rtclock.c clock_timebase_info(), ignores copyout's error, and
        // returns KERN_SUCCESS. Our virtual CNTVCT is 24 MHz (Cpu::GetCNTPCT),
        // hence nanoseconds = ticks * 125 / 3.
        const uint32_t info[2] = {125, 3};
        cpu.proc.mem.write(cpu.x(0), info, sizeof info);
        cpu.set_x(0, KERN_SUCCESS);
        return true;
    }
    // xnu-10002.81.5 osfmk/arm64/sleh.c handle_svc() dispatches this
    // before BSD/Mach; machine_routines.c platform_syscall() uses x3.
    if (uint32_t(number) == 0x80000000u) {
        switch (uint32_t(cpu.x(3))) {
        case 2: // platform_syscall: thread_set_cthread_self(x0), no x0 return value
            // machdep_call.c -> pcb.c machine_thread_set_tsd_base(): an
            // out-of-map pointer clears the TSD base; it is not dereferenced.
            cpu.thread.tpidrro_el0 = cpu.x(0) >= GuestMemory::kAddressLimit ? 0 : cpu.x(0);
            return true;
        case 3: // platform_syscall: thread_get_cthread_self()
            cpu.set_x(0, cpu.thread.tpidrro_el0);
            return true;
        default:
            cpu.fault("unimplemented ARM platform syscall #" + std::to_string(cpu.x(3)), cpu.pc() - 4, 0);
            return true;
        }
    }
    // Zero is BSD's indirect syscall entry, not a Mach trap.
    if (number >= 0) return bsd(cpu, number);
    if (number == -59 || number == -60) return scheduler_yield(cpu, number == -59);
    if (number == -61) return thread_switch(cpu);
    std::unique_lock lock(mutex_);
    ensure_task();
    switch (number) {
    case -100: { // xnu-10002.81.5 iokit/Kernel/IOUserClient.cpp::iokit_user_client_trap
        const auto* e = entry(uint32_t(cpu.x(0)));
        if (e && e->send_refs && e->port && e->port->kind == PortKind::IOSurfaceConnection) {
            std::string missing;
            auto kr = surface_trap(cpu, *e->port, missing);
            if (!missing.empty()) cpu.fault(missing, cpu.pc()-4, 0);
            else cpu.set_x(0, kr);
        } else if (!e || !e->send_refs) cpu.set_x(0, 0xe00002c2u);
        else cpu.fault("IOKit trap on unsupported user client", cpu.pc()-4, 0);
        return true;
    }
    case -43: {
        // xnu-10002.81.5 kern/syscall_sw.c #43, ipc/ipc_voucher.c
        // mach_generate_activity_id. target is unused. OSAddAtomic64
        // returns the old value (libkern/gen/OSAtomicOperations.c).
        const int32_t count = int32_t(cpu.x(1));
        if (count <= 0 || count > 16) { // mach/mach_voucher_types.h MACH_ACTIVITY_ID_COUNT_MAX
            cpu.set_x(0, KERN_INVALID_ARGUMENT);
            return true;
        }
        const auto first = domain_->next_activity_id;
        domain_->next_activity_id += count;
        // The trap returns copyout's errno, including EFAULT (bsd/sys/errno.h).
        cpu.set_x(0, cpu.proc.mem.store<uint64_t>(cpu.x(2), first) ? KERN_SUCCESS : 14);
        return true;
    }
    // xnu task_self_trap / host_self_trap hand out one more send right each
    // call (ipc_port_copy_send); callers balance them with mach_port_deallocate.
    case kTaskSelfTrap: ++space_[task_port_].send_refs; cpu.set_x(0, task_port_); return true;
    case -70: cpu.set_x(0, create_voucher(cpu)); return true; // kern/syscall_sw.c trap 70
    case -44: {
        // xnu-10002.81.5 bsd/vm/vm_unix.c task_name_for_pid: the caller's task
        // port, then a live process that is the caller or has the same
        // uid/ruid (every job here runs as mobile, 501), yields a send right
        // to its task name port; otherwise MACH_PORT_NULL and KERN_FAILURE.
        // These tasks carry no Seatbelt policy for mac_proc_check_get_task.
        const auto* target = entry(uint32_t(cpu.x(0)));
        const auto pid = uint32_t(cpu.x(1));
        uint32_t name = 0;
        const bool task_ok = target && target->send_refs && target->port && target->port->kind == PortKind::Task;
        if (task_ok && domain_->jobs.contains(pid)) {
            auto& port = domain_->task_names[pid];
            if (!port) {
                port = std::make_shared<Port>();
                port->kind = PortKind::TaskName;
                port->object = pid;
            }
            name = copyout_send_right(port, PORT_SEND);
        }
        if (!cpu.proc.mem.store<uint32_t>(cpu.x(2), name == UINT32_MAX ? 0 : name)) {}
        cpu.set_x(0, name && name != UINT32_MAX ? KERN_SUCCESS : 5 /* KERN_FAILURE */);
        return true;
    }
    case -45: {
        // vm_unix.c task_for_pid: a process gets its own port. For any other
        // process, AMFI refuses a caller that is not a debugger.
        const auto* target = entry(uint32_t(cpu.x(0)));
        const bool own = uint32_t(cpu.x(1)) == cpu.proc.pid && target && target->send_refs && target->port &&
                         target->port->kind == PortKind::Task;
        if (own) ++space_[task_port_].send_refs;
        cpu.proc.mem.store<uint32_t>(cpu.x(2), own ? task_port_ : 0);
        cpu.set_x(0, own ? KERN_SUCCESS : 5 /* KERN_FAILURE */);
        return true;
    }
    case -46: {
        // vm_unix.c pid_for_task: a task port or a task name port.
        const auto* target = entry(uint32_t(cpu.x(0)));
        int32_t pid = -1;
        if (target && target->send_refs && target->port) {
            if (target->port == entry(task_port_)->port) pid = int32_t(cpu.proc.pid);
            else if (target->port->kind == PortKind::TaskName && domain_->jobs.contains(uint32_t(target->port->object))) pid = int32_t(target->port->object);
            else if (target->port->kind == PortKind::Task) return false;
        }
        cpu.proc.mem.store<int32_t>(cpu.x(1), pid);
        cpu.set_x(0, pid > 0 ? KERN_SUCCESS : 5 /* KERN_FAILURE */);
        return true;
    }
    case kHostSelfTrap: ++space_[host_port_].send_refs; cpu.set_x(0, host_port_); return true;
    case kThreadSelfTrap: cpu.set_x(0, thread_port_for(cpu.thread.pthread_self())); return true;
    case kMachReplyPort: {
        auto p = std::make_shared<Port>();
        p->kind = PortKind::Reply;
        cpu.set_x(0, insert_port(p, true, 0));
        return true;
    }
    case kThreadGetSpecialReplyPort: {
        // xnu-10002.81.5 osfmk/kern/ipc_tt.c thread_get_special_reply_port:
        // unbind the old thread reference, preserving user rights. Bind a
        // new message queue with receive and one send right to this thread.
        auto p = std::make_shared<Port>();
        p->kind = PortKind::Reply;
        const auto name = insert_port(p, true, 1);
        p->special_reply = true;
        cpu.thread.special_reply_port = std::move(p);
        cpu.set_x(0, name);
        return true;
    }
    case kVmMapTrap: cpu.set_x(0, vm_map(cpu, cpu.x(0), cpu.x(1), cpu.x(2), cpu.x(3), cpu.x(4), cpu.x(5))); return true;
    case kVmAllocateTrap: cpu.set_x(0, vm_allocate(cpu, cpu.x(0), cpu.x(1), cpu.x(2), uint32_t(cpu.x(3)))); return true;
    case kVmPurgableControlTrap: {
        // xnu-10002.81.5 ipc/mach_kernelrpc.c::_kernelrpc_mach_vm_purgable_control_trap
        // and bsd/libkern/copyio.h. Copyin is required even for GET. A failed
        // copyout is reported after the successful object state change.
        if (uint32_t(cpu.x(0)) != task_port_) { cpu.set_x(0, MACH_SEND_INVALID_DEST); return true; }
        auto state = cpu.proc.mem.load<int32_t>(cpu.x(3));
        if (!state) { cpu.set_x(0, 10 /* KERN_MEMORY_ERROR */); return true; }
        std::string unsupported;
        int kr = cpu.proc.mem.purgable_control(cpu.x(1), int32_t(cpu.x(2)), *state, unsupported);
        if (!unsupported.empty()) {
            cpu.fault("mach_vm_purgable_control: " + unsupported, cpu.pc() - 4, cpu.x(1));
            return true;
        }
        if (kr == KERN_SUCCESS && !cpu.proc.mem.store<int32_t>(cpu.x(3), *state)) kr = 10;
        cpu.set_x(0, kr);
        return true;
    }
    case kVmDeallocateTrap: {
        const uint64_t address = cpu.x(1), size = cpu.x(2);
        if (cpu.x(0) != task_port_) {
            cpu.set_x(0, KERN_INVALID_ARGUMENT);
        } else if (address >= GuestMemory::kAddressLimit || size > GuestMemory::kAddressLimit - address) {
            cpu.set_x(0, KERN_INVALID_ADDRESS);
        } else {
            // vm_user.c::mach_vm_deallocate rounds the two endpoints, except
            // that a zero-length request always succeeds.
            const uint64_t a = GuestMemory::page_floor(address), end = GuestMemory::page_ceil(address + size);
            int error = 0;
            cpu.set_x(0, !size || cpu.proc.mem.unmap(a, end-a, false, &error) ? KERN_SUCCESS : error);
        }
        return true;
    }
    case kVmProtectTrap: {
        // xnu-10002.81.5 vm/vm_user.c mach_vm_protect() ->
        // vm_map.c vm_map_protect(): respect both current and max protection.
        const uint64_t a = GuestMemory::page_floor(cpu.x(1));
        if (cpu.x(1) >= GuestMemory::kAddressLimit || cpu.x(2) > GuestMemory::kAddressLimit - cpu.x(1)) {
            cpu.set_x(0, KERN_INVALID_ADDRESS); return true;
        }
        const uint64_t n = GuestMemory::page_ceil(cpu.x(1) + cpu.x(2)) - a;
        if (cpu.x(0) != task_port_) cpu.set_x(0, KERN_INVALID_ARGUMENT);
        else {
            const auto requested = cpu.x(4);
            const bool copy = requested & 0x10;
            const int protection = guest_prot(requested);
            if (requested & ~uint64_t(0x17)) {
                cpu.fault("mach_vm_protect unsupported protection " + std::to_string(requested), cpu.pc() - 4, a);
                return true;
            }
            for (uint64_t at = a; at < a + n;) {
                const auto region = cpu.proc.mem.region_at(at);
                if (!region) { cpu.set_x(0, KERN_INVALID_ADDRESS); return true; }
                if (copy && (region->permanent || region->immutable_submap_entry)) {
                    // vm_map_protect(VM_PROT_COPY) requires an overwrite at the
                    // same address. Non-executable permanent entries survive it.
                    cpu.set_x(0, cpu.proc.mem.permanent_overwrite(a, n));
                    return true;
                }
                // xnu-10002.81.5 osfmk/vm/vm_map.c vm_map_protect does a
                // same-address COW remap, then strips VM_PROT_COPY. For a data
                // mapping already privately copied at map time with writable
                // maximum, the bytes, maximum and other tasks are unchanged.
                // DyldProcessConfig.cpp::setDataConstWritable uses this case.
                if (copy && region->purgeable_object) {
                    cpu.fault("mach_vm_protect VM_PROT_COPY on a purgeable object", cpu.pc() - 4, at);
                    return true;
                }
                if (copy && ((region->prot | protection) & kProtExec ||
                    !(region->max_prot & kProtWrite) || !(region->prot & kProtRead))) {
                    cpu.fault("mach_vm_protect VM_PROT_COPY on executable, unreadable or immutable mapping",
                              cpu.pc() - 4, at);
                    return true;
                }
                if (protection & ~region->max_prot) {
                    cpu.set_x(0, 2 /* mach/kern_return.h KERN_PROTECTION_FAILURE */); return true;
                }
                at = region->start + region->size;
            }
            cpu.set_x(0, n == 0 || cpu.proc.mem.protect(a, n, protection, cpu.x(3) != 0) ? KERN_SUCCESS : KERN_INVALID_ADDRESS);
        }
        return true;
    }
    case kPortTypeTrap: {
        // xnu-10002.81.5 ipc/mach_kernelrpc.c _kernelrpc_mach_port_type_trap:
        // only current task takes the trap fast path. ipc/mach_port.c
        // mach_port_type handles NULL/DEAD, then ipc/ipc_right.c ipc_right_info
        // collects the live right types. mach/port.h shifts right number by 16.
        if (uint32_t(cpu.x(0)) != task_port_) { cpu.set_x(0, MACH_SEND_INVALID_DEST); return true; }
        const uint32_t name = uint32_t(cpu.x(1));
        auto* e = entry(name);
        const uint32_t type = name == UINT32_MAX ? 1u << 20 : (e ? e->right_types() : 0);
        if (!type) cpu.set_x(0, KERN_INVALID_NAME);
        else cpu.set_x(0, cpu.proc.mem.store<uint32_t>(cpu.x(2), type) ? KERN_SUCCESS : 10 /* KERN_MEMORY_ERROR */);
        return true;
    }
    case kPortGetAttributesTrap: {
        // xnu-10002.81.5 ipc/mach_kernelrpc.c _kernelrpc_mach_port_get_attributes_trap,
        // bsd/libkern/copyio.h: mach_copyin/out faults become KERN_MEMORY_ERROR.
        if (uint32_t(cpu.x(0)) != task_port_) { cpu.set_x(0, MACH_SEND_INVALID_DEST); return true; }
        auto count = cpu.proc.mem.load<uint32_t>(cpu.x(4));
        if (!count) { cpu.set_x(0, 10); return true; }
        if (uint32_t(cpu.x(2)) != 1) {
            cpu.fault("mach_port_get_attributes flavor " + std::to_string(uint32_t(cpu.x(2))) +
                      " is not implemented", cpu.pc() - 4, 0);
            return true;
        }
        uint32_t n = std::min(*count, 17u), limit = 0;
        auto result = get_queue_limit(uint32_t(cpu.x(1)), n, limit);
        if (!result && (!cpu.proc.mem.store<uint32_t>(cpu.x(4), n) ||
            (n && !cpu.proc.mem.store<uint32_t>(cpu.x(3), limit)))) result = 10;
        cpu.set_x(0, result);
        return true;
    }
    case kPortAllocateTrap: cpu.set_x(0, port_allocate(cpu, uint32_t(cpu.x(0)), uint32_t(cpu.x(1)), cpu.x(2))); return true;
    case kPortRequestNotificationTrap: cpu.set_x(0, request_notification(cpu)); return true;
    case kPortConstructTrap: cpu.set_x(0, port_construct(cpu, uint32_t(cpu.x(0)), cpu.x(1), cpu.x(2), cpu.x(3))); return true;
    case kPortDestructTrap: cpu.set_x(0, port_destruct(cpu, uint32_t(cpu.x(0)), uint32_t(cpu.x(1)), int32_t(cpu.x(2)), cpu.x(3))); notify_event_queues(cpu); return true;
    case kPortGuardTrap: case kPortUnguardTrap:
        cpu.set_x(0, port_guard(cpu, uint32_t(cpu.x(0)), uint32_t(cpu.x(1)), cpu.x(2),
                                uint32_t(cpu.x(3)) != 0, number == kPortUnguardTrap));
        return true;
    case kPortDeallocateTrap: cpu.set_x(0, port_deallocate(uint32_t(cpu.x(0)), uint32_t(cpu.x(1)))); return true;
    case kPortModRefsTrap:
        cpu.set_x(0, port_mod_refs(cpu, uint32_t(cpu.x(0)), uint32_t(cpu.x(1)), uint32_t(cpu.x(2)), int32_t(cpu.x(3))));
        notify_event_queues(cpu);
        return true;
    case kPortInsertRightTrap:
        cpu.set_x(0, port_insert_right(cpu, uint32_t(cpu.x(0)), uint32_t(cpu.x(1)), uint32_t(cpu.x(2)), uint32_t(cpu.x(3))));
        return true;
    case kPortInsertMemberTrap: case kPortExtractMemberTrap: case kPortMoveMemberTrap: {
        int operation = number == kPortInsertMemberTrap ? 0 : number == kPortExtractMemberTrap ? 1 : 2;
        cpu.set_x(0, port_member(uint32_t(cpu.x(0)), uint32_t(cpu.x(1)), uint32_t(cpu.x(2)), operation));
        notify_event_queues(cpu);
        return true;
    }
    case kMachMsg2Trap: cpu.set_x(0, mach_msg2(cpu, lock)); return true;
    case -91: case -92: case -93: case -94: case -95: cpu.set_x(0, mk_timer_call(cpu, number)); return true;
    case kSemaphoreSignalTrap: cpu.set_x(0, semaphore_signal(uint32_t(cpu.x(0)), false)); return true;
    case kSemaphoreSignalAllTrap: cpu.set_x(0, semaphore_signal(uint32_t(cpu.x(0)), true)); return true;
    case kSemaphoreWaitTrap: cpu.set_x(0, semaphore_wait(cpu, lock, uint32_t(cpu.x(0)), {}, false, 0, 0)); return true;
    case kSemaphoreWaitSignalTrap:
        cpu.set_x(0, semaphore_wait(cpu, lock, uint32_t(cpu.x(0)), uint32_t(cpu.x(1)), false, 0, 0));
        return true;
    case kSemaphoreTimedwaitTrap:
        cpu.set_x(0, semaphore_wait(cpu, lock, uint32_t(cpu.x(0)), {}, true, uint32_t(cpu.x(1)), uint32_t(cpu.x(2))));
        return true;
    case kSemaphoreTimedwaitSignalTrap:
        cpu.set_x(0, semaphore_wait(cpu, lock, uint32_t(cpu.x(0)), uint32_t(cpu.x(1)), true, uint32_t(cpu.x(2)), uint32_t(cpu.x(3))));
        return true;
    case kMachMsgTrap: cpu.set_x(0, mach_msg(cpu, lock, false)); return true;
    case kMachMsgOverwriteTrap: cpu.set_x(0, mach_msg(cpu, lock, true)); return true;
    default: return false;
    }
}

}  // namespace ipa
