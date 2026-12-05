// A mutex that is taken in the order of arrival. A thread that presents one frame
// after the other would otherwise get an ordinary mutex again and again.
#pragma once
#include <atomic>
#include <cstdint>

namespace ipa {
class FairMutex {
public:
    void lock() {
        const uint32_t ticket = next_.fetch_add(1);
        for (uint32_t now = serving_.load(); now != ticket; now = serving_.load()) serving_.wait(now);
    }
    void unlock() {
        serving_.fetch_add(1);
        serving_.notify_all();
    }
private:
    std::atomic<uint32_t> next_{0}, serving_{0};
};
}  // namespace ipa
