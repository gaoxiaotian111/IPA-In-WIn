#include "display_settings.h"
#include "display_profiles.h"
#include <algorithm>
#define BOOST_ALL_NO_LIB
#include <boost/json/src.hpp>
#include <boost/uuid/name_generator_sha1.hpp>
#include <boost/uuid/namespaces.hpp>
#include <boost/uuid/uuid_io.hpp>
#include <cstring>
#include <fstream>
#include <stdexcept>

namespace ipa {
namespace json = boost::json;

std::filesystem::path library_directory(const std::filesystem::path& runner) {
    auto directory = std::filesystem::absolute(runner).parent_path();
    const auto build_dir = std::filesystem::u8path(dev_build_dir);
    if (std::filesystem::exists(build_dir) && std::filesystem::equivalent(directory, build_dir))
        directory = std::filesystem::u8path(dev_library_dir);
    return directory;
}

IPADisplayConfig load_display_settings(const std::filesystem::path& runner, const std::filesystem::path& override_path,
                                       const PlistStringArrays& arrays, int& scene_orientation, double& window_scale) {
    auto path = override_path.empty() ? library_directory(runner) / "settings.json" : override_path;
    json::object settings;
    if (!override_path.empty() || std::filesystem::exists(path)) {
        std::ifstream in(path, std::ios::binary);
        if (!in) throw std::runtime_error("cannot open library display settings: " + path.string());
        const std::string bytes{std::istreambuf_iterator<char>(in), {}};
        settings = json::parse(bytes).as_object();
    }
    auto string_setting = [&](const char* name, const char* fallback) -> std::string {
        const auto* v = settings.if_contains(name);
        return v ? std::string(v->as_string()) : fallback;
    };
    auto int_setting = [&](const char* name, int fallback, int min, int max) -> uint32_t {
        const auto* v = settings.if_contains(name);
        auto n = v ? v->as_int64() : fallback;
        if (n < min || n > max) throw std::runtime_error(std::string("invalid display setting: ") + name);
        return uint32_t(n);
    };
    if (const auto* scale = settings.if_contains("window_scale")) {
        window_scale = scale->to_number<double>();
        if (!(window_scale >= 0.25 && window_scale <= 2.0)) throw std::runtime_error("invalid window_scale");
    }
    const auto catalog = json::parse(profile_catalog).as_object();
    const auto& profiles = catalog.at("profiles").as_object();
    auto key = string_setting("profile", "iphone13");
    const auto* entry = profiles.if_contains(key);
    if (!entry) throw std::runtime_error("unknown display profile: " + key);
    const auto& profile = entry->as_array();
    const auto orientation = string_setting("orientation", "portrait");
    if (orientation != "portrait" && orientation != "landscape") throw std::runtime_error("invalid display orientation");
    auto w = int_setting("width", 390, 240, 2048), h = int_setting("height", 844, 240, 2048);
    if (key != "custom") { w = uint32_t(profile[1].as_int64()); h = uint32_t(profile[2].as_int64()); }
    // UIApplication.h maps landscape right to 3 and landscape left to 4.
    // Prefer the configured axis when supported, then the app's first valid choice.
    scene_orientation = orientation == "landscape" ? 3 : 1;
    const std::string orientations = "UISupportedInterfaceOrientations";
    auto it = arrays.find(orientations + (key == "ipad" ? "~ipad" : "~iphone"));
    if (it == arrays.end()) it = arrays.find(orientations);
    if (it != arrays.end()) {
        int first = 0;
        for (const auto& value : it->second) {
            const std::string_view names[] = {"UIInterfaceOrientationPortrait", "UIInterfaceOrientationPortraitUpsideDown",
                                              "UIInterfaceOrientationLandscapeRight", "UIInterfaceOrientationLandscapeLeft"};
            auto found = std::find(std::begin(names), std::end(names), value);
            if (found == std::end(names)) continue;
            int candidate = int(found - std::begin(names)) + 1;
            if (!first) first = candidate;
            if ((candidate >= 3) == (orientation == "landscape")) { first = candidate; break; }
        }
        if (first) scene_orientation = first;
    }
    if ((scene_orientation >= 3 && w < h) || (scene_orientation <= 2 && w > h)) std::swap(w,h);
    IPADisplayConfig config{};
    config.width_points = w;
    config.height_points = h;
    config.scale = uint32_t(profile[3].as_int64());
    config.refresh_hz = int_setting("refresh_hz", 60, 24, 240);
    if (const auto* unlock = settings.if_contains("unlock_frame_rate")) config.unlock_frame_rate = unlock->as_bool();
    // One connected primary output, first configuration of this guest process.
    // 21D61 FBSDisplayConfiguration 0x1a0274b1c recognizes display id 1 as primary.
    const auto& output = catalog.at("primary").as_object();
    config.display_id = uint32_t(output.at("display_id").as_int64());
    const auto& output_name = output.at("name").as_string();
    if (output_name.size() >= sizeof config.name) throw std::runtime_error("display output name too long");
    std::memcpy(config.name, output_name.c_str(), output_name.size() + 1);
    config.configuration_seed = 1;
    config.user_interface_idiom = key == "ipad" ? 1 : 0;
    // libirecovery data/devices.txt: iPad14,3 / j617ap (11-inch M2);
    // iPhone16,2 / d84ap remains the existing phone identity.
    std::strcpy(config.product_type, key == "ipad" ? "iPad14,3" : "iPhone16,2");
    std::strcpy(config.hardware_model, key == "ipad" ? "J617AP" : "D84AP");
    auto name = std::string(profile[0].as_string());
    if (name.size() >= sizeof config.device_name) throw std::runtime_error("display profile name too long");
    std::memcpy(config.device_name, name.c_str(), name.size() + 1);
    // A stable virtual monitor identity for each profile, independent of window zoom.
    boost::uuids::name_generator_sha1 uuid(boost::uuids::ns::dns());
    auto id = boost::uuids::to_string(uuid("display." + key + ".ipaworkbench.local"));
    std::memcpy(config.unique_id, id.c_str(), id.size() + 1);
    return config;
}
} // namespace ipa
