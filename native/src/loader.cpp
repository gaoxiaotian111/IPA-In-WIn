#include "loader.h"

#include <algorithm>
#include <chrono>
#include <cstring>
#include <functional>
#include <set>

namespace ipa {

namespace {

// dyld opcode constants (mach-o/loader.h).
enum : uint8_t {
    REBASE_TYPE_POINTER = 1,
    REBASE_OPCODE_MASK = 0xF0,
    REBASE_IMMEDIATE_MASK = 0x0F,
    REBASE_OPCODE_DONE = 0x00,
    REBASE_OPCODE_SET_TYPE_IMM = 0x10,
    REBASE_OPCODE_SET_SEGMENT_AND_OFFSET_ULEB = 0x20,
    REBASE_OPCODE_ADD_ADDR_ULEB = 0x30,
    REBASE_OPCODE_ADD_ADDR_IMM_SCALED = 0x40,
    REBASE_OPCODE_DO_REBASE_IMM_TIMES = 0x50,
    REBASE_OPCODE_DO_REBASE_ULEB_TIMES = 0x60,
    REBASE_OPCODE_DO_REBASE_ADD_ADDR_ULEB = 0x70,
    REBASE_OPCODE_DO_REBASE_ULEB_TIMES_SKIPPING_ULEB = 0x80,

