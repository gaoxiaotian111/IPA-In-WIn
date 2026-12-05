// dyld-equivalent: maps bundle images into guest memory, applies rebase /
// bind opcodes and chained fixups, and resolves imports against embedded
// images first, then against the host-provided system symbols.
#pragma once

#include <cstdint>
#include <deque>
#include <functional>
#include <map>
#include <memory>
#include <optional>
#include <string>
#include <unordered_map>
#include <vector>

#include "bundle.h"
#include "guest_memory.h"
#include "layout.h"
#include "macho.h"

namespace ipa {

// Supplies addresses for symbols of libraries that are not in the bundle
// (system frameworks). Returning nullopt means "not provided".
class SystemSymbols {
public:
    virtual ~SystemSymbols() = default;
    virtual std::optional<uint64_t> lookup(const std::string& library, const std::string& symbol) = 0;
};

struct FixupStats {
    uint64_t rebases = 0;           // opcode rebases
    uint64_t binds = 0;             // non-lazy opcode binds
    uint64_t lazy_binds = 0;
    uint64_t weak_binds = 0;
    uint64_t chained_rebases = 0;
    uint64_t chained_binds = 0;
    uint64_t bound_to_bundle = 0;   // resolved to an embedded image
    uint64_t bound_to_system = 0;   // resolved to a host system symbol
    uint64_t missing_strong = 0;    // pointed at a fault trap
    uint64_t missing_weak = 0;      // left NULL
};

struct LoadedImage {
    std::string path;          // path inside the bundle
    std::string install_name;
    std::vector<uint8_t> bytes;
    std::optional<macho::Image> mach;
    uint64_t base = 0;         // address of the mach header
    int64_t slide = 0;
    uint64_t vm_start = 0, vm_end = 0;  // mapped span (slid), page aligned
    std::vector<int> deps;     // per dylib ordinal-1: image index, -1 = system
    std::unordered_map<std::string, macho::ExportInfo> exports;
    FixupStats stats;
    std::vector<uint64_t> initializers;  // C/C++ initializer addresses, in order
    std::string state = "pending";        // pending|mapped|fixed|failed
    std::string error;
    double fixup_ms = 0;
};

// Unknown strong imports point into a no-access trap area. Any load, store
// or jump there faults, and the faulting address names the symbol.
class MissingSymbolTraps {
public:
    static constexpr uint64_t kBase = 0x7000000000;
    static constexpr uint64_t kSize = 0x100000000;  // 4 GiB, never mapped
    static constexpr uint64_t kStride = 16;
    uint64_t address_for(const std::string& library, const std::string& symbol);
    std::optional<std::string> name_at(uint64_t addr) const;
    size_t count() const { return names_.size(); }
    const std::vector<std::string>& names() const { return names_; }

private:
    std::unordered_map<std::string, uint64_t> by_name_;
    std::vector<std::string> names_;
};

class Loader {
public:
    Loader(GuestMemory& mem, Bundle& bundle, SystemSymbols& system)
        : mem_(mem), bundle_(bundle), system_(system) {}

    // Loads the main executable named by Info.plist CFBundleExecutable and
    // every embedded dependency it reaches. Returns false on fatal error.
    bool load_main(std::string& error);
    // Loads a bundle-relative Mach-O (used by NSBundle -load / dlopen).
    std::optional<int> load_path(const std::string& bundle_path, std::string& error);

    // deque: LoadedImage::mach keeps a pointer to LoadedImage::bytes, so
    // images must not move when more are appended.
    std::deque<LoadedImage>& images() { return images_; }
    const MissingSymbolTraps& traps() const { return traps_; }
    // Images in initializer order (dependencies before dependents).
    const std::vector<int>& init_order() const { return init_order_; }
    std::map<std::string, std::string> info_plist;
    std::string executable;

    // Address of an exported symbol in an embedded image (after load).
    std::optional<uint64_t> find_export(int image, const std::string& name, int depth = 0);
    // Which image contains a guest address.
    std::optional<int> image_at(uint64_t addr) const;
    // Entry point of the main executable (LC_MAIN), if any.
    std::optional<uint64_t> main_entry() const;

private:
    std::optional<int> load_recursive(const std::string& path, std::string& error, int depth);
    bool map_image(LoadedImage& img, bool is_main, std::string& error);
    bool fixup_image(int index, std::string& error);
    bool apply_rebase_opcodes(int index, std::string& error);
    bool apply_bind_opcodes(int index, macho::Range range, int kind, std::string& error);
    bool apply_chained_fixups(int index, std::string& error);
    void index_exports(LoadedImage& img);
    void collect_initializers(LoadedImage& img);
    void finalize_protection(LoadedImage& img);
    void compute_init_order();
    std::optional<std::string> resolve_dylib_path(const LoadedImage& from, const std::string& install);
    enum class Origin { Bundle, System, MissingWeak, MissingStrong };
    struct Resolved {
        uint64_t address = 0;
        Origin origin = Origin::MissingStrong;
    };
    // Resolves an import by two-level ordinal; address is 0 if weak and
    // missing, a trap address if strong and missing.
    Resolved resolve_import(int index, int64_t ordinal, const std::string& name, bool weak);
    // Weak-definition coalescing: first non-weak definition in load order,
    // else the first weak one, else a system symbol.
    std::optional<Resolved> resolve_weak_coalesced(const std::string& name);
    static void count(FixupStats& s, Origin o);
    // Pointer store into an image that is still writable during fixups.
    bool store_ptr(LoadedImage& img, uint64_t addr, uint64_t value);
    std::optional<uint64_t> load_ptr(LoadedImage& img, uint64_t addr);

    GuestMemory& mem_;
    Bundle& bundle_;
    SystemSymbols& system_;
    std::deque<LoadedImage> images_;
    std::map<std::string, int> by_path_;
    std::vector<int> init_order_;
    MissingSymbolTraps traps_;
    uint64_t next_dylib_base_ = layout::kDylibBase;
};

}  // namespace ipa
