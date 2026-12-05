#pragma once

#include <cstdint>
#include <memory>

namespace ipa {

class GuestMemory;
struct SharedAnonymousObject;

// Storage belongs to the IOSurface, not its creating task or any one client.
// The native views and section handles remain valid while an exported port or
// client retains this object. Both cached and WC imports map the same bytes.
struct SurfaceStorage {
    std::shared_ptr<SharedAnonymousObject> pixel_object, state_object;
    uint8_t* pixels = nullptr;
    uint8_t* state = nullptr;
    uint64_t mapped_size = 0;
    uint64_t state_mapped_size = 0;
    uint64_t pixel_size = 0;
    bool write_combine = false;
};

struct SurfaceMemory {
    uint64_t address = 0;
    uint64_t mapped_size = 0;
    uint64_t state = 0;
    // Zero when the state page is part of the pixel mapping.
    uint64_t state_mapped_size = 0;
    uint64_t pixel_size = 0;
    // Each client receives independent, normally cached synchronization state.
    uint64_t client_state = 0;
    uint64_t client_mapped_size = 0;
    std::shared_ptr<SurfaceStorage> storage;
    std::shared_ptr<SharedAnonymousObject> client_object;
};

// pixel_size must already be rounded to GuestMemory::kPage. The output is
// assigned only after all views succeed; release a previous allocation before
// reusing it. Write-combined pixels always have a separately cached state page.
bool map_surface_memory(GuestMemory&, uint64_t pixel_size, bool write_combine, SurfaceMemory&);
bool map_surface_memory(GuestMemory&, const std::shared_ptr<SurfaceStorage>&, SurfaceMemory&);
bool unmap_surface_memory(GuestMemory&, const SurfaceMemory&);

} // namespace ipa