    BIND_TYPE_POINTER = 1,
    BIND_SYMBOL_FLAGS_WEAK_IMPORT = 0x1,
    BIND_SYMBOL_FLAGS_NON_WEAK_DEFINITION = 0x8,
    BIND_OPCODE_MASK = 0xF0,
    BIND_IMMEDIATE_MASK = 0x0F,
    BIND_OPCODE_DONE = 0x00,
    BIND_OPCODE_SET_DYLIB_ORDINAL_IMM = 0x10,
    BIND_OPCODE_SET_DYLIB_ORDINAL_ULEB = 0x20,
    BIND_OPCODE_SET_DYLIB_SPECIAL_IMM = 0x30,
    BIND_OPCODE_SET_SYMBOL_TRAILING_FLAGS_IMM = 0x40,
    BIND_OPCODE_SET_TYPE_IMM = 0x50,
    BIND_OPCODE_SET_ADDEND_SLEB = 0x60,
    BIND_OPCODE_SET_SEGMENT_AND_OFFSET_ULEB = 0x70,
    BIND_OPCODE_ADD_ADDR_ULEB = 0x80,
    BIND_OPCODE_DO_BIND = 0x90,
    BIND_OPCODE_DO_BIND_ADD_ADDR_ULEB = 0xA0,
    BIND_OPCODE_DO_BIND_ADD_ADDR_IMM_SCALED = 0xB0,
    BIND_OPCODE_DO_BIND_ULEB_TIMES_SKIPPING_ULEB = 0xC0,
    BIND_OPCODE_THREADED = 0xD0,
};

constexpr uint32_t SG_READ_ONLY = 0x10;

enum BindKind { kBindNormal = 0, kBindLazy = 1, kBindWeak = 2 };

// Chained fixup pointer formats (mach-o/fixup-chains.h).
enum : uint16_t {
    DYLD_CHAINED_PTR_ARM64E = 1,
    DYLD_CHAINED_PTR_64 = 2,
    DYLD_CHAINED_PTR_64_OFFSET = 6,
    DYLD_CHAINED_PTR_ARM64E_USERLAND = 9,
    DYLD_CHAINED_PTR_ARM64E_USERLAND24 = 12,
};
constexpr uint16_t DYLD_CHAINED_PTR_START_NONE = 0xFFFF;
constexpr uint16_t DYLD_CHAINED_PTR_START_MULTI = 0x8000;
constexpr uint16_t DYLD_CHAINED_PTR_START_LAST = 0x8000;

struct Reader {
    const uint8_t* p;
    const uint8_t* end;
    bool ok = true;
    uint64_t uleb() {
        uint64_t v = 0;
        unsigned shift = 0;
        while (p < end) {
            const uint8_t b = *p++;
            if (shift < 64) v |= uint64_t(b & 0x7f) << shift;
            shift += 7;
            if (!(b & 0x80)) return v;
        }
        ok = false;
        return 0;
    }
    int64_t sleb() {
        int64_t v = 0;
        unsigned shift = 0;
        uint8_t b = 0;
        while (p < end) {
            b = *p++;
            if (shift < 64) v |= int64_t(b & 0x7f) << shift;
            shift += 7;
            if (!(b & 0x80)) {
                if (shift < 64 && (b & 0x40)) v |= -(int64_t(1) << shift);
                return v;
            }
        }
        ok = false;
        return 0;
    }
    std::string cstr() {
        const uint8_t* s = p;
        while (p < end && *p) ++p;
        std::string out(reinterpret_cast<const char*>(s), p - s);
        if (p < end) ++p; else ok = false;
        return out;
    }
};

std::string dirname(const std::string& s) {
    const size_t p = s.rfind('/');
    return p == std::string::npos ? std::string() : s.substr(0, p);
}

// Joins and normalises bundle-relative paths ("a/b/../c" -> "a/c").
std::string join_path(const std::string& a, const std::string& b) {
    std::vector<std::string> parts;
    auto push = [&](const std::string& s) {
        size_t i = 0;
        while (i <= s.size()) {
            size_t j = s.find('/', i);
            if (j == std::string::npos) j = s.size();
            std::string part = s.substr(i, j - i);
            if (part == "..") {
                if (!parts.empty()) parts.pop_back();
            } else if (!part.empty() && part != ".") {
                parts.push_back(std::move(part));
            }
            i = j + 1;
        }
    };
    push(a);
    push(b);
    std::string out;
    for (auto& p : parts) {
        if (!out.empty()) out += '/';
        out += p;
    }
    return out;
}

bool starts_with(const std::string& s, const char* prefix) { return s.rfind(prefix, 0) == 0; }

bool is_pagezero(const macho::Segment& s) {
    return s.vmaddr == 0 && s.filesize == 0 && s.initprot == 0;
}

}  // namespace

// --- traps -----------------------------------------------------------------

uint64_t MissingSymbolTraps::address_for(const std::string& library, const std::string& symbol) {
    std::string key = symbol + " (" + (library.empty() ? std::string("flat") : library) + ")";
    auto it = by_name_.find(key);
    if (it != by_name_.end()) return it->second;
    const uint64_t index = names_.size();
    const uint64_t addr = kBase + std::min<uint64_t>(index, kSize / kStride - 1) * kStride;
    names_.push_back(key);
    by_name_.emplace(std::move(key), addr);
    return addr;
}

std::optional<std::string> MissingSymbolTraps::name_at(uint64_t addr) const {
    if (addr < kBase || addr >= kBase + kSize) return std::nullopt;
    const uint64_t index = (addr - kBase) / kStride;
    if (index >= names_.size()) return std::nullopt;
    return names_[index];
}

// --- loader ----------------------------------------------------------------

void Loader::count(FixupStats& s, Origin o) {
    switch (o) {
    case Origin::Bundle: ++s.bound_to_bundle; break;
    case Origin::System: ++s.bound_to_system; break;
    case Origin::MissingWeak: ++s.missing_weak; break;
    case Origin::MissingStrong: ++s.missing_strong; break;
    }
}

bool Loader::load_main(std::string& error) {
    auto plist = bundle_.read("Info.plist");
    if (!plist) {
        error = "Info.plist not found in bundle";
        return false;
    }
    info_plist = read_info_plist(*plist);
    executable = info_plist["CFBundleExecutable"];
    if (executable.empty()) {
        error = "CFBundleExecutable missing from Info.plist";
        return false;
    }
    const size_t first = images_.size();
    if (!load_recursive(executable, error, 0)) return false;
    for (size_t i = first; i < images_.size(); ++i)
        if (!fixup_image(int(i), error)) return false;
    // Weak-definition coalescing runs after every image has its regular
    // binds, like dyld.
    for (size_t i = first; i < images_.size(); ++i) {
        auto& m = *images_[i].mach;
        if (m.weak_bind.present() && !apply_bind_opcodes(int(i), m.weak_bind, kBindWeak, error)) return false;
    }
    for (size_t i = first; i < images_.size(); ++i) {
        collect_initializers(images_[i]);
        finalize_protection(images_[i]);
        images_[i].state = "fixed";
    }
    compute_init_order();
    return true;
}

std::optional<int> Loader::load_path(const std::string& bundle_path, std::string& error) {
    const size_t first = images_.size();
    auto idx = load_recursive(bundle_path, error, 0);
    if (!idx) return std::nullopt;
    for (size_t i = first; i < images_.size(); ++i)
        if (!fixup_image(int(i), error)) return std::nullopt;
    for (size_t i = first; i < images_.size(); ++i) {
        auto& m = *images_[i].mach;
        if (m.weak_bind.present() && !apply_bind_opcodes(int(i), m.weak_bind, kBindWeak, error)) return std::nullopt;
        collect_initializers(images_[i]);
        finalize_protection(images_[i]);
        images_[i].state = "fixed";
    }
    compute_init_order();
    return idx;
}

std::optional<int> Loader::load_recursive(const std::string& path, std::string& error, int depth) {
    if (auto it = by_path_.find(path); it != by_path_.end()) return it->second;
    if (depth > 64) {
        error = "dependency chain too deep at " + path;
        return std::nullopt;
    }
    auto bytes = bundle_.read(path);
    if (!bytes) {
        error = "cannot read " + path + " from bundle";
        return std::nullopt;
    }
    const int index = int(images_.size());
    images_.emplace_back();
    by_path_[path] = index;
    {
        LoadedImage& img = images_.back();
        img.path = path;
        img.bytes = std::move(*bytes);
        auto parsed = macho::parse(img.bytes);
        if (!parsed.image) {
            img.state = "failed";
            img.error = parsed.error;
            error = path + ": " + parsed.error;
            return std::nullopt;
        }
        img.mach = std::move(*parsed.image);
        if (img.mach->encrypted) {
            img.state = "failed";
            img.error = "encrypted (FairPlay) binary";
            error = path + ": " + img.error;
            return std::nullopt;
        }
        img.install_name = img.mach->install_name;
        if (!map_image(img, index == 0 && depth == 0 && img.mach->filetype == macho::MH_EXECUTE, error)) {
            img.state = "failed";
            img.error = error;
            return std::nullopt;
        }
        index_exports(img);
        img.state = "mapped";
        img.deps.assign(img.mach->dylibs.size(), -1);
    }
    const size_t ndeps = images_[index].mach->dylibs.size();
    for (size_t k = 0; k < ndeps; ++k) {
        const macho::DylibRef ref = images_[index].mach->dylibs[k];
        auto resolved = resolve_dylib_path(images_[index], ref.path);
        if (resolved) {
            auto dep = load_recursive(*resolved, error, depth + 1);
            if (!dep) {
                if (ref.kind == macho::DylibKind::Weak) {
                    error.clear();
                    continue;
                }
                return std::nullopt;
            }
            images_[index].deps[k] = *dep;
        } else if (!ref.path.empty() && ref.path[0] == '@' && ref.kind != macho::DylibKind::Weak) {
            error = path + ": dependency not found in bundle: " + ref.path;
            images_[index].state = "failed";
            images_[index].error = error;
            return std::nullopt;
        }
    }
    return index;
}

std::optional<std::string> Loader::resolve_dylib_path(const LoadedImage& from, const std::string& install) {
    const std::string exe_dir = dirname(executable);
    auto expand = [&](const std::string& s, const LoadedImage& owner) -> std::optional<std::string> {
        if (starts_with(s, "@executable_path")) return join_path(exe_dir, s.substr(16));
        if (starts_with(s, "@loader_path")) return join_path(dirname(owner.path), s.substr(12));
        if (!s.empty() && s[0] == '/') return std::nullopt;  // absolute: system location
        return join_path("", s);
    };
    if (starts_with(install, "@rpath/")) {
        const std::string rest = install.substr(7);
        std::vector<std::pair<std::string, const LoadedImage*>> rpaths;
        for (auto& r : from.mach->rpaths) rpaths.push_back({r, &from});
        if (!images_.empty() && &images_[0] != &from)
            for (auto& r : images_[0].mach->rpaths) rpaths.push_back({r, &images_[0]});
        for (auto& [r, owner] : rpaths) {
            auto dir = expand(r, *owner);
            if (!dir) continue;
            std::string cand = join_path(*dir, rest);
            if (bundle_.exists(cand)) return cand;
        }
        return std::nullopt;
    }
    if (starts_with(install, "@executable_path") || starts_with(install, "@loader_path")) {
        auto cand = expand(install, from);
        if (cand && bundle_.exists(*cand)) return cand;
        return std::nullopt;
    }
    return std::nullopt;  // absolute install names are system libraries
}

bool Loader::map_image(LoadedImage& img, bool is_main, std::string& error) {
    const auto& m = *img.mach;
    uint64_t lo = UINT64_MAX, hi = 0;
    for (auto& s : m.segments) {
        if (s.vmsize == 0 || is_pagezero(s)) continue;
        lo = std::min(lo, s.vmaddr);
        hi = std::max(hi, s.vmaddr + s.vmsize);
    }
    if (lo >= hi) {
        error = img.path + ": no loadable segments";
        return false;
    }
    lo = GuestMemory::page_floor(lo);
    hi = GuestMemory::page_ceil(hi);
    const uint64_t span = hi - lo;
    uint64_t target = 0;
    auto at_preferred = mem_.find_free(span, lo);
    if (is_main && lo >= 0x100000000 && at_preferred && *at_preferred == lo) {
        target = lo;
    } else {
        auto f = mem_.find_free(span, next_dylib_base_);
        if (!f) {
            error = img.path + ": no guest address space for image";
            return false;
        }
        target = *f;
        // Keep a 1 MiB gap so images never share a region boundary.
        next_dylib_base_ = (target + span + 0xFFFFF) & ~uint64_t(0xFFFFF);
    }
    if (!mem_.map(target, span, kProtRead | kProtWrite, "image:" + img.path)) {
        error = img.path + ": cannot map image";
        return false;
    }
    img.slide = int64_t(target - lo);
    img.vm_start = target;
    img.vm_end = target + span;
    for (auto& s : m.segments) {
        if (s.vmsize == 0 || is_pagezero(s) || s.filesize == 0) continue;
        const uint64_t n = std::min(s.filesize, s.vmsize);
        if (s.fileoff > m.slice_size || n > m.slice_size - s.fileoff) {
            error = img.path + ": segment " + s.name + " exceeds file";
            return false;
        }
        std::memcpy(mem_.ptr(s.vmaddr + img.slide), m.data(uint32_t(s.fileoff)), n);
    }
    const uint64_t pref = m.preferred_base();
    img.base = (pref ? pref : lo) + img.slide;
    return true;
}

void Loader::index_exports(LoadedImage& img) {
    const auto& m = *img.mach;
    macho::Range r = m.exports_trie.present() ? m.exports_trie : m.exports;
    if (!r.present()) return;
    macho::walk_exports(m.data(r.off), r.size, [&](const std::string& name, const macho::ExportInfo& e) {
        img.exports.emplace(name, e);
    });
}

bool Loader::store_ptr(LoadedImage& img, uint64_t addr, uint64_t value) {
    if (addr < img.vm_start || addr + 8 > img.vm_end) return false;
    std::memcpy(mem_.ptr(addr), &value, 8);
    return true;
}

std::optional<uint64_t> Loader::load_ptr(LoadedImage& img, uint64_t addr) {
    if (addr < img.vm_start || addr + 8 > img.vm_end) return std::nullopt;
    uint64_t v;
    std::memcpy(&v, mem_.ptr(addr), 8);
    return v;
}

bool Loader::fixup_image(int index, std::string& error) {
    const auto t0 = std::chrono::steady_clock::now();
    LoadedImage& img = images_[index];
    const auto& m = *img.mach;
    bool ok = true;
    if (m.chained_fixups.present()) {
        ok = apply_chained_fixups(index, error);
    } else {
        ok = apply_rebase_opcodes(index, error) &&
             (!m.bind.present() || apply_bind_opcodes(index, m.bind, kBindNormal, error)) &&
             (!m.lazy_bind.present() || apply_bind_opcodes(index, m.lazy_bind, kBindLazy, error));
    }
    img.fixup_ms = std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - t0).count();
    if (!ok) {
        img.state = "failed";
        img.error = error;
    }
    return ok;
}

