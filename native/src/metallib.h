#pragma once
#include <cstdint>
#include <functional>
#include <span>
#include <string>
#include <vector>

namespace ipa {
// Directory of a precompiled Metal library. Reading it touches no bitcode.
struct MetalLibraryFunction {
    std::string name;
    unsigned type = 0;      // MTLFunctionType: 1 vertex, 2 fragment, 3 kernel
    uint64_t offset = 0, size = 0; // LLVM bitcode, from the start of the file
    uint64_t limit = 0;     // end of the bitcode section
    uint8_t hash[32]{};     // SHA-256 of the bitcode, written by Apple's linker
};
// Throws std::runtime_error when the data is not a complete library.
std::vector<MetalLibraryFunction> read_metal_library(std::span<const uint8_t> file);
using MetalLibraryReader = std::function<bool(uint64_t, std::span<uint8_t>)>;
// Leaves the size of a function at 0 when only its bitcode wrapper has it. A
// library can have 100000 functions, so the caller asks when it needs one.
std::vector<MetalLibraryFunction> read_metal_library(uint64_t size, const MetalLibraryReader&);
uint64_t metal_function_size(const MetalLibraryFunction&, const MetalLibraryReader&);
} // namespace ipa
