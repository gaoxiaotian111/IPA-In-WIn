#pragma once
#include "../guest/shim/display_config.h"
#include "bundle.h"
#include <filesystem>

namespace ipa {
std::filesystem::path library_directory(const std::filesystem::path& runner);
IPADisplayConfig load_display_settings(const std::filesystem::path& runner, const std::filesystem::path& override_path,
                                       const PlistStringArrays& arrays, int& scene_orientation, double& window_scale);
}
