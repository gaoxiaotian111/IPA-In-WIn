// Optional sampling profiler for guest threads (--profile FILE, Windows).
// Samples the host instruction pointer and return addresses of every guest
// thread once per millisecond and records each translated block, so that
// scripts/profile_report.py can attribute time to guest code, translation,
// kernel handlers, graphics and waits.
#pragma once
#include <cstdint>
#include <filesystem>

namespace ipa {
struct Process;
class GuestThread;

namespace profiler {
void start(const std::filesystem::path& output);
void finish(); // stop sampling and write the file; no effect when not started
// Guest threads register for the lifetime of their outermost execution.
class ThreadScope {
public:
    explicit ThreadScope(GuestThread& thread);
    ~ThreadScope();
private:
    void* entry_ = nullptr;
};
} // namespace profiler
} // namespace ipa
