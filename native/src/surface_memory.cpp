#include "surface_memory.h"
#include "guest_memory.h"

#ifdef _WIN32
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>
#include <limits>
#include <memory>

namespace ipa {
namespace {

bool round_section(uint64_t size, uint64_t& rounded) {
    constexpr uint64_t mask = GuestMemory::kSectionGranularity - 1;
    if (size > std::numeric_limits<uint64_t>::max() - mask) return false;
    rounded = (size + mask) & ~mask;
    return rounded != 0;
}

std::shared_ptr<SharedAnonymousObject> create_storage(uint64_t size, bool write_combine, bool native_view) {
    // Microsoft CreateFileMappingW: shared WC pages use SEC_WRITECOMBINE,
    // with an explicit SEC_COMMIT/SEC_RESERVE. PAGE_WRITECOMBINE is for
    // VirtualAlloc private memory, not the MapViewOfFile3 protection argument.
    const DWORD protection = PAGE_READWRITE | SEC_COMMIT |
                             (write_combine ? SEC_WRITECOMBINE : 0);
    std::shared_ptr<void> section(CreateFileMappingW(
        INVALID_HANDLE_VALUE, nullptr, protection, DWORD(size >> 32), DWORD(size), nullptr), CloseHandle);
    if (!section) return {};
    std::shared_ptr<void> view;
    if (native_view) {
        view = std::shared_ptr<void>(MapViewOfFile(section.get(), FILE_MAP_READ | FILE_MAP_WRITE, 0, 0, SIZE_T(size)),
                                    [](void* p) { if (p) UnmapViewOfFile(p); });
        if (!view) return {};
    }
    return GuestMemory::shared_anonymous_object(std::move(section), std::move(view), native_view ? size : 0);
}

bool matches_view(const GuestMemory& memory, uint64_t address, uint64_t size,
                  const std::shared_ptr<SharedAnonymousObject>& object = {}) {
    const auto region = memory.region_at(address);
    return region && region->start == address && region->size == size &&
           (!object || region->anonymous_object == object);
}

} // namespace

bool map_surface_memory(GuestMemory& memory, uint64_t pixel_size, bool write_combine,
                        SurfaceMemory& output) {
    constexpr uint64_t capacity = GuestMemory::kSectionEnd - GuestMemory::kSectionBase;
    if (!pixel_size || pixel_size % GuestMemory::kPage) return false;

    uint64_t mapped_size = 0;
    const uint64_t state_size = write_combine ? GuestMemory::kSectionGranularity : 0;
    constexpr uint64_t client_size = GuestMemory::kSectionGranularity;
    if (write_combine) {
        if (!round_section(pixel_size, mapped_size) || mapped_size > capacity - state_size - client_size)
            return false;
    } else {
        if (pixel_size > std::numeric_limits<uint64_t>::max() - GuestMemory::kPage ||
            !round_section(pixel_size + GuestMemory::kPage, mapped_size) || mapped_size > capacity - client_size)
            return false;
    }

    try {
        auto storage = std::make_shared<SurfaceStorage>();
        storage->mapped_size = mapped_size;
        storage->state_mapped_size = state_size;
        storage->pixel_size = pixel_size;
        storage->write_combine = write_combine;
        storage->pixel_object = create_storage(mapped_size, write_combine, true);
        if (!storage->pixel_object) return false;
        storage->pixels = static_cast<uint8_t*>(storage->pixel_object->host_view.get());
        if (write_combine) {
            storage->state_object = create_storage(state_size, false, true);
            if (!storage->state_object) return false;
            storage->state = static_cast<uint8_t*>(storage->state_object->host_view.get());
        } else {
            storage->state_object = storage->pixel_object;
            storage->state = storage->pixels + pixel_size;
        }
        return map_surface_memory(memory, storage, output);
    } catch (const std::bad_alloc&) {
        return false;
    }
}

bool map_surface_memory(GuestMemory& memory, const std::shared_ptr<SurfaceStorage>& storage,
                        SurfaceMemory& output) {
    constexpr uint64_t granularity = GuestMemory::kSectionGranularity;
    if (!storage || !storage->pixel_object || !storage->state_object || !storage->pixels || !storage->state ||
        !storage->pixel_size || storage->pixel_size % GuestMemory::kPage ||
        !storage->mapped_size || storage->mapped_size % granularity ||
        storage->pixel_size > storage->mapped_size) return false;
    if (storage->write_combine) {
        if (storage->state_mapped_size != granularity || storage->pixel_object == storage->state_object) return false;
    } else if (storage->state_mapped_size || storage->pixel_object != storage->state_object ||
               storage->mapped_size - storage->pixel_size < GuestMemory::kPage ||
               storage->state != storage->pixels + storage->pixel_size) return false;
    // IOSurface state contains CPU synchronization counters. Keep it out of
    // WC memory: Microsoft documents that Interlocked operations on WC pages
    // can raise EXCEPTION_ILLEGAL_INSTRUCTION.
    SurfaceMemory result;
    result.mapped_size = storage->mapped_size;
    result.state_mapped_size = storage->state_mapped_size;
    result.pixel_size = storage->pixel_size;
    result.client_mapped_size = granularity;
    result.storage = storage;
    try {
        const auto pixels = memory.map_section(storage->pixel_object->section.get(), storage->mapped_size,
            storage->write_combine ? "iosurface:wc" : "iosurface", storage->pixel_object);
        if (!pixels) return false;
        result.address = *pixels;
        result.state = result.address + result.pixel_size;
        if (result.state_mapped_size) {
            const auto state = memory.map_section(storage->state_object->section.get(), result.state_mapped_size,
                "iosurface:state", storage->state_object);
            if (!state) {
                memory.unmap_section(result.address, result.mapped_size);
                return false;
            }
            result.state = *state;
        }
        auto client = create_storage(granularity, false, false);
        const auto client_state = client ? memory.map_section(client->section.get(), granularity,
            "iosurface:client", client) : std::optional<uint64_t>{};
        if (!client_state) {
            if (result.state_mapped_size) memory.unmap_section(result.state, result.state_mapped_size);
            memory.unmap_section(result.address, result.mapped_size);
            return false;
        }
        result.client_state = *client_state;
        result.client_object = std::move(client);
        output = std::move(result);
        return true;
    } catch (const std::bad_alloc&) {
        if (result.client_state) memory.unmap_section(result.client_state, result.client_mapped_size);
        if (result.state_mapped_size && result.state && result.state != result.address + result.pixel_size)
            memory.unmap_section(result.state, result.state_mapped_size);
        if (result.address) memory.unmap_section(result.address, result.mapped_size);
        return false;
    }
}

bool unmap_surface_memory(GuestMemory& memory, const SurfaceMemory& surface) {
    if (!surface.address || !surface.state || !surface.pixel_size ||
        surface.pixel_size > surface.mapped_size ||
        !surface.storage || !surface.client_object || !surface.client_state ||
        surface.client_mapped_size != GuestMemory::kSectionGranularity ||
        !matches_view(memory, surface.address, surface.mapped_size, surface.storage->pixel_object) ||
        !matches_view(memory, surface.client_state, surface.client_mapped_size, surface.client_object)) return false;
    if (surface.state_mapped_size) {
        if (!matches_view(memory, surface.state, surface.state_mapped_size, surface.storage->state_object)) return false;
    } else if (surface.state != surface.address + surface.pixel_size ||
               surface.mapped_size - surface.pixel_size < GuestMemory::kPage) {
        return false;
    }

    // Validate all views before changing any. Still attempt every release
    // if an OS unmap fails, rather than abandoning the other owned mapping.
    bool success = true;
    if (!memory.unmap_section(surface.client_state, surface.client_mapped_size)) success = false;
    if (surface.state_mapped_size && !memory.unmap_section(surface.state, surface.state_mapped_size))
        success = false;
    if (!memory.unmap_section(surface.address, surface.mapped_size)) success = false;
    return success;
}

} // namespace ipa
#else
namespace ipa {
bool map_surface_memory(GuestMemory&, uint64_t, bool, SurfaceMemory&) { return false; }
bool map_surface_memory(GuestMemory&, const std::shared_ptr<SurfaceStorage>&, SurfaceMemory&) { return false; }
bool unmap_surface_memory(GuestMemory&, const SurfaceMemory&) { return false; }
}
#endif
