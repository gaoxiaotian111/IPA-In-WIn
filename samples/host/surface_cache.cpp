// Exercise the actual IOSurface section helper, including host cache attributes.
// Build with surface_memory.cpp and the same GuestMemory dependencies as sparse_vm.
#include "guest_memory.h"
#include "surface_memory.h"

#ifndef _WIN32
#error The surface cache probe requires Windows.
#endif
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>
#include <emmintrin.h>
#include <cstdio>
#include <limits>
#include <memory>

#define CHECK(expr) do { if (!(expr)) { \
    std::fprintf(stderr, "surface cache line %d: %s\n", __LINE__, #expr); return 1; \
} } while (0)

static bool has_cache_mode(uint8_t* current, uint64_t size, bool write_combine) {
    const auto* end = current + size;
    while (current < end) {
        MEMORY_BASIC_INFORMATION info{};
        if (VirtualQuery(current, &info, sizeof(info)) != sizeof(info) ||
            info.State != MEM_COMMIT || info.Type != MEM_MAPPED ||
            (info.Protect & 0xff) != PAGE_READWRITE ||
            (info.Protect & (PAGE_WRITECOMBINE | PAGE_NOCACHE)) !=
                (write_combine ? PAGE_WRITECOMBINE : 0)) return false;
        auto* next = static_cast<uint8_t*>(info.BaseAddress) + info.RegionSize;
        if (next <= current) return false;
        current = next;
    }
    return true;
}

static bool has_cache_mode(const ipa::GuestMemory& memory, uint64_t address,
                           uint64_t size, bool write_combine) {
    return has_cache_mode(memory.ptr(address), size, write_combine);
}

static int check_mapping(ipa::GuestMemory& memory, uint64_t pixel_size, bool write_combine) {
    using namespace ipa;
    const uint64_t before = memory.mapped_bytes();
    SurfaceMemory surface;
    CHECK(map_surface_memory(memory, pixel_size, write_combine, surface));
    CHECK(surface.pixel_size == pixel_size && surface.address && surface.state && surface.client_state && surface.storage);
    CHECK(surface.mapped_size % GuestMemory::kSectionGranularity == 0);
    CHECK(surface.state_mapped_size == (write_combine ? GuestMemory::kSectionGranularity : 0));
    CHECK(surface.client_mapped_size == GuestMemory::kSectionGranularity);
    CHECK(memory.mapped_bytes() == before + surface.mapped_size + surface.state_mapped_size + surface.client_mapped_size);
    CHECK(memory.permits(surface.address, pixel_size, kProtRead | kProtWrite));
    CHECK(!memory.permits(surface.address, pixel_size, kProtExec));
    CHECK(has_cache_mode(memory, surface.address, surface.mapped_size, write_combine));
    CHECK(has_cache_mode(memory, surface.state,
                         write_combine ? surface.state_mapped_size : GuestMemory::kPage, false));
    CHECK(has_cache_mode(memory, surface.client_state, surface.client_mapped_size, false));
    CHECK(has_cache_mode(surface.storage->pixels, surface.mapped_size, write_combine));
    CHECK(has_cache_mode(surface.storage->state,
                         write_combine ? surface.state_mapped_size : GuestMemory::kPage, false));
    if (write_combine) {
        CHECK(surface.state + surface.state_mapped_size <= surface.address ||
              surface.address + surface.mapped_size <= surface.state);
    } else {
        CHECK(surface.state == surface.address + pixel_size);
        CHECK(surface.state + GuestMemory::kPage <= surface.address + surface.mapped_size);
    }

    volatile uint8_t* pixels = memory.ptr(surface.address);
    for (uint64_t i = 0; i < pixel_size; ++i) {
        CHECK(pixels[i] == 0);
        pixels[i] = uint8_t(i * 37 + 11);
    }
    // Drain WC writes before checking data or publishing synchronization state.
    _mm_mfence();
    for (uint64_t i = 0; i < pixel_size; ++i) CHECK(pixels[i] == uint8_t(i * 37 + 11));
    CHECK(memory.load<uint32_t>(surface.state) == 0);
    auto* counter = reinterpret_cast<volatile LONG*>(memory.ptr(surface.state));
    CHECK(InterlockedCompareExchange(counter, 17, 0) == 0);
    CHECK(InterlockedIncrement(counter) == 18);
    CHECK(memory.load<uint32_t>(surface.state) == 18);
    CHECK(memory.store<uint8_t>(surface.state + GuestMemory::kPage - 1, 93));
    CHECK(memory.load<uint8_t>(surface.state + GuestMemory::kPage - 1) == 93);
    CHECK(memory.store<uint32_t>(surface.client_state + 0x28, 0x12345678));
    CHECK(memory.load<uint32_t>(surface.client_state + 0x28) == 0x12345678);
    _mm_mfence();

    CHECK(unmap_surface_memory(memory, surface));
    CHECK(!memory.region_at(surface.address) && !memory.region_at(surface.state) && !memory.region_at(surface.client_state));
    CHECK(memory.mapped_bytes() == before);
    std::printf("surface cache: %s pixels=%llu mapped=%llu state-mapped=%llu, attributes/data/release passed\n",
                write_combine ? "write-combined" : "cached",
                static_cast<unsigned long long>(pixel_size),
                static_cast<unsigned long long>(surface.mapped_size),
                static_cast<unsigned long long>(surface.state_mapped_size));
    return 0;
}

