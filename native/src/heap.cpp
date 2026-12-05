#include "heap.h"

#include <cstring>

#include "layout.h"

namespace ipa {

Heap::Heap(GuestMemory& mem) : mem_(mem), next_(layout::kHeapBase) {}

// Classes 0..63: 16..1024 in steps of 16. Classes 64..: powers of two up to 64 KiB.
int Heap::size_class(uint64_t size) {
    if (size == 0) size = 1;
    if (size <= 1024) return int((size + 15) / 16) - 1;
    int c = 64;
    uint64_t s = 2048;
    while (s < size) {
        s <<= 1;
        ++c;
    }
    return c;
}

uint64_t Heap::class_size(int c) {
    if (c < 64) return uint64_t(c + 1) * 16;
    return uint64_t(2048) << (c - 64);
}

uint64_t Heap::alloc_large(uint64_t size) {
    const uint64_t bytes = GuestMemory::page_ceil(size);
    const auto at = mem_.map_anywhere(bytes, next_, GuestMemory::kPage, GuestMemory::kAddressLimit,
                                      kProtRead | kProtWrite, "malloc-large");
    if (!at) return 0;
    next_ = *at + bytes;
    blocks_[*at] = {-1, bytes};
    live_bytes_ += bytes;
    return *at;
}

uint64_t Heap::alloc(uint64_t size, uint64_t align, bool zero) {
    if (size > (uint64_t(1) << 36)) return 0;
    std::lock_guard lock(mutex_);
    uint64_t p = 0;
    if (size > kLargeThreshold || align > 16) {
        // Large blocks are page aligned, which covers any alignment up to a page.
        if (align > GuestMemory::kPage) return 0;
        p = alloc_large(size);
        return p;  // fresh pages are zero already
    }
    const int c = size_class(size);
    const uint64_t cs = class_size(c);
    auto& fl = free_lists_[size_t(c)];
    if (!fl.empty()) {
        p = fl.back();
        fl.pop_back();
        if (zero) std::memset(mem_.ptr(p), 0, cs);
    } else {
        if (chunk_cur_ + cs > chunk_end_) {
            const auto at = mem_.map_anywhere(kChunk, next_, GuestMemory::kPage, GuestMemory::kAddressLimit,
                                              kProtRead | kProtWrite, "malloc-chunk");
            if (!at) return 0;
            next_ = *at + kChunk;
            chunk_cur_ = *at;
            chunk_end_ = *at + kChunk;
        }
        p = chunk_cur_;
        chunk_cur_ += cs;  // never reused before: already zero
    }
    blocks_[p] = {c, cs};
    live_bytes_ += cs;
    return p;
}

bool Heap::free(uint64_t p) {
    if (!p) return true;
    std::lock_guard lock(mutex_);
    auto it = blocks_.find(p);
    if (it == blocks_.end()) return false;
    const auto [c, size] = it->second;
    blocks_.erase(it);
    live_bytes_ -= size;
    if (c < 0) {
        mem_.unmap(p, size);
    } else {
        free_lists_[size_t(c)].push_back(p);
    }
    return true;
}

std::optional<uint64_t> Heap::usable_size(uint64_t p) {
    std::lock_guard lock(mutex_);
    auto it = blocks_.find(p);
    if (it == blocks_.end()) return std::nullopt;
    return it->second.second;
}

}  // namespace ipa