bool Loader::apply_rebase_opcodes(int index, std::string& error) {
    LoadedImage& img = images_[index];
    const auto& m = *img.mach;
    if (!m.rebase.present()) return true;
    Reader r{m.data(m.rebase.off), m.data(m.rebase.off) + m.rebase.size};
    uint64_t addr = 0;
    bool have_seg = false;
    auto rebase = [&]() -> bool {
        const uint64_t at = addr + img.slide;
        auto v = load_ptr(img, at);
        if (!have_seg || !v || !store_ptr(img, at, *v + img.slide)) {
            error = img.path + ": rebase outside image";
            return false;
        }
        ++img.stats.rebases;
        return true;
    };
    while (r.p < r.end) {
        const uint8_t b = *r.p++;
        const uint8_t imm = b & REBASE_IMMEDIATE_MASK;
        switch (b & REBASE_OPCODE_MASK) {
        case REBASE_OPCODE_DONE: r.p = r.end; break;
        case REBASE_OPCODE_SET_TYPE_IMM:
            if (imm != REBASE_TYPE_POINTER) {
                error = img.path + ": unsupported rebase type " + std::to_string(imm);
                return false;
            }
            break;
        case REBASE_OPCODE_SET_SEGMENT_AND_OFFSET_ULEB:
            if (imm >= m.segments.size()) {
                error = img.path + ": rebase segment out of range";
                return false;
            }
            addr = m.segments[imm].vmaddr + r.uleb();
            have_seg = true;
            break;
        case REBASE_OPCODE_ADD_ADDR_ULEB: addr += r.uleb(); break;
        case REBASE_OPCODE_ADD_ADDR_IMM_SCALED: addr += uint64_t(imm) * 8; break;
        case REBASE_OPCODE_DO_REBASE_IMM_TIMES:
            for (unsigned i = 0; i < imm; ++i) {
                if (!rebase()) return false;
                addr += 8;
            }
            break;
        case REBASE_OPCODE_DO_REBASE_ULEB_TIMES: {
            const uint64_t n = r.uleb();
            for (uint64_t i = 0; i < n; ++i) {
                if (!rebase()) return false;
                addr += 8;
            }
            break;
        }
        case REBASE_OPCODE_DO_REBASE_ADD_ADDR_ULEB:
            if (!rebase()) return false;
            addr += 8 + r.uleb();
            break;
        case REBASE_OPCODE_DO_REBASE_ULEB_TIMES_SKIPPING_ULEB: {
            const uint64_t n = r.uleb(), skip = r.uleb();
            for (uint64_t i = 0; i < n; ++i) {
                if (!rebase()) return false;
                addr += 8 + skip;
            }
            break;
        }
        default:
            error = img.path + ": bad rebase opcode";
            return false;
        }
        if (!r.ok) {
            error = img.path + ": truncated rebase info";
            return false;
        }
    }
    return true;
}

