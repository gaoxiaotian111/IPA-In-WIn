#pragma once

#include <cstdint>
#include <map>
#include <mutex>
#include <optional>

namespace ipa {

// One clock per guest task. Two tasks can share the Windows runner.
class ProcessClock {
public:
    class Execution {
    public:
        explicit Execution(ProcessClock& clock);
        ~Execution();
        Execution(const Execution&) = delete;
        Execution& operator=(const Execution&) = delete;
    private:
        ProcessClock& clock_;
        void* handle_ = nullptr;
    };
    struct Times { uint64_t user, system; }; // 100 ns units from GetThreadTimes
    struct Snapshot { Times total, live; uint32_t threads = 0, runnable = 0; };
    std::optional<Snapshot> snapshot();
    std::optional<uint64_t> microseconds();
    std::optional<Times> terminated_times();
    std::optional<Times> live_times();
private:
    std::mutex mutex_;
    std::map<void*, Times> active_;
    Times finished_{};
    bool available_ = true;
};

}  // namespace ipa
