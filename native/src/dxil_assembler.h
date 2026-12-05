#pragma once
#include <cstdint>
#include <filesystem>
#include <string>
#include <vector>

namespace ipa {
// Assembles LLVM text to a DXIL container, then validates and signs it.
// Thread safe. Throws std::runtime_error with the validator's message.
std::vector<uint8_t> assemble_dxil(const std::string& text);
// dxcompiler.dll in use, part of the key of cached shaders.
std::filesystem::path dxil_compiler();
} // namespace ipa