bool Loader::apply_bind_opcodes(int index, macho::Range range, int kind, std::string& error) {
    LoadedImage& img = images_[index];
    const auto& m = *img.mach;
    Reader r{m.data(range.off), m.data(range.off) + range.size};
    int64_t ordinal = 0, addend = 0;
    uint8_t flags = 0;
    std::string name;
    uint64_t addr = 0;
    bool have_seg = false;
    std::optional<Resolved> target;
    bool resolved = false;
    auto bind = [&]() -> bool {
        if (!have_seg) {
            error = img.path + ": bind before segment";
            return false;
        }
        if (!resolved) {
            target = kind == kBindWeak ? resolve_weak_coalesced(name)
                                       : std::optional<Resolved>(resolve_import(index, ordinal, name, flags & BIND_SYMBOL_FLAGS_WEAK_IMPORT));
            resolved = true;
        }
        const uint64_t at = addr + img.slide;
        if (kind == kBindWeak) {
            // Counted per processed location (same as the Python loader).
            ++img.stats.weak_binds;
            // No definition anywhere: keep the image's own pointer.
            if (!target) return true;
        } else {
            ++(kind == kBindLazy ? img.stats.lazy_binds : img.stats.binds);
        }
        count(img.stats, target->origin);
        uint64_t value = target->address;
        if (target->origin == Origin::Bundle || target->origin == Origin::System) value += uint64_t(addend);
        if (!store_ptr(img, at, value)) {
            error = img.path + ": bind outside image";
            return false;
        }
        return true;
    };
    while (r.p < r.end) {
        const uint8_t b = *r.p++;
        const uint8_t imm = b & BIND_IMMEDIATE_MASK;
        switch (b & BIND_OPCODE_MASK) {
        case BIND_OPCODE_DONE:
            // Lazy bind info is a list of independent entries split by DONE.
            if (kind != kBindLazy) r.p = r.end;
            break;
        case BIND_OPCODE_SET_DYLIB_ORDINAL_IMM: ordinal = imm; resolved = false; break;
        case BIND_OPCODE_SET_DYLIB_ORDINAL_ULEB: ordinal = int64_t(r.uleb()); resolved = false; break;
        case BIND_OPCODE_SET_DYLIB_SPECIAL_IMM:
            ordinal = imm == 0 ? 0 : int64_t(int8_t(0xF0 | imm));
            resolved = false;
            break;
        case BIND_OPCODE_SET_SYMBOL_TRAILING_FLAGS_IMM:
            flags = imm;
            name = r.cstr();
            resolved = false;
            break;
        case BIND_OPCODE_SET_TYPE_IMM:
            if (imm != BIND_TYPE_POINTER) {
                error = img.path + ": unsupported bind type " + std::to_string(imm);
                return false;
            }
            break;
        case BIND_OPCODE_SET_ADDEND_SLEB: addend = r.sleb(); break;
        case BIND_OPCODE_SET_SEGMENT_AND_OFFSET_ULEB:
            if (imm >= m.segments.size()) {
                error = img.path + ": bind segment out of range";
                return false;
            }
            addr = m.segments[imm].vmaddr + r.uleb();
            have_seg = true;
            break;
        case BIND_OPCODE_ADD_ADDR_ULEB: addr += r.uleb(); break;
        case BIND_OPCODE_DO_BIND:
            if (!bind()) return false;
            addr += 8;
            break;
        case BIND_OPCODE_DO_BIND_ADD_ADDR_ULEB:
            if (!bind()) return false;
            addr += 8 + r.uleb();
            break;
        case BIND_OPCODE_DO_BIND_ADD_ADDR_IMM_SCALED:
            if (!bind()) return false;
            addr += 8 + uint64_t(imm) * 8;
            break;
        case BIND_OPCODE_DO_BIND_ULEB_TIMES_SKIPPING_ULEB: {
            const uint64_t n = r.uleb(), skip = r.uleb();
            for (uint64_t i = 0; i < n; ++i) {
                if (!bind()) return false;
                addr += 8 + skip;
            }
            break;
        }
        case BIND_OPCODE_THREADED:
            error = img.path + ": threaded (arm64e) bind opcodes are not supported";
            return false;
        default:
            error = img.path + ": bad bind opcode";
            return false;
        }
        if (!r.ok) {
            error = img.path + ": truncated bind info";
            return false;
        }
    }
    return true;
}

