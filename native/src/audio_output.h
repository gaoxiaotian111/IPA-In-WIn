#pragma once

#include <atomic>
#include <cstdint>
#include <map>
#include <memory>
#include <mutex>

namespace ipa {
class GuestMemory;

class AudioOutput {
public:
    static uint32_t default_rate();
    uint64_t open(uint64_t rate, uint64_t channels, uint64_t block_frames, bool muted);
    bool write(uint64_t stream, GuestMemory& memory, uint64_t address, uint64_t frames,
               const std::atomic<bool>& exiting);
    bool close(uint64_t stream);

    std::atomic<uint64_t> submitted_frames{0}, non_silent_frames{0}, played_frames{0};
    std::atomic<uint64_t> empty_queue_refills{0};
private:
    struct Stream;
    std::mutex mutex_;
    uint64_t next_id_ = 1;
    std::map<uint64_t, std::shared_ptr<Stream>> streams_;
};
}
