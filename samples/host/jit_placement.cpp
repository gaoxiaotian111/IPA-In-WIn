// XNU-10002.81.5 vm_map.c::vm_map_random_address_for_size treats the whole
// shared-region submap as occupied, including holes between its child entries.
// Test the allocator directly, without mapping a fake shared-region entry that
// would hide a missing exclusion in GuestMemory::map_jit.
// Build with guest_memory.cpp/file_page.cpp and psapi/onecore, like sparse_vm.
#include "guest_memory.h"
#include <cstdio>

#define CHECK(expr) do { if (!(expr)) { \
    std::fprintf(stderr, "failed at line %d: %s\n", __LINE__, #expr); return 1; \
} } while (0)

using ipa::GuestMemory;
constexpr uint64_t page = GuestMemory::kPage;
constexpr uint64_t shared_start = GuestMemory::kCacheBase;
constexpr uint64_t shared_end = GuestMemory::kCacheEnd;
// map_jit is the mmap helper: it translates Mach KERN_NO_SPACE to BSD ENOMEM.
constexpr int no_space = 12;
constexpr uint64_t untouched_address = UINT64_MAX;

static int verify_mapping(GuestMemory& memory, uint64_t address, uint64_t size,
                          uint64_t low, uint64_t limit) {
    CHECK(!(address % page) && address >= low && address <= limit - size);
    CHECK(address + size <= shared_start || address >= shared_end);
    CHECK(memory.regions(shared_start, shared_end).empty());
    const auto region = memory.region_at(address);
    CHECK(region && region->start == address && region->size == size);
    CHECK(region->tag == "mmap:jit" && region->prot == 7 && region->max_prot == 7);
    CHECK(region->alias == 64 && region->sparse && region->anonymous_section);
    CHECK(memory.store<uint8_t>(address, 17) && memory.store<uint8_t>(address + size - 1, 29));
    CHECK(memory.load<uint8_t>(address) == 17 && memory.load<uint8_t>(address + size - 1) == 29);
    CHECK(memory.permits(address, size, ipa::kProtRead | ipa::kProtWrite | ipa::kProtExec));
    return 0;
}

static int valid_window(const char* label, uint64_t low, uint64_t limit) {
    GuestMemory memory;
    constexpr uint64_t size = 4 * page;
    uint64_t address = untouched_address;
    CHECK(memory.map_jit(size, low, limit, 7, 64, address) == 0);
    CHECK(verify_mapping(memory, address, size, low, limit) == 0);
    CHECK(memory.unmap(address, size) && memory.mapped_bytes() == 0);
    std::printf("JIT placement: %s valid, no shared-region overlap\n", label);
    return 0;
}

static int invalid_window(const char* label, uint64_t low, uint64_t limit, uint64_t size) {
    GuestMemory memory;
    uint64_t address = untouched_address;
    const int error = memory.map_jit(size, low, limit, 7, 64, address);
    std::printf("JIT placement: %s errno=%d\n", label, error);
    std::fflush(stdout);
    CHECK(error == no_space && address == untouched_address);
    CHECK(memory.mapped_bytes() == 0 && memory.regions(shared_start, shared_end).empty());
    // A failed candidate window must not consume the one allowed JIT mapping.
    constexpr uint64_t retry_low = shared_end + 16 * page;
    constexpr uint64_t retry_limit = shared_end + 32 * page;
    constexpr uint64_t retry_size = 4 * page;
    CHECK(memory.map_jit(retry_size, retry_low, retry_limit, 7, 64, address) == 0);
    CHECK(verify_mapping(memory, address, retry_size, retry_low, retry_limit) == 0);
    CHECK(memory.unmap(address, retry_size) && memory.mapped_bytes() == 0);
    return 0;
}

static int crossing_window() {
    GuestMemory memory;
    constexpr uint64_t low = shared_start - 4 * page;
    constexpr uint64_t limit = shared_end + 4 * page;
    constexpr uint64_t size = 2 * page;
    uint64_t address = untouched_address;
    const int error = memory.map_jit(size, low, limit, 7, 64, address);
    // XNU tries at most 1000 random candidates and has no linear fallback.
    // A tiny valid island is not guaranteed to be selected. Either an actual
    // legal allocation or ENOMEM with no partial state is a correct result.
    CHECK(error == 0 || error == no_space);
    if (!error) {
        CHECK(verify_mapping(memory, address, size, low, limit) == 0);
        CHECK(memory.unmap(address, size));
    } else {
        CHECK(address == untouched_address && memory.mapped_bytes() == 0);
        CHECK(memory.regions(shared_start, shared_end).empty());
        constexpr uint64_t retry_low = shared_end + 16 * page;
        constexpr uint64_t retry_limit = shared_end + 32 * page;
        CHECK(memory.map_jit(size, retry_low, retry_limit, 7, 64, address) == 0);
        CHECK(verify_mapping(memory, address, size, retry_low, retry_limit) == 0);
        CHECK(memory.unmap(address, size));
    }
    CHECK(memory.mapped_bytes() == 0);
    std::puts("JIT placement: crossing window returned a legal address or unchanged ENOMEM");
    return 0;
}

static int occupied_window() {
    GuestMemory memory;
    constexpr uint64_t low = shared_end + 48 * page;
    constexpr uint64_t span = 8 * page;
    constexpr uint64_t size = 2 * page;
    // This ordinary allocation occupies only the allowed test window. The
    // shared region itself remains absent from the sample's region table.
    CHECK(memory.map(low, span, ipa::kProtNone, "jit-placement-blocker"));
    uint64_t address = untouched_address;
    CHECK(memory.map_jit(size, low, low + span, 7, 64, address) == no_space);
    CHECK(address == untouched_address && memory.mapped_bytes() == span);
    CHECK(memory.regions(shared_start, shared_end).empty());
    CHECK(memory.unmap(low, span));
    CHECK(memory.map_jit(size, low, low + span, 7, 64, address) == 0);
    CHECK(verify_mapping(memory, address, size, low, low + span) == 0);
    CHECK(memory.unmap(address, size) && memory.mapped_bytes() == 0);
    std::puts("JIT placement: occupied window rejected without consuming the JIT allowance");
    return 0;
}

int main() {
    CHECK(invalid_window("shared-only", shared_start + page, shared_end - page, 4 * page) == 0);
    // Every candidate starts below or at the shared boundary and overlaps it.
    CHECK(invalid_window("straddles-lower-boundary", shared_start - page,
                         shared_start + 2 * page, 2 * page) == 0);
    // Both outside islands are shorter than one complete allocation.
    CHECK(invalid_window("outside-islands-too-small", shared_start - page,
                         shared_end + page, 2 * page) == 0);
    CHECK(valid_window("below", shared_start - 16 * page, shared_start) == 0);
    CHECK(valid_window("above", shared_end, shared_end + 16 * page) == 0);
    CHECK(crossing_window() == 0);
    CHECK(occupied_window() == 0);
    std::puts("JIT placement excludes the complete shared region; valid windows and failures preserve state");
    return 0;
}