static int shared_lifetime(bool write_combine) {
    using namespace ipa;
    constexpr uint64_t page = GuestMemory::kPage;
    auto source = std::make_unique<GuestMemory>();
    GuestMemory receiver;
    SurfaceMemory first, second;
    CHECK(map_surface_memory(*source, 5 * page, write_combine, first));
    auto storage = first.storage;
    CHECK(map_surface_memory(receiver, storage, second));
    CHECK(second.storage == storage && source->ptr(first.address) != receiver.ptr(second.address));
    CHECK(has_cache_mode(receiver, second.address, second.mapped_size, write_combine));
    CHECK(has_cache_mode(receiver, second.state, page, false));
    CHECK(has_cache_mode(receiver, second.client_state, second.client_mapped_size, false));
    for (uint64_t at = 0; at < 5 * page; at += page) {
        CHECK(source->store<uint8_t>(first.address + at, uint8_t(at / page + 19)));
    }
    _mm_mfence();
    for (uint64_t at = 0; at < 5 * page; at += page)
        CHECK(receiver.load<uint8_t>(second.address + at) == uint8_t(at / page + 19));
    CHECK(receiver.store<uint8_t>(second.address + 37, 0xa7));
    _mm_mfence();
    CHECK(source->load<uint8_t>(first.address + 37) == 0xa7 && storage->pixels[37] == 0xa7);
    CHECK(source->store<uint32_t>(first.state + 12, 31));
    CHECK(receiver.load<uint32_t>(second.state + 12) == 31);
    auto* shared_counter = reinterpret_cast<volatile LONG*>(storage->state + 12);
    CHECK(InterlockedIncrement(shared_counter) == 32);
    CHECK(source->load<uint32_t>(first.state + 12) == 32 && receiver.load<uint32_t>(second.state + 12) == 32);
    CHECK(source->store<uint32_t>(first.client_state + 0x28, 0x41));
    CHECK(receiver.load<uint32_t>(second.client_state + 0x28) == 0);
    CHECK(receiver.store<uint32_t>(second.client_state + 0x28, 0x73));
    CHECK(source->load<uint32_t>(first.client_state + 0x28) == 0x41);

    GuestMemory::VmPageCounts aliases;
    CHECK(source->count_vm_pages(aliases) && receiver.count_vm_pages(aliases));
    GuestMemory::add_cache_pages(aliases);
    // Five pixel pages and one global state page, plus each client's own
    // touched state page. The second pixel/global-state aliases add no pages.
    CHECK(aliases.active + aliases.wired == 8);
    uint64_t resident = 0, wired = 0;
    CHECK(GuestMemory::shared_object_residency(storage->pixel_object, 0, 5 * page, resident, wired));
    CHECK(resident == 5 * page && wired == 0);
    CHECK(source->wire_pages(first.address, page, true) == 0);
    CHECK(receiver.wire_pages(second.address, page, true) == 0);
    CHECK(GuestMemory::shared_object_residency(storage->pixel_object, 0, 5 * page, resident, wired));
    CHECK(wired == page);
    CHECK(unmap_surface_memory(*source, first));
    CHECK(source->mapped_bytes() == 0);
    CHECK(GuestMemory::shared_object_residency(storage->pixel_object, 0, 5 * page, resident, wired));
    CHECK(wired == page); // the receiver still wires the same physical page
    source.reset();
    CHECK(receiver.load<uint8_t>(second.address + 37) == 0xa7);
    CHECK(unmap_surface_memory(receiver, second));
    CHECK(receiver.mapped_bytes() == 0);
    first = {};
    second = {};
    CHECK(GuestMemory::shared_object_residency(storage->pixel_object, 0, 5 * page, resident, wired));
    CHECK(resident == 5 * page && wired == 0);
    GuestMemory::VmPageCounts retained;
    GuestMemory::add_cache_pages(retained);
    CHECK(retained.active == 6 && retained.wired == 0);

    // Only the export-like storage reference remains. Native state access
    // and a later import must work after both task mappings have disappeared.
    storage->pixels[37] = 0xb8;
    _mm_mfence();
    CHECK(InterlockedIncrement(shared_counter) == 33);
    GuestMemory later;
    SurfaceMemory third;
    CHECK(map_surface_memory(later, storage, third));
    CHECK(later.load<uint8_t>(third.address + 37) == 0xb8);
    CHECK(later.load<uint32_t>(third.state + 12) == 33);
    CHECK(later.load<uint32_t>(third.client_state + 0x28) == 0);
    CHECK(has_cache_mode(later, third.address, third.mapped_size, write_combine));
    CHECK(unmap_surface_memory(later, third));
    std::weak_ptr<SurfaceStorage> lifetime = storage;
    third = {};
    storage.reset();
    CHECK(lifetime.expired());
    GuestMemory::VmPageCounts released;
    GuestMemory::add_cache_pages(released);
    CHECK(released.active == 0 && released.wired == 0);
    std::printf("surface cache: %s shared pixels/state, private clients, physical dedup and export lifetime passed\n",
                write_combine ? "write-combined" : "cached");
    return 0;
}

int main() {
    using namespace ipa;
    GuestMemory memory;
    // Invalid requests must fail before any section is mapped and must not
    // change the caller's output, even when rounding would overflow uint64_t.
    const uint64_t invalid[] = {0, 1, std::numeric_limits<uint64_t>::max(),
        std::numeric_limits<uint64_t>::max() & ~(GuestMemory::kPage - 1),
        GuestMemory::kSectionEnd - GuestMemory::kSectionBase};
    for (bool write_combine : {false, true}) {
        for (const auto size : invalid) {
            SurfaceMemory output{11, 22, 33, 44, 55};
            CHECK(!map_surface_memory(memory, size, write_combine, output));
            CHECK(output.address == 11 && output.mapped_size == 22 && output.state == 33 &&
                  output.state_mapped_size == 44 && output.pixel_size == 55);
            CHECK(memory.mapped_bytes() == 0);
        }
        CHECK(check_mapping(memory, GuestMemory::kPage, write_combine) == 0);
        CHECK(check_mapping(memory, 5 * GuestMemory::kPage, write_combine) == 0);
        CHECK(shared_lifetime(write_combine) == 0);
    }
    std::puts("surface cache: invalid sizes leave output and guest mappings unchanged");
    return 0;
}