bool Loader::apply_chained_fixups(int index, std::string& error) {
    LoadedImage& img = images_[index];
    const auto& m = *img.mach;
    const uint8_t* cf = m.data(m.chained_fixups.off);
    const uint32_t cf_size = m.chained_fixups.size;
    auto u16 = [](const uint8_t* p) { uint16_t v; std::memcpy(&v, p, 2); return v; };
    auto u32 = [](const uint8_t* p) { uint32_t v; std::memcpy(&v, p, 4); return v; };
    auto u64 = [](const uint8_t* p) { uint64_t v; std::memcpy(&v, p, 8); return v; };
    if (cf_size < 28) {
        error = img.path + ": chained fixups header truncated";
        return false;
    }
    const uint32_t starts_offset = u32(cf + 4), imports_offset = u32(cf + 8), symbols_offset = u32(cf + 12);
    const uint32_t imports_count = u32(cf + 16), imports_format = u32(cf + 20), symbols_format = u32(cf + 24);
    if (symbols_format != 0) {
        error = img.path + ": compressed chained-fixup symbol names are not supported";
        return false;
    }
    const size_t import_size = imports_format == 1 ? 4 : imports_format == 2 ? 8 : imports_format == 3 ? 16 : 0;
    if (!import_size) {
        error = img.path + ": unknown chained import format " + std::to_string(imports_format);
        return false;
    }
    if (uint64_t(imports_offset) + uint64_t(imports_count) * import_size > cf_size || symbols_offset > cf_size ||
        uint64_t(starts_offset) + 4 > cf_size) {
        error = img.path + ": chained fixups tables exceed blob";
        return false;
    }
    // Resolve every import once.
    std::vector<Resolved> targets(imports_count);
    std::vector<int64_t> addends(imports_count, 0);
    for (uint32_t i = 0; i < imports_count; ++i) {
        const uint8_t* e = cf + imports_offset + i * import_size;
        int64_t ordinal;
        bool weak;
        uint32_t name_off;
        if (imports_format == 3) {
            const uint64_t v = u64(e);
            const uint16_t ord = uint16_t(v & 0xFFFF);
            ordinal = ord > 0xFFF0 ? int64_t(int16_t(ord)) : int64_t(ord);
            weak = (v >> 16) & 1;
            name_off = uint32_t(v >> 32);
            addends[i] = int64_t(u64(e + 8));
        } else {
            const uint32_t v = u32(e);
            const uint8_t ord = uint8_t(v & 0xFF);
            ordinal = ord > 0xF0 ? int64_t(int8_t(ord)) : int64_t(ord);
            weak = (v >> 8) & 1;
            name_off = v >> 9;
            if (imports_format == 2) addends[i] = int32_t(u32(e + 4));
        }
        if (uint64_t(symbols_offset) + name_off >= cf_size) {
            error = img.path + ": chained import name out of range";
            return false;
        }
        const char* s = reinterpret_cast<const char*>(cf + symbols_offset + name_off);
        const std::string name(s, strnlen(s, cf_size - symbols_offset - name_off));
        if (ordinal == -3) {
            auto w = resolve_weak_coalesced(name);
            targets[i] = w ? *w : Resolved{weak ? 0 : traps_.address_for("", name), weak ? Origin::MissingWeak : Origin::MissingStrong};
        } else {
            targets[i] = resolve_import(index, ordinal, name, weak);
        }
    }

    const uint8_t* starts = cf + starts_offset;
    const uint32_t seg_count = u32(starts);
    if (uint64_t(starts_offset) + 4 + uint64_t(seg_count) * 4 > cf_size) {
        error = img.path + ": chained starts exceed blob";
        return false;
    }
    for (uint32_t si = 0; si < seg_count; ++si) {
        const uint32_t seg_info = u32(starts + 4 + si * 4);
        if (seg_info == 0) continue;
        if (uint64_t(starts_offset) + seg_info + 22 > cf_size) {
            error = img.path + ": chained segment info out of range";
            return false;
        }
        const uint8_t* s = starts + seg_info;
        const uint16_t page_size = u16(s + 4);
        const uint16_t format = u16(s + 6);
        const uint64_t segment_offset = u64(s + 8);
        const uint16_t page_count = u16(s + 20);
        const uint8_t* page_starts = s + 22;
        const bool arm64e = format == DYLD_CHAINED_PTR_ARM64E || format == DYLD_CHAINED_PTR_ARM64E_USERLAND ||
                            format == DYLD_CHAINED_PTR_ARM64E_USERLAND24;
        if (!arm64e && format != DYLD_CHAINED_PTR_64 && format != DYLD_CHAINED_PTR_64_OFFSET) {
            error = img.path + ": unsupported chained pointer format " + std::to_string(format);
            return false;
        }
        const uint64_t stride = arm64e ? 8 : 4;
        auto bind_value = [&](uint64_t ordinal, int64_t addend, uint64_t& out) -> bool {
            if (ordinal >= targets.size()) {
                error = img.path + ": chained bind ordinal out of range";
                return false;
            }
            const Resolved& t = targets[ordinal];
            count(img.stats, t.origin);
            ++img.stats.chained_binds;
            out = t.address;
            if (t.origin == Origin::Bundle || t.origin == Origin::System) out += uint64_t(addend + addends[ordinal]);
            return true;
        };
        auto walk = [&](uint64_t loc) -> bool {
            for (size_t guard = 0; guard < (1u << 20); ++guard) {
                auto raw = load_ptr(img, loc);
                if (!raw) {
                    error = img.path + ": chained fixup outside image";
                    return false;
                }
                const uint64_t v = *raw;
                uint64_t out = 0, next = 0;
                if (!arm64e) {
                    next = (v >> 51) & 0xFFF;
                    if (v >> 63) {
                        if (!bind_value(v & 0xFFFFFF, int64_t((v >> 24) & 0xFF), out)) return false;
                    } else {
                        const uint64_t target = v & 0xFFFFFFFFFull, high8 = (v >> 36) & 0xFF;
                        out = (format == DYLD_CHAINED_PTR_64 ? target + img.slide : img.base + target) | (high8 << 56);
                        ++img.stats.chained_rebases;
                    }
                } else {
                    // PAC is treated as disabled: authenticated pointers are
                    // written as plain pointers.
                    next = (v >> 51) & 0x7FF;
                    const bool bind = (v >> 62) & 1, auth = (v >> 63) & 1;
                    const uint64_t ordinal = format == DYLD_CHAINED_PTR_ARM64E_USERLAND24 ? (v & 0xFFFFFF) : (v & 0xFFFF);
                    if (bind) {
                        int64_t addend = 0;
                        if (!auth) {
                            addend = int64_t((v >> 32) & 0x7FFFF);
                            if (addend & 0x40000) addend |= ~int64_t(0x7FFFF);
                        }
                        if (!bind_value(ordinal, addend, out)) return false;
                    } else if (auth) {
                        out = img.base + (v & 0xFFFFFFFF);
                        ++img.stats.chained_rebases;
                    } else {
                        const uint64_t target = v & 0x7FFFFFFFFFFull, high8 = (v >> 43) & 0xFF;
                        out = (format == DYLD_CHAINED_PTR_ARM64E ? target + img.slide : img.base + target) | (high8 << 56);
                        ++img.stats.chained_rebases;
                    }
                }
                store_ptr(img, loc, out);
                if (next == 0) return true;
                loc += next * stride;
            }
            error = img.path + ": chained fixup chain too long";
            return false;
        };
        for (uint16_t page = 0; page < page_count; ++page) {
            const uint16_t start = u16(page_starts + page * 2);
            if (start == DYLD_CHAINED_PTR_START_NONE) continue;
            const uint64_t page_addr = img.base + segment_offset + uint64_t(page) * page_size;
            if (start & DYLD_CHAINED_PTR_START_MULTI) {
                for (uint32_t k = start & ~DYLD_CHAINED_PTR_START_MULTI;; ++k) {
                    const uint16_t o = u16(page_starts + k * 2);
                    if (!walk(page_addr + (o & ~DYLD_CHAINED_PTR_START_LAST))) return false;
                    if (o & DYLD_CHAINED_PTR_START_LAST) break;
                }
            } else if (!walk(page_addr + start)) {
                return false;
            }
        }
    }
    return true;
}

