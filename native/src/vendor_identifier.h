#pragma once
#include <array>
#include <cstdint>
#include <filesystem>
#include <string>

namespace ipa {
std::array<uint8_t, 16> vendor_identifier(const std::filesystem::path& state, const std::string& bundle);
}
