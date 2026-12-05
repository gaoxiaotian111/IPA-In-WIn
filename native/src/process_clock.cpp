#include "process_clock.h"

#define WIN32_LEAN_AND_MEAN
#include <windows.h>
#include <winternl.h>
#include <vector>
#include <set>
#include <algorithm>

namespace ipa {
namespace {
uint64_t ticks(FILETIME time) {
    return (uint64_t(time.dwHighDateTime) << 32) | time.dwLowDateTime;
}

std::optional<ProcessClock::Times> cpu_ticks(HANDLE thread) {
    FILETIME creation, exit, kernel, user;
    if (!GetThreadTimes(thread, &creation, &exit, &kernel, &user)) return {};
    return ProcessClock::Times{ticks(user), ticks(kernel)};
}
}  // namespace

ProcessClock::Execution::Execution(ProcessClock& clock) : clock_(clock) {
    // The main host thread may have mapped both shared caches before exec.
    // Charge only the interval during which it runs this task.
    std::lock_guard lock(clock_.mutex_);
    handle_ = OpenThread(THREAD_QUERY_LIMITED_INFORMATION, FALSE, GetCurrentThreadId());
    auto start = handle_ ? cpu_ticks(handle_) : std::nullopt;
    if (start) clock_.active_.emplace(handle_, *start);
    else clock_.available_ = false;
}

ProcessClock::Execution::~Execution() {
    if (!handle_) return;
    std::lock_guard lock(clock_.mutex_);
    auto pos = clock_.active_.find(handle_);
    if (pos != clock_.active_.end()) {
        auto end = cpu_ticks(handle_);
        if (end && end->user >= pos->second.user && end->system >= pos->second.system) {
            clock_.finished_.user += end->user - pos->second.user;
            clock_.finished_.system += end->system - pos->second.system;
        } else clock_.available_ = false;
        clock_.active_.erase(pos);
    }
    CloseHandle(handle_);
}

std::optional<uint64_t> ProcessClock::microseconds() {
    // xnu-10002.81.5 bsd/kern/kern_resource.c::calcru adds terminated and
    // live thread times. 21D61 libc clock() sums both modes in microseconds.
    std::lock_guard lock(mutex_);
    if (!available_) return {};
    uint64_t total = finished_.user + finished_.system;
    for (const auto& [handle, start] : active_) {
        auto now = cpu_ticks(handle);
        if (!now || now->user < start.user || now->system < start.system) return {};
        total += (now->user - start.user) + (now->system - start.system);
    }
    return total / 10;
}

std::optional<ProcessClock::Times> ProcessClock::terminated_times() {
    std::lock_guard lock(mutex_);
    if (!available_) return {};
    return finished_;
}

std::optional<ProcessClock::Times> ProcessClock::live_times() {
    std::lock_guard lock(mutex_);
    if (!available_) return {};
    Times total{};
    for (const auto& [handle, start] : active_) {
        const auto now = cpu_ticks(handle);
        if (!now || now->user < start.user || now->system < start.system) return {};
        total.user += now->user - start.user;
        total.system += now->system - start.system;
    }
    return total;
}

std::optional<ProcessClock::Snapshot> ProcessClock::snapshot() {
    std::lock_guard lock(mutex_);
    if (!available_) return {};
    Snapshot result{finished_, {}};
    std::set<ULONG_PTR> ids;
    for (const auto& [handle, start] : active_) {
        auto now = cpu_ticks(handle);
        if (!now || now->user < start.user || now->system < start.system) return {};
        result.live.user += now->user - start.user;
        result.live.system += now->system - start.system;
        ids.insert(GetThreadId(handle));
    }
    result.total.user += result.live.user;
    result.total.system += result.live.system;
    result.threads = uint32_t(ids.size());
    // Windows SDK winternl.h: system process records followed by thread
    // records. Query only scheduling states of this task's real host threads.
    using Query = NTSTATUS(NTAPI*)(SYSTEM_INFORMATION_CLASS, PVOID, ULONG, PULONG);
    auto query = reinterpret_cast<Query>(GetProcAddress(GetModuleHandleW(L"ntdll.dll"), "NtQuerySystemInformation"));
    if (!query) return {};
    std::vector<uint8_t> bytes(65536);
    ULONG required = 0;
    for (;;) {
        auto status = query(SystemProcessInformation, bytes.data(), ULONG(bytes.size()), &required);
        if (status == NTSTATUS(0xc0000004u)) { bytes.resize(std::max<size_t>(required, bytes.size() * 2)); continue; }
        if (status < 0) return {};
        break;
    }
    for (size_t at = 0; at + sizeof(SYSTEM_PROCESS_INFORMATION) <= bytes.size();) {
        auto* process = reinterpret_cast<const SYSTEM_PROCESS_INFORMATION*>(bytes.data() + at);
        if (ULONG_PTR(process->UniqueProcessId) == GetCurrentProcessId()) {
            if (process->NumberOfThreads > (bytes.size() - at - sizeof(*process)) / sizeof(SYSTEM_THREAD_INFORMATION)) return {};
            auto* threads = reinterpret_cast<const SYSTEM_THREAD_INFORMATION*>(process + 1);
            for (ULONG i = 0; i < process->NumberOfThreads; ++i) {
                if (!ids.contains(ULONG_PTR(threads[i].ClientId.UniqueThread))) continue;
                // KTHREAD_STATE: Ready, Running, Standby and DeferredReady
                // have work to run; Waiting/Terminated do not.
                const auto state = threads[i].ThreadState;
                result.runnable += state == 1 || state == 2 || state == 3 || state == 7;
            }
            return result;
        }
        if (!process->NextEntryOffset || process->NextEntryOffset > bytes.size() - at) break;
        at += process->NextEntryOffset;
    }
    return {};
}
}  // namespace ipa
