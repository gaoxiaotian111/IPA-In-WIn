#include "mig_call.h"
#include "cpu.h"
#include "guest_process.h"
#include "kernel.h"
#include <algorithm>
#include <utility>
#define WIN32_LEAN_AND_MEAN
#include <windows.h>

// Statistics of a task and of its threads: task_info, task_threads, thread_info.
// xnu-10002.81.5 osfmk/kern/task.c, kern/thread.c, mach/task_info.h and
// mach/thread_info.h. CPU times come from the host threads.
namespace ipa {
namespace {
constexpr int32_t kTimeshare = 1, kRoundRobin = 2; // mach/policy.h

uint64_t ticks(FILETIME t) { return uint64_t(t.dwHighDateTime) << 32 | t.dwLowDateTime; }
uint64_t mach_time(uint64_t t) { return t / 5 * 12 + t % 5 * 12 / 5; } // 100 ns to 24 MHz
void push_time(MigCall& m, uint64_t t) { // time_value_t
    m.push<int32_t>(int32_t(t / 10000000));
    m.push<int32_t>(int32_t(t % 10000000 / 10));
}
} // namespace

void GuestThread::attach_host() {
    std::lock_guard lock(usage_mutex_);
    if (host_handle_) return;
    host_handle_ = OpenThread(THREAD_QUERY_LIMITED_INFORMATION, FALSE, GetCurrentThreadId());
    FILETIME creation, exit, kernel, user;
    if (!host_handle_ || !GetThreadTimes(host_handle_, &creation, &exit, &kernel, &user)) return;
    started_ = {ticks(user), ticks(kernel)};
    sampled_at_ = GetTickCount64();
}
void GuestThread::detach_host() {
    std::lock_guard lock(usage_mutex_);
    if (host_handle_) CloseHandle(host_handle_);
    host_handle_ = nullptr;
}

std::optional<GuestThread::Usage> GuestThread::usage() {
    std::lock_guard lock(usage_mutex_);
    Usage result;
    if (!host_handle_) return result; // not started
    FILETIME creation, exit, kernel, user;
    if (!GetThreadTimes(host_handle_, &creation, &exit, &kernel, &user)) return {};
    result.user = ticks(user) - started_[0];
    result.system = ticks(kernel) - started_[1];
    // The scheduler of XNU ages the load 8 times a second. Here it is the mean
    // since the previous query, over at least one such interval.
    const uint64_t now = GetTickCount64(), total = result.user + result.system;
    if (now - sampled_at_ >= 125) {
        load_ = int(std::min<uint64_t>(1000, (total - sampled_) / (10 * (now - sampled_at_)))); // TH_USAGE_SCALE
        sampled_ = total;
        sampled_at_ = now;
    }
    result.load = load_;
    return result;
}

int GuestThread::run_state(int& suspended) {
    std::lock_guard lock(cpus_mutex_);
    suspended = int(user_stop_count_);
    if (finished) return 5;                       // TH_STATE_HALTED
    if (user_stop_count_) return 2;               // TH_STATE_STOPPED
    return in_kernel && current != this ? 3 : 1;  // TH_STATE_WAITING, TH_STATE_RUNNING
}

bool Kernel::task_statistics(const std::shared_ptr<Port>& port, MigCall& m) {
    const auto flavor = get<int32_t>(m.req, 32);
    constexpr struct { int32_t flavor; uint32_t words; } sizes[] = {
        {1, 8}, {3, 4}, {4, 8}, {5, 8}, {18, 10}, {19, 16}, {20, 12}, {21, 12}, {28, 1}};
    const auto* size = std::find_if(std::begin(sizes), std::end(sizes), [&](auto& s) { return s.flavor == flavor; });
    if (size == std::end(sizes)) return false;
    if (m.req.size() != 40 || (get<uint32_t>(m.req, 0) & 0x80000000u)) return m.begin(MIG_BAD_ARGUMENTS), true;
    const auto it = domain_->live_tasks.find(uint32_t(port->object));
    if (get<uint32_t>(m.req, 36) < size->words || it == domain_->live_tasks.end()) return m.begin(KERN_INVALID_ARGUMENT), true;
    Process& task = *it->second;
    const auto reply = [&] { m.begin(KERN_SUCCESS); m.push(size->words); };
    if (flavor == 28) { // TASK_FLAGS_INFO: TF_64B_ADDR and TF_64B_DATA
        reply();
        return m.push<uint32_t>(3), true;
    }
    if (flavor == 19) { // TASK_EXTMOD_INFO. There is no task_for_pid, and no task changes another one.
        reply();
        for (auto byte : task.executable_uuid) m.push(byte);
        for (int i = 0; i < 6; ++i) m.push<int64_t>(0);
        return true;
    }
    const auto ended = task.cpu_clock.terminated_times();
    if (!ended) return m.begin(KERN_FAILURE), true;
    if (flavor == 1 || flavor == 3 || flavor == 21) { // TASK_ABSOLUTETIME_INFO, TASK_THREAD_TIMES_INFO, TASK_POWER_INFO
        const auto live = task.cpu_clock.live_times();
        if (!live) return m.begin(KERN_FAILURE), true;
        reply();
        if (flavor == 3) return push_time(m, live->user), push_time(m, live->system), true;
        m.push(mach_time(ended->user + live->user));
        m.push(mach_time(ended->system + live->system));
        if (flavor == 1) return m.push(mach_time(live->user)), m.push(mach_time(live->system)), true;
        for (int i = 0; i < 4; ++i) m.push<uint64_t>(0); // the guest has no idle CPUs that a thread could wake
        return true;
    }
    uint64_t virtual_size = 0;
    uint64_t resident = 0;
    if (!task.mem.resident_size(virtual_size, resident)) return m.begin(KERN_FAILURE), true;
    const auto times = [&] { push_time(m, ended->user); push_time(m, ended->system); };
    reply();
    if (flavor == 20) { // MACH_TASK_BASIC_INFO
        task.peak_resident = std::max(task.peak_resident, resident); // seen by these queries
        m.push(virtual_size);
        m.push(resident);
        m.push(task.peak_resident);
        times();
        m.push(kTimeshare);
        m.push<int32_t>(0); // no task-level suspension in this kernel
        return true;
    }
    m.push<int32_t>(0);
    if (flavor == 18) { // TASK_BASIC_INFO_64_2
        m.push(virtual_size);
        m.push(resident);
    } else { // TASK_BASIC_INFO_32, also for the number of TASK_BASIC_INFO_64
        m.push(uint32_t(virtual_size));
        m.push(uint32_t(std::min<uint64_t>(resident, UINT32_MAX)));
    }
    times();
    m.push(kTimeshare);
    return true;
}

void Kernel::task_threads(Cpu& cpu, MigCall& m, MachMessage& answer) {
    if (m.req.size() != 24 || (get<uint32_t>(m.req, 0) & 0x80000000u)) return m.begin(MIG_BAD_ARGUMENTS);
    auto threads = cpu.proc.threads();
    std::erase_if(threads, [](const auto& t) { return t->finished.load(); });
    {
        // task->threads is in the order of creation: the main thread is the first one.
        std::lock_guard lock(bsd_mutex);
        for (const auto& t : threads)
            if (!t->thread_id) t->thread_id = next_thread_id++;
    }
    std::sort(threads.begin(), threads.end(), [](const auto& a, const auto& b) {
        return a->exec_main_thread != b->exec_main_thread ? a->exec_main_thread : a->thread_id < b->thread_id;
    });
    MachMessage::Ool names{28, std::vector<uint8_t>(threads.size() * 4)};
    for (size_t i = 0; i < threads.size(); ++i) {
        const uint32_t name = thread_port_for(threads[i]->pthread_self());
        std::memcpy(&names.data[i * 4], &name, 4);
    }
    m.begin_complex(1);
    m.push<uint64_t>(0);         // address, set on receive
    m.push<uint32_t>(0x02110100); // OOL_PORTS, MOVE_SEND, VIRTUAL_COPY
    m.push(uint32_t(threads.size()));
    m.ndr();
    m.push(uint32_t(threads.size()));
    answer.ool.push_back(std::move(names));
}

// proc_pidinfo flavors 5, 6, 15 and 28: bsd/kern/proc_info.c, osfmk/kern/bsd_kern.c
// fill_taskthreadinfo and fill_taskthreadlist. A handle is the pthread_t of the thread.
bool Kernel::thread_information(Cpu& cpu, uint32_t flavor) {
    const auto fail = [&](int error) { cpu.set_x(0, uint64_t(error)); cpu.set_pstate(cpu.pstate() | 1u << 29); return true; };
    const auto done = [&](uint64_t value) { cpu.set_x(0, value); cpu.set_pstate(cpu.pstate() & ~(1u << 29)); return true; };
    const uint32_t capacity = uint32_t(cpu.x(5));
    const bool list = flavor == 6 || flavor == 28, by_id = flavor >= 15;
    if (capacity < (list ? 8u : 112u)) return fail(12);
    if (int32_t(cpu.x(1)) != int32_t(cpu.proc.pid)) return fail(3);
    auto threads = cpu.proc.threads();
    std::erase_if(threads, [](const auto& t) { return t->finished.load(); });
    {
        std::lock_guard lock(bsd_mutex);
        for (const auto& t : threads)
            if (!t->thread_id) t->thread_id = next_thread_id++;
    }
    const auto key = [&](const auto& t) { return by_id ? t->thread_id : t->tpidrro_el0; };
    if (list) {
        std::sort(threads.begin(), threads.end(), [](const auto& a, const auto& b) {
            return a->exec_main_thread != b->exec_main_thread ? a->exec_main_thread : a->thread_id < b->thread_id;
        });
        std::vector<uint64_t> out;
        for (const auto& t : threads)
            if (out.size() < capacity / 8) out.push_back(key(t));
        if (!cpu.proc.mem.write(cpu.x(4), out.data(), out.size() * 8)) return fail(14);
        return done(out.size() * 8);
    }
    const auto found = std::find_if(threads.begin(), threads.end(), [&](const auto& t) { return key(t) == cpu.x(3); });
    const auto used = found == threads.end() ? std::nullopt : (*found)->usage();
    if (!used) return fail(3);
    const auto& thread = **found;
    int suspended = 0;
    const int priority = int((*found)->effective_priority());
    struct {
        uint64_t user, system;
        int32_t usage, policy, state, flags, sleep, current, priority, maximum;
        char name[64];
    } info{used->user * 100, used->system * 100, used->load, thread.timeshare ? kTimeshare : kRoundRobin,
           (*found)->run_state(suspended), 0, 0, priority, priority, 63, {}};
    static_assert(sizeof info == 112);
    std::copy_n(thread.bsd_name.begin(), std::min(thread.bsd_name.size(), sizeof info.name), info.name);
    if (!cpu.proc.mem.write(cpu.x(4), &info, sizeof info)) return fail(14);
    return done(sizeof info);
}

void Kernel::thread_statistics(const std::shared_ptr<Port>& port, MigCall& m) {
    if (m.req.size() != 40 || (get<uint32_t>(m.req, 0) & 0x80000000u)) return m.begin(MIG_BAD_ARGUMENTS);
    const auto flavor = get<int32_t>(m.req, 32);
    const auto capacity = get<uint32_t>(m.req, 36);
    const auto thread = port->thread_object.lock();
    if (!thread || thread->finished) return m.begin(KERN_INVALID_ARGUMENT);
    const auto start = [&](uint32_t words) {
        m.begin(capacity < words ? KERN_INVALID_ARGUMENT : KERN_SUCCESS);
        if (capacity >= words) m.push(words);
        return capacity >= words;
    };
    if (flavor == 4) { // THREAD_IDENTIFIER_INFO
        if (!start(6)) return;
        {
            std::lock_guard lock(bsd_mutex);
            if (!thread->thread_id) thread->thread_id = next_thread_id++;
        }
        m.push(thread->thread_id);
        m.push(thread->tpidrro_el0);
        m.push(thread->tpidrro_el0 ? thread->tpidrro_el0 + pthread_reg.dispatch_queue_offset : 0);
        return;
    }
    const int priority = int(thread->effective_priority());
    if (flavor == 10 || flavor == 11 || flavor == 12) { // THREAD_SCHED_{TIMESHARE,RR,FIFO}_INFO
        if (flavor == 12 || (flavor == 10) != thread->timeshare) {
            if (capacity < (flavor == 12 ? 4u : 5u)) return m.begin(KERN_INVALID_ARGUMENT);
            return m.begin(28); // KERN_INVALID_POLICY
        }
        if (!start(5)) return;
        m.push<int32_t>(63); // MAXPRI_USER
        m.push(priority);
        m.push(flavor == 10 ? priority : 10); // current priority, or the quantum in milliseconds
        m.push<int32_t>(0); // not depressed
        m.push<int32_t>(-1);
        return;
    }
    if (flavor != 3 && flavor != 5) return m.begin(flavor == 6 ? 46 : KERN_INVALID_ARGUMENT); // KERN_NOT_SUPPORTED
    if (!start(flavor == 3 ? 10 : 28)) return;
    const auto used = thread->usage();
    if (!used) return m.begin(KERN_FAILURE);
    int suspended = 0;
    const int state = thread->run_state(suspended);
    if (flavor == 3) { // THREAD_BASIC_INFO
        push_time(m, used->user);
        push_time(m, used->system);
    } else {           // THREAD_EXTENDED_INFO
        m.push(used->user / 10 * 1000);
        m.push(used->system / 10 * 1000);
    }
    m.push(used->load);
    m.push(thread->timeshare ? kTimeshare : kRoundRobin);
    m.push(state);
    m.push<int32_t>(0); // flags
    if (flavor == 3) m.push(suspended);
    m.push<int32_t>(0); // sleep_time
    if (flavor == 3) return;
    m.push(priority);
    m.push(priority);
    m.push<int32_t>(63);
    for (char c : thread->bsd_name) m.push(c);
}

// osfmk/kern/ipc_tt.c mach_ports_register and mach_ports_lookup.
void Kernel::registered_ports(Cpu& cpu, int32_t id, MigCall& m, MachMessage& answer) {
    const bool complex = (get<uint32_t>(m.req, 0) & 0x80000000u) != 0;
    if (id == 3404) {
        if (complex || m.req.size() != 24) return m.begin(MIG_BAD_ARGUMENTS);
        MachMessage::Ool names{28, std::vector<uint8_t>(registered_.size() * 4)};
        for (size_t i = 0; i < registered_.size(); ++i) {
            const uint32_t name = registered_[i] ? copyout_send_right(registered_[i], 17) : 0;
            std::memcpy(&names.data[i * 4], &name, 4);
        }
        m.begin_complex(1);
        m.push<uint64_t>(0);
        m.push<uint32_t>(0x02110100);
        m.push(uint32_t(registered_.size()));
        m.ndr();
        m.push(uint32_t(registered_.size()));
        answer.ool.push_back(std::move(names));
        return;
    }
    // The descriptor: address, deallocate, copy, disposition, type, count.
    if (!complex || m.req.size() != 56 || get<uint32_t>(m.req, 24) != 1 || m.req[39] != 2) return m.begin(MIG_BAD_ARGUMENTS);
    const uint32_t count = get<uint32_t>(m.req, 40);
    if (count != get<uint32_t>(m.req, 52)) return m.begin(MIG_BAD_ARGUMENTS);
    if (count > registered_.size()) return m.begin(KERN_INVALID_ARGUMENT);
    std::array<uint32_t, 3> names{};
    if (count && !cpu.proc.mem.read(get<uint64_t>(m.req, 28), names.data(), count * 4)) return m.begin(1);
    std::array<std::shared_ptr<Port>, 3> ports;
    for (uint32_t i = 0; i < count; ++i) {
        if (!names[i] || names[i] == UINT32_MAX) continue;
        const auto* e = entry(names[i]);
        if (!e || !e->send_refs || !e->port) return m.begin(20); // KERN_INVALID_CAPABILITY
        ports[i] = e->port;
        if (m.req[38] == 17) port_deallocate(task_port_, names[i]); // MACH_MSG_TYPE_MOVE_SEND
    }
    registered_ = std::move(ports);
    m.begin(KERN_SUCCESS);
}

void Kernel::release_thread_exception_ports(GuestThread& thread) {
    // ipc_tt.c ipc_thread_terminate: the exception actions belong to the
    // thread, not its send-right names or the lifetime of a host observer.
    std::lock_guard lock(mutex_);
    if (!thread.exception_actions) return;
    for (auto& action : *thread.exception_actions)
        if (const auto port = std::exchange(action.port, nullptr)) release_send(*port);
    thread.exception_actions.reset();
}

// osfmk/kern/ipc_tt.c {task,thread}_{get,set,swap}_exception_ports. Registration
// retains real rights for the named owner. Delivery is still an explicit
// unsupported boundary in memory_exception; registration does not deliver it.
void Kernel::exception_ports(const std::shared_ptr<Port>& target, int32_t id, MigCall& m) {
    const bool thread_call = target->kind == PortKind::Thread;
    const bool get_only = id == 3414 || id == 3614;
    const bool set_only = id == 3413 || id == 3613;
    const bool complex = (get<uint32_t>(m.req, 0) & 0x80000000u) != 0;
    if (get_only ? complex || m.req.size() != 36
                 : !complex || m.req.size() != 60 || get<uint32_t>(m.req, 24) != 1 || m.req[38] != 17 || m.req[39] != 0)
        return m.begin(MIG_BAD_ARGUMENTS);
    const uint32_t mask = get<uint32_t>(m.req, get_only ? 32 : 48);
    const uint32_t name = get_only ? 0 : get<uint32_t>(m.req, 28);
    // copy_body normalized COPY_SEND to a temporary MOVE_SEND name. XNU's
    // MIG server destroys that request right on errors too; do not leak a
    // user uref when validation rejects the requested action.
    auto consume_request = [&] {
        if (name && name != UINT32_MAX) port_deallocate(task_port_, name);
    };
    auto error = [&](int32_t code) { consume_request(); m.begin(code); };
    std::shared_ptr<GuestThread> thread;
    ExceptionActions* actions = nullptr;
    if (thread_call) {
        thread = target->thread_object.lock();
        if (!thread) return error(KERN_INVALID_ARGUMENT);
    } else {
        // A task port can cross an IPC-space boundary. Update its owner's
        // table, while input/output port names remain in the caller's space.
        auto owner = domain_->live_tasks.find(uint32_t(target->object));
        if (owner == domain_->live_tasks.end()) return error(KERN_INVALID_ARGUMENT);
        auto& kernel = owner->second->kernel;
        const auto* control = kernel.entry(kernel.task_port_);
        if (!control || control->port != target) return error(KERN_INVALID_ARGUMENT);
        actions = &kernel.exception_actions_;
    }
    ExceptionAction action = get_only ? ExceptionAction{} :
        ExceptionAction{nullptr, get<uint32_t>(m.req, 52), get<uint32_t>(m.req, 56)};
    if (mask & ~0x3ffeu) return error(KERN_INVALID_ARGUMENT); // EXC_MASK_VALID
    if (!get_only) {
        auto* right = entry(name);
        if (right && right->port && right->port->active) action.port = right->port;
        action.dead = name == UINT32_MAX || (right && right->port && !right->port->active);
        const uint32_t kind = action.behavior & 0x1fffffff; // without MACH_EXCEPTION_MASK
        constexpr uint32_t flavors = 0x3fe | 1u << 14 | 1u << 15 | 1u << 16 | 1u << 17 | 1u << 27; // thread_status.h
        if (action.port && (kind < 1 || kind > 4)) return error(KERN_INVALID_ARGUMENT);
        // thread_set alone permits an immovable receive port that explicitly
        // opted out of identity protection (MPO_PROVISIONAL_ID_PROT_OPTOUT).
        const bool opted_out = action.port && (action.port->construct_flags & 0x8000);
        if (action.port && (action.port->immovable_receive || opted_out) && !(thread_call && set_only && opted_out))
            return error(17); // KERN_INVALID_RIGHT
        if (action.flavor > 31 || (action.flavor && !(flavors >> action.flavor & 1))) return error(KERN_INVALID_ARGUMENT);
        if ((kind == 4 || (action.behavior & 0x20000000)) && !(action.behavior & 0x80000000)) return error(KERN_INVALID_ARGUMENT);
    }
    if (thread_call) {
        // ipc_tt.c checks active after the arguments; get on an untouched
        // thread returns no groups, unlike a task's initialized empty table.
        if (thread->finished) return error(KERN_FAILURE);
        if (!thread->exception_actions && !get_only) thread->exception_actions.emplace();
        if (thread->exception_actions) actions = &*thread->exception_actions;
    }
    struct Group { uint32_t mask; ExceptionAction action; };
    std::vector<Group> groups;
    std::vector<std::shared_ptr<Port>> replaced;
    for (uint32_t i = 1; actions && i < actions->size(); ++i) {
        if (!(mask >> i & 1)) continue;
        auto& current = (*actions)[i];
        const auto same = std::find_if(groups.begin(), groups.end(), [&](const Group& g) { return g.action == current; });
        if (same != groups.end()) same->mask |= 1u << i;
        else groups.push_back({1u << i, current});
        if (get_only) continue;
        auto old = std::exchange(current, action);
        if (current.port) ++current.port->send_rights;
        if (old.port) replaced.push_back(std::move(old.port));
    }
    consume_request();
    if (set_only) {
        for (const auto& old : replaced) release_send(*old);
        return m.begin(KERN_SUCCESS);
    }
    m.begin_complex(32);
    for (size_t i = 0; i < 32; ++i) {
        const auto port = i < groups.size() ? groups[i].action.port : nullptr;
        m.push(port ? copyout_send_right(port, 17) :
            (i < groups.size() && groups[i].action.dead ? UINT32_MAX : 0u));
        m.push<uint32_t>(0);
        m.push<uint32_t>(17u << 16); // MACH_MSG_TYPE_MOVE_SEND
    }
    m.ndr();
    m.push(uint32_t(groups.size()));
    for (const auto& g : groups) m.push(g.mask);
    for (const auto& g : groups) m.push(g.action.behavior);
    for (const auto& g : groups) m.push(g.action.flavor);
    for (const auto& old : replaced) release_send(*old);
}
} // namespace ipa
