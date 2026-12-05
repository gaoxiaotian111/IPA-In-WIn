#include "mig_call.h"
#include "cpu.h"
#include "guest_process.h"
#include "kernel.h"
#include "layout.h"
#include <algorithm>

// Queries of the address space and copies through the kernel: mach_vm_write,
// read_overwrite, page_query, region, region_recurse, page_info, page_range_query.
// xnu-10002.81.5 mach/mach_vm.defs, mach/vm_region.h, vm/vm_user.c, vm/vm_map.c.
namespace ipa {
namespace {
constexpr int32_t kInvalidAddress = 1, kProtectionFailure = 2;

struct Usage { uint32_t resident = 0, dirty = 0; };
Usage usage_of(const GuestMemory& mem, const Region& r) {
    Usage out;
    if (const auto pages = mem.residency(r.start, r.size))
        for (uint8_t page : *pages) out.resident += page & 1, out.dirty += page >> 2 & 1;
    return out;
}
bool cache(const Region& r) { return r.start >= GuestMemory::kCacheBase && r.start < layout::kSharedRegionEnd; }
bool file(const Region& r) { return cache(r) || r.tag.find(":/") != std::string::npos; }
uint64_t object_of(const Region& r) { // only compared for equality
    // XNU's VM_OBJECT_ID identifies the object, independently of its mapping
    // address. Shared aliases keep one ID; reusing a source VA does not.
    const auto* object = r.purgeable_object ? static_cast<const void*>(r.purgeable_object.get()) :
                         r.anonymous_section.get();
    const uint64_t key = object ? uint64_t(reinterpret_cast<uintptr_t>(object)) :
                                 r.start / GuestMemory::kPage + 1;
    return key * 0x9e3779b97f4a7c15 >> 8;
}
uint8_t share_mode(const Region& r, const Usage& used) {
    if (file(r)) return 1;         // SM_COW
    return used.resident ? 2 : 3;  // SM_PRIVATE, SM_EMPTY
}
// The entry at `at` or after it. The shared region is one submap entry of the
// task's map; `inside` looks into it.
struct Entry { Region region; bool submap = false; };
std::optional<Entry> entry_at(const GuestMemory& mem, uint64_t at, bool inside) {
    const auto region = mem.next_region(at);
    if (!inside && ((at >= GuestMemory::kCacheBase && at < layout::kSharedRegionEnd) || (region && cache(*region)))) {
        Region submap;
        submap.start = GuestMemory::kCacheBase;
        submap.size = layout::kSharedRegionEnd - GuestMemory::kCacheBase;
        submap.prot = submap.max_prot = kProtRead;
        return Entry{submap, true};
    }
    if (!region) return {};
    return Entry{*region, false};
}
int32_t disposition(const GuestMemory& mem, uint64_t page) {
    const auto region = mem.region_at(page);
    const auto state = region ? mem.residency(page, GuestMemory::kPage) : std::nullopt;
    if (!state || !((*state)[0] & 1)) return 0;
    int32_t out = 1 | ((*state)[0] & 2 ? 4 : 0) | ((*state)[0] & 4 ? 8 : 0); // PRESENT, REF, DIRTY
    if (file(*region)) out |= 0x80;                                        // EXTERNAL
    if (file(*region) && (region->prot & kProtExec)) out |= 0x100;         // CS_VALIDATED
    return out;
}
// vm_map_copyin_internal and vm_map_copy_overwrite. Small copies go through a kernel
// buffer, where a page without access is reported as an invalid address.
int32_t access(const GuestMemory& mem, uint64_t at, uint64_t size, int need, bool buffered) {
    if (!size) return KERN_SUCCESS;
    if (at >= GuestMemory::kAddressLimit || size > GuestMemory::kAddressLimit - at || !mem.check(at, size, kProtNone)) return kInvalidAddress;
    return mem.check(at, size, need) ? KERN_SUCCESS : buffered ? kInvalidAddress : kProtectionFailure;
}
} // namespace

// proc_pidinfo flavors 7, 8, 22, 23 and 31: osfmk/vm/bsd_vm.c and bsd/kern/proc_info.c.
// Queries for a file skip the shared region, which is a submap.
bool Kernel::region_information(Cpu& cpu, uint32_t flavor) {
    const uint32_t size = flavor == 7 ? 96 : flavor == 31 ? 1040 : 96 + KernelFiles::kPathInfo;
    const auto fail = [&](int error) { cpu.set_x(0, uint64_t(error)); cpu.set_pstate(cpu.pstate() | 1u << 29); return true; };
    if (uint32_t(cpu.x(5)) < size) return fail(12);
    if (int32_t(cpu.x(1)) != int32_t(cpu.proc.pid)) return fail(3);
    auto& mem = cpu.proc.mem;
    std::vector<uint8_t> out(size);
    const auto put = [&](size_t at, auto value) { std::memcpy(&out[at], &value, sizeof value); };
    auto found = entry_at(mem, cpu.x(3), false);
    if (flavor != 7)
        while (found && (found->submap || !file(found->region))) found = entry_at(mem, found->region.start + found->region.size, false);
    if (!found) return fail(22);
    const auto& r = found->region;
    if (flavor == 31) {
        put(0, r.start);
        put(8, r.size);
    } else {
        const Usage used = found->submap || flavor >= 22 ? Usage{} : usage_of(mem, r);
        put(0, uint32_t(r.prot));
        put(4, uint32_t(r.max_prot));
        put(8, uint32_t(found->submap ? 0 : 1));
        put(12, uint32_t(found->submap)); // PROC_REGION_SUBMAP
        put(24, uint32_t(r.behavior));
        put(32, uint32_t(r.alias));
        if (flavor < 22) {
            put(36, used.resident);
            put(48, used.dirty);
            put(52, uint32_t(1));
            put(60, uint32_t(found->submap ? 5 : share_mode(r, used)));
            put(64, file(r) ? 0u : used.resident);
            put(68, file(r) ? used.resident : 0u);
            put(72, uint32_t(object_of(r)));
        }
        put(80, r.start);
        put(88, r.size);
    }
    if (flavor != 7) {
        const auto path = r.tag.substr(r.tag.find(":/") + 1);
        if (flavor == 31) std::memcpy(&out[16], path.data(), std::min<size_t>(path.size(), 1023));
        else if (!cpu.proc.files.path_information(cpu.proc, path, &out[96])) return fail(22);
    }
    if (!mem.write(cpu.x(4), out.data(), out.size())) return fail(14);
    cpu.set_x(0, out.size());
    cpu.set_pstate(cpu.pstate() & ~(1u << 29));
    return true;
}

bool Kernel::vm_query(Cpu& cpu, int32_t id, MigCall& m) {
    auto& mem = cpu.proc.mem;
    const auto& req = m.req;
    const bool complex = (get<uint32_t>(req, 0) & 0x80000000u) != 0;
    const auto bad = [&](size_t size) { return complex || req.size() != size; };
    const auto address = get<uint64_t>(req, 32);
    switch (id) {
    case 4806: { // mach_vm_write: one out-of-line memory descriptor
        if (!complex || req.size() != 64 || get<uint32_t>(req, 24) != 1 || req[39] != 1) return m.begin(MIG_BAD_ARGUMENTS), true;
        const auto source = get<uint64_t>(req, 28), target = get<uint64_t>(req, 52);
        const uint32_t size = get<uint32_t>(req, 60);
        if (size != get<uint32_t>(req, 40)) return m.begin(MIG_BAD_ARGUMENTS), true;
        std::vector<uint8_t> bytes(size);
        if (size && !mem.read(source, bytes.data(), size)) return m.begin(kInvalidAddress), true;
        const int32_t error = access(mem, target, size, kProtWrite, false);
        if (!error && size) mem.write(target, bytes.data(), size);
        return m.begin(error), true;
    }
    case 4808: { // mach_vm_read_overwrite
        if (bad(56)) return m.begin(MIG_BAD_ARGUMENTS), true;
        const auto size = get<uint64_t>(req, 40), target = get<uint64_t>(req, 48);
        const bool buffered = size <= 32 * 1024;
        int32_t error = access(mem, address, size, kProtRead, buffered);
        if (!error) error = access(mem, target, size, kProtWrite, buffered);
        std::vector<uint8_t> bytes(error ? 0 : size_t(size));
        if (!bytes.empty() && (!mem.read(address, bytes.data(), bytes.size()) || !mem.write(target, bytes.data(), bytes.size())))
            error = kInvalidAddress;
        m.begin(error);
        if (!error) m.push(size);
        return true;
    }
    case 4814: { // mach_vm_page_query
        if (bad(40)) return m.begin(MIG_BAD_ARGUMENTS), true;
        const int32_t state = disposition(mem, GuestMemory::page_floor(address));
        m.begin(KERN_SUCCESS);
        m.push(state);
        m.push<int32_t>(state ? 1 : 0);
        return true;
    }
    case 4815: { // mach_vm_region_recurse
        if (bad(48)) return m.begin(MIG_BAD_ARGUMENTS), true;
        const uint32_t depth = get<uint32_t>(req, 40), capacity = get<uint32_t>(req, 44);
        if (capacity < 12) return m.begin(KERN_INVALID_ARGUMENT), true; // VM_REGION_SUBMAP_SHORT_INFO_COUNT_64
        const auto found = entry_at(mem, address, depth > 0);
        if (!found) return m.begin(kInvalidAddress), true;
        const auto& r = found->region;
        const uint32_t words = capacity < 16 ? 12 : capacity < 17 ? 16 : capacity < 19 ? 17 : 19;
        const bool full = words > 12;
        const Usage used = found->submap ? Usage{} : usage_of(mem, r);
        m.begin(KERN_SUCCESS);
        m.push(r.start);
        m.push(r.size);
        m.push<uint32_t>(!found->submap && cache(r));
        m.push(words);
        m.push<int32_t>(r.prot);
        m.push<int32_t>(r.max_prot);
        m.push<int32_t>(found->submap ? 0 : 1); // VM_INHERIT_SHARE, VM_INHERIT_COPY
        m.push<uint64_t>(0); // the offset in a file is not kept with the mapping
        m.push<uint32_t>(r.alias);
        if (full) {
            m.push(used.resident);
            m.push<uint32_t>(0); // shared now private
            m.push<uint32_t>(0); // swapped out
            m.push(used.dirty);
        }
        m.push<uint32_t>(1); // ref_count
        m.push<uint16_t>(0);
        m.push<uint8_t>(!found->submap && file(r));
        m.push<uint8_t>(found->submap ? 5 : share_mode(r, used)); // SM_TRUESHARED
        m.push<int32_t>(found->submap);
        m.push<int32_t>(r.behavior);
        m.push(uint32_t(object_of(r)));
        m.push<uint32_t>(0); // user_wired_count
        if (words >= 17) m.push<uint32_t>(0); // reusable
        if (words >= 19) m.push(object_of(r));
        return true;
    }
    case 4816: { // mach_vm_region
        if (bad(48)) return m.begin(MIG_BAD_ARGUMENTS), true;
        const int32_t flavor = get<int32_t>(req, 40);
        const uint32_t capacity = get<uint32_t>(req, 44);
        const uint32_t words = flavor == 9 || flavor == 10 ? 9 : flavor == 11 ? 8 : flavor == 13 ? 9 : flavor == 12 ? 5 : 0;
        if (!words || capacity < words) return m.begin(KERN_INVALID_ARGUMENT), true;
        const auto found = entry_at(mem, address, false);
        if (!found) return m.begin(kInvalidAddress), true;
        const auto& r = found->region;
        m.begin_complex(1);
        m.push<uint32_t>(0); // object_name is IP_NULL
        m.push<uint32_t>(0);
        m.push<uint32_t>(17u << 16);
        m.ndr();
        m.push(r.start);
        m.push(r.size);
        m.push(words);
        if (words == 9 && flavor != 13) { // VM_REGION_BASIC_INFO_64
            m.push<int32_t>(r.prot);
            m.push<int32_t>(r.max_prot);
            m.push<int32_t>(found->submap ? 0 : 1);
            m.push<int32_t>(0); // is_shared
            m.push<int32_t>(found->submap);
            m.push<uint64_t>(0);
            m.push<int32_t>(r.behavior);
            m.push<uint32_t>(0);
            return true;
        }
        const Usage used = found->submap ? Usage{} : usage_of(mem, r);
        if (flavor == 12) { // VM_REGION_TOP_INFO
            m.push(uint32_t(object_of(r)));
            m.push<uint32_t>(1);
            m.push(file(r) ? 0u : used.resident);
            m.push(file(r) ? used.resident : 0u);
            m.push<uint32_t>(share_mode(r, used));
            return true;
        }
        m.push<int32_t>(r.prot);
        m.push<uint32_t>(r.alias);
        m.push(used.resident);
        m.push<uint32_t>(0);
        m.push<uint32_t>(0);
        m.push(used.dirty);
        m.push<uint32_t>(1);
        m.push<uint16_t>(0);
        m.push<uint8_t>(file(r));
        m.push<uint8_t>(share_mode(r, used));
        if (flavor == 13) m.push<uint32_t>(0);
        return true;
    }
    case 4819: { // mach_vm_page_info, VM_PAGE_INFO_BASIC
        const uint32_t count = get<uint32_t>(req, 44);
        if (bad(48)) return m.begin(MIG_BAD_ARGUMENTS), true;
        if (get<int32_t>(req, 40) != 1 || (count != 8 && count != 7)) return m.begin(KERN_INVALID_ARGUMENT), true;
        if (address >= GuestMemory::kAddressLimit) return m.begin(kInvalidAddress), true;
        const auto region = mem.region_at(address);
        m.begin(KERN_SUCCESS);
        m.push(count);
        m.push(disposition(mem, GuestMemory::page_floor(address)));
        m.push<int32_t>(region ? 1 : 0);
        m.push<uint64_t>(region ? object_of(*region) : 0);
        m.push<uint64_t>(region ? address - region->start : 0);
        m.push<int32_t>(0);
        if (count == 8) m.push<int32_t>(0);
        return true;
    }
    case 4820: { // mach_vm_page_range_query
        if (bad(64)) return m.begin(MIG_BAD_ARGUMENTS), true;
        const auto size = get<uint64_t>(req, 40), target = get<uint64_t>(req, 48), capacity = get<uint64_t>(req, 56);
        const uint64_t start = GuestMemory::page_floor(address), end = GuestMemory::page_ceil(address + size);
        if (end < start || end - start < size || capacity > UINT32_MAX) return m.begin(KERN_INVALID_ARGUMENT), true;
        const uint64_t pages = std::min((end - start) / GuestMemory::kPage, capacity);
        for (uint64_t i = 0; i < pages; ++i)
            if (!mem.store(target + i * 4, disposition(mem, start + i * GuestMemory::kPage))) return m.begin(10), true; // copyout
        m.begin(KERN_SUCCESS);
        m.push(pages);
        return true;
    }
    default: return false;
    }
}
} // namespace ipa
