// Kernel exec preparation for route B. No dylib binding or initializers here.
#pragma once
#include <cstdint>
#include <string>
#include <vector>

namespace ipa {
struct Process;
class GuestThread;
struct ExecImage {
    uint64_t header = 0, entry = 0, stack = 0, dyld_header = 0;
    std::string executable;
};
struct ExecInput {
    std::string guest_path; // explicit vnode path for an unbundled Mach-O
    std::vector<std::string> environment;
    std::vector<std::string> insert_libraries; // bundle-relative paths, loaded by the original dyld
    std::vector<std::string> mach_services; // host job's ordinary MachServices entries
    std::string static_trust_cache;
    std::string cryptex_trust_cache;
};
bool prepare_exec(Process&, GuestThread&, const std::string& path, const std::string& bootstrap,
                  const ExecInput&, const std::vector<std::string>& args, ExecImage&, std::string& error);
}
