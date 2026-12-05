// ipa-runner: translated code shared by every guest thread of one process and
// kept on disk between launches. Installed into dynarmic's
// interface/A64 directory by scripts/patch_dynarmic.py.
//
// Emitted blocks hold no pointer to a particular Jit: everything thread
// specific is reached through the JitState register (r15). A block is compiled
// once, by whichever thread needs it first.
#pragma once

#include <cstddef>
#include <cstdint>
#include <filesystem>
#include <memory>

namespace Dynarmic::A64 {

struct UserConfig;
class SharedCode;

/// `conf` supplies the code generation options and the translation buffer size.
/// Its callbacks, processor_id and TPIDR pointers are not used: each Jit
/// constructed with UserConfig::shared_code brings its own.
std::shared_ptr<SharedCode> CreateSharedCode(const UserConfig& conf);

/// The guest code in [start, start + length) is being replaced or removed.
/// Blocks already running on other threads finish; later entries look the
/// address up again.
void InvalidateSharedCode(SharedCode& code, std::uint64_t start, std::uint64_t length);

struct SharedCodeStatistics {
    std::size_t translated = 0;  // blocks compiled by this process
    std::size_t loaded = 0;      // blocks read from the file
    std::size_t reused = 0;      // loaded blocks whose guest code matched when first entered
    std::size_t rejected = 0;    // loaded blocks whose guest code differed
    std::size_t code_bytes = 0;
};
SharedCodeStatistics GetSharedCodeStatistics(const SharedCode& code);

/// Reads translations written by SaveSharedCode. `identity` must identify the
/// host executable. A loaded block is entered only after its guest
/// instructions were compared with the current guest memory. Call before any
/// Jit runs. Returns false when there was nothing usable.
bool LoadSharedCode(SharedCode& code, const std::filesystem::path& file, std::uint64_t identity);

/// Appends everything translated since the previous load or save.
bool SaveSharedCode(SharedCode& code, const std::filesystem::path& file, std::uint64_t identity);

}  // namespace Dynarmic::A64