std::optional<uint64_t> Loader::find_export(int image, const std::string& name, int depth) {
    if (depth > 16 || image < 0 || size_t(image) >= images_.size()) return std::nullopt;
    LoadedImage& img = images_[image];
    if (!img.mach) return std::nullopt;
    auto it = img.exports.find(name);
    if (it != img.exports.end()) {
        const macho::ExportInfo& e = it->second;
        if (e.flags & macho::EXPORT_SYMBOL_FLAGS_REEXPORT) {
            const uint64_t ord = e.other;
            const std::string& target = e.import_name.empty() ? name : e.import_name;
            if (ord == 0 || ord > img.deps.size()) return std::nullopt;
            const int dep = img.deps[ord - 1];
            if (dep >= 0) return find_export(dep, target, depth + 1);
            return system_.lookup(img.mach->dylibs[ord - 1].path, target);
        }
        if ((e.flags & macho::EXPORT_SYMBOL_FLAGS_KIND_MASK) == macho::EXPORT_SYMBOL_FLAGS_KIND_ABSOLUTE) return e.address;
        return img.base + e.address;
    }
    for (size_t k = 0; k < img.mach->dylibs.size(); ++k) {
        if (img.mach->dylibs[k].kind != macho::DylibKind::Reexport) continue;
        const int dep = img.deps[k];
        auto r = dep >= 0 ? find_export(dep, name, depth + 1) : system_.lookup(img.mach->dylibs[k].path, name);
        if (r) return r;
    }
    return std::nullopt;
}

