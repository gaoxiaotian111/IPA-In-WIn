#pragma once
#include <filesystem>
#include <string>
namespace ipa {
// Existing persistent identifier namespace. Changing display/device class
// must not silently rotate a saved identifier (especially existing accounts).
inline constexpr char device_model[] = "iPhone16,2";
inline constexpr char device_udid_prefix[] = "00008130-";
std::string device_udid(const std::filesystem::path& state, bool renew = false);
}
