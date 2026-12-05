#include "macho.h"

#include <cstring>
#include <functional>

namespace ipa::macho {

namespace {

template <typename T>
bool rd(const std::vector<uint8_t>& f, uint64_t off, T& out) {
    if (off > f.size() || sizeof(T) > f.size() - off) return false;
    std::memcpy(&out, f.data() + off, sizeof(T));
    return true;
}

uint32_t be32(uint32_t v) {
    return (v >> 24) | ((v >> 8) & 0xff00) | ((v << 8) & 0xff0000) | (v << 24);
}
uint64_t be64(uint64_t v) { return (uint64_t(be32(uint32_t(v))) << 32) | be32(uint32_t(v >> 32)); }

std::string fixed_name(const char* s, size_t n) {
    size_t len = 0;
    while (len < n && s[len]) ++len;
    return std::string(s, len);
}

bool read_uleb(const uint8_t*& p, const uint8_t* end, uint64_t& out) {
    out = 0;
    unsigned shift = 0;
    while (p < end) {
        const uint8_t b = *p++;
        if (shift < 64) out |= uint64_t(b & 0x7f) << shift;
        shift += 7;
        if (!(b & 0x80)) return true;
    }
    return false;
}

}  // namespace

const Segment* Image::segment(std::string_view name) const {
    for (auto& s : segments)
        if (s.name == name) return &s;
    return nullptr;
}

const Section* Image::section(std::string_view seg, std::string_view sect) const {
    for (auto& s : segments)
        for (auto& c : s.sections)
            if (c.segname == seg && c.sectname == sect) return &c;
    return nullptr;
}

uint64_t Image::preferred_base() const {
    for (auto& s : segments)
        if (s.fileoff == 0 && s.filesize != 0) return s.vmaddr;
    return 0;
}

std::vector<Symbol> Image::symbols() const {
    std::vector<Symbol> out;
    if (!symtab_syms.present()) return out;
    const uint8_t* syms = data(symtab_syms.off);
    const char* strs = reinterpret_cast<const char*>(data(symtab_strs.off));
    out.reserve(nsyms);
    for (uint32_t i = 0; i < nsyms; ++i) {
        const uint8_t* e = syms + i * 16;
        uint32_t strx;
        std::memcpy(&strx, e, 4);
        Symbol s;
        s.type = e[4];
        s.sect = e[5];
        std::memcpy(&s.desc, e + 6, 2);
        std::memcpy(&s.value, e + 8, 8);
        if (strx < symtab_strs.size) s.name = strs + strx;
        out.push_back(std::move(s));
    }
    return out;
}

ParseResult parse(const std::vector<uint8_t>& f, bool allow_arm64e) {
    ParseResult res;
    uint32_t magic = 0;
    if (!rd(f, 0, magic)) return {std::nullopt, "file too small"};
    uint64_t slice_off = 0, slice_size = f.size();
    if (magic == 0xBEBAFECA || magic == 0xBFBAFECA) {  // FAT_MAGIC / FAT_MAGIC_64 (byte swapped)
        const bool fat64 = magic == 0xBFBAFECA;
        uint32_t n = 0;
        rd(f, 4, n);
        n = be32(n);
        bool found = false, saw_arm64e = false;
        for (uint32_t i = 0; i < n && i < 64; ++i) {
            uint32_t cpu, sub;
            uint64_t off, size;
            const uint64_t at = 8 + uint64_t(i) * (fat64 ? 32 : 20);
            if (!rd(f, at, cpu) || !rd(f, at + 4, sub)) break;
            cpu = be32(cpu);
            sub = be32(sub) & 0x00ffffff;
            if (fat64) {
                uint64_t o, s;
                rd(f, at + 8, o);
                rd(f, at + 16, s);
                off = be64(o);
                size = be64(s);
            } else {
                uint32_t o, s;
                rd(f, at + 8, o);
                rd(f, at + 12, s);
                off = be32(o);
                size = be32(s);
            }
            if (cpu != kCpuArm64) continue;
            if (sub == kSubArm64E && !allow_arm64e) { saw_arm64e = true; continue; }
            slice_off = off;
            slice_size = size;
            found = true;
            break;
        }
        if (!found) return {std::nullopt, saw_arm64e ? "only arm64e slice present (PAC not supported yet)" : "no arm64 slice"};
        if (!rd(f, slice_off, magic)) return {std::nullopt, "bad fat slice"};
    }
    if (magic != 0xFEEDFACF) return {std::nullopt, "not a 64-bit Mach-O"};
    if (slice_off > f.size() || slice_size > f.size() - slice_off || slice_size < 32)
        return {std::nullopt, "truncated or out-of-range slice"};

    Image img;
    img.file = &f;
    img.slice_off = slice_off;
    img.slice_size = slice_size;
    uint32_t cpu, sub, filetype, ncmds, sizeofcmds, flags;
    rd(f, slice_off + 4, cpu);
    rd(f, slice_off + 8, sub);
    rd(f, slice_off + 12, filetype);
    rd(f, slice_off + 16, ncmds);
    rd(f, slice_off + 20, sizeofcmds);
    rd(f, slice_off + 24, flags);
    if (cpu != kCpuArm64) return {std::nullopt, "not arm64"};
    img.cpusubtype = sub & 0x00ffffff;
    if (img.cpusubtype == kSubArm64E && !allow_arm64e) return {std::nullopt, "arm64e requires the native dyld exec path"};
    img.filetype = filetype;
    img.flags = flags;

    uint64_t at = slice_off + 32;
    const uint64_t end = at + sizeofcmds;
    if (end > slice_off + slice_size) return {std::nullopt, "load commands exceed slice"};
    for (uint32_t i = 0; i < ncmds; ++i) {
        uint32_t cmd, cmdsize;
        if (!rd(f, at, cmd) || !rd(f, at + 4, cmdsize) || cmdsize < 8 || at + cmdsize > end)
            return {std::nullopt, "malformed load command"};
        auto u32 = [&](uint64_t o) { uint32_t v = 0; rd(f, at + o, v); return v; };
        auto u64 = [&](uint64_t o) { uint64_t v = 0; rd(f, at + o, v); return v; };
        auto lcstr = [&](uint64_t o) {
            const uint32_t so = u32(o);
            if (so >= cmdsize) return std::string();
            return fixed_name(reinterpret_cast<const char*>(f.data() + at + so), cmdsize - so);
        };
        switch (cmd) {
        case LC_UUID: {
            // xnu-10002.81.5 EXTERNAL_HEADERS/mach-o/loader.h uuid_command.
            if (cmdsize != 24 || img.uuid) return {std::nullopt, "malformed LC_UUID"};
            std::array<uint8_t, 16> uuid;
            std::memcpy(uuid.data(), f.data() + at + 8, uuid.size());
            img.uuid = uuid;
            break;
        }
        case LC_UNIXTHREAD: {
            // xnu-10002.81.5 mach_loader.c load_threadentry();
            // mach/arm/thread_status.h and arm/_structs.h: flavor 6,
            // 68 uint32 words; PC at byte 256 of ARM_THREAD_STATE64.
            uint64_t off = 8;
            while (off < cmdsize) {
                if (cmdsize - off < 8) return {std::nullopt, "truncated LC_UNIXTHREAD"};
                const uint32_t flavor = u32(off), count = u32(off + 4);
                const uint64_t bytes = uint64_t(count) * 4;
                if (bytes > cmdsize - off - 8) return {std::nullopt, "truncated thread state"};
                if (flavor != 6 || count != 68 || img.thread_entry)
                    return {std::nullopt, "unsupported LC_UNIXTHREAD state"};
                img.thread_entry = u64(off + 8 + 256);
                off += 8 + bytes;
            }
            break;
        }
        case LC_SEGMENT_64: {
            Segment s;
            s.name = fixed_name(reinterpret_cast<const char*>(f.data() + at + 8), 16);
            s.vmaddr = u64(24);
            s.vmsize = u64(32);
            s.fileoff = u64(40);
            s.filesize = u64(48);
            s.maxprot = u32(56);
            s.initprot = u32(60);
            const uint32_t nsects = u32(64);
            s.flags = u32(68);
            for (uint32_t k = 0; k < nsects; ++k) {
                const uint64_t sa = at + 72 + uint64_t(k) * 80;
                if (sa + 80 > at + cmdsize) break;
                Section c;
                c.sectname = fixed_name(reinterpret_cast<const char*>(f.data() + sa), 16);
                c.segname = fixed_name(reinterpret_cast<const char*>(f.data() + sa + 16), 16);
                rd(f, sa + 32, c.addr);
                rd(f, sa + 40, c.size);
                rd(f, sa + 48, c.offset);
                rd(f, sa + 64, c.flags);
                s.sections.push_back(std::move(c));
            }
            img.segments.push_back(std::move(s));
            break;
        }
        case LC_LOAD_DYLIB: img.dylibs.push_back({lcstr(8), DylibKind::Normal}); break;
        case LC_LOAD_WEAK_DYLIB: img.dylibs.push_back({lcstr(8), DylibKind::Weak}); break;
        case LC_REEXPORT_DYLIB: img.dylibs.push_back({lcstr(8), DylibKind::Reexport}); break;
        case LC_LAZY_LOAD_DYLIB: img.dylibs.push_back({lcstr(8), DylibKind::Lazy}); break;
        case LC_LOAD_UPWARD_DYLIB: img.dylibs.push_back({lcstr(8), DylibKind::Upward}); break;
        case LC_ID_DYLIB: img.install_name = lcstr(8); break;
        case LC_RPATH: img.rpaths.push_back(lcstr(8)); break;
        case LC_MAIN: img.entry_offset = u64(8); break;
        case LC_DYLD_INFO:
        case LC_DYLD_INFO_ONLY:
            img.rebase = {u32(8), u32(12)};
            img.bind = {u32(16), u32(20)};
            img.weak_bind = {u32(24), u32(28)};
            img.lazy_bind = {u32(32), u32(36)};
            img.exports = {u32(40), u32(44)};
            break;
        case LC_DYLD_CHAINED_FIXUPS: img.chained_fixups = {u32(8), u32(12)}; break;
        case LC_DYLD_EXPORTS_TRIE: img.exports_trie = {u32(8), u32(12)}; break;
        case LC_SYMTAB:
            img.nsyms = u32(12);
            img.symtab_syms = {u32(8), u32(12) * 16};
            img.symtab_strs = {u32(16), u32(20)};
            break;
        case LC_CODE_SIGNATURE:
            if (cmdsize != 16 || img.code_signature.present() || !u32(12))
                return {std::nullopt, "invalid LC_CODE_SIGNATURE"};
            img.code_signature = {u32(8), u32(12)};
            break;
        case LC_ENCRYPTION_INFO_64: img.encrypted = u32(16) != 0; break;
        case LC_BUILD_VERSION:
            img.platform = u32(8);
            img.minos = u32(12);
            img.sdk = u32(16);
            break;
        case LC_VERSION_MIN_IPHONEOS:
            img.platform = 2;
            img.minos = u32(8);
            img.sdk = u32(12);
            break;
        default: break;
        }
        at += cmdsize;
    }
    // Validate that every referenced table lies inside the slice.
    for (Range r : {img.rebase, img.bind, img.weak_bind, img.lazy_bind, img.exports, img.chained_fixups,
                    img.exports_trie, img.symtab_syms, img.symtab_strs, img.code_signature}) {
        if (r.present() && uint64_t(r.off) + r.size > slice_size) return {std::nullopt, "table exceeds slice"};
    }
    return {std::move(img), ""};
}

void walk_exports(const uint8_t* trie, size_t size,
                  const std::function<void(const std::string&, const ExportInfo&)>& fn) {
    if (!trie || size == 0) return;
    struct Item { uint64_t node; std::string prefix; };
    std::vector<Item> stack{{0, ""}};
    size_t guard = 0;
    while (!stack.empty() && guard++ < 50'000'000) {
        Item it = std::move(stack.back());
        stack.pop_back();
        if (it.node >= size) continue;
        const uint8_t* p = trie + it.node;
        const uint8_t* end = trie + size;
        uint64_t term = 0;
        if (!read_uleb(p, end, term)) continue;
        const uint8_t* children = p + term;
        if (term != 0) {
            ExportInfo e;
            const uint8_t* q = p;
            read_uleb(q, end, e.flags);
            if (e.flags & EXPORT_SYMBOL_FLAGS_REEXPORT) {
                read_uleb(q, end, e.other);
                const char* s = reinterpret_cast<const char*>(q);
                e.import_name = std::string(s, strnlen(s, end - q));
            } else {
                read_uleb(q, end, e.address);
                if (e.flags & EXPORT_SYMBOL_FLAGS_STUB_AND_RESOLVER) read_uleb(q, end, e.other);
            }
            fn(it.prefix, e);
        }
        if (children >= end) continue;
        const uint8_t* c = children;
        const uint8_t count = *c++;
        for (unsigned i = 0; i < count && c < end; ++i) {
            const char* label = reinterpret_cast<const char*>(c);
            const size_t len = strnlen(label, end - c);
            c += len + 1;
            uint64_t child = 0;
            if (!read_uleb(c, end, child)) break;
            stack.push_back({child, it.prefix + std::string(label, len)});
        }
    }
}

std::optional<ExportInfo> lookup_export(const uint8_t* trie, size_t size, std::string_view name) {
    if (!trie || size == 0) return std::nullopt;
    const uint8_t* end = trie + size;
    const uint8_t* p = trie;
    for (int depth = 0; depth < 4096; ++depth) {
        uint64_t term = 0;
        if (!read_uleb(p, end, term) || p + term > end) return std::nullopt;
        if (name.empty()) {
            if (term == 0) return std::nullopt;
            ExportInfo e;
            const uint8_t* q = p;
            read_uleb(q, end, e.flags);
            if (e.flags & EXPORT_SYMBOL_FLAGS_REEXPORT) {
                read_uleb(q, end, e.other);
                const char* s = reinterpret_cast<const char*>(q);
                e.import_name = std::string(s, strnlen(s, end - q));
            } else {
                read_uleb(q, end, e.address);
                if (e.flags & EXPORT_SYMBOL_FLAGS_STUB_AND_RESOLVER) read_uleb(q, end, e.other);
            }
            return e;
        }
        const uint8_t* c = p + term;
        if (c >= end) return std::nullopt;
        const uint8_t count = *c++;
        const uint8_t* next = nullptr;
        for (unsigned i = 0; i < count && c < end; ++i) {
            const char* label = reinterpret_cast<const char*>(c);
            const size_t len = strnlen(label, end - c);
            c += len + 1;
            uint64_t child = 0;
            if (!read_uleb(c, end, child)) return std::nullopt;
            if (!next && name.size() >= len && name.compare(0, len, label, len) == 0) {
                if (child >= size) return std::nullopt;
                next = trie + child;
                name.remove_prefix(len);
            }
        }
        if (!next) return std::nullopt;
        p = next;
    }
    return std::nullopt;
}

}  // namespace ipa::macho