Loader::Resolved Loader::resolve_import(int index, int64_t ordinal, const std::string& name, bool weak) {
    LoadedImage& img = images_[index];
    std::string library;
    std::optional<uint64_t> addr;
    Origin origin = Origin::Bundle;
    if (ordinal > 0) {
        if (size_t(ordinal) <= img.deps.size()) {
            library = img.mach->dylibs[ordinal - 1].path;
            const int dep = img.deps[ordinal - 1];
            if (dep >= 0) {
                addr = find_export(dep, name);
            } else {
                addr = system_.lookup(library, name);
                origin = Origin::System;
            }
        }
    } else if (ordinal == 0) {
        addr = find_export(index, name);
    } else if (ordinal == -1) {
        addr = find_export(0, name);
    } else {  // -2 flat lookup (and anything else): every image, then system
        for (size_t i = 0; i < images_.size() && !addr; ++i) addr = find_export(int(i), name);
        if (!addr) {
            addr = system_.lookup("", name);
            origin = Origin::System;
        }
    }
    if (addr) return {*addr, origin};
    if (weak) return {0, Origin::MissingWeak};
    return {traps_.address_for(library, name), Origin::MissingStrong};
}

std::optional<Loader::Resolved> Loader::resolve_weak_coalesced(const std::string& name) {
    std::optional<uint64_t> weak_def;
    for (size_t i = 0; i < images_.size(); ++i) {
        auto it = images_[i].exports.find(name);
        if (it == images_[i].exports.end()) continue;
        if (it->second.flags & macho::EXPORT_SYMBOL_FLAGS_WEAK_DEFINITION) {
            if (!weak_def) weak_def = find_export(int(i), name);
            continue;
        }
        if (auto a = find_export(int(i), name)) return Resolved{*a, Origin::Bundle};
    }
    if (weak_def) return Resolved{*weak_def, Origin::Bundle};
    if (auto a = system_.lookup("", name)) return Resolved{*a, Origin::System};
    return std::nullopt;
}

