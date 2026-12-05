#pragma once
#include <cstdint>
#include <map>
#include <optional>
#include <span>
#include <string>
#include <variant>
#include <vector>

namespace ipa {
// Index from the sealed device's /System/Library/xpc/launchd.plist.
struct LaunchdServiceBundle {
    std::string identifier, executable;
    std::map<std::string, std::variant<std::string, bool>> configuration;
    bool supported = false;
    bool system = false;
    std::string role_account;
    bool multiple_instances = false;
};
using LaunchdLibraryTree = std::map<std::string, std::vector<LaunchdServiceBundle>>;
std::optional<LaunchdLibraryTree> read_launchd_library_tree(std::span<const uint8_t> plist);
struct Process;
using LaunchdSearchPaths = std::map<std::string, uint64_t>;
std::string discover_launchd_services(Process&, const LaunchdSearchPaths&, std::optional<LaunchdLibraryTree>&,
                                      std::map<std::string, LaunchdServiceBundle>& local,
                                      std::map<std::string, LaunchdServiceBundle>& system, std::map<std::string, int64_t>&);
// launchd's per-process XPC domain, populated by libxpc routine 802.
struct LaunchdProcessDomain {
    uint64_t type = 0, handle = 0;
    std::string origin;
    LaunchdSearchPaths paths;
    std::map<std::string, std::string> environment;
    bool has_paths = false;
    static std::optional<LaunchdProcessDomain> decode(std::span<const uint8_t> dictionary, bool initialization);
};
// Inline version-5 XPC objects retained by launchd service routine 710.
// The dictionary bytes include their size and count, so 711 can return them
// without changing values, strings or nested objects.
struct LaunchdBootstrapRequest {
    uint64_t type = 0, handle = 0;
    std::string name;
    bool self = false;
    std::vector<uint8_t> bootstrap;
    static std::optional<LaunchdBootstrapRequest> decode(std::span<const uint8_t>, std::string& error);
};
struct LaunchdSignalRequest {
    uint64_t type = 0, handle = 0;
    int64_t signal = 0;
    std::string name;
    bool has_name = false;
    static std::optional<LaunchdSignalRequest> decode(std::span<const uint8_t>, std::string& error);
};
}
