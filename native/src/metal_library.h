#pragma once
#include <cstdint>
#include <filesystem>
#include <mutex>

namespace ipa {
class MetalGraphics;
class GuestMemory;
class KernelFiles;
// Host cache shared by every app and virtual device: host-cache/shaders beside the runner, .build/host-cache/shaders in the workspace.
std::filesystem::path shader_cache_directory();
// Called with the process Metal mutex held through `metal_lock`; released while compiling.
uint64_t compile_metal_library(MetalGraphics&, GuestMemory&, uint64_t request, std::unique_lock<std::mutex>& metal_lock);

// Precompiled libraries (metal_air.cpp). Opening reads only the directory. Each
// function is translated when a pipeline first needs it and kept in the host cache.
uint64_t open_metal_library(MetalGraphics&, GuestMemory&, uint64_t address, uint64_t size); // 0: not a library
uint64_t open_metal_library_file(MetalGraphics&, KernelFiles&, int fd);
uint64_t stitch_metal_library(MetalGraphics&, GuestMemory&, uint64_t address, uint64_t size);
uint64_t find_metal_function(MetalGraphics&, GuestMemory&, uint64_t library, uint64_t name); // MTLFunctionType << 32 | index + 1
uint64_t metal_function_name(MetalGraphics&, GuestMemory&, uint64_t library, uint64_t index, uint64_t buffer); // length, 0 at the end
uint64_t translate_metal_function(MetalGraphics&, GuestMemory&, uint64_t request, std::unique_lock<std::mutex>& metal_lock);
}
