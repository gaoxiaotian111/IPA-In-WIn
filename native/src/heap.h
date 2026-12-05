// Guest malloc. Small blocks come from size-class free lists carved out of
// 4 MiB chunks; large blocks get their own page-aligned mapping. Block sizes
// are tracked host side, so free() of a wild pointer is detected instead of
// corrupting guest memory.
#pragma once

#include <array>
#include <cstdint>
#include <mutex>
#include <optional>
#include <unordered_map>
#include <vector>

#include "guest_memory.h"

namespace ipa {

class Heap {
public:
    explicit Heap(GuestMemory& mem);

    // Returns 0 when out of memory. Memory is zeroed only when `zero`.
    uint64_t alloc(uint64_t size, uint64_t align = 16, bool zero = false);
    // Returns false if `p` is not a live block.
    bool free(uint64_t p);
    std::optional<uint64_t> usable_size(uint64_t p);
    uint64_t live_bytes() const { return live_bytes_; }
    uint64_t live_blocks() const { return blocks_.size(); }

private:
    static constexpr uint64_t kChunk = 4 << 20;
    static constexpr uint64_t kLargeThreshold = 64 << 10;
    static int size_class(uint64_t size);
    static uint64_t class_size(int c);
    uint64_t alloc_large(uint64_t size);

    GuestMemory& mem_;
    std::mutex mutex_;
    std::array<std::vector<uint64_t>, 80> free_lists_{};
    uint64_t chunk_cur_ = 0, chunk_end_ = 0;
    uint64_t next_ = 0;
    // block -> (class index or -1 for large, size)
    std::unordered_map<uint64_t, std::pair<int, uint64_t>> blocks_;
    uint64_t live_bytes_ = 0;
};

}  // namespace ipa