void Loader::collect_initializers(LoadedImage& img) {
    for (auto& seg : img.mach->segments) {
        for (auto& sect : seg.sections) {
            if (sect.type() == macho::S_MOD_INIT_FUNC_POINTERS) {
                for (uint64_t off = 0; off + 8 <= sect.size; off += 8)
                    if (auto p = load_ptr(img, sect.addr + img.slide + off)) img.initializers.push_back(*p);
            } else if (sect.type() == macho::S_INIT_FUNC_OFFSETS) {
                for (uint64_t off = 0; off + 4 <= sect.size; off += 4) {
                    const uint64_t at = sect.addr + img.slide + off;
                    if (at < img.vm_start || at + 4 > img.vm_end) break;
                    uint32_t v;
                    std::memcpy(&v, mem_.ptr(at), 4);
                    img.initializers.push_back(img.base + v);
                }
            }
        }
    }
}

void Loader::finalize_protection(LoadedImage& img) {
    // Union of permissions per page, so segments that share a page (images
    // linked with 4 KiB alignment) keep every access they need.
    std::map<uint64_t, int> pages;
    for (auto& s : img.mach->segments) {
        if (s.vmsize == 0 || is_pagezero(s)) continue;
        int prot = int(s.initprot & 7);
        if (s.flags & SG_READ_ONLY) prot &= ~kProtWrite;
        const uint64_t a = GuestMemory::page_floor(s.vmaddr + img.slide);
        const uint64_t e = GuestMemory::page_ceil(s.vmaddr + img.slide + s.vmsize);
        for (uint64_t p = a; p < e; p += GuestMemory::kPage) pages[p] |= prot;
    }
    for (uint64_t p = img.vm_start; p < img.vm_end; p += GuestMemory::kPage) pages.try_emplace(p, kProtNone);
    auto it = pages.begin();
    while (it != pages.end()) {
        const uint64_t start = it->first;
        const int prot = it->second;
        uint64_t end = start + GuestMemory::kPage;
        ++it;
        while (it != pages.end() && it->first == end && it->second == prot) {
            end += GuestMemory::kPage;
            ++it;
        }
        mem_.protect(start, end - start, prot);
    }
}

void Loader::compute_init_order() {
    init_order_.clear();
    std::vector<int> state(images_.size(), 0);
    std::function<void(int)> visit = [&](int i) {
        if (state[i]) return;
        state[i] = 1;
        auto& img = images_[i];
        for (size_t k = 0; k < img.deps.size(); ++k) {
            if (img.deps[k] < 0 || img.mach->dylibs[k].kind == macho::DylibKind::Upward) continue;
            visit(img.deps[k]);
        }
        init_order_.push_back(i);
    };
    for (size_t i = 0; i < images_.size(); ++i) visit(int(i));
}

std::optional<int> Loader::image_at(uint64_t addr) const {
    for (size_t i = 0; i < images_.size(); ++i)
        if (addr >= images_[i].vm_start && addr < images_[i].vm_end) return int(i);
    return std::nullopt;
}

std::optional<uint64_t> Loader::main_entry() const {
    if (images_.empty() || !images_[0].mach || !images_[0].mach->entry_offset) return std::nullopt;
    return images_[0].base + *images_[0].mach->entry_offset;
}

}  // namespace ipa
