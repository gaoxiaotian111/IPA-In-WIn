#pragma once
#include <array>
#include <cstddef>
#include <cstdint>
#include <memory>
#include <string>
#include <vector>

namespace ipa {
class Cpu;
class GuestMemory;
struct Port;
struct SurfaceObject;
struct IpcDomain;
// xnu mach/task_info.h rev3, uncompressed slots for each VM_LEDGER_TAG.
struct SurfaceLedger {
    std::array<int64_t, 6> nonvolatile{}, other{};
    uint64_t mapped_pixel_bytes = 0, footprint_bytes = 0;
};
bool surface_ledger(const IpcDomain&, uint32_t pid, SurfaceLedger&);
void change_surface_use(SurfaceObject&, unsigned category, bool add);
bool close_surface_connection(GuestMemory&, Port&);
uint32_t import_surface(Cpu&, Port&, const std::shared_ptr<SurfaceObject>&,
                        std::array<uint8_t, 0xa68>& output);
constexpr size_t surface_reply_size = 0xa68;
uint32_t create_surface(Cpu&, Port&, IpcDomain&, const std::vector<uint8_t>& request,
                        std::array<uint8_t, surface_reply_size>& output, std::string& missing);
uint32_t surface_trap(Cpu&, Port&, std::string& missing);
uint32_t change_surface_value(Cpu&, Port&, const std::vector<uint8_t>& request,
                           uint32_t& generation, std::string& missing);
uint32_t copy_surface_values(Cpu&, Port&, const std::vector<uint8_t>& request,
                             std::vector<uint8_t>& inband, uint64_t& out_size, std::string& missing);
}
