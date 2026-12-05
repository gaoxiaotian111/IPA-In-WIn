// Kernel-object MIG routines (what xnu's ipc_kobject_server dispatches).
//
// Request/reply layouts follow the MIG-generated structs: a request is
// header(24) + NDR_record(8) + arguments; a simple reply is
// header(24) + NDR_record(8) + RetCode(4) + out arguments. The header of
// the reply is filled in by Kernel::msg_send. Unknown routines stop the
// guest with the routine id instead of returning MIG_BAD_ID silently.
#include <algorithm>
#include <chrono>
#include <cstring>
#include <thread>

#include "cpu.h"
#include "guest_process.h"
#include "kernel.h"
#include "mig_call.h"
#include "layout.h"
#include "iosurface.h"
#if defined(_WIN32)
#include <d3d12.h>
#include <emmintrin.h>
#include <winternl.h>
#endif

namespace ipa {

namespace {

unsigned host_cpus() { return std::max(1u, std::min(8u, std::thread::hardware_concurrency())); }

#if defined(_WIN32)
// xnu-10002.81.5 kern/processor.c::processor_cpu_load_info, mach/machine.h.
// Slot i samples Windows logical processor i. Windows includes idle time in
// KernelTime. XNU clock.c::clock_timebase_init uses a 10 ms tick.
bool processor_load(unsigned slots, std::vector<uint32_t>& words) {
    using Query = NTSTATUS(NTAPI*)(SYSTEM_INFORMATION_CLASS, PVOID, ULONG, PULONG);
    static const auto query = reinterpret_cast<Query>(GetProcAddress(GetModuleHandleW(L"ntdll.dll"), "NtQuerySystemInformation"));
    if (!query) return false;
    std::vector<SYSTEM_PROCESSOR_PERFORMANCE_INFORMATION> counters(GetActiveProcessorCount(ALL_PROCESSOR_GROUPS));
    ULONG bytes = 0;
    if (counters.empty() || query(SystemProcessorPerformanceInformation, counters.data(),
        ULONG(counters.size() * sizeof(counters[0])), &bytes) < 0 || bytes < slots * sizeof(counters[0])) return false;
    for (unsigned i = 0; i < slots; ++i) {
        const auto& counter = counters[i];
        const auto idle = counter.IdleTime.QuadPart;
        if (idle < 0 || counter.KernelTime.QuadPart < idle || counter.UserTime.QuadPart < 0) return false;
        constexpr int64_t units_per_tick = 100000; // 100 ns -> 10 ms
        words.insert(words.end(), {uint32_t(counter.UserTime.QuadPart / units_per_tick),
            uint32_t((counter.KernelTime.QuadPart - idle) / units_per_tick), uint32_t(idle / units_per_tick), 0});
    }
    return true;
}
#endif

const char* object_name(PortKind k) {
    switch (k) {
    case PortKind::Task: return "task";
    case PortKind::TaskName: return "task name";
    case PortKind::MemoryEntry: return "memory entry";
    case PortKind::TaskIdentityToken: return "task identity token";
    case PortKind::IOSurfaceSendRight: return "IOSurface send-right identity";
    case PortKind::Host: return "host";
    case PortKind::MainDevice: return "main device";
    case PortKind::IOIterator: return "IOKit iterator";
    case PortKind::IOSurfaceRoot: return "IOCoreSurfaceRoot";
    case PortKind::IOSurfaceConnection: return "IOSurface user client";
    case PortKind::Thread: return "thread";
    case PortKind::Clock: return "clock";
    case PortKind::Semaphore: return "semaphore";
    default: return "port";
    }
}

// On this virtual device the D3D12-backed surface driver is published under
// IOResources. The 21D61 IOSurfaceRoot personality in __PRELINK_INFO names
// IOResources as IOProviderClass; libIOSurface looks up IOCoreSurfaceRoot.
std::shared_ptr<Port> resource_child(IpcDomain& domain, const std::string& name) {
#if defined(_WIN32)
    if (name == "IOCoreSurfaceRoot") {
        if (!domain.surface_root) {
            domain.surface_root = std::make_shared<Port>();
            domain.surface_root->kind = PortKind::IOSurfaceRoot;
        }
        return domain.surface_root;
    }
#endif
    return {};
}

}  // namespace

int32_t Kernel::register_restartable_ranges(Cpu& cpu, const std::vector<uint8_t>& req) {
    // xnu-10002.81.5 osfmk/mach/restartable.defs: subsystem 8000, an
    // inline variable array of up to 64 two-word ranges following NDR/count.
    const auto count = get<uint32_t>(req, 32);
    if ((get<uint32_t>(req, 0) & 0x80000000u) || count > 64 ||
        req.size() != 36 + count * sizeof(RestartableRange)) return MIG_BAD_ARGUMENTS;
    if (!count) return KERN_INVALID_ARGUMENT;
    std::vector<RestartableRange> ranges(count);
    std::memcpy(ranges.data(), req.data() + 36, ranges.size() * sizeof(RestartableRange));
    // osfmk/kern/restartable.c _ranges_cmp, _ranges_validate and
    // task_restartable_ranges_register (release kernel, 64-bit task).
    std::sort(ranges.begin(), ranges.end(), [](auto& a, auto& b) {
        return a.location == b.location ? a.length < b.length : a.location < b.location;
    });
    uint64_t previous_end = 0;
    for (const auto& range : ranges) {
        if (range.flags || range.length > 4096 || range.recovery_offset > 4096 ||
            range.location > UINT64_MAX - std::max(range.length, range.recovery_offset) ||
            range.location < previous_end) return KERN_INVALID_ARGUMENT;
        previous_end = range.location + range.length;
    }
    if (cpu.proc.thread_count() > 1 || !restartable_ranges_.empty())
        return 46; // osfmk/mach/kern_return.h: KERN_NOT_SUPPORTED
    restartable_ranges_ = std::move(ranges);
    return KERN_SUCCESS;
}

std::optional<uint64_t> Kernel::restartable_recovery(uint64_t pc) const {
    for (const auto& r : restartable_ranges_)
        if (pc >= r.location && pc - r.location < r.length) return r.location + r.recovery_offset;
    return std::nullopt;
}

int32_t Kernel::synchronize_restartable_ranges(Cpu& cpu) {
    // xnu-10002.81.5 osfmk/kern/restartable.c task_restartable_ranges_synchronize:
    // no ranges -> success; concurrent use -> KERN_ALREADY_WAITING; otherwise
    // every other thread gets AST_RESET_PCS and the caller waits for each
    // thread that is running user code to acknowledge. A thread inside a
    // kernel entry is not in a range (ranges contain no svc) and needs no
    // acknowledgement; its pending AST is handled when it resumes.
    if (restartable_ranges_.empty()) return KERN_SUCCESS;
    if (restartable_sync_in_flight_) return 30; // KERN_ALREADY_WAITING
    restartable_sync_in_flight_ = true;
    std::vector<std::shared_ptr<GuestThread>> waiting;
    for (auto& t : cpu.proc.threads()) {
        if (t.get() == &cpu.thread || t->finished) continue;
        t->reset_pcs_pending = true;
        if (t->request_reset_pcs()) waiting.push_back(std::move(t));
        else t->reset_pcs_pending = false;
    }
    for (auto& t : waiting)
        while (t->reset_pcs_pending && !t->in_kernel && !t->finished) std::this_thread::yield();
    restartable_sync_in_flight_ = false;
    return KERN_SUCCESS;
}

bool IpcDomain::count_vm(std::array<uint64_t, 15>& counts, uint64_t& external) const {
    GuestMemory::VmPageCounts pages;
    for (const auto& [_, task] : live_tasks)
        if (!task->mem.count_vm_pages(pages)) return false;
    GuestMemory::add_cache_pages(pages);
    constexpr uint64_t total_pages = (uint64_t(6) << 30) / GuestMemory::kPage;
    // The guest has no inactive/speculative queues, asynchronous pager, or VM
    // fault-based COW. Zero fills are guest commit events.
    external = pages.external;
    counts = {total_pages - std::min(total_pages, pages.active + pages.wired), pages.active, 0, pages.wired,
        pages.zero_fills, 0, 0, 0, 0, 0, 0, 0, pages.purgeable, pages.purges, 0};
    return true;
}

bool Kernel::kobject_call(Cpu& cpu, const std::shared_ptr<Port>& port, const std::vector<uint8_t>& req,
                          MachMessage& answer) {
    const int32_t id = get<int32_t>(req, 20);
    MigCall m{req, answer.bytes};
    const auto discard_request_ports = [&] {
        // ipc_kobject_server/ipc_kmsg_destroy cleans body rights when MIG
        // rejects a request's shape. copy_body already validated these
        // descriptors and acquired the input refs before this dispatch.
        if (req.size() < 28 || !(get<uint32_t>(req, 0) & 0x80000000u)) return;
        size_t at = 28;
        for (uint32_t i = 0; i < get<uint32_t>(req, 24) && at + 12 <= req.size(); ++i) {
            const auto type = req[at + 11];
            if (type == 0) {
                const auto name = get<uint32_t>(req, at);
                if (name && name != UINT32_MAX) {
                    if (req[at + 10] == 17) port_deallocate(task_port_, name);
                    else if (req[at + 10] == 18) {
                        const auto* e = entry(name);
                        const auto right = e ? e->port : nullptr;
                        port_mod_refs(cpu, task_port_, name, 2 /* SEND_ONCE */, -1);
                        if (right) send_name_notification(right, 71, 0);
                    }
                }
                at += 12;
            } else if ((type == 1 || type == 2 || type == 3) && at + 16 <= req.size()) at += 16;
            else return;
        }
    };
    if (port->kind == PortKind::Task && id == 3457) {
        // xnu-10002.81.5 mach/task.defs, kern/task_ident.c:
        // task_create_identity_token creates a fresh proc_ident snapshot.
        if (req.size() != 24 || (get<uint32_t>(req, 0) & 0x80000000u)) {
            discard_request_ports();
            m.begin(MIG_BAD_ARGUMENTS);
            return true;
        }
        const auto found = domain_->live_tasks.find(uint32_t(port->object));
        if (found == domain_->live_tasks.end() || found->second->exiting) {
            m.begin(KERN_INVALID_ARGUMENT);
            return true;
        }
        auto& task = *found->second;
        auto* control = task.kernel.entry(task.kernel.task_port_);
        if (!control || control->port != port) { m.begin(KERN_INVALID_ARGUMENT); return true; }
        auto token = std::make_shared<Port>();
        token->kind = PortKind::TaskIdentityToken;
        token->task_identity = TaskIdentity{task.unique_id, task.pid, task.pid_version};
        // convert_task_id_token_to_port donates a send right to the reply.
        // Allocate the receiver's name only at copyout; reply destruction
        // must release the token without leaving an unreachable space entry.
        token->send_rights = 1;
        m.port_reply(0);
        answer.rights.push_back({28, std::move(token)});
        return true;
    }
    if (port->kind == PortKind::Task && id == 3200) {
        // xnu-10002.81.5 mach/mach_port.defs mach_port_names, ipc/mach_port.c.
        // The domain lock holds the named task's space stable for both arrays.
        if (req.size() != 24 || (get<uint32_t>(req,0) & 0x80000000u)) {
            m.begin(MIG_BAD_ARGUMENTS);
            return true;
        }
        auto task = domain_->live_tasks.find(uint32_t(port->object));
        if (task == domain_->live_tasks.end()) { m.begin(16); return true; } // KERN_INVALID_TASK
        auto& owner = task->second->kernel;
        auto* control = owner.entry(owner.task_port_);
        if (!control || control->port != port) { m.begin(16); return true; }
        std::vector<uint32_t> names, types;
        for (const auto& [name, right] : owner.space_) {
            const uint32_t type = right.right_types();
            if (!type) continue;
            names.push_back(name);
            types.push_back(type);
        }
        m.reply.assign(24, 0);
        m.reply[3] = 0x80;
        m.push<uint32_t>(2);
        for (const auto* values : {&names,&types}) {
            const size_t size = values->size() * sizeof(uint32_t);
            MachMessage::Ool array{m.reply.size(), std::vector<uint8_t>(size)};
            if (size) std::memcpy(array.data.data(),values->data(),size);
            m.push<uint64_t>(0);
            m.push<uint32_t>(0x01000100); // mach_msg_ool_descriptor_t, virtual copy
            m.push<uint32_t>(uint32_t(size));
            answer.ool.push_back(std::move(array));
        }
        m.push<uint32_t>(0);
        m.push<uint32_t>(1); // little-endian NDR
        m.push<uint32_t>(uint32_t(names.size()));
        m.push<uint32_t>(uint32_t(types.size()));
        return true;
    }
    if (port->kind == PortKind::Thread && id == 3617) {
        // xnu-10002.81.5 mach/thread_act.defs and mach/mach_types.defs:
        // NDR, flavor, count, then up to 16 inline integers.
        const auto flavor = get<uint32_t>(req, 32), count = get<uint32_t>(req, 36);
        const auto value = get<int32_t>(req, 40);
        if (count > 16 || req.size() != 40 + count * 4 || (get<uint32_t>(req, 0) & 0x80000000u)) {
            m.begin(MIG_BAD_ARGUMENTS);
            return true;
        }
        auto target = port->thread_object.lock();
        // kern/thread_policy.c::thread_policy_set{,_internal}, release iOS.
        if (!target) m.begin(KERN_INVALID_ARGUMENT);
        else if (target->workqueue_thread) m.begin(51); // KERN_POLICY_STATIC, kern/thread.c TH_OPTION_WORKQ
        else if (target->finished) m.begin(37); // KERN_TERMINATED, mach/kern_return.h
        else if (flavor == 1) { // THREAD_EXTENDED_POLICY, mach/thread_policy.h
            if (const int error = target->set_time_constraint(cpu.thread, {})) {
                m.begin(error);
                return true;
            }
            target->timeshare = !count || value == 1;
            target->pthread_priority = 0;
            m.begin(KERN_SUCCESS);
        } else if (flavor == 2) { // THREAD_TIME_CONSTRAINT_POLICY
            // xnu-10002.81.5 thread_policy.c::thread_policy_set_internal and
            // sched_prim.c::sched_realtime_timebase_init set 50 us and 50 ms limits.
            constexpr uint32_t ticks_per_us = 24;
            const auto computation = get<uint32_t>(req, 44), constraint = get<uint32_t>(req, 48);
            if (count < 4 || computation < 50 * ticks_per_us || computation > 50000 * ticks_per_us ||
                constraint < computation) {
                m.begin(KERN_INVALID_ARGUMENT);
            } else {
                GuestThread::TimeConstraint policy{get<uint32_t>(req,40),
                    std::max(computation,std::min(constraint/2,50000*ticks_per_us)),
                    constraint,get<uint32_t>(req,52)};
                const int error = target->set_time_constraint(cpu.thread,policy);
                if (!error) {
                    target->timeshare = false;
                    target->pthread_priority = 0;
                }
                m.begin(error);
            }
        } else if (flavor == 3) { // THREAD_PRECEDENCE_POLICY
            if (!count) m.begin(KERN_INVALID_ARGUMENT);
            else {
                target->importance = value;
                target->pthread_priority = 0;
                m.begin(KERN_SUCCESS);
            }
        } else if (flavor == 4) { // affinity hints disabled on iOS (kern/affinity.c)
            m.begin(28); // KERN_INVALID_POLICY
        } else if (flavor == 9) { // THREAD_QOS_POLICY, mach/thread_policy_private.h
            m.begin(KERN_INVALID_ARGUMENT);
        } else {
            cpu.fault("thread_policy_set flavor " + std::to_string(flavor) + " is not implemented", cpu.pc()-4, 0);
            return false;
        }
        return true;
    }
    if (port->kind == PortKind::Thread && id == 3616) {
        // xnu-10002.81.5 mach/thread_act.defs thread_policy (policy_base_t
        // has at most 5 integers), kern/mk_sp.c::thread_policy/thread_set_policy.
        const auto policy = get<uint32_t>(req, 32), count = get<uint32_t>(req, 36);
        const int priority = get<int32_t>(req, 40);
        const bool set_limit = get<uint32_t>(req, 40 + size_t(count)*4) != 0;
        auto target = port->thread_object.lock();
        if (count > 5 || req.size() != 44 + count*4 || (get<uint32_t>(req, 0) & 0x80000000u))
            m.begin(MIG_BAD_ARGUMENTS);
        else if (!target) m.begin(KERN_INVALID_ARGUMENT);
        else if (policy != 1 && policy != 2 && policy != 4) m.begin(28); // KERN_INVALID_POLICY
        else if (count != (policy == 2 ? 2 : 1)) m.begin(KERN_INVALID_ARGUMENT);
        else if (!set_limit && priority > 63) m.begin(27); // KERN_POLICY_LIMIT before invalid_pri
        else if (priority < 0 || priority > 127) m.begin(KERN_INVALID_ARGUMENT);
        else if (target->workqueue_thread) m.begin(51); // thread.c TH_OPTION_WORKQ sets static_param
        else if (const int error = target->set_time_constraint(cpu.thread, {})) m.begin(error);
        else {
            // thread_policy.c::thread_set_mode_and_absolute_pri: legacy policies
            // remove requested QoS. RR and FIFO both select fixed scheduling.
            target->pthread_priority = 0;
            target->timeshare = policy == 1;
            target->importance = std::min(priority, 63) - 31;
            m.begin(KERN_SUCCESS);
        }
        return true;
    }
    if (port->kind == PortKind::Thread && id == 3618 && get<uint32_t>(req,32) == 2) {
        // mach/thread_act.defs CountInOut plus an inout boolean. The MIG reply
        // carries the returned word count and inline data before get_default.
        auto target = port->thread_object.lock();
        if (req.size() != 44 || (get<uint32_t>(req,0) & 0x80000000u)) m.begin(MIG_BAD_ARGUMENTS);
        else if (!target || get<uint32_t>(req,36) < 4) m.begin(KERN_INVALID_ARGUMENT);
        else {
            const bool use_default = get<uint32_t>(req,40) || !target->time_constraint;
            // sched_prim.c::sched_timeshare_timebase_init: 100 Hz preemption,
            // std_quantum/2 computation and std_quantum constraint, at 24 MHz.
            const GuestThread::TimeConstraint defaults{0,120000,240000,1};
            m.begin(KERN_SUCCESS);
            m.push<uint32_t>(4);
            m.push(use_default ? defaults : *target->time_constraint);
            m.push<uint32_t>(use_default);
        }
        return true;
    }
    if (port->kind == PortKind::Thread && id == 3603) {
        // mach/thread_act.defs thread_get_state, kern/thread_act.c
        // thread_get_state_internal, arm64/status.c handle_get_arm64_thread_state.
        const auto flavor = get<uint32_t>(req, 32), capacity = get<uint32_t>(req, 36);
        // Counts of 32-bit words for a 64-bit thread; 0 is a flavor that it does not have.
        const uint32_t count = flavor == 0 || flavor == 128 ? 4 : flavor == 129 ? 5 : flavor == 1 ? 70 : flavor == 6 ? 68 :
                               flavor == 7 ? 4 : flavor == 15 ? 130 : flavor == 17 ? 132 : flavor == 27 ? 1 : 0;
        if (req.size() != 40 || (get<uint32_t>(req, 0) & 0x80000000u)) m.begin(MIG_BAD_ARGUMENTS);
        else if (flavor == 2) {
            cpu.fault("thread_get_state flavor ARM_VFP_STATE is not implemented", cpu.pc()-4, 0);
            return false;
        } else if (!count || capacity < count) m.begin(KERN_INVALID_ARGUMENT);
        else if (auto t = port->thread_object.lock()) {
            const bool self = t.get() == &cpu.thread;
            const int held = self ? 0 : t->suspend(false);
            if (held) { m.begin(held); return true; }
            const auto state = t->stopped_state();
            const auto vectors = flavor == 17 ? t->stopped_vectors() : VectorState{};
            if (!self) t->resume();
            if (!state) {
                cpu.fault("thread_get_state flavor " + std::to_string(flavor) +
                          ": no saved user register context on " + (self ? "calling " : "other ") +
                          (t->workqueue_thread ? "workqueue thread" : "thread"), cpu.pc()-4, 0);
                return false;
            }
            m.begin(KERN_SUCCESS);
            m.push(count);
            switch (flavor) {
            case 0: for (uint32_t v : {1u, 2u, 3u, 4u}) m.push(v); break;
            case 128: case 129:
                for (uint32_t v : {1u, 2u, 7u, 15u}) m.push(v);
                if (flavor == 129) m.push(27u);
                break;
            case 1: m.push(6u); m.push(68u); m.push(*state); break;
            case 6: m.push(*state); break;
            case 7: m.push(uint64_t(0)); m.push(0x56000080u); m.push(0u); break; // in a system call: ESR of svc #0x80
            case 15: m.push(std::array<uint32_t, 130>{}); break; // no thread has debug registers: thread_set_state is not implemented
            case 17: m.push(vectors); break;
            case 27: m.push(0u); break;
            }
        } else m.begin(KERN_INVALID_ARGUMENT);
        return true;
    }
    if (port->kind == PortKind::Thread && (id == 3605 || id == 3606)) {
        // xnu-10002.81.5 mach/thread_act.defs: header-only request and
        // a simple NDR/RetCode reply for thread_suspend and thread_resume.
        if (req.size() != 24 || (get<uint32_t>(req, 0) & 0x80000000u)) m.begin(MIG_BAD_ARGUMENTS);
        else if (auto t = port->thread_object.lock())
            m.begin(id == 3605 ? t->suspend(t.get() == &cpu.thread) : t->resume());
        else m.begin(KERN_INVALID_ARGUMENT);
        return true;
    }
    if (port->kind == PortKind::Task && id == 3240) {
        // xnu-10002.81.5 mach/mach_port.defs, ipc/mach_port.c
        // mach_port_is_connection_for_service. For host-declared services
        // the Seatbelt payload is absent: XNU writes policy 0 before trying
        // to translate the connection name. Both names must still be valid.
        if (req.size() != 40 || (get<uint32_t>(req, 0) & 0x80000000u)) {
            m.begin(MIG_BAD_ARGUMENTS);
            return true;
        }
        const auto connection = get<uint32_t>(req, 32), service = get<uint32_t>(req, 36);
        if (!connection || connection == UINT32_MAX || !service || service == UINT32_MAX) {
            m.begin(15); // KERN_INVALID_NAME
            return true;
        }
        auto provider = entry(service);
        if (!provider || (!provider->is_pset && (!provider->port || !provider->port->active))) m.begin(15);
        else if (!provider->receive) m.begin(17); // KERN_INVALID_RIGHT
        else if (!provider->port->host_service_port()) m.begin(20); // KERN_INVALID_CAPABILITY
        else { m.begin(KERN_SUCCESS); m.push<uint64_t>(0); }
        return true;
    }
    if (port->kind == PortKind::Thread && id == 3625) {
        // xnu-10002.81.5 mach/thread_act.defs, kern/thread.c
        // thread_get_mach_voucher: selector is unused. Transfer the reference
        // in a descriptor; allocate its name in the receiver's space.
        if (req.size() != 36 || (get<uint32_t>(req, 0) & 0x80000000u)) {
            m.begin(MIG_BAD_ARGUMENTS);
            return true;
        }
        auto thread = port->thread_object.lock();
        if (!thread) { m.begin(KERN_INVALID_ARGUMENT); return true; }
        m.port_reply(0);
        if (thread->voucher) answer.rights.push_back({28, thread->voucher});
        return true;
    }
    if (port->kind == PortKind::Task && id == 3213) {
        // xnu-10002.81.5 mach/mach_port.defs, mach_port_request_notification.
        // The fast trap falls back to MIG for a null notify descriptor.
        if (req.size() != 60 || !(get<uint32_t>(req, 0) & 0x80000000u) ||
            get<uint32_t>(req, 24) != 1 || req[38] != 18 || req[39]) {
            m.begin(MIG_BAD_ARGUMENTS);
            return true;
        }
        const auto kind = get<uint32_t>(req, 52), notify_name = get<uint32_t>(req, 28);
        if (kind != 66 && kind != 70) {
            cpu.fault("mach_port_request_notification MIG id " + std::to_string(kind) + " is not implemented",
                      cpu.pc() - 4, notify_name);
            return false;
        }
        std::shared_ptr<Port> notify;
        if (notify_name) {
            auto* e = entry(notify_name);
            if (!e || !e->send_once) { m.begin(KERN_INVALID_ARGUMENT); return true; }
            notify = e->port;
            if (!--e->send_once && !e->send_refs && !e->receive) {
                delete_name_request(*e);
                space_.erase(notify_name);
            }
        }
        uint32_t previous = 0;
        const auto target = get<uint32_t>(req, 48), sync = get<uint32_t>(req, 56);
        auto kr = kind == 70 ? request_no_senders(cpu, target, sync, notify, previous)
                             : request_send_possible(target, sync != 0, notify, previous);
        if (kr) { send_name_notification(notify, 71, 0); m.begin(kr); }
        else m.port_reply(previous, 18); // MACH_MSG_TYPE_MOVE_SEND_ONCE
        return true;
    }
    if (port->kind == PortKind::Task && id == 4811) {
        // 21D61 libsystem_kernel 0x1cf5431d0..0x1cf54328c builds the
        // 100-byte mach_vm.defs request. The null memory-object descriptor
        // arrives as a send right, followed by NDR and 4-byte-aligned arguments.
        if (req.size() != 100 || !(get<uint32_t>(req, 0) & 0x80000000u) ||
            get<uint32_t>(req, 24) != 1 || req[38] != 17 || req[39] != 0) {
            discard_request_ports();
            m.begin(MIG_BAD_ARGUMENTS);
            return true;
        }
        const auto object = get<uint32_t>(req, 28), inherit = get<uint32_t>(req, 96);
        // mach_types.defs memory_object_t is an input send right. Preserve
        // the object before consuming the request reference, including the
        // last MOVE_SEND reference (mach_memory_entry_no_senders).
        std::shared_ptr<MemoryEntryBacking> backing;
        uint64_t entry_size = 0, data_offset = 0;
        uint32_t entry_protection = 0;
        if (object && object != UINT32_MAX) {
            const auto* e = entry(object);
            if (e && e->port && e->port->active && e->port->kind == PortKind::MemoryEntry) {
                backing = e->port->memory_backing;
                entry_size = e->port->memory_size;
                data_offset = e->port->memory_data_offset;
                entry_protection = e->port->memory_prot;
            }
            port_deallocate(task_port_, object);
        }
        const auto size = get<uint64_t>(req, 56), mask = get<uint64_t>(req, 64);
        const auto flags = get<uint32_t>(req, 72);
        if (inherit > 2 || (flags & ~0xff97509fu)) { m.begin(KERN_INVALID_ARGUMENT); return true; }
        auto address = get<uint64_t>(req, 48);
        if (!object || object == UINT32_MAX) {
            const auto kr = map_anonymous(cpu, address, size, mask, flags,
                                          get<uint32_t>(req, 88), get<uint32_t>(req, 92));
            m.begin(int32_t(kr));
            if (kr == KERN_SUCCESS) m.push(address);
            return true;
        }
        // vm_map.c::vm_map_enter_mem_object_helper: basic argument checks
        // precede conversion; named-entry permissions precede offset bounds.
        auto current = get<uint32_t>(req, 88), maximum = get<uint32_t>(req, 92);
        if (!size || !GuestMemory::page_ceil(size) || ((current | maximum) & ~0x47u)) {
            m.begin(KERN_INVALID_ARGUMENT); return true;
        }
        if (!backing) { m.begin(29 /* KERN_INVALID_OBJECT */); return true; }
        const bool mask_current = current & 0x40, mask_maximum = maximum & 0x40;
        current &= ~0x40u;
        maximum &= ~0x40u;
        if (current & kProtExec) current |= kProtRead; // arm64 execute implies read
        if (mask_current) current &= entry_protection;
        if (mask_maximum) maximum &= entry_protection;
        if ((current & ~entry_protection) || (maximum & ~entry_protection)) {
            m.begin(17 /* KERN_INVALID_RIGHT */); return true;
        }
        auto offset = get<uint64_t>(req, 76);
        constexpr uint32_t return_data = 0x100000, return_4k_data = 0x800000;
        if (flags & (return_data | return_4k_data)) {
            if (offset > UINT64_MAX - data_offset) { m.begin(KERN_INVALID_ARGUMENT); return true; }
            offset += data_offset;
        }
        const auto rounded_size = GuestMemory::page_ceil(size);
        if (offset + rounded_size <= offset || offset > entry_size || size > entry_size - offset) {
            m.begin(KERN_INVALID_ARGUMENT); return true;
        }
        // vm_map_enter_mem_object_helper: an is_object handle maps the
        // requested object subrange; an is_copy handle maps its entire list.
        const auto object_offset = backing->single_object ? GuestMemory::page_floor(offset) : 0;
        const auto map_size = backing->single_object ? GuestMemory::page_ceil(offset + size) - object_offset : entry_size;
        // VM_SHARE is an entry list. XNU accepts just these mapping flags,
        // then reserves/maps the entire list even when initial_size is small.
        if (flags & ~(1u | 0x4000u | return_data | return_4k_data)) {
            m.begin(KERN_INVALID_ARGUMENT); return true;
        }
        // vm_map.c vm_map_enter, VM_MAP_POLICY_WX_FAIL: these entry-list
        // mappings are not MAP_JIT allocations.
        if ((current & kProtWrite) && (current & kProtExec)) {
            m.begin(2 /* KERN_PROTECTION_FAILURE */); return true;
        }
        if (current & kProtExec) {
            cpu.fault("mach_vm_map executable named memory object is not implemented", cpu.pc() - 4, address);
            return false;
        }
        const bool private_copy = get<uint32_t>(req, 84) != 0;
        if (private_copy && !backing->single_object) {
            cpu.fault("mach_vm_map named memory object private copy is not implemented", cpu.pc() - 4, address);
            return false;
        }
        const bool anywhere = flags & 1;
        auto target = GuestMemory::page_floor(address);
        const auto limit = cpu.proc.map_limit();
        if (anywhere) target = std::max(target, layout::kMmapBase);
        else {
            if (target & mask) { m.begin(3 /* KERN_NO_SPACE */); return true; }
            if (target < (cpu.proc.native_exec ? layout::kMainImage : GuestMemory::kPage) ||
                target >= limit || map_size > limit - target) {
                m.begin(1 /* KERN_INVALID_ADDRESS */); return true;
            }
        }
        if (mask & (mask + 1)) {
            cpu.fault("mach_vm_map named memory object noncontiguous alignment mask is not implemented",
                      cpu.pc() - 4, address);
            return false;
        }
        uint64_t within_page = 0;
        if (flags & (return_data | return_4k_data)) {
            within_page = offset & (GuestMemory::kPage - 1);
            if (flags & return_4k_data) within_page &= ~uint64_t(0xfff);
        }
        std::string unsupported;
        const auto kr = cpu.proc.mem.map_memory_entry(target, map_size, backing, object_offset,
            int(current), int(maximum), !anywhere && (flags & 0x4000), unsupported,
            anywhere, false, mask, limit, private_copy);
        if (!unsupported.empty()) {
            cpu.fault("mach_vm_map named memory object " + unsupported, cpu.pc() - 4, address);
            return false;
        }
        m.begin(int32_t(kr));
        if (kr == KERN_SUCCESS) m.push(target + within_page);
        return true;
    }
    if (port->kind == PortKind::Task && id == 4813) {
        // xnu-10002.81.5 osfmk/mach/mach_vm.defs: subsystem 4800, legacy
        // mach_vm_remap. MIG packs the source task port ahead of NDR and
        // aligns inline 64-bit arguments on four-byte boundaries (mach/message.h).
        if (req.size() != 92 || !(get<uint32_t>(req, 0) & 0x80000000u) ||
            get<uint32_t>(req, 24) != 1 || req[38] != 17 || req[39] != 0) {
            m.begin(MIG_BAD_ARGUMENTS);
            return true;
        }
        const auto src_task = get<uint32_t>(req, 28);
        const bool own_map = src_task == task_port_;
        // vm_map_t's server conversion consumes the incoming descriptor
        // right (mach/mach_types.defs, kern/ipc_tt.c).
        port_deallocate(task_port_, src_task);
        const auto address = get<uint64_t>(req, 48), size = get<uint64_t>(req, 56);
        const auto mask = get<uint64_t>(req, 64), source = get<uint64_t>(req, 76);
        const auto flags = get<uint32_t>(req, 72), inherit = get<uint32_t>(req, 88);
        const bool copy = get<uint32_t>(req, 84) != 0;
        // vm/vm_user.c mach_vm_remap_kernel_helper, mach/vm_statistics.h
        // VM_FLAGS_USER_REMAP and vm/vm_map.c vm_map_remap.
        if (!own_map || !size || inherit > 2 || (flags & ~0x104069u) ||
            ((flags & 0x40) && !copy)) {
            m.begin(KERN_INVALID_ARGUMENT);
            return true;
        }
        const bool anywhere = flags & 1, random = flags & 8;
        if ((flags & ~0x104009u) || (anywhere && (copy || (flags & 0x4000))) || (random && !anywhere)) {
            const auto src = cpu.proc.mem.region_at(source), dst = cpu.proc.mem.region_at(address);
            std::fprintf(stderr, "[mach-vm-remap] source=%#llx (%s %d/%d) target=%#llx (%s) size=%#llx mask=%#llx copy=%u flags=%#x\n",
                         source, src ? src->tag.c_str() : "unmapped", src ? src->prot : 0, src ? src->max_prot : 0,
                         address, dst ? dst->tag.c_str() : "unmapped", size, mask, unsigned(copy), flags);
            cpu.fault("mach_vm_remap unsupported copy=" + std::to_string(copy) +
                      " flags=" + std::to_string(flags), cpu.pc() - 4, source);
            return false;
        }
        auto& mem = cpu.proc.mem;
        const auto limit = cpu.proc.map_limit();
        auto target = GuestMemory::page_floor(address);
        const auto start = GuestMemory::page_floor(source);
        if (source >= GuestMemory::kAddressLimit || size > GuestMemory::kAddressLimit - source) {
            m.begin(1); // KERN_INVALID_ADDRESS
            return true;
        }
        // This kernel sets VM_FLAGS_RETURN_DATA_ADDR for the old interface
        // too. The source offset counts toward both size and returned address.
        const auto span = GuestMemory::page_ceil(source + size) - start;
        if (!anywhere && (target & mask)) { m.begin(3); return true; } // KERN_NO_SPACE
        if (!anywhere && (target >= limit || span > limit - target)) { m.begin(1); return true; }
        int current = 0, maximum = 0;
        std::string unsupported;
        const int kr = copy ? mem.remap_copy(target, start, span, flags & 0x4000, current, maximum, unsupported)
                            : mem.remap_shared(target, start, span, flags & 0x4000, current, maximum, unsupported,
                                               anywhere, random, mask, limit);
        if (!unsupported.empty()) {
            cpu.fault("mach_vm_remap: " + unsupported, cpu.pc() - 4, target);
            return false;
        }
        m.begin(kr);
        if (kr == KERN_SUCCESS) {
            m.push(target + (source - start));
            m.push<int32_t>(current);
            m.push<int32_t>(maximum);
        }
        if (cpu.proc.opts.trace_kernel)
            std::fprintf(stderr, "[mach-vm-remap] source=%#llx target=%#llx size=%#llx copy=%u kr=%d prot=%d/%d\n",
                         source, target, size, unsigned(copy), kr, current, maximum);
        return true;
    }
    if (port->kind == PortKind::Task && id == 4804) {
        // xnu-10002.81.5 mach/mach_vm.defs, vm/vm_user.c::mach_vm_read:
        // header + NDR + address:u64 + size:u64. The successful reply has
        // one OOL descriptor, NDR and dataCnt, without an inline RetCode.
        if (req.size() != 48 || (get<uint32_t>(req, 0) & 0x80000000u)) {
            m.begin(MIG_BAD_ARGUMENTS); return true;
        }
        const auto source = get<uint64_t>(req, 32), size = get<uint64_t>(req, 40);
        if (size > UINT32_MAX) { m.begin(KERN_INVALID_ARGUMENT); return true; }
        auto& mem = cpu.proc.mem;
        const auto map_end = cpu.proc.map_limit();
        if (size && (source >= GuestMemory::kAddressLimit || size > GuestMemory::kAddressLimit - source ||
                     !mem.check(source, size, kProtNone))) {
            m.begin(1); return true; // KERN_INVALID_ADDRESS
        }
        // vm_map.c::vm_map_copyin_internal selects a kernel buffer for
        // small in-map reads. copyin failures there return INVALID_ADDRESS;
        // the entry-list path returns PROTECTION_FAILURE for unreadable pages.
        const bool kernel_buffer = size <= 32 * 1024 &&
            (!cpu.proc.native_exec || GuestMemory::page_floor(source) >= layout::kMainImage) &&
            source < map_end && size < map_end - source && GuestMemory::page_ceil(source + size) < map_end;
        if (size && !mem.check(source, size, kProtRead)) {
            m.begin(kernel_buffer ? 1 : 2); return true;
        }
        MachMessage::Ool data{28, std::vector<uint8_t>(static_cast<size_t>(size))};
        if (size && !mem.read(source, data.data.data(), size)) {
            m.begin(1); return true;
        }
        // mach/message.h: 16-byte LP64 OOL descriptor (virtual copy).
        // Snapshot actual bytes; the common IPC receiver owns the new mapping
        // and mach_vm_deallocate releases it independently of the source.
        m.reply.assign(24, 0);
        m.reply[3] = 0x80;
        m.push<uint32_t>(1);
        m.push<uint64_t>(0);
        m.push<uint32_t>(0x01000100); // type=OOL, copy=VIRTUAL_COPY
        m.push<uint32_t>(uint32_t(size));
        m.push<uint32_t>(0);
        m.push<uint32_t>(1); // NDR int_rep (fifth byte) little endian
        m.push<uint32_t>(uint32_t(size));
        answer.ool.push_back(std::move(data));
        return true;
    }
    if (port->kind == PortKind::Task && id == 4807) {
        // xnu-10002.81.5 osfmk/mach/mach_vm.defs mach_vm_copy (subsystem 4800 + 7):
        // header, NDR, source@32, size@40, dest@48 (four-byte aligned u64s).
        // vm/vm_user.c mach_vm_copy: vm_map_copyin (snapshot of the source)
        // then vm_map_copy_overwrite, so overlapping ranges behave like memmove.
        // Unmapped -> KERN_INVALID_ADDRESS, source not readable or destination
        // not writable -> KERN_PROTECTION_FAILURE; size 0 succeeds.
        if (req.size() != 56 || (get<uint32_t>(req, 0) & 0x80000000u)) {
            m.begin(MIG_BAD_ARGUMENTS);
            return true;
        }
        const auto source = get<uint64_t>(req, 32), size = get<uint64_t>(req, 40), dest = get<uint64_t>(req, 48);
        auto& mem = cpu.proc.mem;
        int32_t kr = KERN_SUCCESS;
        if (size) {
            const bool overflow = source >= GuestMemory::kAddressLimit || dest >= GuestMemory::kAddressLimit ||
                                  size > GuestMemory::kAddressLimit - source || size > GuestMemory::kAddressLimit - dest;
            // vm_map_copyin_internal uses vm_map_copyout_kernel_buffer for
            // small in-map copies (ipc_init.c::msg_ool_size_small, arm64
            // kern/kalloc.h::KHEAP_MAX_SIZE). Ordinary copyout requires write
            // access; it doesn't replace the destination mapping.
            const auto map_end = cpu.proc.map_limit();
            const bool kernel_buffer = !overflow && size <= 32 * 1024 &&
                (!cpu.proc.native_exec || source >= layout::kMainImage) &&
                GuestMemory::page_ceil(source + size) < map_end;
            if (overflow || !mem.check(source, size, kProtNone) || !mem.check(dest, size, kProtNone)) kr = 1;
            else if (!mem.check(source, size, kProtRead) || !mem.check(dest, size, kProtWrite)) kr = kernel_buffer ? 1 : 2;
            else {
                // vm_map.c::vm_map_entry_is_overwritable on arm64 rejects
                // permanent destinations on the virtual-copy path.
                if (!kernel_buffer)
                    for (const auto& r : mem.regions(dest, dest + size))
                        if (r.permanent || r.immutable_submap_entry) { kr = 2; break; }
                if (!kr) {
                    std::vector<uint8_t> snapshot(static_cast<size_t>(size));
                    mem.read(source, snapshot.data(), snapshot.size());
                    mem.write(dest, snapshot.data(), snapshot.size());
                }
            }
        }
        m.begin(kr);
        return true;
    }
    if (port->kind == PortKind::Voucher && id == 5403) {
        // xnu-10002.81.5 mach/mach_voucher.defs mach_voucher_attr_command:
        // key, command, variable inline byte array, CountInOut capacity.
        // bank/bank.c bank_command and bank/bank_types.h supply the layouts.
        if (req.size() < 48 || (get<uint32_t>(req, 0) & 0x80000000u)) {
            m.begin(MIG_BAD_ARGUMENTS); return true;
        }
        const auto key = get<uint32_t>(req, 32), cmd = get<uint32_t>(req, 36), size = get<uint32_t>(req, 40);
        if (size > 4096 || req.size() != 48 + ((size + 3) & ~3u)) { m.begin(MIG_BAD_ARGUMENTS); return true; }
        if (key != 3 || cmd < 1 || cmd > 4) {
            cpu.fault("mach_voucher_attr_command key " + std::to_string(key) + " command " + std::to_string(cmd) +
                      " is not implemented", cpu.pc() - 4, 0);
            return false;
        }
        const uint32_t needed = cmd == 2 ? 2 * sizeof(BankTask) : sizeof(uint32_t);
        if (get<uint32_t>(req, req.size() - 4) < needed) { m.begin(3); return true; } // KERN_NO_SPACE
        // bank_command checks capacity first. No bank value yields
        // KERN_INVALID_VALUE for commands 1..3; ADOPT_ANY queries the caller.
        if (!port->bank && cmd != 4) { m.begin(18); return true; }
        if (cmd == 4) {
            m.begin(KERN_SUCCESS); m.push(needed); m.push(uint32_t(bank_task()->flags & 1));
            return true;
        }
        const auto& bank = *port->bank;
        if (cmd == 2 && (!bank.holder || bank.is_task())) { m.begin(29); return true; } // KERN_INVALID_OBJECT
        m.begin(KERN_SUCCESS);
        m.push(needed);
        auto holder = bank.holder ? bank.holder : bank_task();
        switch (cmd) {
        case 1: m.push(holder->pid); break;               // BANK_ORIGINATOR_PID (holder)
        case 2: m.push(*bank.originator); m.push(*bank.proximate); break; // BANK_PERSONA_TOKEN
        case 3: m.push(bank.originator ? bank.originator->persona_id : holder->persona_id); break;
        case 4: m.push(uint32_t(bank_task()->flags & 1)); break; // BANK_PERSONA_ADOPT_ANY
        }
        return true;
    }
    // xnu-10002.81.5 osfmk/mach/mach_port.defs mach_port_{get,set}_context.
    // 64-bit context is four-byte aligned on the MIG wire.
    if (port->kind == PortKind::Task && (id == 3228 || id == 3229)) {
        const bool set = id == 3229;
        if (req.size() != (set ? 44u : 36u) || (get<uint32_t>(req, 0) & 0x80000000u)) {
            m.begin(MIG_BAD_ARGUMENTS);
            return true;
        }
        uint64_t context = set ? get<uint64_t>(req, 36) : 0;
        const auto result = port_context(cpu, get<uint32_t>(req, 32), set, context);
        m.begin(result);
        if (!set && result == KERN_SUCCESS) m.push(context);
        return true;
    }
    if (port->kind == PortKind::Task && id == 3209) {
        // XNU 10002.81.5 mach_port.defs, mach_port.c::mach_port_peek and
        // ipc_mqueue.c::ipc_mqueue_peek_locked. The queue stays locked here.
        if (req.size() != 48 || (get<uint32_t>(req, 0) & 0x80000000u)) { m.begin(MIG_BAD_ARGUMENTS); return true; }
        const auto name = get<uint32_t>(req, 32);
        if (!name || name == UINT32_MAX) { m.begin(17 /* KERN_INVALID_RIGHT */); return true; }
        const auto elements = (get<uint32_t>(req, 36) >> 24) & 15;
        constexpr uint32_t lengths[] = {8, 12, 20, 52};
        if (elements > 3 || lengths[elements] > get<uint32_t>(req, 44)) { m.begin(18); return true; }
        const auto* e = entry(name);
        if (!e) { m.begin(15); return true; }
        if (!e->receive || !e->port || !e->port->active) { m.begin(17); return true; }
        const auto& src = *e->port;
        const uint32_t seq = get<uint32_t>(req, 40);
        const uint32_t index = seq ? seq - src.seqno : 0;
        if ((seq && seq < src.seqno) || index >= src.queue.size()) { m.begin(KERN_FAILURE); return true; }
        const auto& msg = src.queue[index];
        // ipc_kmsg_get_from_user and ipc_kmsg_copyin_body expand the LP64
        // header by eight bytes and each 12-byte port descriptor by four.
        uint32_t size = uint32_t(msg.bytes.size()) + 8;
        if (get<uint32_t>(msg.bytes, 0) & 0x80000000u) {
            size_t at = 28;
            const auto count = get<uint32_t>(msg.bytes, 24);
            for (uint32_t i = 0; i < count; ++i) {
                if (at + 12 > msg.bytes.size()) { m.begin(KERN_FAILURE); return true; }
                const bool port_descriptor = msg.bytes[at + 11] == 0;
                if (port_descriptor) size += 4;
                at += port_descriptor ? 12 : 16;
            }
        }
        const uint32_t sequence = src.seqno + index;
        m.begin(KERN_SUCCESS);
        m.push(sequence);
        m.push(size);
        m.push(get<int32_t>(msg.bytes, 20));
        m.push(lengths[elements]);
        m.push<uint32_t>(0);
        m.push<uint32_t>(8); // ipc_kmsg_init_trailer stores MINIMUM_SIZE internally
        if (elements >= 1) m.push(sequence);
        if (elements >= 2) m.push(msg.security);
        if (elements >= 3) m.push(msg.audit);
        return true;
    }
    if (port->kind == PortKind::Task && id == 3205) {
        // xnu-10002.81.5 mach/mach_port.defs: mach_port_destroy is 3205
        // (mach_port_type is 3201). The task port selects the target IPC space.
        if (req.size() != 36 || (get<uint32_t>(req, 0) & 0x80000000u)) { m.begin(MIG_BAD_ARGUMENTS); return true; }
        const auto task = domain_->live_tasks.find(uint32_t(port->object));
        if (task == domain_->live_tasks.end()) { m.begin(16 /* KERN_INVALID_TASK */); return true; }
        auto& owner = task->second->kernel;
        const auto* control = owner.entry(owner.task_port_);
        if (!control || control->port != port) { m.begin(16); return true; }
        m.begin(int32_t(owner.port_destroy(cpu, get<uint32_t>(req, 32))));
        if (!owner.notify_event_queues())
            cpu.fault("mach_port_destroy could not schedule event queues", cpu.pc() - 4, 0);
        return true;
    }
    if (port->kind == PortKind::Task && id == 3207) {
        // xnu-10002.81.5 ipc/mach_port.c mach_port_get_refs; the right is a
        // MACH_PORT_RIGHT_* of mach/port.h.
        if (req.size() != 40 || (get<uint32_t>(req, 0) & 0x80000000u)) { m.begin(MIG_BAD_ARGUMENTS); return true; }
        const auto name = get<uint32_t>(req, 32), right = get<uint32_t>(req, 36);
        const auto* e = entry(name);
        uint32_t count = 0;
        if (right >= 6) { m.begin(18 /* KERN_INVALID_VALUE */); return true; }
        if (!name || name == UINT32_MAX) {
            if (right != 0 && right != 2) { m.begin(15 /* KERN_INVALID_NAME */); return true; }
            count = 1;
        } else if (!e) { m.begin(15); return true; }
        else {
            const bool dead = e->port && !e->port->active && !e->receive;
            if (right == 0) count = dead ? 0 : e->send_refs;
            else if (right == 1) count = e->receive;
            else if (right == 2) count = !dead && e->send_once;
            else if (right == 3) count = e->is_pset;
            else if (right == 4) count = dead ? e->send_refs + e->send_once : 0;
        }
        m.begin(KERN_SUCCESS);
        m.push(count);
        return true;
    }
    if (port->kind == PortKind::Task && id == 3215) {
        // xnu-10002.81.5 ipc/mach_port.c mach_port_extract_right: the right is
        // copied in with the disposition and copied out again to the caller.
        if (req.size() != 40 || (get<uint32_t>(req, 0) & 0x80000000u)) { m.begin(MIG_BAD_ARGUMENTS); return true; }
        constexpr uint32_t move_receive = 16, move_send = 17, move_send_once = 18, copy_send = 19, make_send = 20, make_send_once = 21;
        const auto name = get<uint32_t>(req, 32), disposition = get<uint32_t>(req, 36);
        if (disposition < move_receive || disposition > make_send_once) { m.begin(18 /* KERN_INVALID_VALUE */); return true; }
        if (!name || name == UINT32_MAX) { m.begin(17 /* KERN_INVALID_RIGHT */); return true; }
        auto* e = entry(name);
        if (!e) { m.begin(15 /* KERN_INVALID_NAME */); return true; }
        const bool sends = disposition == move_send || disposition == copy_send;
        const bool held = sends ? e->send_refs != 0 : disposition == move_send_once ? e->send_once != 0 : e->receive;
        if (!e->port || !held) { m.begin(17); return true; }
        if (disposition == move_receive || !e->port->active) {
            cpu.fault(disposition == move_receive ? "mach_port_extract_right of a receive right is not implemented"
                                                  : "mach_port_extract_right of a dead name is not implemented", cpu.pc() - 4, name);
            return false;
        }
        if (disposition == move_send) { m.port_reply(name, 17); return true; } // leaves and returns under its name
        if (disposition == copy_send || disposition == make_send) {
            if (disposition == make_send) ++e->port->make_send_count;
            set_named_sends(*e, e->send_refs + 1);
            m.port_reply(name, 17);
            return true;
        }
        const auto target = e->port;
        if (disposition == move_send_once && !--e->send_once && !e->send_refs && !e->receive) {
            delete_name_request(*e);
            space_.erase(name);
        }
        m.port_reply(copyout_send_right(target, 18), 18);
        return true;
    }
    if (port->kind == PortKind::Task && (id == 3217 || id == 3218)) {
        // xnu-10002.81.5 osfmk/mach/mach_port.defs: get/set_attributes.
        // mach_types.defs limits the inline array to 17 natural_t elements.
        const bool set = id == 3218;
        auto count = get<uint32_t>(req, 40);
        if ((get<uint32_t>(req, 0) & 0x80000000u) || (set && count > 17) ||
            req.size() != 44 + (set ? count * 4 : 0)) { m.begin(MIG_BAD_ARGUMENTS); return true; }
        const auto name = get<uint32_t>(req, 32), flavor = get<uint32_t>(req, 36);
        if (flavor != 1) {
            cpu.fault(std::string(set ? "mach_port_set_attributes" : "mach_port_get_attributes") +
                      " flavor " + std::to_string(flavor) + " is not implemented", cpu.pc() - 4, 0);
            return false;
        }
        // ipc/mach_port.c MACH_PORT_LIMITS_INFO, ipc_object_translate:
        // count and the proposed limit are checked before name translation.
        if (!set) {
            uint32_t limit = 0;
            const auto result = get_queue_limit(name, count, limit);
            m.begin(result);
            if (!result) { m.push(count); if (count) m.push(limit); }
            return true;
        }
        const auto limit = get<uint32_t>(req, 44);
        if (!count) m.begin(KERN_FAILURE);
        else if (limit > Port::max_limit) m.begin(18); // KERN_INVALID_VALUE
        else if (!name || name == UINT32_MAX) m.begin(17); // KERN_INVALID_RIGHT
        else {
            const auto* e = entry(name);
            if (!e) m.begin(15); // KERN_INVALID_NAME
            else if (!e->receive || !e->port || !e->port->active) m.begin(17);
            else {
                auto& p = *e->port;
                if (limit > p.queue_limit) grant_senders(p, limit - p.queue_limit);
                p.queue_limit = limit;
                if (cpu.proc.opts.trace_kernel) std::fprintf(stderr, "[mach-port] name=%#x qlimit=%u\n", name, limit);
                m.begin(KERN_SUCCESS);
            }
        }
        return true;
    }

    if (port->kind == PortKind::Task && id == 4817) {
        // xnu-10002.81.5 osfmk/mach/mach_vm.defs mach_make_memory_entry_64
        // (4800 + 17): parent_entry port descriptor, then NDR, inout size,
        // offset, permission (four-byte aligned u64s). vm/vm_user.c
        // mach_make_memory_entry_internal, MAP_MEM_VM_SHARE path:
        // vm_map_copy_extract of the page-rounded range; an unmapped range
        // is KERN_INVALID_ADDRESS; the requested protection must be present
        // unless VM_PROT_IS_MASK (0x40) makes it a mask. The reply carries a
        // send right to the named entry and the rounded size.
        if (req.size() != 68 || !(get<uint32_t>(req, 0) & 0x80000000u) || get<uint32_t>(req, 24) != 1 ||
            req[38] != 17 || req[39] != 0) {
            discard_request_ports();
            m.begin(MIG_BAD_ARGUMENTS);
            return true;
        }
        const uint64_t size = get<uint64_t>(req, 48), offset = get<uint64_t>(req, 56);
        const uint32_t permission = get<uint32_t>(req, 64);
        const auto parent = get<uint32_t>(req, 28);
        bool copy_parent = false;
        bool object_parent = false;
        if (parent && parent != UINT32_MAX) {
            const auto* e = entry(parent);
            if (e && e->port && e->port->active && e->port->kind == PortKind::MemoryEntry) {
                object_parent = e->port->memory_backing && e->port->memory_backing->single_object;
                copy_parent = !object_parent;
            }
            port_deallocate(task_port_, parent);
        }
        // memory_object_types.h MAP_MEM_FLAGS_MASK / MAP_MEM_FLAGS_USER.
        // Reject unknown flag bits before the is_copy parent and range checks.
        if ((permission & 0x00ffff00u) & ~0x00ffe000u) { m.begin(18 /* KERN_INVALID_VALUE */); return true; }
        if (copy_parent) { m.begin(KERN_INVALID_ARGUMENT); return true; }
        if (object_parent) {
            cpu.fault("mach_make_memory_entry_64 deriving an object parent is not implemented", cpu.pc() - 4, offset);
            return false;
        }
        constexpr uint32_t vm_share = 0x400000, use_data = 0x100000, use_4k_data = 0x800000, is_mask = 0x40;
        const auto start = GuestMemory::page_floor(offset);
        const auto sum = offset + size, end = GuestMemory::page_ceil(sum);
        // vm_map_range_overflows excludes empty intervals, even at a
        // non-page-aligned address. Preserve that distinction for size zero.
        if (size && (sum < offset || end <= start)) { m.begin(1 /* KERN_INVALID_ADDRESS */); return true; }
        if (permission & ~(vm_share | use_data | use_4k_data | is_mask | 7u)) {
            cpu.fault("mach_make_memory_entry_64 permission " + std::to_string(permission) +
                      " is not implemented", cpu.pc() - 4, offset);
            return false;
        }
        if (end == start || !end) { m.begin(KERN_INVALID_ARGUMENT); return true; }
        if (start >= GuestMemory::kAddressLimit || end > GuestMemory::kAddressLimit) {
            m.begin(1 /* KERN_INVALID_ADDRESS */); return true;
        }
        std::shared_ptr<MemoryEntryBacking> backing;
        int prot = 0;
        std::string unsupported;
        const auto kr = cpu.proc.mem.export_memory_entry(start, end - start, int(permission & 7u),
                                                         permission & is_mask, backing, prot, unsupported,
                                                         !(permission & vm_share));
        if (!unsupported.empty()) {
            const auto source = cpu.proc.mem.region_at(start);
            std::fprintf(stderr, "[memory-entry] source=%#llx size=%#llx permission=%#x region=%s %d/%d\n",
                         start, end - start, permission, source ? source->tag.c_str() : "unmapped",
                         source ? source->prot : 0, source ? source->max_prot : 0);
            cpu.fault("mach_make_memory_entry_64 " + unsupported, cpu.pc() - 4, offset);
            return false;
        }
        if (kr != KERN_SUCCESS) { m.begin(kr); return true; }
        auto data_offset = (permission & (use_data | use_4k_data)) ? offset - start : 0;
        if (permission & use_4k_data) data_offset &= ~uint64_t(0xfff);
        auto entry_port = std::make_shared<Port>();
        entry_port->kind = PortKind::MemoryEntry;
        entry_port->memory_size = backing->size;
        entry_port->memory_prot = uint32_t(prot);
        entry_port->memory_data_offset = data_offset;
        entry_port->memory_backing = std::move(backing);
        m.port_reply(insert_port(entry_port, false, 1));
        m.ndr();
        m.push(uint64_t(entry_port->memory_size - data_offset));
        return true;
    }
    if (port->kind == PortKind::Task && id == 8000) {
        m.begin(register_restartable_ranges(cpu, req));
        return true;
    }
    if (port->kind == PortKind::Task && id == 8001) {
        // restartable.defs routine 1, task_restartable_ranges_synchronize(task):
        // no arguments past the header.
        if (req.size() != 24 || (get<uint32_t>(req, 0) & 0x80000000u)) { m.begin(MIG_BAD_ARGUMENTS); return true; }
        m.begin(synchronize_restartable_ranges(cpu));
        return true;
    }

    if (port->kind == PortKind::Task && id == 3409) {
        // xnu-10002.81.5 osfmk/mach/task.defs task_get_special_port,
        // mach/task_special_ports.h and kern/ipc_tt.c: task_get_special_port_internal
        // copies the itk_bootstrap send right, or IP_NULL for a parentless task.
        if (req.size() != 36 || (get<uint32_t>(req, 0) & 0x80000000u)) {
            m.begin(MIG_BAD_ARGUMENTS);
            return true;
        }
        const int which = get<int32_t>(req, 32);
        if (which == 4 || which == 10) {
            const auto& special = which == 4 ? bootstrap_endpoint_ : debug_control_port_;
            if (!special || !special->active) {
                m.port_reply(special || (which == 10 && debug_control_dead_) ? UINT32_MAX : 0);
                return true;
            }
            // ipc_right_copyout coalesces with an existing receive/send name.
            for (auto& [name, e] : space_) {
                if (e.port == special && (e.receive || e.send_refs)) {
                    set_named_sends(e, e.send_refs + 1);
                    m.port_reply(name);
                    return true;
                }
            }
            m.port_reply(insert_port(special, false, 1));
            return true;
        }
        cpu.fault("task_get_special_port selector " + std::to_string(which) + " is not implemented",
                  cpu.pc() - 4, 0);
        return false;
    }

    if (port->kind == PortKind::Task && id == 3410) {
        // xnu-10002.81.5 osfmk/mach/task.defs task_set_special_port:
        // one send descriptor, NDR, which. ipc_tt.c task_set_special_port_internal
        // replaces itk_debug_control and releases its old send right.
        if (req.size() != 52 || !(get<uint32_t>(req, 0) & 0x80000000u) ||
            get<uint32_t>(req, 24) != 1 || req[39] != 0 || req[38] != 17) {
            m.begin(MIG_BAD_ARGUMENTS);
            return true;
        }
        const auto which = get<int32_t>(req, 48);
        if (which != 10) {
            cpu.fault("task_set_special_port selector " + std::to_string(which) + " is not implemented",
                      cpu.pc() - 4, 0);
            return false;
        }
        const auto name = get<uint32_t>(req, 28);
        auto* e = entry(name);
        if (name && name != UINT32_MAX && (!e || !e->port || e->port->kind != PortKind::Receive)) {
            cpu.fault("task_set_special_port with a non-ordinary send right is not implemented", cpu.pc() - 4, 0);
            return false;
        }
        if (e) ++e->port->send_rights;
        if (debug_control_port_) release_send(*debug_control_port_);
        debug_control_port_ = e ? e->port : nullptr;
        debug_control_dead_ = name == UINT32_MAX;
        // msg_send holds a transferred send reference under the local name.
        // The task slot now owns the Port independently of that name.
        if (e) port_deallocate(task_port_, name);
        m.begin(KERN_SUCCESS);
        return true;
    }

    // xnu-10002.81.5 osfmk/mach/task.defs: subsystem 3400, task_info 3405.
    // osfmk/kern/task.c TASK_DYLD_INFO and mach/task_info.h (pack 4):
    // legacy count 4, current count 5; { uint64 addr, uint64 size, int format }.
    if ((port->kind == PortKind::Task || port->kind == PortKind::TaskName) &&
        id == 3405 && get<int32_t>(req, 32) == 2) {
        // xnu-10002.81.5 task.c::task_info_from_user accepts task name
        // rights. TASK_EVENTS_INFO clamps its eight signed words at INT32_MAX.
        constexpr uint32_t words = 8;
        if (req.size() != 40 || (get<uint32_t>(req, 0) & 0x80000000u)) {
            m.begin(MIG_BAD_ARGUMENTS);
            return true;
        }
        const auto it = domain_->live_tasks.find(uint32_t(port->object));
        if (get<uint32_t>(req, 36) < words || it == domain_->live_tasks.end()) {
            m.begin(KERN_INVALID_ARGUMENT);
            return true;
        }
        const auto& events = it->second->task_events;
        m.begin(KERN_SUCCESS);
        m.push<uint32_t>(words);
        const auto push = [&](uint64_t value) { m.push<int32_t>(int32_t(std::min<uint64_t>(value, INT32_MAX))); };
        push(events.faults.load(std::memory_order_relaxed));
        // Memory is backed by the host's VM. There is no guest pager or
        // guest fault-driven copy-on-write, and no guest CPU dispatcher.
        push(0); // pageins
        push(0); // cow_faults
        push(events.messages_sent);
        push(events.messages_received);
        push(events.syscalls_mach.load(std::memory_order_relaxed));
        push(events.syscalls_unix.load(std::memory_order_relaxed));
        push(0); // csw
        return true;
    }
#ifdef _WIN32
    if (id == 3405 && (port->kind == PortKind::Task || port->kind == PortKind::TaskName) && task_statistics(port, m)) return true;
    if (port->kind == PortKind::Task && id == 3402) return task_threads(cpu, m, answer), true;
    if (port->kind == PortKind::Task && (id == 3403 || id == 3404)) return registered_ports(cpu, id, m, answer), true;
    if ((port->kind == PortKind::Task && id >= 3413 && id <= 3415) ||
        (port->kind == PortKind::Thread && id >= 3613 && id <= 3615))
        return exception_ports(port, id, m), true;
    if (id == 4808) {
        // mach_vm.defs requires vm_map_read_t. XNU ipc_tt.c::convert_port_to_map_read
        // yields VM_MAP_NULL for non-task kobjects and task-name rights.
        // vm_user.c::mach_vm_read_overwrite rejects that map before copying.
        if (req.size() != 56 || (get<uint32_t>(req, 0) & 0x80000000u)) {
            m.begin(MIG_BAD_ARGUMENTS);
            return true;
        }
        if (port->kind != PortKind::Task) { m.begin(KERN_INVALID_ARGUMENT); return true; }
        if (port->object != cpu.proc.pid) {
            cpu.fault("mach_vm_read_overwrite between tasks is not implemented", cpu.pc() - 4, 0);
            return false;
        }
    }
    if (port->kind == PortKind::Task && id / 100 == 48 && vm_query(cpu, id, m)) return true;
    if (port->kind == PortKind::Thread && id == 3612) return thread_statistics(port, m), true;
#endif
    const auto task_flavor = get<int32_t>(req, 32);
    const bool vm_info = task_flavor == 22 || task_flavor == 23;
    if (id == 3405 && (port->kind == PortKind::Task || ((vm_info || task_flavor == 15) && port->kind == PortKind::TaskName))) {
        if (req.size() != 40 || (get<uint32_t>(req, 0) & 0x80000000u)) { m.begin(MIG_BAD_ARGUMENTS); return true; }
        const auto flavor = get<int32_t>(req, 32);
        const auto count = get<uint32_t>(req, 36);
        // xnu-10002.81.5 osfmk/kern/task.c, case TASK_AUDIT_TOKEN.
        // osfmk/mach/task_info.h defines the count in units of natural_t.
        if (flavor == 15) {
            auto token = cpu.proc.audit_token;
            const auto job = domain_->jobs.find(uint32_t(port->object));
            if (port->kind == PortKind::TaskName && job != domain_->jobs.end()) token = job->second.audit_token;
            if (count < token.size() || (port->kind == PortKind::TaskName && job == domain_->jobs.end())) { m.begin(KERN_INVALID_ARGUMENT); return true; }
            m.begin(KERN_SUCCESS);
            m.push<uint32_t>(uint32_t(token.size()));
            for (auto word : token) m.push<uint32_t>(word);
            return true;
        }
        if (vm_info) {
            // xnu-10002.81.5 osfmk/kern/task.c TASK_VM_INFO / TASK_VM_INFO_PURGEABLE and
            // mach/task_info.h struct task_vm_info: fill up to the caller's
            // revision (counts in natural_t), report the revision filled.
            // Old iOS SDK callers have revision caps to protect short buffers.
            // #pragma pack(4): 356 bytes = 89 natural_t; rev0 ends after
            // compressed_lifetime (144 bytes = 36).
            constexpr uint32_t rev6 = 89, rev5 = rev6 - 2, rev4 = rev5 - 1, rev3 = rev4 - 2,
                               rev2 = rev3 - 42, rev1 = rev2 - 4, rev0 = rev1 - 2;
            const auto it = domain_->live_tasks.find(uint32_t(port->object));
            if (it == domain_->live_tasks.end()) { m.begin(KERN_INVALID_ARGUMENT); return true; }
            const Process& task = *it->second;
            uint32_t want = std::min(count, rev6);
            if (cpu.proc.executable_platform == 2 && cpu.proc.executable_sdk) {
                const auto sdk = cpu.proc.executable_sdk >> 16;
                if (sdk <= 12) want = std::min(want, rev2);
                else if (sdk <= 15) want = std::min(want, rev5);
            }
            if (want < rev0) { m.begin(KERN_INVALID_ARGUMENT); return true; }
            // vm_map_adjusted_size excludes the shared region. Private sparse
            // reservations increase virtual size; only touched pages enter
            // their internal ledger. No guest swap or compressor.
            const auto usage = task.mem.task_usage();
            const auto [internal, external, regions, virtual_size] = usage;
            SurfaceLedger surfaces;
            if (want >= rev1 && !surface_ledger(*domain_, task.pid, surfaces)) {
                m.begin(KERN_FAILURE);
                return true;
            }
            const uint64_t footprint = internal - std::min(internal, surfaces.mapped_pixel_bytes) + surfaces.footprint_bytes;
            std::vector<uint8_t> info(rev6 * 4, 0);
            auto at = [&](size_t offset, auto value) { std::memcpy(info.data() + offset, &value, sizeof value); };
            at(0, virtual_size);
            at(8, int32_t(regions));
            at(12, int32_t(GuestMemory::kPage));
            at(16, internal + external);   // resident_size
            at(24, internal + external);   // resident_size_peak (current; no history kept)
            at(48, internal); at(56, internal);
            at(64, external); at(72, external);
            if (flavor == 23 || want >= rev3) {
                GuestMemory::VmPageCounts pages;
                if (!task.mem.count_purgeable_pages(pages)) { m.begin(KERN_FAILURE); return true; }
                if (flavor == 23) {
                    at(96, pages.volatile_pmap);
                    at(104, pages.volatile_resident);
                    at(112, pages.volatile_virtual);
                }
                at(176, int64_t(pages.ledger_nonvolatile) + surfaces.nonvolatile[0]);
                at(192, int64_t(pages.ledger_volatile) + surfaces.other[0]);
                // task_info.h rev3 exports network, media, graphics and neural.
                for (size_t tag = 2; tag <= 5; ++tag) {
                    const size_t offset = 208 + (tag - 2) * 32;
                    at(offset, surfaces.nonvolatile[tag]);
                    at(offset + 16, surfaces.other[tag]);
                }
            }
            uint32_t filled = rev0;
            if (want >= rev1) { at(144, footprint); filled = rev1; }
            if (want >= rev2) {
                at(152, uint64_t(0));
                at(160, uint64_t(task.map_limit()));
                filled = rev2;
            }
            if (want >= rev3) { at(168, int64_t(footprint)); filled = rev3; } // current, as for resident_size_peak
            if (want >= rev4) {
                at(336, usage.available_memory());
                filled = rev4;
            }
            if (want >= rev5) filled = rev5; // decompressions: 0, no compressor
            if (want >= rev6) filled = rev6; // ledger_swapins: 0, no guest swap
            m.begin(KERN_SUCCESS);
            m.push<uint32_t>(filled);
            for (size_t i = 0; i < size_t(filled) * 4; ++i) m.push<uint8_t>(info[i]);
            return true;
        }
        if (flavor != 17) {
            cpu.fault("task_info flavor " + std::to_string(flavor) + " is not implemented", cpu.pc() - 4, 0);
            return false;
        }
        if (count < 4) { m.begin(KERN_INVALID_ARGUMENT); return true; }
        m.begin(KERN_SUCCESS);
        m.push<uint32_t>(count >= 5 ? 5 : 4);
        m.push<uint64_t>(dyld_info_address);
        m.push<uint64_t>(dyld_info_size);
        if (count >= 5) m.push<int32_t>(1); // TASK_DYLD_ALL_IMAGE_INFO_64
        return true;
    }

    if (port->kind == PortKind::Host && id == 204) {
        // xnu-10002.81.5 mach/mach_host.defs::host_processor_info.
        if (req.size() != 36 || (get<uint32_t>(req, 0) & 0x80000000u)) {
            m.begin(MIG_BAD_ARGUMENTS);
            return true;
        }
        const auto flavor = get<int32_t>(req, 32);
        const unsigned slots = host_cpus();
        std::vector<uint32_t> words;
        if (cpu.proc.opts.trace_kernel) std::fprintf(stderr, "[host_processor_info] flavor=%d slots=%u\n", flavor, slots);
        if (flavor == 1) { // PROCESSOR_BASIC_INFO, mach/processor_info.h
            for (unsigned i = 0; i < slots; ++i)
                words.insert(words.end(), {0x0100000c, 2, 1, i, uint32_t(i == 0)});
#if defined(_WIN32)
        } else if (flavor == 2) { // PROCESSOR_CPU_LOAD_INFO
            if (!processor_load(slots, words)) { m.begin(KERN_FAILURE); return true; }
#endif
        } else if (flavor == 2 || flavor == 0x10000003 || flavor == 0x10000004) {
            // mach/arm/processor_info.h, CPU_STAT and CPU_STAT64 exception counters.
            cpu.fault("host_processor_info flavor " + std::to_string(flavor) + " is not implemented", cpu.pc() - 4, 0);
            return false;
        } else {
            m.begin(KERN_FAILURE); // arm/cpu_common.c::cpu_info_count
            return true;
        }
        m.begin_complex(1);
        const auto bytes = uint32_t(words.size() * sizeof(uint32_t));
        MachMessage::Ool array{m.reply.size(), std::vector<uint8_t>(bytes)};
        std::memcpy(array.data.data(), words.data(), bytes);
        m.push<uint64_t>(0);
        m.push<uint32_t>(0x01000100); // mach/message.h: virtual-copy OOL descriptor
        m.push(bytes);
        answer.ool.push_back(std::move(array));
        m.ndr();
        m.push<uint32_t>(slots);
        m.push<uint32_t>(uint32_t(words.size()));
        return true;
    }
    if (port->kind == PortKind::Host && (id == 216 || id == 219)) {
        // mach_host.defs host_statistics: NDR, flavor, output word capacity.
        if (req.size() != 40 || (get<uint32_t>(req, 0) & 0x80000000u)) {
            m.begin(MIG_BAD_ARGUMENTS);
            return true;
        }
        const auto flavor = get<int32_t>(req, 32);
        const bool vm64 = id == 219 && flavor == 4;
        if (id == 216 && flavor == 4) { m.begin(KERN_INVALID_ARGUMENT); return true; }
        if (flavor == 3) { // mach/host_info.h HOST_CPU_LOAD_INFO
            // xnu-10002.81.5 kern/host.c::host_statistics adds every processor's
            // four 32-bit tick counters. host_statistics64 falls back to that
            // same implementation and returns the same four-word structure.
            if (get<uint32_t>(req, 36) < 4) { m.begin(KERN_FAILURE); return true; }
#if defined(_WIN32)
            auto& cache = domain_->cpu_stats_cache;
            const bool rate_limit = !cpu.proc.static_trust.value_or(false);
            auto reply = [&](const auto& ticks) {
                m.begin(KERN_SUCCESS);
                m.push<uint32_t>(4);
                for (unsigned state = 0; state < 4; ++state) m.push<uint32_t>(ticks[state]);
            };
            if (rate_limit) {
                // host.c::rate_limit_host_statistics: one shared cache for this
                // flavor, independent of VM revisions; 2..10 samples per second.
                const auto now = std::chrono::steady_clock::now();
                if (!cache.valid || now - cache.window >= std::chrono::seconds(1)) {
                    cache.window = now;
                    cache.requests = 0;
                    cache.limit = 2 + unsigned(cpu.GetCNTPCT() % 9);
                    cache.valid = false;
                }
                if (cache.requests >= cache.limit && cache.valid) { reply(cache.words); return true; }
                ++cache.requests;
            }
            std::vector<uint32_t> per_cpu;
            if (!processor_load(host_cpus(), per_cpu)) { m.begin(KERN_FAILURE); return true; }
            std::array<uint32_t, 4> ticks{};
            for (size_t i = 0; i < per_cpu.size(); ++i) ticks[i % ticks.size()] += per_cpu[i];
            // processor_load uses the same real Windows logical-CPU counters
            // as host_processor_info, in 10 ms ticks. Unsigned addition keeps
            // XNU's 32-bit wraparound; processor.c leaves NICE at zero.
            if (rate_limit) {
                std::copy(ticks.begin(), ticks.end(), cache.words.begin());
                cache.valid = true;
            }
            reply(ticks);
            return true;
#else
            cpu.fault("host_statistics HOST_CPU_LOAD_INFO is not implemented on this host", cpu.pc() - 4, 0);
            return false;
#endif
        }
        if (flavor == 2 || vm64) {
            // xnu-10002.81.5 kern/host.c::host_statistics HOST_VM_INFO.
            // Revisions end after hits, purges and speculative_count.
            const auto capacity = get<uint32_t>(req, 36);
            if (capacity < (vm64 ? 24u : 12u)) { m.begin(KERN_FAILURE); return true; }
            const uint32_t filled = vm64 ? (capacity >= 38 ? 38 : 24) : capacity >= 15 ? 15 : capacity >= 14 ? 14 : 12;
            // host.c::rate_limit_host_statistics keeps one sampling window
            // per revision, shared across non-platform tasks.
            auto& cache = domain_->vm_stats_cache[vm64 ? (filled == 24 ? 3 : 4) : filled == 12 ? 0 : filled == 14 ? 1 : 2];
            const bool rate_limit = !cpu.proc.static_trust.value_or(false);
            auto reply = [&](const auto& words) {
                m.begin(KERN_SUCCESS);
                m.push<uint32_t>(filled);
                for (uint32_t i = 0; i < filled; ++i) m.push<uint32_t>(words[i]);
            };
            if (rate_limit) {
                const auto now = std::chrono::steady_clock::now();
                if (!cache.valid || now - cache.window >= std::chrono::seconds(1)) {
                    cache.window = now;
                    cache.requests = 0;
                    cache.limit = 2 + unsigned(cpu.GetCNTPCT() % 9);
                    cache.valid = false;
                }
                if (cache.requests >= cache.limit && cache.valid) { reply(cache.words); return true; }
                ++cache.requests;
            }
            // host.c::host_statistics_from_user only serves a cached reply
            // after the revision-specific request limit above is reached.
            std::array<uint64_t, 15> counts{};
            uint64_t external = 0;
            if (!domain_->count_vm(counts, external)) { m.begin(KERN_FAILURE); return true; }
            counts[4] += domain_->retired_zero_fills;
            counts[13] += domain_->retired_purges;
            std::array<uint32_t, 38> words{};
            if (vm64) {
                // xnu-10002.81.5 mach/vm_statistics.h and kern/host.c::vm_stats:
                // rev0 uses 64-bit event counters, including purges before purgeable_count.
                for (unsigned i = 0; i < 4; ++i) words[i] = uint32_t(counts[i]);
                for (unsigned i = 4; i < 12; ++i)
                    std::memcpy(&words[4 + 2 * (i - 4)], &counts[i], sizeof(uint64_t));
                std::memcpy(&words[20], &counts[13], sizeof(uint64_t));
                words[22] = uint32_t(counts[12]);
                words[23] = uint32_t(counts[14]);
                // This VM has no compressed pager, swap or throttled queues.
                // Shared file/cache views are external, private host commits internal.
                words[34] = uint32_t(external);
                words[35] = uint32_t(counts[1] - external);
            } else {
                for (uint32_t i = 0; i < filled; ++i)
                    words[i] = uint32_t(std::min<uint64_t>(counts[i], UINT32_MAX));
            }
            if (rate_limit) { cache.words = words; cache.valid = true; }
            reply(words);
            return true;
        }
        cpu.fault(std::string(id == 219 ? "host_statistics64 flavor " : "host_statistics flavor ") + std::to_string(flavor) +
                  " count " + std::to_string(get<uint32_t>(req, 36)) + " is not implemented", cpu.pc() - 4, 0);
        return false;
    }
    if (port->kind == PortKind::Host && id == 217) {
        // xnu-10002.81.5 mach/mach_host.defs host_request_notification:
        // received send-once descriptor followed by NDR and host_flavor_t.
        if (req.size() != 52 || !(get<uint32_t>(req, 0) & 0x80000000u) ||
            get<uint32_t>(req, 24) != 1 || req[38] != 18 || req[39] != 0) {
            m.begin(MIG_BAD_ARGUMENTS);
            return true;
        }
        const auto type = get<uint32_t>(req, 48), name = get<uint32_t>(req, 28);
        auto* e = entry(name);
        if (!e || !e->send_once || !e->port || !e->port->active) {
            m.begin(20); // host_notify.c: KERN_INVALID_CAPABILITY
            return true;
        }
        auto notify = e->port;
        if (!--e->send_once && !e->send_refs && !e->receive) {
            delete_name_request(*e);
            space_.erase(name);
        }
        if (type >= domain_->calendar_requests.size()) {
            // MIG error cleanup releases the copied-in send-once right.
            send_name_notification(notify, 71, 0);
            m.begin(KERN_INVALID_ARGUMENT);
            return true;
        }
        if (!register_calendar_notification(cpu, notify, type)) return false;
        m.begin(KERN_SUCCESS);
        return true;
    }
    if (port->kind == PortKind::Host && id == 200) {  // host_info(host, flavor, host_info_out[], *count)
        const int32_t flavor = get<int32_t>(req, 32);
        const uint32_t count = get<uint32_t>(req, 36);
        std::vector<int32_t> out;
        const unsigned n = host_cpus();
        switch (flavor) {
        case 1: {  // HOST_BASIC_INFO: max_cpus avail_cpus memory_size cpu_type cpu_subtype cpu_threadtype
                   //                 physical_cpu physical_cpu_max logical_cpu logical_cpu_max max_mem(u64)
            const uint64_t max_mem = uint64_t(6) << 30;
            out = {int32_t(n), int32_t(n), int32_t(0x80000000u), 0x0100000C /* CPU_TYPE_ARM64 */,
                   2 /* CPU_SUBTYPE_ARM64E */, 0, int32_t(n), int32_t(n), int32_t(n), int32_t(n),
                   int32_t(uint32_t(max_mem)), int32_t(uint32_t(max_mem >> 32))};
            if (count < 12) out.resize(5);  // HOST_BASIC_INFO_OLD_COUNT
            break;
        }
        case 3:  // HOST_SCHED_INFO: min_timeout (ms), min_quantum (ms)
            out = {1, 10};
            break;
        case 5:  // HOST_PRIORITY_INFO: kernel system server user depress idle minimum maximum
            out = {95, 81, 63, 31, 0, 0, 0, 127};
            break;
        case 12: // xnu-10002.81.5 kern/host.c HOST_PREFERRED_USER_ARCH
            // iPhone uses the boot processor's slot_type and slot_subtype.
            out = {0x0100000c, 2}; // CPU_TYPE_ARM64, CPU_SUBTYPE_ARM64E
            break;
        default:
            cpu.fault("host_info flavor " + std::to_string(flavor) + " is not implemented", cpu.pc() - 4, 0);
            return false;
        }
        if (count < out.size()) {
            m.begin(KERN_FAILURE);
            m.push<uint32_t>(0);
            return true;
        }
        m.begin(KERN_SUCCESS);
        m.push<uint32_t>(uint32_t(out.size()));
        for (int32_t v : out) m.push(v);
        return true;
    }

    if (port->kind == PortKind::MainDevice && id == 2806) {
        // xnu-10002.81.5 device/device.defs io_registry_create_iterator.
        // 21D61 IOKit 0x190890398..0x1908903b0 puts options after the
        // four-byte-padded variable io_name_t (c_string[*:128]).
        const auto count = get<uint32_t>(req, 36);
        if ((get<uint32_t>(req, 0) & 0x80000000u) || get<uint32_t>(req, 32) ||
            !count || count > 128 || req.size() != 44 + ((count + 3) & ~3u) ||
            !std::memchr(req.data() + 40, 0, count)) {
            m.begin(MIG_BAD_ARGUMENTS);
            return true;
        }
        const std::string plane(reinterpret_cast<const char*>(req.data() + 40));
        const auto options = get<uint32_t>(req, req.size() - 4);
        if (plane != "IODeviceTree") {
            cpu.fault("io_registry_create_iterator unsupported plane " + plane +
                      " options " + std::to_string(options), cpu.pc() - 4, 0);
            return false;
        }
        // No firmware device tree was imported at boot. IORegistryIterator::
        // iterateOver rejects a null plane before processing options.
        // IOUserClient.cpp is_io_registry_create_iterator maps NULL to BadArgument.
        if (cpu.proc.opts.trace_kernel)
            std::fprintf(stderr, "[registry] absent plane %s options=%u\n", plane.c_str(), options);
        m.begin(int32_t(0xe00002c2u));
        return true;
    }
    if (port->kind == PortKind::MainDevice && id == 2809) {
        // xnu-10002.81.5 device/device.defs io_registry_entry_from_path:
        // io_string_t is c_string[*:512]. 21D61 IOKit 0x190825444..0x190825478
        // places the offset/count at 32/36 and the padded path at 40.
        const auto count = get<uint32_t>(req, 36);
        if ((get<uint32_t>(req, 0) & 0x80000000u) || get<uint32_t>(req, 32) ||
            !count || count > 512 || req.size() != 40 + ((count + 3) & ~3u) ||
            !std::memchr(req.data() + 40, 0, count)) {
            m.begin(MIG_BAD_ARGUMENTS);
            return true;
        }
        const std::string path(reinterpret_cast<const char*>(req.data() + 40));
        constexpr std::string_view resources = "IOService:/IOResources/";
        if (path.starts_with(resources)) {
            const auto child = path.substr(resources.size());
            // xnu-10002.81.5 IOService::setPlatform attaches IOResources to
            // the service root. IORegistryEntry::fromPath returns NULL when a
            // component has no child. is_io_registry_entry_from_path returns
            // KERN_SUCCESS and the corresponding (possibly null) send right.
            if (!child.empty() && child.find_first_of("/@:") == std::string::npos) {
                auto match = resource_child(*domain_, child);
                if (cpu.proc.opts.trace_kernel)
                    std::fprintf(stderr, "[registry] %s %s\n", match ? "found" : "absent", path.c_str());
                m.port_reply(match ? copyout_send_right(match, 17) : 0);
                return true;
            }
        }
        if (!path.starts_with("IODeviceTree:")) {
            cpu.fault("io_registry_entry_from_path unsupported plane for " + path, cpu.pc() - 4, 0);
            return false;
        }
        // IODeviceTreeSupport.cpp creates this plane when importing an Apple
        // device tree. This boot has no device tree. IORegistryEntry::fromPath
        // returns NULL for a missing plane, and IOUserClient.cpp
        // is_io_registry_entry_from_path returns success with that null right.
        if (cpu.proc.opts.trace_kernel) std::fprintf(stderr, "[registry] absent %s\n", path.c_str());
        m.port_reply(0);
        return true;
    }
    if (port->kind == PortKind::IOIterator && (id == 2802 || id == 2803)) {
        // device/device.defs io_iterator_next/reset; IOUserClient.cpp
        // is_io_iterator_next returns kIOReturnNoDevice when copyNextObject is null.
        if (req.size() != 24 || get<uint32_t>(req, 0) & 0x80000000u) m.begin(MIG_BAD_ARGUMENTS);
        else if (id == 2803) {
            port->io_iterator_consumed = false;
            m.begin(KERN_SUCCESS);
        } else if (port->io_iterator_match && !port->io_iterator_consumed) {
            port->io_iterator_consumed = true;
            m.port_reply(copyout_send_right(port->io_iterator_match, 17));
        } else m.begin(int32_t(0xe00002c0u));
        return true;
    }
    if (port->kind == PortKind::MainDevice && (id == 2880 || id == 2881)) {
        // xnu-10002.81.5 device/device.defs io_service_get_matching_service_bin,
        // device_types.h io_struct_inband_t. 21D61 IOKit 0x190819bc0..0x190819bdc
        // copies the payload to +36 and puts the byte count at +32.
        const auto count = get<uint32_t>(req, 32);
        if ((get<uint32_t>(req, 0) & 0x80000000u) || count > 4096 || req.size() != 36 + ((count + 3) & ~3u)) {
            m.begin(MIG_BAD_ARGUMENTS);
            return true;
        }
        // IOUserClient.cpp::internal_io_service_get_matching_service invokes
        // OSUnserializeXML (also accepts the binary encoding), then requires an
        // OSDictionary. Support the single class predicate from IOServiceMatching.
        constexpr int32_t bad_argument = int32_t(0xe00002c2u), not_found = int32_t(0xe00002f0u); // IOReturn.h
        const size_t end = 36 + count;
        if (count < 8) { m.begin(bad_argument); return true; }
        if (get<uint32_t>(req, 36) != 0xd3 || (get<uint32_t>(req, 40) & 0x7fffffffu) != 0x01000001) {
            cpu.fault("io_service_get_matching_service_bin unsupported matching serialization", cpu.pc() - 4, 0);
            return false;
        }
        // libkern/c++/OSSerializeBinary.cpp: symbol length includes NUL,
        // string length excludes it, and the last value closes the dictionary.
        size_t pos = 44;
        std::string fields[2];
        for (unsigned i = 0; i < 2; ++i) {
            if (pos + 4 > end) { m.begin(bad_argument); return true; }
            const auto tag = get<uint32_t>(req, pos);
            pos += 4;
            const auto type = (tag >> 24) & 0x7f, length = tag & 0xffffff;
            const auto padded = (length + 3) & ~3u;
            if (padded > end - pos) { m.begin(bad_argument); return true; }
            if ((type != 8 && type != 9) || (tag >> 31) != i) {
                cpu.fault("io_service_get_matching_service_bin unsupported matching tag " + std::to_string(tag), cpu.pc() - 4, 0);
                return false;
            }
            if (type == 8 && (!length || req[pos + length - 1])) { m.begin(bad_argument); return true; }
            fields[i].assign(reinterpret_cast<const char*>(req.data() + pos), length - unsigned(type == 8));
            pos += padded;
        }
        // iokit/Kernel/IOService.cpp::serviceMatching / nameMatching.
        if (pos != end || (fields[0] != "IOProviderClass" && fields[0] != "IONameMatch")) {
            cpu.fault("io_service_get_matching_service_bin unsupported predicate " + fields[0], cpu.pc() - 4, 0);
            return false;
        }
        auto match = resource_child(*domain_, fields[1]);
        if (cpu.proc.opts.trace_kernel) std::fprintf(stderr, "[registry] %s %s %s\n", match ? "found" : "absent", fields[0].c_str(), fields[1].c_str());
        if (id == 2881) {
            // IOUserClient.cpp::internal_io_service_get_matching_services
            // wraps IOService::getMatchingServices in a new IOUserIterator.
            auto iterator = std::make_shared<Port>();
            iterator->kind = PortKind::IOIterator;
            iterator->io_iterator_match = match;
            m.port_reply(copyout_send_right(iterator, 17 /* MACH_MSG_TYPE_PORT_SEND */));
        } else if (match) m.port_reply(copyout_send_right(match, 17));
        else m.begin(not_found);
        return true;
    }
#if defined(_WIN32)
    if (port->kind == PortKind::IOSurfaceRoot && id == 2862) {
        // xnu-10002.81.5 device/device.defs io_service_open_extended and
        // IOUserClient.cpp is_io_service_open_extended. 21D61 IOKit
        // 0x190825650..0x19082568c packs task, OOL properties, NDR, type,
        // caller NDR and property count. The success reply ends in NDR/result.
        if (req.size() != 80 || !(get<uint32_t>(req, 0) & 0x80000000u) ||
            get<uint32_t>(req, 24) != 2 || req[38] != 17 || req[39] || req[51] != 1 ||
            get<uint32_t>(req, 52) != get<uint32_t>(req, 76)) {
            m.begin(MIG_BAD_ARGUMENTS);
            return true;
        }
        const auto task = get<uint32_t>(req, 28);
        if (task) port_deallocate(task_port_, task); // consume copyin reference
        if (task != task_port_) { m.begin(int32_t(0xe00002c2u)); return true; }
        if (get<uint32_t>(req, 52)) { m.begin(int32_t(0xe00002c7u)); return true; }
        const auto type = get<uint32_t>(req, 64);
        if (type) {
            cpu.fault("IOCoreSurfaceRoot unsupported connection type " + std::to_string(type), cpu.pc()-4, 0);
            return false;
        }
        auto connection = std::make_shared<Port>();
        connection->kind = PortKind::IOSurfaceConnection;
        connection->io_owner_pid = cpu.proc.pid;
        std::erase_if(domain_->surface_connections, [](const auto& p) { return p.expired(); });
        domain_->surface_connections.emplace_back(connection);
        // The reply, not an as-yet nonexistent guest name, owns the send
        // right until copyout. Abandoned replies close the new connection.
        connection->send_rights = 1;
        m.port_reply(0);
        answer.rights.push_back({28, connection});
        m.push<uint64_t>(uint64_t(1) << 32); // little-endian NDR_record
        m.push<int32_t>(KERN_SUCCESS);
        return true;
    }
    if (port->kind == PortKind::IOSurfaceConnection && id == 2816) {
        // IOUserClient.cpp is_io_service_close only closes once.
        if (req.size() != 24 || get<uint32_t>(req, 0) & 0x80000000u) m.begin(MIG_BAD_ARGUMENTS);
        else if (port->io_owner_pid != cpu.proc.pid) {
            cpu.fault("IOSurface connection close from another task", cpu.pc()-4, 0); return false;
        } else {
            if (!close_surface_connection(cpu.proc.mem, *port)) {
                cpu.fault("IOSurface connection close of modified guest mapping", cpu.pc()-4, 0);
                return false;
            }
            m.begin(KERN_SUCCESS);
        }
        return true;
    }
    if (port->kind == PortKind::IOSurfaceConnection && id == 2866) {
        // xnu device.defs io_connect_async_method, IOUserClient.cpp
        // is_io_connect_async_method. 21D61 IOKit 0x19081a120..0x19081a298.
        if (req.size() < 104 || !(get<uint32_t>(req, 0) & 0x80000000u) ||
            get<uint32_t>(req, 24) != 1 || req[38] != 17 || req[39]) {
            m.begin(MIG_BAD_ARGUMENTS);
            return true;
        }
        const auto name = get<uint32_t>(req, 28);
        const auto* wake_entry = entry(name);
        auto wake = wake_entry ? wake_entry->port : nullptr;
        if (wake) port_deallocate(task_port_, name); // hold port object independently of its guest name
        const auto refs = get<uint32_t>(req, 48);
        if (refs > 8 || req.size() < 104 + 8 * refs) { m.begin(MIG_BAD_ARGUMENTS); return true; }
        const auto selector = get<uint32_t>(req, 52 + 8 * refs);
        if (selector != 40 || port->io_connection_closed) {
            cpu.fault("IOSurface async selector " + std::to_string(selector) +
                (port->io_connection_closed ? " on closed connection" : " is unimplemented"), cpu.pc()-4, 0);
            return false;
        }
        // IOSurface 0x1a9bfc97c..9bc supplies [reserved, callback, refcon].
        // The kext stores all three (0xfffffff029ceae38..ae4c) and rejects
        // duplicate refcon (0xfffffff029d11ef4..1f40).
        if (!wake || refs != 3 || req.size() != 128 ||
            std::any_of(req.begin()+80, req.end(), [](uint8_t v) { return v != 0; }) ||
            !port->io_surface_listeners.emplace(get<uint64_t>(req, 68),
                Port::IOSurfaceListener{wake, get<uint64_t>(req, 60)}).second) {
            m.begin(int32_t(0xe00002c2u)); return true;
        }
        m.begin(KERN_SUCCESS);
        m.push<uint32_t>(0); m.push<uint32_t>(0); m.push<uint64_t>(0);
        return true;
    }
    if (port->kind == PortKind::IOSurfaceConnection && id == 2865) {
        // io_connect_method, device.defs. 21D61 IOKit client 0x1908067fc
        // through 0x19080691c. Selector 13 has no inputs or scalar outputs.
        if (req.size() < 84 || get<uint32_t>(req, 0) & 0x80000000u) {
            m.begin(MIG_BAD_ARGUMENTS);
            return true;
        }
        const auto selector = get<uint32_t>(req, 32);
        if (selector == 35 && !port->io_connection_closed) {
            // 21D61 IOSurfaceClientCreateMachPortWithOptions / user-client
            // 0xfffffff029d0c518: two u64 scalars, truncated to u32.
            if (req.size() != 100 || get<uint32_t>(req,36) != 2 ||
                get<uint32_t>(req,56) || get<uint64_t>(req,60) || get<uint64_t>(req,68) ||
                get<uint32_t>(req,76) || get<uint32_t>(req,80) != 1 ||
                get<uint64_t>(req,84) || get<uint64_t>(req,92)) {
                m.begin(int32_t(0xe00002c2u)); return true;
            }
            const auto found = port->surfaces.find(get<uint32_t>(req,40));
            if (found == port->surfaces.end()) { m.begin(int32_t(0xe00002c2u)); return true; }
            const uint32_t options = get<uint32_t>(req,48);
            if (options & 1) {
                cpu.fault("IOSurfaceCreateMachPortWithOptions wired memory preparation", cpu.pc()-4, 0);
                return false;
            }
            // Each factory allocates a new IOSurfaceSendRight wrapper; type
            // IKOT_IOKIT_IDENT=27 (IOUserClient.cpp copyPortNameForObjectInTask).
            // The wrapper holds the object, not this connection or source VA.
            auto exported = std::make_shared<Port>();
            exported->kind = PortKind::IOSurfaceSendRight;
            exported->surface_send_right = std::make_shared<SurfaceSendRight>();
            auto& wrapper = *exported->surface_send_right;
            wrapper.surface = found->second.object;
            wrapper.holds_use = !(options & 2);
            if (wrapper.holds_use) change_surface_use(*wrapper.surface, 0, true);
            const uint32_t name = copyout_send_right(exported, 17);
            m.begin(KERN_SUCCESS);
            m.push<uint32_t>(0); m.push<uint32_t>(1); m.push<uint64_t>(name); m.push<uint64_t>(0);
            return true;
        }
        if (selector == 34 && !port->io_connection_closed) {
            // 21D61 0xfffffff029d0de24: one port-name scalar, 0xa68 output.
            // copyObjectForPortNameInTask borrows a SEND of IKOT_IOKIT_IDENT.
            if (req.size() != 92 || get<uint32_t>(req,36) != 1 ||
                get<uint32_t>(req,48) || get<uint64_t>(req,52) || get<uint64_t>(req,60) ||
                get<uint32_t>(req,68) != surface_reply_size || get<uint32_t>(req,72) ||
                get<uint64_t>(req,76) || get<uint64_t>(req,84)) {
                m.begin(int32_t(0xe00002c2u)); return true;
            }
            const auto* source = entry(get<uint32_t>(req,40));
            if (!source || !source->send_refs || !source->port || !source->port->active ||
                source->port->kind != PortKind::IOSurfaceSendRight) {
                m.begin(int32_t(0xe00002bfu)); return true;
            }
            const auto& wrapper = source->port->surface_send_right;
            if (!wrapper || !wrapper->surface) { m.begin(int32_t(0xe00002c2u)); return true; }
            std::array<uint8_t, surface_reply_size> output{};
            const auto kr = import_surface(cpu, *port, wrapper->surface, output);
            m.begin(kr);
            if (!kr) {
                m.push<uint32_t>(uint32_t(output.size()));
                m.reply.insert(m.reply.end(), output.begin(), output.end());
                m.push<uint32_t>(0); m.push<uint64_t>(0);
            }
            return true;
        }
        if ((selector == 21 || selector == 44) && !port->io_connection_closed) {
            // 21D61 IOSurfaceRootUserClient (0xfffffff029d0bf0c): four
            // uint64 scalars consumed as 32-bit values, no structure or outputs.
            constexpr int32_t bad_argument = int32_t(0xe00002c2u);
            if (req.size() != 116 || get<uint32_t>(req, 36) != 4 ||
                std::any_of(req.begin() + 72, req.end(), [](uint8_t v) { return v != 0; })) {
                m.begin(bad_argument); return true;
            }
            const auto name = get<uint32_t>(req, 48);
            const auto* target = entry(name);
            Process* owner_task = nullptr;
            if (selector == 44) {
                // 21D61 IOSurfaceRootUserClient 0xfffffff029d0c668 calls
                // task_id_token_port_name_to_task before looking up the
                // surface. kern/task_ident.c resolves proc_ident without
                // 3458's task-port flavor/MAC conversion and retains no name.
                // The driver maps every failed conversion to BadArgument.
                if (name && name != UINT32_MAX && target && target->send_refs && target->port &&
                    target->port->active && target->port->kind == PortKind::TaskIdentityToken &&
                    target->port->task_identity) {
                    const auto& identity = *target->port->task_identity;
                    const auto found = domain_->live_tasks.find(identity.pid);
                    if (found != domain_->live_tasks.end() && !found->second->exiting &&
                        found->second->unique_id == identity.unique_id &&
                        found->second->pid_version == identity.pid_version) owner_task = found->second;
                }
            } else if (target && target->send_refs && target->port && target->port->active &&
                       target->port->kind == PortKind::Task) {
                const auto found = domain_->live_tasks.find(uint32_t(target->port->object));
                if (found != domain_->live_tasks.end()) {
                    const auto* control = found->second->kernel.entry(found->second->kernel.task_port_);
                    if (control && control->port == target->port) owner_task = found->second;
                }
            }
            auto surface = port->surfaces.find(get<uint32_t>(req, 40));
            if (!owner_task || surface == port->surfaces.end() || surface->second.released) {
                m.begin(bad_argument); return true;
            }
            const uint32_t owner = owner_task->pid, flags = get<uint32_t>(req, 64);
            const int tag = get<int32_t>(req, 56);
            // XNU IOMemoryDescriptor::memoryReferenceSetOwnership forwards
            // vm_user.c mach_memory_entry_ownership's privilege and tag errors.
            if (owner != uint32_t(cpu.proc.pid) || (flags & 3) || tag == 2) {
                const auto& sig = cpu.proc.executable_signature;
                const auto allowed = sig ? signed_boolean_entitlement(*sig, "com.apple.private.memory.ownership_transfer")
                                         : std::optional<bool>(false);
                if (!allowed) { cpu.fault("IOSurface ownership entitlement decoding", cpu.pc()-4, 0); return false; }
                if (!*allowed) { m.begin(8); return true; } // KERN_NO_ACCESS
            }
            if (tag < -1 || tag > 5 || (flags & ~3u)) { m.begin(KERN_INVALID_ARGUMENT); return true; }
            surface->second.object->ledger_owner = owner;
            surface->second.object->ledger_owner_identity = TaskIdentity{owner_task->unique_id, owner, owner_task->pid_version};
            if (tag != -1) surface->second.object->ledger_tag = tag;
            surface->second.object->no_footprint = (flags & 3) != 0;
            m.begin(KERN_SUCCESS);
            m.push<uint32_t>(0); m.push<uint32_t>(0); m.push<uint64_t>(0);
            return true;
        }
        if (selector == 0 && !port->io_connection_closed) {
            std::array<uint8_t, surface_reply_size> surface{};
            std::string missing;
            const auto kr = create_surface(cpu, *port, *domain_, req, surface, missing);
            if (!missing.empty()) { cpu.fault(missing, cpu.pc()-4, 0); return false; }
            m.begin(kr);
            if (!kr) {
                m.push<uint32_t>(uint32_t(surface.size()));
                m.reply.insert(m.reply.end(), surface.begin(), surface.end());
                m.push<uint32_t>(0);
                m.push<uint64_t>(0);
            }
            return true;
        }
        if (selector == 27 && !port->io_connection_closed) {
            // 21D61 IOSurfaceRootUserClient external-method table, record 27:
            // exactly 0x88 inline input bytes, no scalars or output.
            constexpr size_t input = 44, length = 0x88, tail = input + length;
            if (req.size() != tail + 40 || get<uint32_t>(req,36) || get<uint32_t>(req,40) != length ||
                std::any_of(req.begin()+tail, req.end(), [](uint8_t b) { return b != 0; })) {
                m.begin(int32_t(0xe00002c2u)); return true;
            }
            const auto found = port->surfaces.find(get<uint32_t>(req,input+0x80));
            if (found == port->surfaces.end() || found->second.released) {
                m.begin(int32_t(0xe00002c2u)); return true;
            }
            // IOSurface.kext 0xfffffff029d0f7d0 forwards the mask at +0x78.
            // 0xfffffff029cfb9e8 updates these 16 fields in shared state.
            // The encoded input length at +0x70 is not used by the driver.
            static constexpr struct { uint8_t offset, size; } fields[] = {
                {0,32}, {32,16}, {48,8}, {56,1}, {57,1}, {58,1}, {59,1}, {60,1},
                {61,1}, {62,1}, {63,1}, {64,24}, {88,4}, {92,8}, {100,1}, {104,8}
            };
            const auto mask = get<uint64_t>(req,input+0x78);
            auto* state = found->second.object->storage->state;
            for (unsigned bit = 0; bit < std::size(fields); ++bit) {
                if (!(mask & (uint64_t{1} << bit))) continue;
                const auto [offset, size] = fields[bit];
                std::memcpy(state+0x30+offset, req.data()+input+offset, size);
                if (bit == 5) {
                    const uint32_t mirrored = req[input+offset];
                    std::memcpy(state+0x24, &mirrored, sizeof mirrored);
                }
            }
            m.begin(KERN_SUCCESS);
            m.push<uint32_t>(0); m.push<uint32_t>(0); m.push<uint64_t>(0);
            return true;
        }
        if ((selector == 9 || selector == 11) && !port->io_connection_closed) {
            std::string missing;
            uint32_t generation = 0;
            const auto kr = change_surface_value(cpu, *port, req, generation, missing);
            if (!missing.empty()) { cpu.fault(missing, cpu.pc()-4, 0); return false; }
            m.begin(kr);
            if (!kr) {
                m.push<uint32_t>(4); m.push<uint32_t>(generation);
                m.push<uint32_t>(0); m.push<uint64_t>(0);
            }
            return true;
        }
        if (selector == 10 && !port->io_connection_closed) {
            std::string missing;
            std::vector<uint8_t> inband;
            uint64_t out_size = 0;
            const auto kr = copy_surface_values(cpu,*port,req,inband,out_size,missing);
            if (!missing.empty()) { cpu.fault(missing,cpu.pc()-4,0); return false; }
            m.begin(kr);
            if (!kr) {
                m.push<uint32_t>(uint32_t(inband.size()));
                m.reply.insert(m.reply.end(),inband.begin(),inband.end());
                m.push<uint32_t>(0); m.push<uint64_t>(out_size);
            }
            return true;
        }
        if (selector == 20 && !port->io_connection_closed) {
            // IOSurfaceClientSetPurgeable (21D61 0x1a9bfc9f0), driver
            // 0xfffffff029d0bec0: two input scalars, one output scalar.
            // IOSurfaceTypes.h states 0/1/2/3: nonvolatile/volatile/empty/query.
            if (req.size() != 100 || get<uint32_t>(req,36) != 2 ||
                get<uint32_t>(req,56) || get<uint64_t>(req,60) || get<uint64_t>(req,68) ||
                get<uint32_t>(req,76) || get<uint32_t>(req,80) != 1 ||
                get<uint64_t>(req,84) || get<uint64_t>(req,92) ||
                get<uint64_t>(req,40) > UINT32_MAX || get<uint64_t>(req,48) > 3) {
                m.begin(int32_t(0xe00002c2u)); return true;
            }
            auto it = port->surfaces.find(uint32_t(get<uint64_t>(req,40)));
            if (it == port->surfaces.end() || it->second.released) {
                m.begin(int32_t(0xe00002c2u)); return true;
            }
            auto& surface = it->second;
            const auto previous = surface.object->purgeable;
            const auto state = uint32_t(get<uint64_t>(req,48));
            if (state != 3) {
                if (state == 2) {
                    // Discard pixels, never the shared control page.
                    std::vector<uint8_t> zeros(size_t(surface.pixel_size));
                    if (!cpu.proc.mem.write(surface.address,zeros.data(),zeros.size())) {
                        m.begin(int32_t(0xe00002c2u)); return true;
                    }
                    // Split-state surfaces have WC pixel storage. Complete
                    // those stores before publishing the purgeable state.
                    if (surface.state_mapped_size) _mm_sfence();
                }
                surface.object->purgeable = state;
            }
            m.begin(KERN_SUCCESS);
            m.push<uint32_t>(0); m.push<uint32_t>(1); m.push<uint64_t>(previous); m.push<uint64_t>(0);
            return true;
        }
        if (selector == 41 && !port->io_connection_closed) {
            // 21D61 IOSurface.kext 0xfffffff029d0c624..c630 calls the removal
            // routine: compare listener refcon at +0x48, remove the matching
            // entry (0xfffffff029d100d4..10124), otherwise kIOReturnBadArgument.
            if (req.size() != 92 || get<uint32_t>(req, 36) != 1 ||
                std::any_of(req.begin()+48, req.end(), [](uint8_t v) { return v != 0; }) ||
                !port->io_surface_listeners.erase(get<uint64_t>(req, 40))) {
                m.begin(int32_t(0xe00002c2u)); return true;
            }
            m.begin(KERN_SUCCESS);
            m.push<uint32_t>(0); m.push<uint32_t>(0); m.push<uint64_t>(0);
            return true;
        }
        if (selector != 13 || port->io_connection_closed) {
            cpu.fault("IOSurface user client selector " + std::to_string(selector) +
                (port->io_connection_closed ? " on closed connection" : " is unimplemented"), cpu.pc()-4, 0);
            return false;
        }
        // IOUserClient2022::dispatchExternalMethod checks the exact sizes.
        if (req.size() != 84 || get<uint32_t>(req, 36) || get<uint32_t>(req, 40) ||
            get<uint64_t>(req, 44) || get<uint64_t>(req, 52) || get<uint32_t>(req, 60) != 24 ||
            get<uint32_t>(req, 64) || get<uint64_t>(req, 68) || get<uint64_t>(req, 76)) {
            m.begin(int32_t(0xe00002c2u)); // kIOReturnBadArgument
            return true;
        }
        // 21D61 IOSurface.kext 0xfffffff029d0bd64..bd9c: five limits,
        // entitlement flag (+20), spare byte, version (+22).
        const auto& sig = cpu.proc.executable_signature;
        bool privileged = false;
        for (const char* key : {"com.apple.private.iosurfaceinfo", "com.apple.private.IOSurface.protected-access"}) {
            auto enabled = sig ? signed_boolean_entitlement(*sig, key) : std::optional<bool>(false);
            if (!enabled) { cpu.fault(std::string("IOSurface cannot decode entitlement ") + key, cpu.pc()-4, 0); return false; }
            privileged |= *enabled;
        }
        // The root combines alignment masks with OR, limits with MIN
        // (0xfffffff029d07e68..7ea4). Use D3D12 texture copy footprints for
        // this virtual graphics provider. The row limit is the driver's
        // initial signed 32-bit maximum (0xfffffff029d05a1c).
        m.begin(KERN_SUCCESS);
        m.push<uint32_t>(24);
        m.push<uint32_t>(D3D12_TEXTURE_DATA_PLACEMENT_ALIGNMENT - 1);
        m.push<uint32_t>(D3D12_TEXTURE_DATA_PITCH_ALIGNMENT - 1);
        m.push<uint32_t>(INT32_MAX); // bytes per row
        m.push<uint32_t>(D3D12_REQ_TEXTURE2D_U_OR_V_DIMENSION); // width
        m.push<uint32_t>(D3D12_REQ_TEXTURE2D_U_OR_V_DIMENSION); // height
        m.push<uint32_t>((1u << 16) | uint32_t(privileged));
        m.push<uint32_t>(0); // scalar_outputCnt
        m.push<uint64_t>(0); // ool_output_size
        return true;
    }
#endif
    if (port->kind == PortKind::MainDevice && id == 2877) {
        // xnu-10002.81.5 device/device.defs io_server_version (no inputs),
        // IOUserClient.cpp is_io_server_version and device/device_types.h.
        if (req.size() != 24 || get<uint32_t>(req, 0) & 0x80000000u) m.begin(MIG_BAD_ARGUMENTS);
        else {
            m.begin(KERN_SUCCESS);
            m.push<uint64_t>(20210810);
        }
        return true;
    }
    if (port->kind == PortKind::Host && id == 205) {
        // xnu-10002.81.5 mach/mach_host.defs host_get_io_main, kern/host.c
        // host_get_special_port, and device/device_init.c device_service_create:
        // a send right to one permanent IKOT_MAIN_DEVICE per boot.
        if (req.size() != 24 || get<uint32_t>(req, 0) & 0x80000000u) {
            m.begin(MIG_BAD_ARGUMENTS);
            return true;
        }
        if (!domain_->main_device) {
            domain_->main_device = std::make_shared<Port>();
            domain_->main_device->kind = PortKind::MainDevice;
        }
        m.port_reply(copyout_send_right(domain_->main_device, 17 /* MACH_MSG_TYPE_PORT_SEND */));
        return true;
    }

    if (port->kind == PortKind::Host && id == 206) {  // host_get_clock_service(host, clock_id, &clock_serv)
        const int32_t clock_id = get<int32_t>(req, 32);
        if (clock_id != 0 && clock_id != 1) {  // SYSTEM_CLOCK, CALENDAR_CLOCK
            m.begin(KERN_INVALID_ARGUMENT);
            return true;
        }
        m.port_reply(clock_port(uint32_t(clock_id)));
        return true;
    }

    if (port->kind == PortKind::Host && id == 412) {
        // xnu-10002.81.5 mach/host_priv.defs host_get_special_port_from_user
        // takes host_priv_t. ipc_host.c convert_port_to_host_priv accepts
        // IKOT_HOST_PRIV; this App has IKOT_HOST. host.c rejects HOST_PRIV_NULL
        // with KERN_INVALID_ARGUMENT before inspecting the selector.
        m.begin(req.size() == 40 && !(get<uint32_t>(req, 0) & 0x80000000u)
                    ? KERN_INVALID_ARGUMENT : MIG_BAD_ARGUMENTS);
        return true;
    }

    if (port->kind == PortKind::Clock && id == 1000) {  // clock_get_time(clock, &mach_timespec_t{u32 sec, i32 nsec})
        int64_t ns;
        if (port->object == 0) {
            ns = std::chrono::duration_cast<std::chrono::nanoseconds>(std::chrono::steady_clock::now().time_since_epoch()).count();
        } else {
            ns = std::chrono::duration_cast<std::chrono::nanoseconds>(std::chrono::system_clock::now().time_since_epoch()).count();
        }
        m.begin(KERN_SUCCESS);
        m.push<uint32_t>(uint32_t(ns / 1000000000));
        m.push<int32_t>(int32_t(ns % 1000000000));
        return true;
    }

    if (port->kind == PortKind::Task && id == 3418) {  // semaphore_create(task, &semaphore, policy, value)
        // xnu-10002.81.5 mach/task.defs, kern/sync_sema.c semaphore_create,
        // mach/sync_policy.h SYNC_POLICY_USER_MASK and kern/waitq.c waitq_init.
        if (req.size() != 40 || (get<uint32_t>(req, 0) & 0x80000000u)) {
            discard_request_ports();
            m.begin(MIG_BAD_ARGUMENTS);
            return true;
        }
        const auto policy = get<uint32_t>(req, 32);
        const int32_t value = get<int32_t>(req, 36);
        if (value < 0 || (policy & ~6u)) {
            m.begin(KERN_INVALID_ARGUMENT);
            return true;
        }
        const auto owner = domain_->live_tasks.find(uint32_t(port->object));
        if (owner == domain_->live_tasks.end() || owner->second->exiting) {
            m.begin(16 /* KERN_INVALID_TASK */); return true;
        }
        auto& task = *owner->second;
        auto* control = task.kernel.entry(task.kernel.task_port_);
        if (!control || control->port != port) { m.begin(KERN_INVALID_ARGUMENT); return true; }
        auto s = std::make_shared<Port>();
        s->kind = PortKind::Semaphore;
        s->sem_count = value;
        s->sem_lifo = (policy & 2) != 0;
        s->sem_owner = TaskIdentity{task.unique_id, task.pid, task.pid_version};
        auto& owned = task.kernel.owned_semaphores_;
        std::erase_if(owned, [](const auto& weak) { auto old = weak.lock(); return !old || !old->sem_owner; });
        owned.push_back(s);
        // convert_semaphore_to_port donates a send-group reference to the
        // MIG reply; an unreceived reply must not leave a hidden space name.
        s->send_rights = 1;
        m.port_reply(0);
        answer.rights.push_back({28, std::move(s)});
        return true;
    }

    if (port->kind == PortKind::Task && id == 3419) {  // semaphore_destroy(task, semaphore) - semaphore sent as port descriptor
        // xnu-10002.81.5 mach/task.defs semaphore_consume_ref_t, kern/sync_sema.c
        // semaphore_destroy_internal: consume one moved send ref and wake waiters with THREAD_RESTART.
        if (req.size() != 40 || !(get<uint32_t>(req, 0) & 0x80000000u) ||
            get<uint32_t>(req, 24) != 1 || req[39] != 0 || req[38] != 17) {
            discard_request_ports();
            m.begin(MIG_BAD_ARGUMENTS);
            return true;
        }
        const uint32_t name = get<uint32_t>(req, 28);
        PortEntry* e = entry(name);
        const auto semaphore = e && e->port && e->port->kind == PortKind::Semaphore ? e->port : nullptr;
        const auto owner = domain_->live_tasks.find(uint32_t(port->object));
        auto* task = owner == domain_->live_tasks.end() ? nullptr : owner->second;
        auto* control = task ? task->kernel.entry(task->kernel.task_port_) : nullptr;
        const bool valid_task = control && control->port == port;
        m.begin(semaphore && valid_task ? KERN_SUCCESS : KERN_INVALID_ARGUMENT);
        // sync_sema.c semaphore_destroy only deactivates when task is the
        // owner. A different valid task still consumes the passed ref.
        if (semaphore && valid_task && semaphore->sem_owner &&
            semaphore->sem_owner->unique_id == task->unique_id) {
            deactivate_semaphore(*semaphore);
        }
        if (name && name != UINT32_MAX) port_deallocate(task_port_, name);
        return true;
    }

    cpu.fault(std::string("unimplemented MIG routine ") + std::to_string(id) + " on " + object_name(port->kind) +
                  " port (request " + std::to_string(req.size()) + " bytes)",
              cpu.pc() - 4, 0);
    (void)KERN_INVALID_ARGUMENT;
    (void)MIG_BAD_ARGUMENTS;
    return false;
}

}  // namespace ipa
