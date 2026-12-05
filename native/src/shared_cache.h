// Maps an iOS dyld shared cache into the guest address space at its own
// (unslid) addresses and applies its slide info, so real Apple system
// libraries run as guest code ("route B").
//
// arm64e authenticated pointers are written as plain pointers: the JIT runs
// with pointer authentication disabled (native/dynarmic_ext/ipa_a64_ext.cpp).
#pragma once

#include <cstdint>
#include <optional>
#include <string>

#include "dyld_cache.h"
#include "code_signature.h"
#include "guest_memory.h"
#include "loader.h"

namespace ipa {

struct SharedCacheStats {
    uint64_t bytes = 0;
    uint64_t mappings = 0;
    uint64_t plain_pointers = 0;
    uint64_t auth_pointers = 0;
    uint32_t slide_info_version = 0;
    double ms = 0;
};

bool map_shared_cache(GuestMemory& mem, const DyldCache& cache, SharedCacheStats& stats, std::string& error,
                      SignaturePolicy policy);
// Read-only commpage at _COMM_PAGE_START_ADDRESS, as the kernel provides it.
bool map_commpage(GuestMemory& mem, std::string& error);

// Resolves imports against the cache's exports by install name
// (library "" = search libSystem's re-exports).
class SharedCacheSymbols : public SystemSymbols {
public:
    explicit SharedCacheSymbols(const DyldCache& cache) : cache_(cache) {}
    std::optional<uint64_t> lookup(const std::string& library, const std::string& symbol) override;

private:
    const DyldCache& cache_;
};

}  // namespace ipa
