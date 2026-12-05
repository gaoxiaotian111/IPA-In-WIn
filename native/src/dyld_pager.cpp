// Private dyld mappings, xnu-10002.81.5 bsd/vm/vm_unix.c
// map_with_linking_np and osfmk/vm/vm_dyld_pager.c.
#include "guest_process.h"
#include <algorithm>
#include <cstdio>
#include <cstring>
#include <span>

namespace ipa {
namespace {
using Bytes = std::span<const uint8_t>;
constexpr uint64_t page_size = GuestMemory::kPage;

// osfmk/mach/dyld_pager.h, mwl_region and mwl_info_hdr (LP64).
struct Mapping {
    int32_t fd;
    uint32_t prot;
    uint64_t offset, address, size;
};
struct LinkInfo {
    uint32_t version;
    uint16_t page, format;
    uint32_t binds_offset, binds_count, chains_offset, chains_size;
    uint64_t slide, image_address;
};
static_assert(sizeof(Mapping) == 32 && sizeof(LinkInfo) == 40);

bool contains(uint64_t limit, uint64_t offset, uint64_t size) {
    return offset <= limit && size <= limit - offset;
}

template<class T> T field(Bytes bytes, size_t at) {
    T value;
    std::memcpy(&value, bytes.data() + at, sizeof value);
    return value;
}

struct ChainSegment {
    uint64_t address;
    Bytes starts; // array of 16-bit offsets indexed by page
};

bool read_chains(Bytes chains, const LinkInfo& info, std::vector<ChainSegment>& segments) {
    // vm_dyld_pager.c fixupPage; EXTERNAL_HEADERS/mach-o/fixup-chains.h.
    const auto count = field<uint32_t>(chains, 0);
    if (!contains(chains.size(), 4, uint64_t(count) * 4)) return false;
    for (uint32_t i = 0; i < count; ++i) {
        const size_t offset = field<uint32_t>(chains, 4 + i * 4);
        if (!offset) continue; // segment has no chains
        if (!contains(chains.size(), offset, 22)) return false;
        const auto seg = chains.subspan(offset);
        const auto size = field<uint32_t>(seg, 0);
        const size_t pages = field<uint16_t>(seg, 20);
        const auto vm_offset = field<uint64_t>(seg, 8);
        if (size > seg.size() || !contains(size, 22, pages * 2) ||
            field<uint16_t>(seg, 4) != page_size || field<uint16_t>(seg, 6) != info.format ||
            !contains(GuestMemory::kAddressLimit, info.image_address, vm_offset)) return false;
        segments.push_back({info.image_address + vm_offset, seg.subspan(22, pages * 2)});
    }
    return true;
}

bool link_page(std::span<uint8_t> page, uint64_t address, const std::vector<ChainSegment>& segments,
               const LinkInfo& info, Bytes binds, size_t& fixed) {
    const auto seg = std::find_if(segments.begin(), segments.end(), [&](const ChainSegment& s) {
        return address >= s.address && (address - s.address) / page_size < s.starts.size() / 2;
    });
    if (seg == segments.end()) return false;
    size_t at = field<uint16_t>(seg->starts, 2 * ((address - seg->address) / page_size));
    if (at == 0xffff) return true; // DYLD_CHAINED_PTR_START_NONE

    // vm_dyld_pager.c fixupPage64 and fixupPageAuth64. In this guest's
    // PAC-off CPU configuration authenticated pointers hold the plain target.
    const bool arm64e = info.format != 2 && info.format != 6;
    const auto adjust = (info.format == 2 || info.format == 1) ? info.slide : info.image_address;
    for (;;) {
        if (!contains(page.size(), at, 8)) return false;
        const auto word = field<uint64_t>(page, at);
        const bool auth = arm64e && (word >> 63);
        const bool bind = (word >> (arm64e ? 62 : 63)) & 1;
        const auto next = (word >> 51) & (arm64e ? 0x7ff : 0xfff);
        uint64_t target;
        if (bind) {
            const auto ordinal = word & 0xffffff;
            if (ordinal >= info.binds_count) return false;
            target = field<uint64_t>(binds, ordinal * 8);
            if (!arm64e) target += (word >> 24) & 0xff;
            else if (!auth) {
                const uint64_t addend = (word >> 32) & 0x7ffff;
                target += (addend ^ 0x40000) - 0x40000;
            }
        } else if (auth) {
            target = info.image_address + uint32_t(word);
        } else if (arm64e) {
            target = adjust + (word & 0x7ffffffffffULL) + (((word >> 43) & 0xff) << 56);
        } else {
            target = adjust + (word & 0xfffffffffULL) + (((word >> 36) & 0xff) << 56);
        }
        std::memcpy(page.data() + at, &target, sizeof target);
        ++fixed;
        if (!next) return true;
        at += next * (arm64e ? 8 : 4);
    }
}
}

int KernelFiles::map_with_linking(Cpu& c, std::string& stop) {
    // vm_unix.c map_with_linking_np translates validation/copyin failures
    // to EINVAL. Limits from mach/dyld_pager.h and vm/vm_dyld_pager.h.
    const uint32_t count = uint32_t(c.x(1)), size = uint32_t(c.x(3));
    if (c.proc.kernel.disallow_map_with_linking || !count || count > 5 ||
        size <= sizeof(LinkInfo) || size >= 64 * 1024 * 1024) return 22;
    std::vector<Mapping> regions(count);
    std::vector<uint8_t> blob(size);
    auto& mem = c.proc.mem;
    if (!mem.read(c.x(0), regions.data(), count * sizeof(Mapping)) ||
        !mem.read(c.x(2), blob.data(), size)) return 22;
    const auto info = field<LinkInfo>(blob, 0);
    const auto bind_size = uint64_t(info.binds_count) * (info.format == 3 ? 4 : 8);
    if (info.version != 7 || info.page != page_size || !contains(size, info.binds_offset, bind_size) ||
        info.chains_size < 8 || !contains(size, info.chains_offset, info.chains_size)) return 22;
    const auto descriptor = descriptors_.find(regions.front().fd);
    if (descriptor == descriptors_.end()) return 22;
    const auto node = descriptor->second.file->node;
    if (!node || node->directory || (descriptor->second.file->flags & 3) == 1) return 22;
    for (const auto& r : regions) {
        // mach/shared_region.h VM_PROT_ZF, mach/vm_prot.h VM_PROT_TPRO.
        if (r.fd != regions.front().fd || (r.prot & (4 | 0x10)) ||
            ((r.prot & 0x200) && !(r.prot & 2))) return 22;
        // ubc_subr.c ubc_cs_is_range_codesigned: one authenticated cs_blob
        // covers the whole nonempty slice-relative file interval.
        const auto it = node->signatures.upper_bound(r.offset);
        if (!r.size || it == node->signatures.begin()) return 22;
        const auto& [base, sig] = *std::prev(it);
        if (!contains(sig.end_offset, r.offset - base, r.size)) return 22;
        if (!contains(GuestMemory::kAddressLimit, r.address, r.size) || r.offset >= node->size()) return 22;
        if ((r.prot & ~3u) || ((r.address | r.size | r.offset) & (page_size - 1))) {
            stop = "unaligned region or extended protections " + std::to_string(r.prot) + " are not implemented";
            return 0;
        }
    }
    // vm_dyld_pager.c fixupPage: the five userland 64-bit pointer formats
    // defined by mach-o/fixup-chains.h. Other formats need a separate pager.
    if (info.format != 1 && info.format != 2 && info.format != 6 && info.format != 9 && info.format != 12) {
        stop = "pointer format " + std::to_string(info.format) + " is not implemented";
        return 0;
    }
    const auto bytes = Bytes(blob);
    const auto binds = bytes.subspan(info.binds_offset, bind_size);
    std::vector<ChainSegment> segments;
    if (!read_chains(bytes.subspan(info.chains_offset, info.chains_size), info, segments)) {
        stop = "invalid chained segment table"; return 0;
    }
    // Materialize all private pages before replacing any mapping. The JIT
    // uses resident host pages; the immutable vnode retains the chain words.
    std::vector<std::vector<uint8_t>> images;
    size_t fixed = 0;
    for (const auto& r : regions) {
        auto& image = images.emplace_back(size_t(r.size));
        node->read_bytes(r.offset, image.data(), std::min(r.size, node->size() - r.offset));
        for (size_t p = 0; p < r.size; p += page_size) {
            if (!link_page(std::span(image).subspan(p, page_size), r.address + p, segments, info, binds, fixed)) {
                stop = "invalid chain or bind ordinal at guest page " + std::to_string(r.address + p);
                return 0;
            }
        }
    }
    for (size_t i = 0; i < regions.size(); ++i) {
        const auto& r = regions[i];
        // vm_dyld_pager.c vm_map_with_linking: fixed private mapping and
        // identical current/max protections, masked with VM_PROT_DEFAULT.
        if (!mem.map(r.address, r.size, 3, "dyld-pager:" + node->path, true, int(r.prot)) ||
            !mem.write(r.address, images[i].data(), images[i].size()) ||
            !mem.protect(r.address, r.size, int(r.prot))) {
            stop = "could not install linked private mapping"; return 0;
        }
    }
    if (c.proc.opts.trace_kernel) std::fprintf(stderr, "[dyld-pager] %s format=%u regions=%u fixups=%zu\n",
                                             node->path.c_str(), unsigned(info.format), count, fixed);
    return 0;
}
}
