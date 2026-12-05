// Mach-O parsing for iOS arm64 images (no Apple headers needed).
#pragma once

#include <cstdint>
#include <array>
#include <functional>
#include <optional>
#include <string>
#include <string_view>
#include <vector>

namespace ipa::macho {

constexpr uint32_t kCpuArm64 = 0x0100000C;
constexpr uint32_t kSubArm64All = 0, kSubArm64V8 = 1, kSubArm64E = 2;

// Load command ids.
enum : uint32_t {
    LC_REQ_DYLD = 0x80000000,
    LC_SYMTAB = 0x2,
    LC_UNIXTHREAD = 0x5,
    LC_DYSYMTAB = 0xb,
    LC_LOAD_DYLIB = 0xc,
    LC_ID_DYLIB = 0xd,
    LC_SEGMENT_64 = 0x19,
    LC_UUID = 0x1b,
    LC_CODE_SIGNATURE = 0x1d,  // xnu EXTERNAL_HEADERS/mach-o/loader.h
    LC_LOAD_WEAK_DYLIB = 0x18 | LC_REQ_DYLD,
    LC_LAZY_LOAD_DYLIB = 0x20,
    LC_REEXPORT_DYLIB = 0x1f | LC_REQ_DYLD,
    LC_LOAD_UPWARD_DYLIB = 0x23 | LC_REQ_DYLD,
    LC_RPATH = 0x1c | LC_REQ_DYLD,
    LC_DYLD_INFO = 0x22,
    LC_DYLD_INFO_ONLY = 0x22 | LC_REQ_DYLD,
    LC_VERSION_MIN_IPHONEOS = 0x25,
    LC_MAIN = 0x28 | LC_REQ_DYLD,
    LC_ENCRYPTION_INFO_64 = 0x2C,
    LC_BUILD_VERSION = 0x32,
    LC_DYLD_EXPORTS_TRIE = 0x33 | LC_REQ_DYLD,
    LC_DYLD_CHAINED_FIXUPS = 0x34 | LC_REQ_DYLD,
};

enum : uint32_t { MH_EXECUTE = 2, MH_DYLIB = 6, MH_DYLINKER = 7, MH_BUNDLE = 8 };

// Section types (low byte of flags).
enum : uint32_t {
    S_MOD_INIT_FUNC_POINTERS = 0x9,
    S_MOD_TERM_FUNC_POINTERS = 0xa,
    S_INIT_FUNC_OFFSETS = 0x16,
};

struct Section {
    std::string segname, sectname;
    uint64_t addr = 0, size = 0;
    uint32_t offset = 0, flags = 0;
    uint32_t type() const { return flags & 0xff; }
};

struct Segment {
    std::string name;
    uint64_t vmaddr = 0, vmsize = 0, fileoff = 0, filesize = 0;
    uint32_t maxprot = 0, initprot = 0, flags = 0;
    std::vector<Section> sections;
};

enum class DylibKind { Normal, Weak, Reexport, Lazy, Upward };

struct DylibRef {
    std::string path;
    DylibKind kind = DylibKind::Normal;
};

struct Range {
    uint32_t off = 0, size = 0;
    bool present() const { return size != 0; }
};

struct Symbol {
    std::string name;
    uint64_t value = 0;
    uint8_t type = 0, sect = 0;
    uint16_t desc = 0;
};

// One arm64 slice of a Mach-O file.
struct Image {
    std::vector<uint8_t> const* file = nullptr;  // backing bytes (owned by caller)
    uint64_t slice_off = 0, slice_size = 0;
    uint32_t cpusubtype = 0, filetype = 0, flags = 0;
    std::vector<Segment> segments;
    std::vector<DylibRef> dylibs;  // ordinal = index + 1
    std::vector<std::string> rpaths;
    std::string install_name;
    std::optional<uint64_t> entry_offset;  // LC_MAIN, from __TEXT start
    std::optional<uint64_t> thread_entry;  // LC_UNIXTHREAD ARM_THREAD_STATE64 PC
    std::optional<std::array<uint8_t, 16>> uuid; // LC_UUID (mach-o/loader.h)
    Range rebase, bind, weak_bind, lazy_bind, exports, chained_fixups, exports_trie;
    Range symtab_syms, symtab_strs;  // symoff/nsyms*16, stroff/strsize
    uint32_t nsyms = 0;
    bool encrypted = false;
    Range code_signature;
    uint32_t platform = 0, minos = 0, sdk = 0;

    const uint8_t* data(uint32_t off) const { return file->data() + slice_off + off; }
    const Segment* segment(std::string_view name) const;
    const Section* section(std::string_view seg, std::string_view sect) const;
    // Preferred base: vmaddr of the segment that maps file offset 0.
    uint64_t preferred_base() const;
    std::vector<Symbol> symbols() const;
};

struct ParseResult {
    std::optional<Image> image;
    std::string error;
};

// Diagnostic loader selects plain arm64. The kernel exec path opts into
// arm64e, whose PAC instructions are handled by the native JIT extension.
ParseResult parse(const std::vector<uint8_t>& file, bool allow_arm64e = false);

// Export trie lookup and enumeration.
struct ExportInfo {
    uint64_t flags = 0;
    uint64_t address = 0;       // image offset (regular / resolver stub)
    uint64_t other = 0;         // resolver offset or reexport ordinal
    std::string import_name;    // reexport: name in the other dylib ("" = same)
};
constexpr uint64_t EXPORT_SYMBOL_FLAGS_KIND_MASK = 0x03;
constexpr uint64_t EXPORT_SYMBOL_FLAGS_KIND_ABSOLUTE = 0x02;
constexpr uint64_t EXPORT_SYMBOL_FLAGS_WEAK_DEFINITION = 0x04;
constexpr uint64_t EXPORT_SYMBOL_FLAGS_REEXPORT = 0x08;
constexpr uint64_t EXPORT_SYMBOL_FLAGS_STUB_AND_RESOLVER = 0x10;

void walk_exports(const uint8_t* trie, size_t size,
                  const std::function<void(const std::string&, const ExportInfo&)>& fn);
// Follows one path through the trie (no full walk).
std::optional<ExportInfo> lookup_export(const uint8_t* trie, size_t size, std::string_view name);

}  // namespace ipa::macho
