#include "guest_memory.h"
#include "file_page.h"
#include <atomic>

#include <algorithm>
#include <bit>
#include <mutex>
#include <random>
#include <stdexcept>

#ifdef _WIN32
#define WIN32_LEAN_AND_MEAN
#define NOMINMAX
#include <windows.h>
#include <psapi.h>
#else
#include <sys/mman.h>
#endif

namespace ipa {

namespace {

constexpr uint64_t image_base = 0x100000000; // lower bound of the arm64 app map
// Only destruction and a cross-map purge need this lock. Ordinary faults,
// reads, writes and mapping operations retain their existing per-map locks.
std::mutex memory_lifetime_mutex;
std::set<GuestMemory*> live_memories;
// Independent of map lifetime locking: object creation already owns a map
// lock, while a purge takes map locks after pinning their lifetimes.
std::mutex purgeable_registry_mutex;
std::vector<std::weak_ptr<PurgeableObject>> live_purgeable_objects;
std::map<const void*, std::weak_ptr<SharedAnonymousObject>> live_anonymous_objects;

std::shared_ptr<SharedAnonymousObject> anonymous_object_for(const std::shared_ptr<void>& section) {
    std::lock_guard registry(purgeable_registry_mutex);
    auto& weak = live_anonymous_objects[section.get()];
    if (auto object = weak.lock()) return object;
    auto object = std::make_shared<SharedAnonymousObject>();
    object->section = section;
    weak = object;
    return object;
}

void observe_anonymous_range(const std::shared_ptr<SharedAnonymousObject>& object, uint64_t offset, uint64_t size) {
    if (!object) return;
    std::lock_guard lock(object->mutex);
    for (uint64_t page = offset / GuestMemory::kPage, end = (offset + size) / GuestMemory::kPage; page < end; ++page)
        object->observed[page / 64] |= uint64_t{1} << (page % 64);
}

// The object's mutex is held. Native IOSurface accesses bypass GuestMemory,
// so include their actual working-set pages without touching demand-zero RAM.
bool observe_anonymous_host_pages(SharedAnonymousObject& object) {
#ifdef _WIN32
    if (!object.host_view || !object.host_view_size) return true;
    constexpr size_t host_page = 4096;
    PSAPI_WORKING_SET_EX_INFORMATION pages[1024]{};
    uint64_t offsets[1024]{};
    auto* base = static_cast<uint8_t*>(object.host_view.get());
    size_t count = 0;
    auto flush = [&] {
        if (!count) return true;
        if (!QueryWorkingSetEx(GetCurrentProcess(), pages, DWORD(count * sizeof(pages[0])))) return false;
        for (size_t i = 0; i < count; ++i) {
            if (!pages[i].VirtualAttributes.Valid) continue;
            const uint64_t page = offsets[i] / GuestMemory::kPage;
            object.observed[page / 64] |= uint64_t{1} << (page % 64);
        }
        count = 0;
        return true;
    };
    for (uint64_t offset = 0; offset < object.host_view_size; offset += GuestMemory::kPage) {
        const uint64_t page = offset / GuestMemory::kPage;
        const auto word = object.observed.find(page / 64);
        if (word != object.observed.end() && (word->second & (uint64_t{1} << (page % 64)))) continue;
        for (uint64_t inner = 0; inner < GuestMemory::kPage; inner += host_page) {
            offsets[count] = offset + inner;
            pages[count++].VirtualAddress = base + offset + inner;
            if (count == 1024 && !flush()) return false;
        }
    }
    return flush();
#else
    (void)object;
    return true;
#endif
}

void add_anonymous_object_pages(GuestMemory::VmPageCounts& counts, const std::shared_ptr<SharedAnonymousObject>& object) {
    std::lock_guard lock(object->mutex);
    observe_anonymous_host_pages(*object);
    for (const auto& [word, bits] : object->observed) {
        uint64_t pending = bits;
        while (pending) {
            const uint64_t offset = (word * 64 + std::countr_zero(pending)) * GuestMemory::kPage;
            pending &= pending - 1;
            const bool wired = object->wired_offsets.contains(offset);
            auto [seen, added] = counts.object_pages.emplace(std::make_pair(object->section.get(), offset),
                GuestMemory::VmPageCounts::ObjectPage{wired, false});
            if (added) { if (wired) ++counts.wired; else ++counts.active; }
            else if (wired && !seen->second.wired) { seen->second.wired = true; --counts.active; ++counts.wired; }
        }
    }
}

void add_purgeable_object_pages(GuestMemory::VmPageCounts& counts, const std::shared_ptr<PurgeableObject>& object) {
    std::lock_guard object_lock(object->mutex);
    const bool is_volatile = object->state == 1;
    for (uint64_t i = 0; i < object->size / GuestMemory::kPage; ++i) {
        if (!(object->committed[i / 64] & (uint64_t{1} << (i % 64)))) continue;
        const bool wired = object->wired_offsets.contains(i * GuestMemory::kPage);
        auto [seen, added] = counts.object_pages.emplace(std::make_pair(object.get(), i * GuestMemory::kPage),
            GuestMemory::VmPageCounts::ObjectPage{wired, is_volatile && !wired});
        if (!added) {
            if (wired && !seen->second.wired) {
                seen->second.wired = true;
                --counts.active;
                ++counts.wired;
                if (seen->second.purgeable) { --counts.purgeable; seen->second.purgeable = false; }
            }
            continue;
        }
        if (wired) ++counts.wired;
        else ++counts.active;
        if (is_volatile && !wired) ++counts.purgeable;
    }
}
#ifdef _WIN32
DWORD win_prot(int prot) {
    // Guest execute permission is enforced by the JIT's code fetch, the host
    // only needs read/write.
    if (prot & kProtWrite) return PAGE_READWRITE;
    if (prot & kProtRead) return PAGE_READONLY;
    if (prot & kProtExec) return PAGE_READONLY;  // execute-only: JIT reads code via host
    return PAGE_NOACCESS;
}
bool page_views(uint64_t addr) {
    return (addr >= image_base && addr < GuestMemory::kCacheBase) ||
           (addr >= GuestMemory::kCacheEnd && addr < GuestMemory::kSectionBase);
}
// VirtualAlloc2/MapViewOfFile3 placeholder views can be 16 KiB. Keep the
// surrounding private reservations contiguous for ordinary dynarmic fastmem.
template<class Operation>
bool host_ranges(uint8_t* base, uint64_t addr, uint64_t size, Operation operation) {
    while (size) {
        bool in_view_area = page_views(addr);
        uint64_t part = size;
        // The surrounding reservations end at these addresses.
        for (auto boundary : {image_base, GuestMemory::kCacheBase, GuestMemory::kCacheEnd, GuestMemory::kFileViewEnd,
                              GuestMemory::kSectionBase, GuestMemory::kSectionEnd})
            if (addr < boundary) part = std::min(part, boundary - addr);
        const auto rest_of_allocation = [&] {
            MEMORY_BASIC_INFORMATION info{};
            if (!VirtualQuery(base + addr, &info, sizeof info)) return uint64_t(0);
            return std::min<uint64_t>(part, static_cast<uint8_t*>(info.BaseAddress) + info.RegionSize - (base + addr));
        };
        // Views, committed ranges and holes are separate allocations, and no
        // call of Windows goes across the boundary of two of them.
        if (addr >= GuestMemory::kCacheBase && addr < GuestMemory::kCacheEnd && !(part = rest_of_allocation())) return false;
        if (!operation(addr, part, in_view_area)) {
            // A query walks the pages of the allocation, so it is left until a call fails.
            const uint64_t whole = part;
            if (!in_view_area || !(part = rest_of_allocation()) || part == whole || !operation(addr, part, in_view_area)) return false;
        }
        addr += part;
        size -= part;
    }
    return true;
}
bool isolate_placeholder(uint8_t* address) {
    MEMORY_BASIC_INFORMATION info{};
    if (!VirtualQuery(address, &info, sizeof info) || info.State != MEM_RESERVE) return false;
    if (info.AllocationBase == address && info.RegionSize == GuestMemory::kPage) return true;
    return VirtualFree(address, GuestMemory::kPage, MEM_RELEASE | MEM_PRESERVE_PLACEHOLDER) != FALSE;
}
// Turns exactly this range of placeholders into one: splits at both ends, then
// joins the pieces earlier mappings left behind.
bool isolate_placeholders(uint8_t* address, uint64_t size) {
    uint8_t* const end = address + size;
    unsigned pieces = 0;
    for (uint8_t* a = address; a < end; ++pieces) {
        MEMORY_BASIC_INFORMATION info{};
        if (!VirtualQuery(a, &info, sizeof info) || info.State != MEM_RESERVE) return false;
        const uint64_t part = std::min<uint64_t>(end - a, info.RegionSize);
        if ((info.AllocationBase != a || info.RegionSize != part) &&
            !VirtualFree(a, part, MEM_RELEASE | MEM_PRESERVE_PLACEHOLDER)) return false;
        a += part;
    }
    return pieces <= 1 || VirtualFree(address, size, MEM_RELEASE | MEM_COALESCE_PLACEHOLDERS);
}
// One allocation for the whole range. Windows splits it when a part is released.
bool commit_private(uint8_t* address, uint64_t size, DWORD protection = PAGE_READWRITE) {
    return isolate_placeholders(address, size) &&
        VirtualAlloc2(GetCurrentProcess(), address, size, MEM_REPLACE_PLACEHOLDER | MEM_RESERVE | MEM_COMMIT,
                      protection, nullptr, 0) == address;
}
#else
int posix_prot(int prot) {
    int p = PROT_NONE;
    if (prot & kProtRead) p |= PROT_READ;
    if (prot & kProtWrite) p |= PROT_READ | PROT_WRITE;
    if (prot & kProtExec) p |= PROT_READ;
    return p;
}
#endif

}  // namespace

GuestMemory::GuestMemory() {
#ifdef _WIN32
    base_ = static_cast<uint8_t*>(VirtualAlloc2(GetCurrentProcess(), nullptr, kAddressLimit,
        MEM_RESERVE | MEM_RESERVE_PLACEHOLDER, PAGE_NOACCESS, nullptr, 0));
    if (base_) {
        if (!VirtualFree(ptr(kFileViewBase), kFileViewEnd - kFileViewBase, MEM_RELEASE | MEM_PRESERVE_PLACEHOLDER) ||
            !VirtualFree(ptr(kSectionBase), kSectionEnd - kSectionBase, MEM_RELEASE | MEM_PRESERVE_PLACEHOLDER)) {
            VirtualFree(base_, 0, MEM_RELEASE);
            throw std::runtime_error("cannot split guest shared-file view reservation");
        }
        auto reserve = [&](uint64_t start, uint64_t size) {
            return VirtualAlloc2(GetCurrentProcess(), ptr(start), size, MEM_REPLACE_PLACEHOLDER | MEM_RESERVE,
                                 PAGE_NOACCESS, nullptr, 0) == ptr(start);
        };
        if (!VirtualFree(ptr(kCacheBase), kCacheEnd - kCacheBase, MEM_RELEASE | MEM_PRESERVE_PLACEHOLDER) ||
            !VirtualFree(ptr(image_base), kCacheBase - image_base, MEM_RELEASE | MEM_PRESERVE_PLACEHOLDER) ||
            !reserve(0, image_base) || !reserve(kCacheBase, kCacheEnd - kCacheBase) ||
            !reserve(kSectionEnd, kAddressLimit - kSectionEnd)) {
            for (auto start : {uint64_t(0), image_base, kCacheBase, kCacheEnd, kFileViewBase, kFileViewEnd, kSectionBase, kSectionEnd})
                VirtualFree(ptr(start), 0, MEM_RELEASE);
            throw std::runtime_error("cannot reserve guest private memory on either side of shared-file views");
        }
    }
#else
    void* p = mmap(nullptr, kAddressLimit, PROT_NONE, MAP_PRIVATE | MAP_ANONYMOUS | MAP_NORESERVE, -1, 0);
    base_ = p == MAP_FAILED ? nullptr : static_cast<uint8_t*>(p);
#endif
    if (!base_) throw std::runtime_error("cannot reserve guest address space");
#ifdef _WIN32
    // Zero and free of charge until used.
    resident_ = static_cast<std::atomic<uint64_t>*>(VirtualAlloc(nullptr, kAddressLimit / kPage / 8, MEM_RESERVE | MEM_COMMIT, PAGE_READWRITE));
    if (!resident_) throw std::runtime_error("cannot allocate the table of resident pages");
#endif
    std::lock_guard lifetime(memory_lifetime_mutex);
    live_memories.insert(this);
}

GuestMemory::~GuestMemory() {
    closing_ = true;
    if (cache_refresh_task_.valid()) cache_refresh_task_.wait();
    std::lock_guard lifetime(memory_lifetime_mutex);
    std::unique_lock lock(mutex_);
    live_memories.erase(this);
    for (const auto& [start, region] : regions_) observe_anonymous_pages(start, region.size);
    for (const auto& [page, _] : wire_depth_) account_purgeable_wire(page, false);
#ifdef _WIN32
    VirtualFree(resident_, 0, MEM_RELEASE);
    // Split placeholders, private pages and section views are each released
    // once, even when different protections split a Windows allocation.
    for (auto [begin, end] : {std::pair(kSectionBase, kSectionEnd), std::pair(image_base, kSectionBase)})
        for (uint64_t a = begin; a < end;) {
            MEMORY_BASIC_INFORMATION info{};
            if (!VirtualQuery(ptr(a), &info, sizeof info) || !info.RegionSize) break;
            const uint64_t next = a + info.RegionSize;
            if (info.AllocationBase == ptr(a)) {
                if (info.Type == MEM_MAPPED) UnmapViewOfFile(ptr(a));
                else VirtualFree(ptr(a), 0, MEM_RELEASE);
            }
            a = next;
        }
    VirtualFree(ptr(kSectionEnd), 0, MEM_RELEASE);
    VirtualFree(base_, 0, MEM_RELEASE);
#else
    munmap(base_, kAddressLimit);
#endif
}

void report_host_memory(uint64_t wanted, unsigned long error) {
#ifdef _WIN32
    // Other programs can use up what Windows may hand out. The application then
    // fails in its own way, far from the cause: name the cause in the log. Studio
    // looks for this line.
    MEMORYSTATUSEX memory{sizeof memory};
    const bool refused = error == ERROR_COMMITMENT_LIMIT || error == ERROR_NOT_ENOUGH_QUOTA || error == ERROR_NOT_ENOUGH_MEMORY;
    if (!GlobalMemoryStatusEx(&memory) || (!refused && memory.ullAvailPageFile > wanted + (uint64_t(512) << 20))) return;
    static std::atomic<bool> reported = false;
    if (reported.exchange(true)) return;
    std::fprintf(stderr, "[memory] Windows has %llu MB of %llu MB left, the application asked for %llu MB\n",
                 memory.ullAvailPageFile >> 20, memory.ullTotalPageFile >> 20, (unsigned long long)(wanted >> 20));
    std::fflush(stderr);
#else
    (void)wanted; (void)error;
#endif
}

bool GuestMemory::host_commit(uint64_t addr, uint64_t size, int prot, bool fresh) {
#ifdef _WIN32
    // Decommit first so a replaced (fixed) range comes back as fresh zero
    // pages; MEM_COMMIT alone keeps the old contents of committed pages.
    // Freshly committed pages are zero, so no memset (which would touch and
    // charge every page of large reservations up front).
    uint64_t committed = 0;
    bool ok = fresh || host_decommit(addr, size);
    while (ok && committed < size) {
        const uint64_t a = addr + committed;
        uint64_t n = size - committed;
        for (auto boundary : {image_base, kCacheBase, kCacheEnd, kFileViewEnd, kSectionBase, kSectionEnd})
            if (a < boundary) n = std::min(n, boundary - a);
        if (page_views(a)) ok = commit_private(ptr(a), n, win_prot(prot));
        else ok = host_ranges(base_, a, n, [&](uint64_t part, uint64_t bytes, bool) {
            return VirtualAlloc(ptr(part), bytes, MEM_COMMIT, win_prot(prot)) != nullptr;
        });
        if (ok) committed += n;
    }
    if (!ok) report_host_memory(size, GetLastError());
    if (!ok && fresh && committed) host_decommit(addr, committed);
#else
    file_pages_.erase(file_pages_.lower_bound(addr), file_pages_.lower_bound(addr + size));
    // MAP_FIXED over our own reservation gives fresh zero pages.
    void* p = mmap(base_ + addr, size, posix_prot(prot), MAP_PRIVATE | MAP_ANONYMOUS | MAP_FIXED | MAP_NORESERVE, -1, 0);
    bool ok = p != MAP_FAILED;
#endif
    if (ok) {
        zero_fills_ += size / kPage;
        wire_depth_.erase(wire_depth_.lower_bound(addr), wire_depth_.lower_bound(addr + size));
    }
    return ok;
}

bool GuestMemory::host_protect(uint64_t addr, uint64_t size, int prot) {
#ifdef _WIN32
    return host_ranges(base_, addr, size, [&](uint64_t a, uint64_t n, bool) {
        DWORD old;
        return VirtualProtect(ptr(a), n, win_prot(prot), &old) != FALSE;
    });
#else
    return mprotect(base_ + addr, size, posix_prot(prot)) == 0;
#endif
}

bool GuestMemory::host_decommit(uint64_t addr, uint64_t size) {
    // Unmapping releases user wiring along with the mapping (vm_map_delete).
#ifdef _WIN32
    observe_anonymous_pages(addr, size);
    forget_resident(addr, size);
    bool ok = host_ranges(base_, addr, size, [&](uint64_t a, uint64_t n, bool view_area) {
        if (!view_area) {
            if (a >= kCacheBase && a < kCacheEnd) {
                // A view of a cache file goes as a whole and leaves a reservation.
                MEMORY_BASIC_INFORMATION info{};
                if (!VirtualQuery(ptr(a), &info, sizeof info)) return false;
                if (info.State == MEM_RESERVE) return true;
                if (info.Type == MEM_MAPPED) {
                    if (info.AllocationBase != ptr(a) || info.RegionSize != n ||
                        !UnmapViewOfFile2(GetCurrentProcess(), ptr(a), MEM_PRESERVE_PLACEHOLDER)) return false;
                    return VirtualAlloc2(GetCurrentProcess(), ptr(a), n, MEM_REPLACE_PLACEHOLDER | MEM_RESERVE, PAGE_NOACCESS, nullptr, 0) == ptr(a);
                }
            }
            return VirtualFree(ptr(a), n, MEM_DECOMMIT) != FALSE;
        }
        const auto file = file_pages_.lower_bound(a);
        const auto section = section_pages_.lower_bound(a);
        if ((file != file_pages_.end() && file->first < a + n) || (section != section_pages_.end() && section->first < a + n)) {
            if (n != kPage) return false; // the pages before it, and then each view
            if (!UnmapViewOfFile2(GetCurrentProcess(), ptr(a), MEM_PRESERVE_PLACEHOLDER)) return false;
            if (wire_depth_.contains(a) && section_pages_.contains(a)) account_purgeable_wire(a, false);
            file_pages_.erase(a);
            section_pages_.erase(a);
            return true;
        }
        // Anonymous section views are mapped one guest page at a time.
        // An uncommitted hole is a placeholder and can be left in place.
        MEMORY_BASIC_INFORMATION info{};
        if (!VirtualQuery(ptr(a), &info, sizeof info) || info.RegionSize < n) return false;
        if (info.Type == MEM_MAPPED) {
            return n == kPage && info.AllocationBase == ptr(a) &&
                   UnmapViewOfFile2(GetCurrentProcess(), ptr(a), MEM_PRESERVE_PLACEHOLDER);
        }
        if (info.State == MEM_RESERVE) return true;
        return VirtualFree(ptr(a), n, MEM_RELEASE | MEM_PRESERVE_PLACEHOLDER) != FALSE;
    });
#else
    file_pages_.erase(file_pages_.lower_bound(addr), file_pages_.lower_bound(addr + size));
    void* p = mmap(base_ + addr, size, PROT_NONE, MAP_PRIVATE | MAP_ANONYMOUS | MAP_FIXED | MAP_NORESERVE, -1, 0);
    bool ok = p != MAP_FAILED;
#endif
    if (ok) {
        for (auto it = wire_depth_.lower_bound(addr); it != wire_depth_.end() && it->first < addr + size; ++it)
            account_purgeable_wire(it->first, false);
        wire_depth_.erase(wire_depth_.lower_bound(addr), wire_depth_.lower_bound(addr + size));
    }
    return ok;
}

bool GuestMemory::isolate_range(uint64_t addr, uint64_t size) {
#ifdef _WIN32
    return isolate_placeholders(ptr(addr), size);
#else
    (void)addr; (void)size;
    return false;
#endif
}

void GuestMemory::observe_anonymous_pages(uint64_t address, uint64_t size) const {
#ifdef _WIN32
    if (!size) return;
    const uint64_t end = address + size;
    auto it = regions_.upper_bound(address);
    if (it != regions_.begin()) --it;
    for (; it != regions_.end() && it->first < end; ++it) {
        const auto& region = it->second;
        const uint64_t low = std::max(address, region.start), high = std::min(end, region.start + region.size);
        if (low >= high) continue;
        const auto first_section = section_pages_.lower_bound(low);
        if (!region.anonymous_object && (first_section == section_pages_.end() || first_section->first >= high)) continue;
        for (uint64_t at = low; at < high; at += kPage) {
            auto object = region.anonymous_object;
            uint64_t offset = at - region.object_origin;
            if (!object) {
                const auto section = section_pages_.find(at);
                if (section == section_pages_.end() || !section->second.anonymous_object) continue;
                object = section->second.anonymous_object;
                offset = section->second.offset;
            }
            bool seen = is_resident(at);
            // Sparse sections install a view only through touch_sparse, which
            // records the page. Eager read-only views can fault in without a
            // callback, so query their actual working set before they go away.
            if (!seen && !region.sparse) {
                PSAPI_WORKING_SET_EX_INFORMATION pages[kPage / 4096]{};
                for (size_t i = 0; i < kPage / 4096; ++i) pages[i].VirtualAddress = ptr(at + i * 4096);
                if (QueryWorkingSetEx(GetCurrentProcess(), pages, sizeof pages))
                    for (const auto& page : pages) seen = seen || page.VirtualAttributes.Valid;
            }
            if (seen) observe_anonymous_range(object, offset, kPage);
        }
    }
#else
    (void)address; (void)size;
#endif
}

void GuestMemory::bind_anonymous_object(const std::shared_ptr<SharedAnonymousObject>& object) {
#ifdef _WIN32
    for (auto& [start, region] : regions_) {
        if (region.anonymous_section != object->section || region.purgeable_object) continue;
        if (!region.anonymous_object) {
            std::lock_guard object_lock(object->mutex);
            for (auto w = wire_depth_.lower_bound(start); w != wire_depth_.end() && w->first < start + region.size; ++w)
                ++object->wired_offsets[w->first - region.object_origin];
        }
        region.anonymous_object = object;
        region.aliased = true;
        observe_anonymous_pages(start, region.size);
    }
    for (auto& [at, page] : section_pages_) {
        if (page.handle != object->section) continue;
        if (!page.anonymous_object && wire_depth_.contains(at)) {
            std::lock_guard object_lock(object->mutex);
            ++object->wired_offsets[page.offset];
        }
        page.anonymous_object = object;
        auto region = std::prev(regions_.upper_bound(at));
        region->second.aliased = true;
        observe_anonymous_pages(at, kPage);
    }
#else
    (void)object;
#endif
}

bool GuestMemory::map_cache_views(const std::vector<FileView>& views, const std::string& tag) {
#ifdef _WIN32
    std::unique_lock lock(mutex_);
    const auto existing = regions_.lower_bound(kCacheBase);
    if (existing != regions_.end() && existing->first < kCacheEnd) return false;
    if (!VirtualFree(ptr(kCacheBase), kCacheEnd - kCacheBase, MEM_RELEASE | MEM_PRESERVE_PLACEHOLDER)) return false;
    bool ok = true;
    for (const auto& v : views) {
        HANDLE retained = nullptr;
        if (!DuplicateHandle(GetCurrentProcess(), static_cast<HANDLE>(v.section), GetCurrentProcess(),
                             &retained, 0, FALSE, DUPLICATE_SAME_ACCESS)) return false;
        cache_file_backings_.push_back({v.addr, v.size, v.offset, v.file_id, std::shared_ptr<void>(retained, CloseHandle)});
        if (v.addr < kCacheBase || v.addr >= kCacheEnd || v.size > kCacheEnd - v.addr || ((v.addr | v.size) & (kPage - 1)) ||
            !isolate_range(v.addr, v.size) ||
            MapViewOfFile3(static_cast<HANDLE>(v.section), GetCurrentProcess(), ptr(v.addr), v.offset, v.size,
                           MEM_REPLACE_PLACEHOLDER, PAGE_READONLY, nullptr, 0) != ptr(v.addr)) { ok = false; break; }
        regions_.emplace(v.addr, Region{v.addr, v.size, v.prot, tag, v.max_prot, 0, 0, nullptr, false,
                                        !(v.max_prot & (kProtWrite | kProtExec)), v.file_id});
    }
    // The holes become ordinary reservations again, for the private mappings.
    for (uint64_t a = kCacheBase; a < kCacheEnd;) {
        MEMORY_BASIC_INFORMATION info{};
        if (!VirtualQuery(ptr(a), &info, sizeof info)) return false;
        const uint64_t part = std::min<uint64_t>(info.RegionSize, kCacheEnd - a);
        if (info.State == MEM_RESERVE &&
            VirtualAlloc2(GetCurrentProcess(), ptr(a), part, MEM_REPLACE_PLACEHOLDER | MEM_RESERVE, PAGE_NOACCESS, nullptr, 0) != ptr(a))
            return false;
        a += part;
    }
    return ok;
#else
    (void)views; (void)tag;
    return false;
#endif
}

std::shared_ptr<SharedAnonymousObject> GuestMemory::shared_anonymous_object(
    std::shared_ptr<void> section, std::shared_ptr<void> host_view, uint64_t host_view_size) {
    if (!section || (bool(host_view) != bool(host_view_size)) || (host_view_size % kPage)) return {};
    auto object = anonymous_object_for(section);
    if (host_view) {
        std::lock_guard lock(object->mutex);
        if (object->host_view && object->host_view != host_view) return {};
        object->host_view = std::move(host_view);
        object->host_view_size = host_view_size;
    }
    return object;
}

bool GuestMemory::shared_object_residency(const std::shared_ptr<SharedAnonymousObject>& object,
                                         uint64_t offset, uint64_t size, uint64_t& resident, uint64_t& wired) {
    if (!object || !size || ((offset | size) & (kPage - 1)) || size > UINT64_MAX - offset) return false;
    // Match the export/purge lock order: lifetime -> map -> object. No object
    // mutex is held while acquiring a task's map lock.
    std::lock_guard lifetime(memory_lifetime_mutex);
    for (auto* memory : live_memories) {
        std::shared_lock lock(memory->mutex_);
        for (const auto& [start, region] : memory->regions_)
            if (region.anonymous_object == object) memory->observe_anonymous_pages(start, region.size);
#ifdef _WIN32
        for (const auto& [at, page] : memory->section_pages_)
            if (page.anonymous_object == object) memory->observe_anonymous_pages(at, kPage);
#endif
    }
    std::lock_guard lock(object->mutex);
    if (!observe_anonymous_host_pages(*object)) return false;
    resident = wired = 0;
    for (uint64_t at = offset; at < offset + size; at += kPage) {
        const uint64_t page = at / kPage;
        const auto word = object->observed.find(page / 64);
        if (word == object->observed.end() || !(word->second & (uint64_t{1} << (page % 64)))) continue;
        resident += kPage;
        if (object->wired_offsets.contains(at)) wired += kPage;
    }
    return true;
}

std::optional<uint64_t> GuestMemory::map_section(void* section, uint64_t size, std::string tag,
                                                std::shared_ptr<SharedAnonymousObject> object) {
#ifdef _WIN32
    if (!section || !size || size % kSectionGranularity || size > kSectionEnd - kSectionBase ||
        (object && object->section.get() != section)) return {};
    std::unique_lock lock(mutex_);
    const auto free = find_free_locked(size, kSectionBase, kSectionGranularity);
    if (!free || *free + size > kSectionEnd) return {};
    const uint64_t addr = *free;
    if (!isolate_range(addr, size)) return {};
    Region region{addr, size, kProtRead | kProtWrite, std::move(tag), kProtRead | kProtWrite};
    if (object) {
        region.anonymous_section = object->section;
        region.anonymous_object = std::move(object);
        region.object_origin = addr;
        region.aliased = true;
    }
    const auto entry = regions_.emplace(addr, std::move(region)).first;
    if (MapViewOfFile3(static_cast<HANDLE>(section), GetCurrentProcess(), ptr(addr), 0, size, MEM_REPLACE_PLACEHOLDER,
                       PAGE_READWRITE, nullptr, 0) != ptr(addr)) {
        regions_.erase(entry);
        return {};
    }
    note_gap(addr + size);
    return addr;
#else
    (void)section; (void)size; (void)tag; (void)object;
    return {};
#endif
}

bool GuestMemory::unmap_section(uint64_t addr, uint64_t size) {
#ifdef _WIN32
    std::unique_lock lock(mutex_);
    const auto it = regions_.find(addr);
    if (it == regions_.end() || it->second.size != size || addr < kSectionBase || addr >= kSectionEnd) return false;
    observe_anonymous_pages(addr, size);
    if (!UnmapViewOfFile2(GetCurrentProcess(), ptr(addr), MEM_PRESERVE_PLACEHOLDER)) return false;
    forget_resident(addr, size);
    for (auto w = wire_depth_.lower_bound(addr); w != wire_depth_.end() && w->first < addr + size; ++w)
        account_purgeable_wire(w->first, false);
    wire_depth_.erase(wire_depth_.lower_bound(addr), wire_depth_.lower_bound(addr + size));
    regions_.erase(it);
    note_gap(addr);
    return true;
#else
    (void)addr; (void)size;
    return false;
#endif
}

bool GuestMemory::map_file_pages(uint64_t addr, const std::vector<std::shared_ptr<FilePage>>& pages,
                                 int prot, int max_prot, std::string tag) {
    if (pages.empty() || addr % kPage || addr < kFileViewBase || addr >= kFileViewEnd ||
        pages.size() > (kFileViewEnd - addr) / kPage) return false;
    std::unique_lock lock(mutex_);
    const uint64_t size = pages.size() * kPage;
    auto next = regions_.lower_bound(addr);
    if ((next != regions_.end() && next->first < addr + size) ||
        (next != regions_.begin() && std::prev(next)->first + std::prev(next)->second.size > addr)) return false;
    uint64_t at = addr;
    for (const auto& page : pages) {
#ifdef _WIN32
        if (!isolate_placeholder(ptr(at))) break;
#endif
        if (!page->attach(ptr(at))) break;
        file_pages_.emplace(at, page);
        at += kPage;
    }
    if (at != addr + size || !host_protect(addr, size, prot)) {
        if (at > addr) host_decommit(addr, at - addr);
        return false;
    }
    regions_.emplace(addr, Region{addr, size, prot, std::move(tag), max_prot});
    note_gap(addr + size);
    return true;
}

void GuestMemory::forget_code(uint64_t addr, uint64_t size) {
    if (!executable_removed) return;
    const uint64_t end = addr + size;
    auto it = regions_.upper_bound(addr);
    if (it != regions_.begin()) --it;
    for (; it != regions_.end() && it->first < end; ++it) {
        const uint64_t low = std::max(addr, it->first), high = std::min(end, it->first + it->second.size);
        if (low < high && (it->second.prot & kProtExec)) executable_removed(low, high - low);
    }
}

void GuestMemory::carve(uint64_t addr, uint64_t size) {
    const uint64_t end = addr + size;
    auto it = regions_.upper_bound(addr);
    if (it != regions_.begin()) --it;
    while (it != regions_.end() && it->second.start < end) {
        Region r = it->second;
        const uint64_t rend = r.start + r.size;
        if (rend <= addr) { ++it; continue; }
        observe_anonymous_pages(std::max(addr, r.start), std::min(end, rend) - std::max(addr, r.start));
        // Replacing a VM entry releases that mapping's user wire, even when
        // the same object remains wired through an alias in another map.
        for (auto w = wire_depth_.lower_bound(std::max(addr, r.start));
             w != wire_depth_.end() && w->first < std::min(end, rend);) {
            account_purgeable_wire(w->first, false);
#ifdef _WIN32
            VirtualUnlock(ptr(w->first), kPage);
#else
            munlock(ptr(w->first), kPage);
#endif
            w = wire_depth_.erase(w);
        }
        it = regions_.erase(it);
        if (r.start < addr) {
            Region left = r;
            left.size = addr - r.start;
            regions_.emplace(left.start, left);
        }
        if (rend > end) {
            Region right = r;
            right.start = end;
            right.size = rend - end;
            it = regions_.emplace(right.start, right).first;
            ++it;
        }
        note_gap(std::max(r.start, addr));
    }
}

// Walk committed runs only. VirtualProtect/MEM_RESET reject uncommitted
// Windows pages, although a guest protection change covers the whole VM entry.
#ifdef _WIN32
template<class Operation>
static bool committed_runs(uint8_t* start, uint64_t size, Operation operation) {
    auto* end = start + size;
    while (start < end) {
        MEMORY_BASIC_INFORMATION info{};
        if (!VirtualQuery(start, &info, sizeof info)) return false;
        auto* next = std::min(end, static_cast<uint8_t*>(info.BaseAddress) + info.RegionSize);
        if (info.State == MEM_COMMIT && !operation(start, uint64_t(next - start))) return false;
        start = next;
    }
    return true;
}
#endif

bool GuestMemory::protect_region(const Region& region, uint64_t addr, uint64_t size, int prot) {
#ifdef _WIN32
    if (region.sparse) {
        return committed_runs(ptr(addr), size, [prot](uint8_t* base, uint64_t length) {
            DWORD previous;
            return VirtualProtect(base, length, win_prot(prot), &previous) != FALSE;
        });
    }
#endif
    return host_protect(addr, size, prot);
}

bool GuestMemory::touch_sparse(const Region& region, uint64_t addr, uint64_t end) const {
#ifdef _WIN32
    // A first fastmem fault falls back to Cpu's checked accessor; native
    // copyin/copyout uses the same path. GuestMemory's region lock prevents
    // unmap/protect until the page is installed with the current permission.
    std::lock_guard faults(sparse_mutex_);
    // Commit a shared physical page only once even if two tasks fault it
    // simultaneously. A purge obtains all map locks before this object lock.
    std::unique_lock<std::mutex> object_lock;
    if (region.purgeable_object && region.purgeable_object->section)
        object_lock = std::unique_lock(region.purgeable_object->mutex);
    for (uint64_t page = page_floor(addr); page < end; page += kPage) {
        if (is_resident(page)) {
            observe_anonymous_range(region.anonymous_object, page - region.object_origin, kPage);
            continue;
        }
        uint8_t* base = ptr(page);
        MEMORY_BASIC_INFORMATION info{};
        if (!VirtualQuery(base, &info, sizeof info)) return false;
        if (info.State != MEM_COMMIT && region.anonymous_section) {
            if (!isolate_placeholder(base)) return false;
            // MapViewOfFile3 allows a 16 KiB object offset with a matching
            // placeholder. SEC_RESERVE charges only pages committed here.
            if (MapViewOfFile3(region.anonymous_section.get(), GetCurrentProcess(), base, page - region.object_origin,
                               kPage, MEM_REPLACE_PLACEHOLDER,
                               region.readonly_file_section ? PAGE_READONLY : PAGE_READWRITE, nullptr, 0) != base) return false;
            MEMORY_BASIC_INFORMATION view{};
            bool ok = VirtualQuery(base, &view, sizeof view) != 0;
            const bool fresh = view.State != MEM_COMMIT;
            if (ok && fresh) ok = VirtualAlloc(base, kPage, MEM_COMMIT, PAGE_READWRITE) == base;
            DWORD previous;
            if (ok) ok = VirtualProtect(base, kPage, win_prot(region.prot), &previous) != FALSE;
            if (!ok) {
                const DWORD error = GetLastError();
                UnmapViewOfFile2(GetCurrentProcess(), base, MEM_PRESERVE_PLACEHOLDER);
                report_host_memory(kPage, error);
                return false;
            }
            if (fresh) sparse_zero_fills_.fetch_add(1, std::memory_order_relaxed);
            if (region.purgeable_object && region.purgeable_object->section) {
                auto& object = *region.purgeable_object;
                const uint64_t index = (page - region.object_origin) / kPage;
                const uint64_t bit = uint64_t{1} << (index % 64);
                if (!(object.committed[index / 64] & bit)) {
                    object.committed[index / 64] |= bit;
                    ++object.committed_pages;
                }
            }
        } else if (info.State != MEM_COMMIT) {
            bool ok = page_views(page) ? commit_private(base, kPage, win_prot(region.prot))
                : VirtualAlloc(base, kPage, MEM_COMMIT, win_prot(region.prot)) == base;
            if (!ok) { report_host_memory(kPage, GetLastError()); return false; }
            sparse_zero_fills_.fetch_add(1, std::memory_order_relaxed);
        }
        const auto index = page / kPage;
        resident_[index / 64].fetch_or(uint64_t{1} << (index % 64), std::memory_order_relaxed);
        observe_anonymous_range(region.anonymous_object, page - region.object_origin, kPage);
    }
#endif
    return true;
}

bool GuestMemory::covered(uint64_t addr, uint64_t size, int need, bool touch) const {
    if (size == 0) return true;
    if (addr >= kAddressLimit || size > kAddressLimit - addr) return false;
    uint64_t cur = addr;
    const uint64_t end = addr + size;
    auto it = regions_.upper_bound(cur);
    if (it == regions_.begin()) return false;
    --it;
    while (cur < end) {
        if (it == regions_.end()) return false;
        const Region& r = it->second;
        if (r.start > cur || r.start + r.size <= cur) return false;
        if ((r.prot & need) != need) return false;
        if (touch && r.sparse && !touch_sparse(r, cur, std::min(end, r.start + r.size))) return false;
        cur = r.start + r.size;
        ++it;
    }
    return true;
}

void GuestMemory::split_at(uint64_t address) {
    auto after = regions_.upper_bound(address);
    if (after == regions_.begin()) return;
    auto& left = std::prev(after)->second;
    if (address <= left.start || address >= left.start + left.size) return;
    Region right = left;
    right.start = address;
    right.size -= address - left.start;
    regions_.emplace(address, std::move(right));
    left.size = address - left.start;
}

int GuestMemory::check_permanent_overwrite(uint64_t addr, uint64_t size) {
    // xnu-10002.81.5 vm_map.c::vm_map_enter/vm_map_delete: a permanent
    // submap rejects removal of immutable children. A user-created permanent
    // entry instead survives at 0/0 and prevents allocating over its address.
    const uint64_t end = addr + size;
    auto it = regions_.upper_bound(addr);
    if (it != regions_.begin()) --it;
    bool has_permanent = false;
    for (; it != regions_.end() && it->first < end; ++it) {
        if (it->first + it->second.size <= addr) continue;
        if (it->second.immutable_submap_entry) return 2; // KERN_PROTECTION_FAILURE
        has_permanent |= it->second.permanent;
    }
    if (!has_permanent) return 0;
    split_at(addr);
    split_at(end);
    uint64_t first_removed = end, last_removed = 0;
    for (it = regions_.lower_bound(addr); it != regions_.end() && it->first < end; ++it) {
        auto& r = it->second;
        if (!r.permanent) {
            first_removed = std::min(first_removed, r.start);
            last_removed = r.start + r.size;
            continue;
        }
        if (!protect_region(r, r.start, r.size, kProtNone)) return 6; // KERN_RESOURCE_SHORTAGE
        r.prot = r.max_prot = kProtNone;
    }
    // Failed fixed map: vm_map_enter restores the zap list only when its
    // entire [first start,last end] still lies in a single hole.
    if (last_removed) {
        bool can_restore = true;
        for (it = regions_.lower_bound(first_removed); it != regions_.end() && it->first <= last_removed; ++it)
            if (it->second.permanent || it->first == end) { can_restore = false; break; }
        if (!can_restore) {
            for (it = regions_.lower_bound(first_removed); it != regions_.end() && it->first < last_removed;) {
                if (it->second.permanent) { ++it; continue; }
                if (!host_decommit(it->first, it->second.size)) return 6;
                const uint64_t removed = it->first;
                it = regions_.erase(it);
                note_gap(removed);
            }
        }
    }
    return 3; // KERN_NO_SPACE
}

int GuestMemory::permanent_overwrite(uint64_t addr, uint64_t size) {
    std::unique_lock lock(mutex_);
    return check_permanent_overwrite(addr, size);
}

bool GuestMemory::map(uint64_t addr, uint64_t size, int prot, std::string tag, bool fixed, int max_prot,
                      uint8_t alias, bool purgeable, bool permanent, int* mach_error) {
    if (mach_error) *mach_error = 3; // KERN_NO_SPACE
    if ((addr | size) & (kPage - 1) || size == 0) return false;
    if (addr >= kAddressLimit || size > kAddressLimit - addr) return false;
    std::unique_lock lock(mutex_);
    return map_locked(addr, size, prot, std::move(tag), fixed, max_prot, alias, purgeable, permanent, mach_error);
}

std::optional<uint64_t> GuestMemory::map_anywhere(uint64_t size, uint64_t hint, uint64_t align, uint64_t limit, int prot,
                                                  std::string tag, int max_prot, uint8_t alias, bool purgeable,
                                                  bool permanent, int* mach_error) {
    if (mach_error) *mach_error = 3; // KERN_NO_SPACE
    if (!size || (size & (kPage - 1)) || size > limit) return {};
    std::unique_lock lock(mutex_);
    const auto addr = find_free_locked(size, hint, align);
    if (!addr || *addr > limit - size ||
        !map_locked(*addr, size, prot, std::move(tag), false, max_prot, alias, purgeable, permanent, mach_error)) return {};
    return addr;
}

int GuestMemory::map_jit(uint64_t size, uint64_t low, uint64_t limit, int prot, uint8_t alias, uint64_t& address) {
    // xnu-10002.81.5 vm_map.c vm_map_locate_space_anywhere and
    // vm_map_random_address_for_size. VM_MAP_IS_ALIEN is true on iOS.
    std::unique_lock lock(mutex_);
    if (jit_entry_exists_) return 22;
    if (!size || size % kPage || low % kPage || limit <= low || limit > kAddressLimit || size >= limit - low) return 12;
    std::random_device entropy;
    const uint64_t slots = (limit - low - size) / kPage;
    if (!slots) return 12;
    std::uniform_int_distribution<uint64_t> random_page(0, slots - 1);
    for (unsigned attempt = 0; attempt < 1000; ++attempt) {
        const auto at = low + random_page(entropy) * kPage;
        // vm_shared_region.c maps the complete arm64 shared region as a
        // top-level submap (shared_region.h), including holes between images.
        // vm_map_random_address_for_size cannot allocate inside that entry.
        if (at < kCacheEnd && at + size > kCacheBase) continue;
        const auto next = regions_.lower_bound(at);
        if (next != regions_.end() && next->first < at + size) continue;
        if (next != regions_.begin() && std::prev(next)->first + std::prev(next)->second.size > at) continue;
        if (!map_locked(at, size, prot, "mmap:jit", false, 7, alias, false, false, nullptr)) return 12;
        jit_entry_exists_ = true;
        address = at;
        return 0;
    }
    return 12;
}

bool GuestMemory::map_locked(uint64_t addr, uint64_t size, int prot, std::string tag, bool fixed, int max_prot,
                             uint8_t alias, bool purgeable, bool permanent, int* mach_error) {
    if (!fixed) {
        auto it = regions_.lower_bound(addr);
        if (it != regions_.end() && it->second.start < addr + size) return false;
        if (it != regions_.begin()) {
            --it;
            if (it->second.start + it->second.size > addr) return false;
        }
    } else {
        if (int kr = check_permanent_overwrite(addr, size)) {
            if (mach_error) *mach_error = kr;
            return false;
        }
        forget_code(addr, size);
        carve(addr, size);
    }
    // vm_map.c::vm_map_enter distinguishes no address space from allocation
    // failure (KERN_RESOURCE_SHORTAGE). BSD mmap retries only the former.
    if (mach_error) *mach_error = 6;
    bool sparse = false;
    std::shared_ptr<void> backing;
#ifdef _WIN32
    // XNU vm_map_enter creates an anonymous entry; vm_fault provides the
    // zero-fill pages on access. Use Windows reservations for large private
    // objects; small allocations retain the cheaper ordinary fastmem path.
    const bool shareable_range = (addr >= image_base && addr + size <= kCacheBase) ||
                                 (addr >= kCacheEnd && addr + size <= kSectionBase);
    sparse = (purgeable && shareable_range) || (!purgeable && (tag == "mmap:jit" || (size >= (uint64_t{256} << 20) &&
             (max_prot & kProtWrite) && (tag == "vm_map" || tag == "mmap:anonymous"))));
    if (sparse) {
        if ((addr >= image_base && addr + size <= kCacheBase) || (addr >= kCacheEnd && addr + size <= kSectionBase)) {
            HANDLE section = CreateFileMappingW(INVALID_HANDLE_VALUE, nullptr, PAGE_READWRITE | SEC_RESERVE,
                                                DWORD(size >> 32), DWORD(size), nullptr);
            if (!section) { report_host_memory(size, GetLastError()); return false; }
            backing = std::shared_ptr<void>(section, CloseHandle);
        }
        if (fixed && !host_decommit(addr, size)) return false;
    // Read-only VM objects get a shareable backing when created. The loader
    // can initialize the bytes before applying their final guest protections.
    } else if (!fixed && !purgeable && (max_prot & kProtRead) && !(max_prot & kProtWrite) &&
        ((addr >= image_base && addr + size <= kCacheBase) || (addr >= kCacheEnd && addr + size <= kFileViewEnd))) {
        if (!map_section_pages(addr, size, prot)) return false;
    } else
#endif
    if (!host_commit(addr, size, prot, !fixed)) return false;
    // xnu-10002.81.5 vm_map.c::vm_map_enter creates a distinct zero-fill
    // object in VM_PURGABLE_NONVOLATILE for each VM_FLAGS_PURGABLE allocation.
    auto object = purgeable ? std::make_shared<PurgeableObject>() : nullptr;
    if (object) {
        object->base = addr;
        object->ever_executable = (prot & kProtExec) != 0;
        object->size = size;
        object->section = backing;
        if (backing) object->committed.resize(size_t((size / kPage + 63) / 64));
        owned_purgeable_objects_.push_back(object);
        if (backing) {
            std::lock_guard registry(purgeable_registry_mutex);
            live_purgeable_objects.push_back(object);
        }
    }
    // xnu-10002.81.5 vm_shared_region.c::shared_region_make_permanent
    // marks arm64 shared-region entries with neither write nor execute in max_prot.
    const bool immutable_submap = (tag == "dyld-cache" || tag == "dyld-cache-dynamic-data") &&
                                  !(max_prot & (kProtWrite | kProtExec));
    regions_.emplace(addr, Region{addr, size, prot, std::move(tag), max_prot, alias, 0,
                                  std::move(object), permanent, immutable_submap, 0, std::move(backing), addr, sparse});
    note_gap(addr + size); // the rest of the gap
    if (mach_error) *mach_error = 0;
    return true;
}

int GuestMemory::purgable_control(uint64_t address, int control, int& state, std::string& unsupported) {
    // xnu-10002.81.5 mach/vm_purgable.h (control, state and hint masks),
    // vm_user.c::mach_vm_purgable_control and vm_map.c::vm_map_purgable_control.
    constexpr int set = 0, get = 1, purge_all = 2;
    constexpr int volatile_state = 1, empty = 2, deny = 3;
    constexpr int state_mask = 3, all_masks = 0x13773;
    if (control == purge_all) {
        unsupported = "VM_PURGABLE_PURGE_ALL across tasks";
        return 0;
    }
    if (control != get && control != set) return 4; // KERN_INVALID_ARGUMENT
    if (control == set && (state & ~all_masks)) return 4;

    address = page_floor(address);
    // vm_object_purge acts on the object, including aliases in other tasks.
    // Pin map lifetimes, then take map locks in one global order. No ordinary
    // memory operation takes the lifetime lock while holding a map lock.
    std::lock_guard lifetime(memory_lifetime_mutex);
    std::vector<std::unique_lock<std::shared_mutex>> map_locks;
    map_locks.reserve(live_memories.size());
    for (auto* memory : live_memories) map_locks.emplace_back(memory->mutex_);
    auto next = regions_.upper_bound(address);
    if (next == regions_.begin()) return 1; // KERN_INVALID_ADDRESS
    const auto& entry = std::prev(next)->second;
    if (address >= entry.start + entry.size) return 1;
    if (control == set && !(entry.prot & kProtWrite)) return 2; // KERN_PROTECTION_FAILURE
    const auto& object = entry.purgeable_object;
    if (!object) return 4;
    const int previous = object->state.load(std::memory_order_relaxed);
    if (control == set) {
        // vm_object.c::vm_object_purgable_control returns the previous state.
        // With no pressure-driven eviction, VOLATILE retains its resident pages.
        if ((state & state_mask) == deny) return 4;
        if (state & ~state_mask) {
            unsupported = "purgeable state hints " + std::to_string(state & ~state_mask);
            return 0;
        }
        // vm_object.c dispatches EMPTY again if an emptied object is made
        // volatile. This also purges pages that faulted in since the last purge.
        const int requested = state == volatile_state && previous == empty ? empty : state;
        if (requested == empty) {
            // vm_object_purge discards the object's unwired pages. Every surviving
            // entry still belongs to that object after protect or partial unmap.
            if (object->ever_executable) {
                unsupported = "purging an object previously mapped executable";
                return 0;
            }
            for (auto* memory : live_memories) {
                for (const auto& [base, region] : memory->regions_) {
                    if (region.purgeable_object != object) continue;
                    auto wired = memory->wire_depth_.lower_bound(base);
                    if (wired != memory->wire_depth_.end() && wired->first < base + region.size) {
                        unsupported = "purging a partially wired object";
                        return 0;
                    }
                }
            }
#ifdef _WIN32
            if (object->section) {
                HANDLE handle = CreateFileMappingW(INVALID_HANDLE_VALUE, nullptr, PAGE_READWRITE | SEC_RESERVE,
                                                    DWORD(object->size >> 32), DWORD(object->size), nullptr);
                if (!handle) { report_host_memory(object->size, GetLastError()); return 6; }
                std::shared_ptr<void> replacement(handle, CloseHandle);
                std::lock_guard object_lock(object->mutex);
                // Keep the old section until every view has been detached. If
                // a detach fails, removed views can still fault the old bytes
                // back in: neither object identity nor stored data was changed.
                for (auto* memory : live_memories) {
                    for (const auto& [base, region] : memory->regions_) {
                        if (region.purgeable_object == object && !memory->host_decommit(base, region.size)) {
                            unsupported = "host could not detach shared purgeable pages";
                            return 0;
                        }
                    }
                }
                for (auto* memory : live_memories)
                    for (auto& [_, region] : memory->regions_)
                        if (region.purgeable_object == object) region.anonymous_section = replacement;
                object->section = std::move(replacement);
                purges_ += object->committed_pages;
                object->committed_pages = 0;
                std::fill(object->committed.begin(), object->committed.end(), uint64_t{0});
            } else
#endif
            {
                // Non-view host address ranges retain the existing private
                // implementation and cannot be exported as named objects.
                for (const auto& [base, region] : regions_) {
                    if (region.purgeable_object != object) continue;
                    if (!host_commit(base, region.size, region.prot)) {
                        unsupported = "host could not replace purged pages";
                        return 0;
                    }
                    purges_ += region.size / kPage;
                }
            }
        }
        object->state = requested;
    }
    state = previous;
    return 0;
}

bool GuestMemory::will_need(uint64_t start, uint64_t end) {
    // xnu-10002.81.5 vm/vm_map.c vm_map_willneed: require full coverage
    // before issuing one-shot paging advice, skip unreadable entries and
    // ignore a pager declining the request. Entry access behavior is preserved.
    std::shared_lock lock(mutex_);
    if (end <= start || !covered(start, end-start, kProtNone)) return false;
    auto it = std::prev(regions_.upper_bound(start));
    for (; it != regions_.end() && it->first < end; ++it) {
        const auto& region = it->second;
        if (!(region.prot & kProtRead)) continue;
        const auto lo = std::max(start, it->first), hi = std::min(end, it->first + region.size);
#ifdef _WIN32
        WIN32_MEMORY_RANGE_ENTRY range{ptr(lo), size_t(hi-lo)};
        PrefetchVirtualMemory(GetCurrentProcess(), 1, &range, 0);
#else
        madvise(ptr(lo), hi-lo, MADV_WILLNEED);
#endif
    }
    return true;
}

std::optional<bool> GuestMemory::free_pages(uint64_t start, uint64_t end) {
    // xnu-10002.81.5 vm_map.c vm_map_msync(VM_SYNC_KILLPAGES |
    // VM_SYNC_CONTIGUOUS): stop at the first hole. Pages encountered
    // before it may already have been advised. Keep the logical mappings.
    std::shared_lock lock(mutex_);
    auto it = regions_.upper_bound(start);
    if (it != regions_.begin()) --it;
    while (start < end) {
        if (it == regions_.end() || it->first > start || it->first + it->second.size <= start) return false;
        const auto& r = it->second;
        const auto next = std::min(end, r.start + r.size);
        if (r.prot & kProtExec || (r.tag != "vm_map" && r.tag != "mmap:anonymous")) return std::nullopt;
#ifdef _WIN32
        if (r.sparse) {
            if (!committed_runs(ptr(start), next - start, [](uint8_t* p, uint64_t n) {
                return VirtualAlloc(p, n, MEM_RESET, PAGE_READWRITE) != nullptr;
            })) return std::nullopt;
        } else if (!host_ranges(base_, start, next - start, [&](uint64_t a, uint64_t n, bool) {
                forget_resident(a, n); // Windows can take these pages away
        return VirtualAlloc(ptr(a), n, MEM_RESET, PAGE_READWRITE) != nullptr;
            })) return std::nullopt;
#else
        if (madvise(ptr(start), next - start, MADV_FREE)) return std::nullopt;
#endif
        start = next;
        ++it;
    }
    return true;
}

bool GuestMemory::mark_reusable(uint64_t addr, uint64_t size) {
    // xnu-10002.81.5 vm/vm_map.c vm_map_reusable_pages: require a
    // mapped range without holes; the private pages may be reclaimed.
    if (!size || ((addr | size) & (kPage - 1)) || addr >= kAddressLimit || size > kAddressLimit - addr)
        return false;
    std::unique_lock lock(mutex_);
    if (!covered(addr, size, kProtNone)) return false;
#ifdef _WIN32
    for (auto it = std::prev(regions_.upper_bound(addr)); it != regions_.end() && it->first < addr + size; ++it) {
        const auto lo = std::max(it->first, addr), hi = std::min(it->first + it->second.size, addr + size);
        if (!committed_runs(ptr(lo), hi - lo, [](uint8_t* p, uint64_t n) {
            return VirtualAlloc(p, n, MEM_RESET, PAGE_READWRITE) != nullptr;
        })) return false;
        if (!it->second.sparse) forget_resident(lo, hi - lo);
    }
    return true;
#else
    return madvise(base_ + addr, size, MADV_FREE) == 0;
#endif
}

bool GuestMemory::unmap(uint64_t addr, uint64_t size, bool remove_shared_region, int* mach_error) {
    if (mach_error) *mach_error = 1; // KERN_INVALID_ADDRESS
    if ((addr | size) & (kPage - 1) || addr >= kAddressLimit || size > kAddressLimit - addr) return false;
    std::unique_lock lock(mutex_);
    const uint64_t end = addr + size;
    forget_code(addr, size);
    split_at(addr);
    split_at(end);
    for (auto it = regions_.lower_bound(addr); it != regions_.end() && it->first < end;) {
        auto& r = it->second;
        if (r.immutable_submap_entry && !remove_shared_region) {
            if (mach_error) *mach_error = 2;
            return false;
        }
        if (r.permanent && !remove_shared_region) {
            if (!protect_region(r, r.start, r.size, kProtNone)) return false;
            r.prot = r.max_prot = kProtNone;
            ++it;
        } else {
            if (!host_decommit(r.start, r.size)) {
                std::fprintf(stderr, "[memory] the host cannot release %#llx + %#llx of %s (error %lu)\n", r.start + 0ull, r.size + 0ull, r.tag.c_str(), GetLastError());
                return false;
            }
            const uint64_t removed = r.start;
            it = regions_.erase(it);
            note_gap(removed);
        }
    }
    return true;
}

std::optional<bool> GuestMemory::advise_reusable(uint64_t start, uint64_t end, int advice) {
    // xnu-10002.81.5 vm/vm_map.c vm_map_range_check, vm_map_entry_is_reusable,
    // vm_map_{reusable,reuse}_pages and vm_map_can_reuse. Alias values are
    // VM_MEMORY_MALLOC* and VM_MEMORY_REALLOC in mach/vm_statistics.h.
    std::unique_lock lock(mutex_);
    auto it = regions_.upper_bound(start);
    if (it == regions_.begin()) return false;
    --it;
    if (it->second.start + it->second.size <= start || !covered(start, end - start, kProtNone)) return false;
    for (; it != regions_.end() && it->first < end; ++it) {
        auto& region = it->second;
        const auto alias = region.alias;
        const bool malloc_region = (alias >= 1 && alias <= 3) || (alias >= 6 && alias <= 9);
        if (malloc_region && (region.prot != (kProtRead | kProtWrite) || region.max_prot != 7)) return false;
        if (advice == 7) {
            if (!(region.prot & kProtWrite)) return false;
            if (region.tag != "vm_map" && region.tag != "mmap:anonymous") return std::nullopt;
            if (region.prot & kProtExec) return std::nullopt;
            const auto lo = std::max(start, region.start), hi = std::min(end, region.start + region.size);
            auto wired = wire_depth_.lower_bound(lo);
            if (wired != wire_depth_.end() && wired->first < hi) return std::nullopt;
            // Private, unshared anonymous pages may be discarded immediately.
            // Recommit zero pages with their old protection and logical mapping.
            if (region.anonymous_section) {
#ifdef _WIN32
                // Reusable pages may retain bytes, including through aliases.
                if (!committed_runs(ptr(lo), hi - lo, [](uint8_t* p, uint64_t n) {
                    return VirtualAlloc(p, n, MEM_RESET, PAGE_READWRITE) != nullptr;
                })) return std::nullopt;
#endif
            } else if (region.sparse ? !host_decommit(lo, hi - lo) : !host_commit(lo, hi - lo, region.prot))
                return std::nullopt;
            if (alias == 3 || alias == 9) region.alias = 8;
        } else if (advice == 8 && alias == 8) region.alias = 9;
    }
    return true;
}

#ifdef _WIN32
bool GuestMemory::attach_page(uint64_t address, const SectionPage& page, int prot) {
    if (!isolate_placeholder(ptr(address))) return false;
    // Hold ownership before publishing the view so an allocation failure
    // cannot leave a Windows view without a backing record.
    auto [entry, inserted] = section_pages_.emplace(address, page);
    if (!inserted) return false;
    if (MapViewOfFile3(page.handle.get(), GetCurrentProcess(), ptr(address), page.offset, kPage,
                       MEM_REPLACE_PLACEHOLDER, PAGE_READWRITE, nullptr, 0) == ptr(address)) {
        DWORD previous;
        if (VirtualProtect(ptr(address), kPage, win_prot(prot), &previous)) return true;
        UnmapViewOfFile2(GetCurrentProcess(), ptr(address), MEM_PRESERVE_PLACEHOLDER);
    }
    section_pages_.erase(entry);
    return false;
}

bool GuestMemory::map_section_pages(uint64_t addr, uint64_t size, int prot) {
    HANDLE section = CreateFileMappingW(INVALID_HANDLE_VALUE, nullptr, PAGE_READWRITE,
                                        DWORD(size >> 32), DWORD(size), nullptr);
    if (!section) return false;
    std::shared_ptr<void> owner(section, CloseHandle);
    uint64_t installed = 0;
    try {
        while (installed < size && attach_page(addr + installed, {owner, installed}, prot)) installed += kPage;
    } catch (const std::bad_alloc&) {
        // The prefix is released below with all its section references.
    }
    if (installed != size) {
        if (installed) host_decommit(addr, installed);
        return false;
    }
    zero_fills_ += size / kPage;
    return true;
}
#endif

int GuestMemory::export_memory_entry(uint64_t source, uint64_t size, int requested_prot, bool protection_is_mask,
                                      std::shared_ptr<MemoryEntryBacking>& backing, int& allowed_prot,
                                      std::string& unsupported, bool single_object) {
    // xnu-10002.81.5 vm_user.c::mach_make_memory_entry_internal and
    // vm_map.c::vm_map_copy_extract(copy=false): retain the actual objects.
    if (!size || ((source | size) & (kPage - 1)) || source >= kAddressLimit || size > kAddressLimit - source ||
        (requested_prot & ~7)) return 4;
    // A section may already have aliases in another task when it is first
    // named. Attach its accounting metadata to every existing alias while
    // their lifetimes and map tables are stable. This is an export-only cost.
    std::lock_guard lifetime(memory_lifetime_mutex);
    std::vector<std::unique_lock<std::shared_mutex>> map_locks;
    map_locks.reserve(live_memories.size());
    for (auto* memory : live_memories) map_locks.emplace_back(memory->mutex_);
    if (single_object) {
        // vm_map.c vm_map_copy_extract(vmkf_copy_single_object) stops after
        // the first map entry, even when the next entry uses the same object.
        // Clamp before checking coverage/protection of the requested tail.
        const auto after = regions_.upper_bound(source);
        if (after == regions_.begin()) return 1;
        const auto& first = std::prev(after)->second;
        if (source >= first.start + first.size) return 1;
        size = std::min(size, first.start + first.size - source);
    }
    if (!covered(source, size, kProtNone)) return 1;
    int permitted = 7, maximum = 7;
    for (auto it = std::prev(regions_.upper_bound(source)); it != regions_.end() && it->first < source + size; ++it) {
        permitted &= it->second.prot;
        maximum &= it->second.max_prot;
    }
    const int result_prot = protection_is_mask ? requested_prot & permitted : requested_prot;
    if (protection_is_mask ? !result_prot : (requested_prot & ~(permitted & maximum))) return 2;
#ifdef _WIN32
    if (source >= kCacheBase && source + size <= kCacheEnd) {
        // Cache text is already a read-only file section. Retain that exact
        // object and offset; never replace the immutable source mapping or
        // label a snapshot as shared storage.
        const auto found = std::find_if(cache_file_backings_.begin(), cache_file_backings_.end(),
            [&](const auto& view) { return source >= view.start && source - view.start < view.size &&
                size <= view.size - (source - view.start); });
        const auto& region = std::prev(regions_.upper_bound(source))->second;
        if (found == cache_file_backings_.end() || !region.shared_cache_file_id ||
            region.shared_cache_file_id != found->file_id || ((region.prot | region.max_prot) & kProtWrite)) {
            unsupported = "exporting a private shared-cache memory object";
            return 0;
        }
        auto result = std::make_shared<MemoryEntryBacking>();
        result->size = size;
        result->single_object = single_object;
        result->pieces.push_back({0, size, found->section, found->offset + source - found->start, {}, {}, true});
        backing = std::move(result);
        allowed_prot = result_prot;
        return 0;
    }
    if (!((source >= image_base && source + size <= kCacheBase) ||
          (source >= kCacheEnd && source + size <= kSectionBase))) {
        unsupported = "named memory source outside host section-view ranges";
        return 0;
    }
    const auto file = file_pages_.lower_bound(source);
    if (file != file_pages_.end() && file->first < source + size) {
        unsupported = "exporting a file-pager memory object";
        return 0;
    }
    // Validation precedes any host-layout change, including wired pages which
    // cannot be migrated from a private allocation without changing wiring.
    for (auto it = std::prev(regions_.upper_bound(source)); it != regions_.end() && it->first < source + size; ++it) {
        const auto& region = it->second;
        if (region.purgeable_object && !region.purgeable_object->section) {
            unsupported = "exporting a private host purgeable object";
            return 0;
        }
        if (!region.anonymous_section && !section_pages_.contains(std::max(source, region.start))) {
            auto wired = wire_depth_.lower_bound(std::max(source, region.start));
            if (wired != wire_depth_.end() && wired->first < std::min(source + size, region.start + region.size)) {
                unsupported = "exporting wired private memory";
                return 0;
            }
        }
    }
    try {
        auto result = std::make_shared<MemoryEntryBacking>();
        result->size = size;
        result->single_object = single_object;
        split_at(source);
        split_at(source + size);
        for (auto it = regions_.lower_bound(source); it != regions_.end() && it->first < source + size; ++it) {
            auto& region = it->second;
            if (region.anonymous_section || section_pages_.contains(region.start)) continue;
            // A private Windows allocation has no transferable object handle.
            // Move its bytes into a section and replace the source mapping too;
            // a snapshot kept only by the named entry would not implement SHARE.
            HANDLE handle = CreateFileMappingW(INVALID_HANDLE_VALUE, nullptr, PAGE_READWRITE | SEC_RESERVE,
                                                DWORD(region.size >> 32), DWORD(region.size), nullptr);
            if (!handle) { report_host_memory(region.size, GetLastError()); return 6; }
            std::shared_ptr<void> section(handle, CloseHandle);
            void* view = MapViewOfFile(handle, FILE_MAP_READ | FILE_MAP_WRITE, 0, 0, SIZE_T(region.size));
            if (!view) { report_host_memory(region.size, GetLastError()); return 6; }
            std::shared_ptr<void> temporary(view, [](void* p) { UnmapViewOfFile(p); });
            if (VirtualAlloc(view, SIZE_T(region.size), MEM_COMMIT, PAGE_READWRITE) != view) {
                report_host_memory(region.size, GetLastError());
                return 6;
            }
            auto object = anonymous_object_for(section);
            // Allocate bookkeeping before freezing the source. It becomes
            // visible only after the actual copy below succeeds.
            {
                std::lock_guard object_lock(object->mutex);
                for (uint64_t word = 0; word < (region.size / kPage + 63) / 64; ++word)
                    object->observed.emplace(word, 0);
            }
            // Freeze writes before copying and keep the source read-only until
            // its old storage has gone. A fastmem write fault enters Cpu's
            // checked callback, which waits for our map lock and then writes
            // to the published shared section instead of the old allocation.
            if (!host_protect(region.start, region.size, kProtRead)) {
                if (!host_protect(region.start, region.size, region.prot))
                    unsupported = "restoring source protection after a failed shared export";
                return 6;
            }
            std::memcpy(view, ptr(region.start), SIZE_T(region.size));
            observe_anonymous_range(object, 0, region.size);
            forget_code(region.start, region.size);
            if (!host_decommit(region.start, region.size)) {
                // host_decommit can detach a prefix before a later host error.
                // Adopt the copied backing only for pages actually detached;
                // untouched private pages retain their original object/bytes.
                const Region original = region;
                for (uint64_t at = original.start; at < original.start + original.size; at += kPage) {
                    MEMORY_BASIC_INFORMATION info{};
                    if (!VirtualQuery(ptr(at), &info, sizeof info)) {
                        unsupported = "querying a source page after a failed shared export";
                        continue;
                    }
                    if (info.State == MEM_RESERVE) {
                        split_at(at);
                        split_at(at + kPage);
                        auto& detached = regions_.at(at);
                        detached.anonymous_section = section;
                        detached.object_origin = original.start;
                        detached.sparse = true;
                        detached.anonymous_object = object;
                    } else if (!host_protect(at, kPage, original.prot)) {
                        unsupported = "restoring source protection after a failed shared export";
                    }
                }
                return 6;
            }
            region.anonymous_section = std::move(section);
            region.object_origin = region.start;
            region.sparse = true;
            region.anonymous_object = std::move(object);
        }
        for (auto it = regions_.lower_bound(source); it != regions_.end() && it->first < source + size; ++it) {
            auto& region = it->second;
            region.aliased = true;
            if (region.anonymous_section) {
                if (!region.purgeable_object && !region.readonly_file_section) {
                    const auto object = region.anonymous_object ? region.anonymous_object : anonymous_object_for(region.anonymous_section);
                    for (auto* memory : live_memories) memory->bind_anonymous_object(object);
                }
                // Purgeable entries retain the mutable object, not an obsolete
                // section handle which would keep purged physical pages alive.
                result->pieces.push_back({region.start - source, region.size,
                    region.purgeable_object ? std::shared_ptr<void>{} : region.anonymous_section,
                    region.start - region.object_origin, region.purgeable_object, region.anonymous_object,
                    region.readonly_file_section});
            } else {
                for (uint64_t at = region.start; at < region.start + region.size; at += kPage) {
                    const auto page = section_pages_.find(at);
                    if (page == section_pages_.end()) {
                        unsupported = "exporting a source page without shared storage";
                        return 0;
                    }
                    if (!page->second.anonymous_object) {
                        const auto object = anonymous_object_for(page->second.handle);
                        for (auto* memory : live_memories) memory->bind_anonymous_object(object);
                    }
                    result->pieces.push_back({at - source, kPage, page->second.handle, page->second.offset, {},
                                               page->second.anonymous_object});
                }
            }
        }
        backing = std::move(result);
        allowed_prot = result_prot;
    } catch (const std::bad_alloc&) {
        return 6;
    }
#else
    unsupported = "host named memory section views";
#endif
    return 0;
}

int GuestMemory::map_memory_entry(uint64_t& target, uint64_t size, const std::shared_ptr<MemoryEntryBacking>& backing,
                                   uint64_t object_offset, int current, int maximum, bool overwrite,
                                   std::string& unsupported, bool anywhere, bool random, uint64_t mask, uint64_t limit,
                                   bool private_copy) {
    // vm_map_enter_mem_object_helper maps the complete VM_SHARE entry list.
    // MIG checks the caller's initial_size, data offset and port protection.
    if (!backing || !size || ((current | maximum) & ~7)) return 4;
    if ((current & (kProtWrite | kProtExec)) == (kProtWrite | kProtExec)) return 2;
    if (current & kProtExec) {
        unsupported = "mapping an executable named memory entry";
        return 0;
    }
    if (!backing->single_object && (object_offset || size != backing->size)) {
        unsupported = "mapping a partial named memory entry list";
        return 0;
    }
    if (object_offset > backing->size || size > backing->size - object_offset ||
        (object_offset & (kPage - 1))) return 4;
    if ((size & (kPage - 1)) || limit > kAddressLimit || size > limit ||
        (mask & (mask + 1))) return 4;
    std::unique_lock lock(mutex_);
    if (overwrite && !(private_copy && backing->single_object)) {
        unsupported = "overwriting a named memory entry mapping";
        return 0;
    }
    uint64_t address = target;
    if (anywhere) {
        if (mask >= limit || limit <= image_base || size >= limit - image_base) return 3;
        const uint64_t alignment = std::max(mask + 1, kPage);
        if (random) {
            std::random_device entropy;
            const uint64_t slots = (limit - image_base - size) / kPage;
            if (!slots) return 3;
            std::uniform_int_distribution<uint64_t> pick(0, slots - 1);
            bool found = false;
            for (unsigned i = 0; i < 1000; ++i) {
                const uint64_t at = (image_base + pick(entropy) * kPage + alignment - 1) & ~(alignment - 1);
                if (at >= limit || size > limit - at || (at < kCacheEnd && at + size > kCacheBase)) continue;
                const auto after = regions_.lower_bound(at);
                if (after != regions_.end() && after->first < at + size) continue;
                if (after != regions_.begin() && std::prev(after)->first + std::prev(after)->second.size > at) continue;
                address = at;
                found = true;
                break;
            }
            if (!found) return 3;
        } else {
            auto free = find_free_locked(size, std::max(target, image_base), alignment);
            if (free && *free < kCacheEnd && *free + size > kCacheBase)
                free = find_free_locked(size, kCacheEnd, alignment);
            if (!free || *free > limit - size) return 3;
            address = *free;
        }
    }
    if ((address & (kPage - 1)) || address >= limit || size > limit - address) return 3;
    auto after = regions_.lower_bound(address);
    if (!overwrite && ((after != regions_.end() && after->first < address + size) ||
        (after != regions_.begin() && std::prev(after)->first + std::prev(after)->second.size > address))) return 3;
    if (overwrite) {
        if (const auto kr = check_permanent_overwrite(address, size)) return kr;
    }
#ifdef _WIN32
    if (!((address >= image_base && address + size <= kCacheBase) ||
          (address >= kCacheEnd && address + size <= kSectionBase))) {
        unsupported = "named memory destination outside host section-view ranges";
        return 0;
    }
    if (private_copy) {
        // vm_map.c vm_map_enter_mem_object_helper -> vm_object_copy_strategically:
        // subsequent writes to either mapping are independent. Materialize an
        // eager snapshot here, as remap_copy does, rather than leave a live alias.
        if (!backing->single_object) { unsupported = "private copy of a named entry list"; return 0; }
        try {
            std::vector<uint8_t> bytes(size, 0);
            uint64_t copied = 0;
            for (const auto& piece : backing->pieces) {
                const auto begin = std::max(piece.start, object_offset);
                const auto end = std::min(piece.start + piece.size, object_offset + size);
                if (begin >= end) continue;
                std::unique_lock<std::mutex> object_lock;
                if (piece.purgeable) object_lock = std::unique_lock(piece.purgeable->mutex);
                const auto section = piece.purgeable ? piece.purgeable->section : piece.section;
                if (!section) return 4;
                const auto offset = piece.offset + begin - piece.start;
                const auto aligned = offset & ~uint64_t(0xffff); // Windows allocation granularity
                const auto length = end - begin, span = offset - aligned + length;
                void* view = MapViewOfFile(section.get(), FILE_MAP_READ, DWORD(aligned >> 32), DWORD(aligned), SIZE_T(span));
                if (!view) { report_host_memory(span, GetLastError()); return 6; }
                std::shared_ptr<void> owner(view, [](void* p) { UnmapViewOfFile(p); });
                // Untouched SEC_RESERVE pages are zero. Do not dereference or
                // commit those pages merely to copy their logical zero contents.
                auto* cursor = static_cast<uint8_t*>(view) + offset - aligned;
                auto* finish = cursor + length;
                while (cursor < finish) {
                    MEMORY_BASIC_INFORMATION info{};
                    if (!VirtualQuery(cursor, &info, sizeof info)) return 6;
                    auto* stop = std::min(finish, static_cast<uint8_t*>(info.BaseAddress) + info.RegionSize);
                    const auto count = size_t(stop - cursor);
                    if (!count) return 6;
                    if (info.State == MEM_COMMIT)
                        std::memcpy(bytes.data() + begin - object_offset + (cursor - (static_cast<uint8_t*>(view) + offset - aligned)), cursor, count);
                    cursor = stop;
                }
                copied += length;
            }
            if (copied != size) return 4;
            // Prepare metadata before committing; every failure leaves the
            // destination absent and preserves the source/entry references.
            std::map<uint64_t, Region> prepared;
            prepared.emplace(address, Region{address, size, current, "vm_map:memory-copy", maximum});
            if (overwrite) forget_code(address, size);
            if (!host_commit(address, size, kProtRead | kProtWrite, !overwrite)) return 6;
            std::memcpy(ptr(address), bytes.data(), size);
            if (!host_protect(address, size, current)) {
                host_decommit(address, size);
                return 6;
            }
            if (overwrite) carve(address, size);
            regions_.merge(prepared);
            note_gap(address + size);
            target = address;
            return 0;
        } catch (const std::bad_alloc&) { return 6; }
    }
    try {
        std::map<uint64_t, Region> prepared;
        uint64_t consumed = 0;
        for (const auto& original : backing->pieces) {
            auto piece = original;
            const auto begin = std::max(piece.start, object_offset);
            const auto end = std::min(piece.start + piece.size, object_offset + size);
            if (begin >= end) continue;
            piece.offset += begin - piece.start;
            piece.start = begin - object_offset;
            piece.size = end - begin;
            if (piece.start != consumed || !piece.size || ((piece.offset | piece.size) & (kPage - 1)) ||
                piece.size > size - consumed) return 4;
            auto section = piece.purgeable ? piece.purgeable->section : piece.section;
            if (!section || (piece.purgeable && (piece.offset > piece.purgeable->size ||
                piece.size > piece.purgeable->size - piece.offset))) return 4;
            const uint64_t at = address + piece.start;
            Region region{at, piece.size, current, "vm_map:memory-entry", maximum};
            region.purgeable_object = piece.purgeable;
            region.anonymous_object = piece.anonymous_object;
            region.anonymous_section = std::move(section);
            region.readonly_file_section = piece.readonly_file;
            region.object_origin = at - piece.offset;
            region.sparse = region.aliased = true;
            if (piece.purgeable && (current & kProtExec)) piece.purgeable->ever_executable = true;
            prepared.emplace(at, std::move(region));
            consumed += piece.size;
        }
        if (consumed != size) return 4;
        regions_.merge(prepared);
        note_gap(address + size);
        target = address;
    } catch (const std::bad_alloc&) {
        return 6;
    }
#else
    unsupported = "host named memory section views";
#endif
    return 0;
}

int GuestMemory::remap_shared(uint64_t& target, uint64_t source, uint64_t size, bool overwrite,
                              int& current, int& maximum, std::string& unsupported, bool anywhere, bool random,
                              uint64_t mask, uint64_t limit) {
    // xnu-10002.81.5 vm_map.c::vm_map_remap_extract: copy=false maps the
    // same objects/offsets and preserves per-entry protections. Removing or
    // reusing a source address cannot change the identity of the destination.
    std::unique_lock lock(mutex_);
    if (!covered(source, size, kProtNone)) return 1;
    if (overwrite) {
        unsupported = "shared overwrite";
        return 0;
    }
    if (anywhere) {
        if (mask >= limit || (mask & (mask + 1))) return 3;
        const uint64_t alignment = std::max(mask + 1, kPage);
        if (limit <= image_base || limit > kAddressLimit || size >= limit - image_base) return 3;
        if (random) {
            // vm_map_random_address_for_size followed by mask alignment.
            std::random_device entropy;
            std::uniform_int_distribution<uint64_t> pick(0, (limit - image_base - size) / kPage - 1);
            bool found = false;
            for (unsigned i = 0; i < 1000; ++i) {
                const auto at = (image_base + pick(entropy) * kPage + alignment - 1) & ~(alignment - 1);
                if (at >= limit || size > limit - at ||
                    (at < kCacheEnd && at + size > kCacheBase)) continue;
                const auto after = regions_.lower_bound(at);
                if (after != regions_.end() && after->first < at + size) continue;
                if (after != regions_.begin() && std::prev(after)->first + std::prev(after)->second.size > at) continue;
                target = at;
                found = true;
                break;
            }
            if (!found) return 3;
        } else {
            auto free = find_free_locked(size, std::max(target, kCacheEnd), alignment);
            if (!free || *free > limit - size) return 3;
            target = *free;
        }
    }
    auto next = regions_.lower_bound(target);
    if ((next != regions_.end() && next->first < target + size) ||
        (next != regions_.begin() && std::prev(next)->second.start + std::prev(next)->second.size > target)) return 3;
#ifdef _WIN32
    if (!((target >= image_base && target + size <= kCacheBase) ||
          (target >= kCacheEnd && target + size <= kSectionBase))) {
        unsupported = "shared destination outside placeholder ranges";
        return 0;
    }
    std::map<uint64_t, Region> prepared;
    current = maximum = 7;
    for (auto it = std::prev(regions_.upper_bound(source)); it != regions_.end() && it->first < source + size; ++it) {
        it->second.aliased = true;
        auto piece = it->second;
        const uint64_t start = std::max(source, piece.start), end = std::min(source + size, piece.start + piece.size);
        if (piece.anonymous_section) {
            // vm_map_remap_extract retains VME_OBJECT and VME_OFFSET. An
            // alias of an alias uses the same underlying page-file section.
            piece.object_origin += target - source;
        } else if ((piece.max_prot | piece.prot) & kProtWrite) {
            unsupported = "shared writable VM object";
            return 0;
        }
        if (!piece.anonymous_section) for (uint64_t a = start; a < end; a += kPage) {
            if (!section_pages_.contains(a)) { unsupported = "source has no shareable backing"; return 0; }
        }
        current &= piece.prot;
        maximum &= piece.max_prot;
        piece.start = target + start - source;
        piece.size = end - start;
        piece.permanent = piece.immutable_submap_entry = false;
        piece.tag = "vm_remap:shared";
        prepared.emplace(piece.start, std::move(piece));
    }
    uint64_t installed = 0;
    try {
        for (const auto& [start, piece] : prepared) {
            if (piece.anonymous_section) {
                installed += piece.size; // the target view is installed on first access
                continue;
            }
            for (uint64_t a = start; a < start + piece.size; a += kPage) {
                if (!attach_page(a, section_pages_.at(source + installed), piece.prot)) {
                    if (installed) host_decommit(target, installed);
                    return 6;
                }
                installed += kPage;
            }
        }
    } catch (const std::bad_alloc&) {
        if (installed) host_decommit(target, installed);
        return 6;
    }
    regions_.merge(prepared);
    note_gap(target + size);
#else
    unsupported = "host shared section views";
#endif
    return 0;
}

int GuestMemory::remap_copy(uint64_t target, uint64_t source, uint64_t size, bool overwrite,
                            int& current, int& maximum, std::string& unsupported) {
    // xnu-10002.81.5 osfmk/vm/vm_map.c vm_map_remap_extract collects the
    // intersection for the legacy OUT arguments and preserves each entry's
    // own protections. An eager private copy has independent subsequent writes.
    std::unique_lock lock(mutex_);
    if (!covered(source, size, kProtNone)) return 1; // KERN_INVALID_ADDRESS
    if (!covered(source, size, kProtRead)) {
        unsupported = "extracting non-readable source pages";
        return 0;
    }
    std::vector<Region> pieces;
    current = maximum = 7;
    for (auto it = std::prev(regions_.upper_bound(source)); it != regions_.end() && it->first < source + size; ++it) {
        auto piece = it->second;
        if (piece.purgeable_object) {
            unsupported = "copying a purgeable VM object";
            return 0;
        }
        const auto start = std::max(source, piece.start);
        piece.size = std::min(source + size, piece.start + piece.size) - start;
        piece.start = target + (start - source);
        if (piece.sparse && !touch_sparse(piece, start, start + piece.size)) return 6;
        piece.anonymous_section.reset();
        piece.anonymous_object.reset();
        piece.sparse = piece.aliased = false; // the private memmove below materializes this snapshot
        piece.tag = "vm_remap:copy";
        piece.shared_cache_file_id = 0;
        // vm_map.c::vm_map_entry_copy clears vme_permanent; only the
        // VM_PROT_COPY remap variant restores it in vm_map_remap_extract.
        piece.permanent = piece.immutable_submap_entry = false;
        current &= piece.prot;
        maximum &= piece.max_prot;
        pieces.push_back(std::move(piece));
    }
    // vm_map_remap_range_allocate: validate the entire destination before
    // replacing entries. Replacing existing executable pages needs JIT eviction.
    if (overwrite) {
        if (int kr = check_permanent_overwrite(target, size)) return kr;
    }
    auto it = regions_.upper_bound(target);
    if (it != regions_.begin()) --it;
    std::vector<std::pair<uint64_t, uint64_t>> views;
    for (; it != regions_.end() && it->first < target + size; ++it) {
        const auto& old = it->second;
        if (old.start + old.size <= target) continue;
        if (!overwrite) return 3; // KERN_NO_SPACE
#ifdef _WIN32
        const uint64_t low = std::max(target, old.start), high = std::min(target + size, old.start + old.size);
        const auto page = section_pages_.lower_bound(low);
        if (old.anonymous_section || (page != section_pages_.end() && page->first < high)) views.emplace_back(low, high - low);
#endif
        if ((old.prot & kProtExec) || (old.tag != "vm_map" && old.tag != "mmap:anonymous" && old.tag != "vm_remap:copy")) {
            unsupported = "overwriting an executable or non-anonymous destination";
            return 0;
        }
    }
    // Commit holes without discarding existing bytes. memmove handles overlap,
    // including a copy onto itself. MAX protection is recorded per new entry.
    const uint8_t* bytes = ptr(source);
#ifdef _WIN32
    // vm_map_remap deletes the old entries, and the objects live on in their other
    // mappings. Writing through a section view would change those as well, so the
    // views go first, after the bytes that the copy still takes from them.
    std::unique_ptr<uint8_t[]> snapshot;
    if (!views.empty() && source < target + size && target < source + size) {
        snapshot.reset(new (std::nothrow) uint8_t[size]);
        if (!snapshot) return 6;
        std::memcpy(snapshot.get(), bytes, size);
        bytes = snapshot.get();
    }
    for (const auto& [low, length] : views)
        if (!host_decommit(low, length)) {
            unsupported = "host could not detach the overwritten shared pages";
            return 0;
        }
    if (!host_ranges(base_, target, size, [&](uint64_t a, uint64_t n, bool view_area) {
        // A placeholder is a hole here; anything else in this area is committed.
        MEMORY_BASIC_INFORMATION info{};
        if (view_area && VirtualQuery(ptr(a), &info, sizeof info) && info.State == MEM_RESERVE) return commit_private(ptr(a), n);
        return VirtualAlloc(ptr(a), n, MEM_COMMIT, PAGE_READWRITE) != nullptr;
    })) {
        if (views.empty()) return 6; // KERN_RESOURCE_SHORTAGE
        unsupported = "host has no memory to replace the overwritten shared pages";
        return 0;
    }
#endif
    if (!host_protect(target, size, kProtRead | kProtWrite)) {
        unsupported = "host could not prepare destination pages";
        return 0;
    }
    std::memmove(ptr(target), bytes, size);
    carve(target, size);
    for (auto& piece : pieces) {
        if (!host_protect(piece.start, piece.size, piece.prot)) {
            unsupported = "host could not install remapped page protections";
            return 0;
        }
        regions_.emplace(piece.start, std::move(piece));
    }
    return 0;
}

bool GuestMemory::set_access_behavior(uint64_t start, uint64_t end, uint8_t behavior) {
    // xnu-10002.81.5 osfmk/vm/vm_map.c vm_map_behavior_set checks the whole
    // range, clips its boundary entries, then stores behavior on each entry.
    std::unique_lock lock(mutex_);
    if (start == end) return true;
    if (end < start || !covered(start, end - start, kProtNone)) return false;
    split_at(start);
    split_at(end);
    for (auto it = regions_.lower_bound(start); it != regions_.end() && it->first < end; ++it)
        it->second.behavior = behavior;
    return true;
}

bool GuestMemory::protect(uint64_t addr, uint64_t size, int prot, bool set_max) {
    if ((addr | size) & (kPage - 1)) return false;
    std::unique_lock lock(mutex_);
    if (!covered(addr, size, kProtNone)) return false;
    const auto end = addr + size;
    split_at(addr);
    split_at(end);
    auto first = regions_.lower_bound(addr), last = regions_.lower_bound(end);
    if (set_max) for (auto it = first; it != last; ++it)
        if (prot & ~it->second.max_prot) return false;
    if (!(prot & kProtExec) || (prot & kProtWrite)) forget_code(addr, size);
    for (auto it = first; it != last; ++it) {
        auto& r = it->second;
        // vm_map.c::vm_map_protect intersects current permission with a lowered maximum.
        const int current = set_max ? r.prot & prot : prot;
        if (current != r.prot && !protect_region(r, r.start, r.size, current)) {
            for (auto undo = first; undo != it; ++undo)
                protect_region(undo->second, undo->first, undo->second.size, undo->second.prot);
            return false;
        }
    }
    for (auto it = first; it != last; ++it) {
        auto& r = it->second;
        r.prot = set_max ? r.prot & prot : prot;
        if (r.purgeable_object && (r.prot & kProtExec)) r.purgeable_object->ever_executable = true;
        if (set_max) r.max_prot = prot;
    }
    return true;
}

std::optional<uint64_t> GuestMemory::find_free(uint64_t size, uint64_t hint, uint64_t align) const {
    std::unique_lock lock(mutex_); // the search updates gaps_
    return find_free_locked(size, hint, align);
}

std::optional<uint64_t> GuestMemory::find_free_locked(uint64_t size, uint64_t hint, uint64_t align) const {
    size = page_ceil(size);
    if (!size || size > kAddressLimit) return std::nullopt;
    const auto end_of = [](const auto& entry) { return entry->second.start + entry->second.size; };
    uint64_t gap = std::max<uint64_t>(hint, kPage); // where free memory starts, up to `it`
    auto it = regions_.upper_bound(gap);
    if (it != regions_.begin()) gap = std::max(gap, end_of(std::prev(it)));
    size_t walked = SIZE_MAX; // the chunk whose gaps are all seen from the first one
    uint32_t longest = 0;
    for (;;) {
        const uint64_t at = (gap + align - 1) & ~(align - 1), limit = it == regions_.end() ? kAddressLimit : it->second.start;
        if (at <= limit && size <= limit - at) return at;
        if (it == regions_.end()) return std::nullopt;
        longest = std::max(longest, uint32_t((limit - gap) / kPage));
        gap = end_of(it++);
        while (gap / kGapChunk != walked) {
            if (walked != SIZE_MAX) gaps_[walked] = longest;
            walked = size_t(gap / kGapChunk);
            longest = 0;
            size_t next = walked;
            while (next < gaps_.size() && gaps_[next] < size / kPage) ++next;
            if (next >= gaps_.size()) return std::nullopt;
            if (next == walked) break;
            // The first gap that starts in the chunk. One that starts before it is too small.
            walked = next;
            it = regions_.upper_bound(next * kGapChunk);
            if (it != regions_.begin() && end_of(std::prev(it)) >= next * kGapChunk) gap = end_of(std::prev(it));
            else if (it == regions_.end()) return std::nullopt;
            else gap = end_of(it++);
        }
    }
}

void GuestMemory::note_gap(uint64_t address) {
    const auto next = regions_.upper_bound(address);
    const uint64_t start = next == regions_.begin() ? 0 : std::prev(next)->second.start + std::prev(next)->second.size;
    if (start > address || start >= kAddressLimit) return;
    auto& longest = gaps_[size_t(start / kGapChunk)];
    longest = std::max(longest, uint32_t(((next == regions_.end() ? kAddressLimit : next->second.start) - start) / kPage));
}

bool GuestMemory::permits(uint64_t addr, uint64_t size, int need) const {
    std::shared_lock lock(mutex_);
    return covered(addr, size, need);
}

bool GuestMemory::check(uint64_t addr, uint64_t size, int need) const {
    std::shared_lock lock(mutex_);
    return covered(addr, size, need, need != kProtNone);
}

std::optional<GuestMemory::LockedAccess> GuestMemory::lock_access(uint64_t addr, uint64_t size, int need) const {
    std::shared_lock lock(mutex_);
    if (!covered(addr, size, need, true)) return std::nullopt;
    return LockedAccess{std::move(lock), ptr(addr)};
}

bool GuestMemory::fetch_instructions(uint64_t addr, uint32_t* words, size_t count) const {
    if (!count) return true;
    if (count > kAddressLimit / sizeof(*words)) return false;
    const size_t bytes = count * sizeof(*words);
    std::shared_lock lock(mutex_);
    if (!covered(addr, bytes, kProtExec, true)) return false;
    std::memcpy(words, ptr(addr), bytes);
    return true;
}

std::optional<uint64_t> GuestMemory::read_atomic(uint64_t addr, size_t width) const {
    std::shared_lock lock(mutex_);
    if ((width != 4 && width != 8) || (addr & (width - 1)) || !covered(addr, width, kProtRead, true)) return {};
    if (width == 4) return std::atomic_ref(*reinterpret_cast<uint32_t*>(ptr(addr))).load();
    return std::atomic_ref(*reinterpret_cast<uint64_t*>(ptr(addr))).load();
}

std::optional<Region> GuestMemory::region_at(uint64_t addr) const {
    std::shared_lock lock(mutex_);
    auto it = regions_.upper_bound(addr);
    if (it == regions_.begin()) return std::nullopt;
    --it;
    if (it->second.start + it->second.size <= addr) return std::nullopt;
    return it->second;
}

std::optional<Region> GuestMemory::next_region(uint64_t addr) const {
    std::shared_lock lock(mutex_);
    auto it = regions_.upper_bound(addr);
    if (it != regions_.begin() && std::prev(it)->second.start + std::prev(it)->second.size > addr) return std::prev(it)->second;
    if (it == regions_.end()) return std::nullopt;
    return it->second;
}

std::vector<Region> GuestMemory::regions(uint64_t start, uint64_t end) const {
    std::shared_lock lock(mutex_);
    std::vector<Region> out;
    auto it = regions_.upper_bound(start);
    if (it != regions_.begin()) --it;
    for (; it != regions_.end() && it->first < end; ++it)
        if (it->first + it->second.size > start) out.push_back(it->second);
    return out;
}

uint64_t GuestMemory::mapped_bytes() const {
    std::shared_lock lock(mutex_);
    uint64_t n = 0;
    for (auto& [_, r] : regions_) n += r.size;
    return n;
}

GuestMemory::TaskUsage GuestMemory::task_usage() const {
    std::shared_lock lock(mutex_);
    TaskUsage usage;
    for (const auto& [start, r] : regions_) {
        if (r.tag.starts_with("dyld-cache") || r.tag.starts_with("commpage")) continue;
        ++usage.regions;
        usage.virtual_size += r.size;
        if (r.sparse) {
            usage.internal += count_resident(start, r.size) * kPage;
            continue;
        }
        const bool file = r.tag.starts_with("mmap:/") || r.tag.starts_with("exec:") || r.tag.starts_with("dyld-pager:");
        (file ? usage.external : usage.internal) += r.size;
    }
    return usage;
}

void GuestMemory::account_purgeable_wire(uint64_t address, bool added) {
    auto after = regions_.upper_bound(address);
    if (after == regions_.begin()) return;
    const auto& region = std::prev(after)->second;
    if (address >= region.start + region.size) return;
    auto anonymous = region.anonymous_object;
    uint64_t offset = address - region.object_origin;
#ifdef _WIN32
    if (!anonymous) {
        if (auto page = section_pages_.find(address); page != section_pages_.end()) {
            anonymous = page->second.anonymous_object;
            offset = page->second.offset;
        }
    }
#endif
    if (anonymous) {
        std::lock_guard lock(anonymous->mutex);
        if (added) ++anonymous->wired_offsets[offset];
        else if (auto it = anonymous->wired_offsets.find(offset); it != anonymous->wired_offsets.end()) {
            if (!--it->second) anonymous->wired_offsets.erase(it);
        }
    }
    if (!region.purgeable_object || !region.purgeable_object->section) return;
    auto& object = *region.purgeable_object;
    std::lock_guard lock(object.mutex);
    offset = address - region.object_origin;
    if (added) ++object.wired_offsets[offset];
    else if (auto it = object.wired_offsets.find(offset); it != object.wired_offsets.end()) {
        if (!--it->second) object.wired_offsets.erase(it);
    }
}

int GuestMemory::wire_pages(uint64_t address, uint64_t size, bool wiring) {
    // xnu-10002.81.5 kern_mman.c::mlock/munlock, vm_map.c::vm_map_{wire,unwire}.
    const uint64_t start = page_floor(address), end = page_ceil(address + size);
    if (size && (size > UINT64_MAX - address || end <= start)) return 22;
    if (wiring && !size) return 0;
    if (start == end) return 0;
    std::unique_lock lock(mutex_);
    if (!covered(start, wiring ? end - start : kPage, kProtNone)) return 12;
    auto release = [&](uint64_t page) {
        auto it = wire_depth_.find(page);
        if (it == wire_depth_.end()) return;
        if (--it->second) return;
#ifdef _WIN32
        VirtualUnlock(ptr(page), kPage);
#else
        munlock(ptr(page), kPage);
#endif
        account_purgeable_wire(page, false);
        wire_depth_.erase(it);
    };
    if (!wiring) {
        // vm_map_unwire skips unwired entries. A user unwire also skips an
        // entry followed immediately by a hole inside the requested range.
        auto it = std::prev(regions_.upper_bound(start));
        for (; it != regions_.end() && it->first < end; ++it) {
            const uint64_t stop = it->first + it->second.size;
            auto next = std::next(it);
            if (stop < end && (next == regions_.end() || next->first != stop)) continue;
            for (auto w = wire_depth_.lower_bound(std::max(start, it->first));
                 w != wire_depth_.end() && w->first < std::min(end, stop);) release((w++)->first);
        }
        return 0;
    }
    for (uint64_t page = start; page < end; page += kPage) {
        auto it = wire_depth_.find(page);
        if (it != wire_depth_.end()) {
            if (it->second < UINT16_MAX) { ++it->second; continue; }
        } else {
#ifdef _WIN32
            const auto& r = std::prev(regions_.upper_bound(page))->second;
            bool locked = (!r.sparse || (r.prot && touch_sparse(r, page, page + kPage))) &&
                          VirtualLock(ptr(page), kPage) != FALSE;
#else
            bool locked = mlock(ptr(page), kPage) == 0;
#endif
            if (locked) {
                wire_depth_.emplace(page, 1);
                account_purgeable_wire(page, true);
                continue;
            }
        }
        for (uint64_t undo = start; undo < page; undo += kPage) release(undo);
        return covered(page, kPage, kProtRead) ? 35 : 13;
    }
    return 0;
}

uint64_t GuestMemory::TaskUsage::available_memory() const {
    // xnu-10002.81.5 kern_memorystatus.c::memorystatus_available_memory_internal.
    // No guest task has dirty tracking or an explicit Jetsam footprint limit.
    constexpr uint64_t limit = uint64_t(INT32_MAX) & ~uint64_t((1 << 20) - 1);
    return limit > internal ? limit - internal : 0;
}

void GuestMemory::add_vm_events(uint64_t& zero_fills, uint64_t& purges) const {
    std::shared_lock lock(mutex_);
    zero_fills += zero_fills_ + sparse_zero_fills_.load(std::memory_order_relaxed);
    purges += purges_;
}

std::optional<std::vector<uint8_t>> GuestMemory::residency(uint64_t addr, uint64_t size, uint64_t* wired_bytes) const {
    // xnu-10002.81.5 kern_mman.c mincore: INCORE 1, REFERENCED 2, MODIFIED 4,
    // ANONYMOUS 0x80 for every page without a pager, holes included.
    std::vector<uint8_t> out(size / kPage, 0x80);
    std::shared_lock lock(mutex_);
    if (wired_bytes) *wired_bytes = 0;
#ifdef _WIN32
    SYSTEM_INFO info;
    GetSystemInfo(&info);
    const size_t stride = kPage / info.dwPageSize;
    std::vector<PSAPI_WORKING_SET_EX_INFORMATION> host;
#endif
    for (size_t i = 0; i < out.size();) {
        const uint64_t at = addr + i * kPage;
        auto it = regions_.upper_bound(at);
        if (it == regions_.begin() || std::prev(it)->second.start + std::prev(it)->second.size <= at) {
            const auto next = it == regions_.end() ? addr + size : std::min(it->first, addr + size);
            i += (next - at) / kPage;
            continue;
        }
        const auto& r = std::prev(it)->second;
        size_t pages = size_t(std::min(addr + size, r.start + r.size) - at) / kPage;
        const bool file = r.tag.starts_with("mmap:/") || r.tag.starts_with("dyld-cache");
#ifdef _WIN32
        if (!r.sparse) {
            pages = std::min(pages, size_t(1024));
            host.resize(pages * stride);
            for (size_t p = 0; p < host.size(); ++p) host[p].VirtualAddress = ptr(at + p * info.dwPageSize);
            if (!QueryWorkingSetEx(GetCurrentProcess(), host.data(), DWORD(host.size() * sizeof host[0]))) return {};
        }
#endif
        for (size_t j = 0; j < pages; ++j) {
            const uint64_t address = at + j * kPage;
            bool present = true;
#ifdef _WIN32
            present = r.sparse ? is_resident(address) : std::any_of(&host[j * stride],
                &host[j * stride] + stride, [](const auto& v) { return v.VirtualAttributes.Valid; });
#endif
            out[i + j] = uint8_t((file ? 0 : 0x80) | (present ? file ? 3 : 7 : 0));
            if (wired_bytes && present && wire_depth_.contains(address)) *wired_bytes += kPage;
        }
        i += pages;
    }
    return out;
}

void GuestMemory::forget_resident(uint64_t start, uint64_t size) {
#ifdef _WIN32
    for (uint64_t page = start / kPage, end = (start + size + kPage - 1) / kPage; page < end;) {
        const uint64_t n = std::min(end - page, 64 - page % 64);
        const uint64_t mask = (n == 64 ? ~uint64_t{0} : (uint64_t{1} << n) - 1) << (page % 64);
        auto& word = resident_[page / 64];
        if (word.load(std::memory_order_relaxed) & mask) word.fetch_and(~mask, std::memory_order_relaxed);
        page += n;
    }
#else
    (void)start; (void)size;
#endif
}

uint64_t GuestMemory::count_resident(uint64_t start, uint64_t size) const {
    uint64_t count = 0;
    for (uint64_t page = start / kPage, end = (start + size) / kPage; page < end;) {
        const uint64_t n = std::min(end - page, 64 - page % 64);
        const uint64_t mask = (n == 64 ? ~uint64_t{0} : (uint64_t{1} << n) - 1) << (page % 64);
        count += uint64_t(std::popcount(resident_[page / 64].load(std::memory_order_relaxed) & mask));
        page += n;
    }
    return count;
}

bool GuestMemory::refresh_resident(uint64_t start, uint64_t size, bool background) const {
#ifdef _WIN32
    constexpr uint64_t host_page = 4096, parts = kPage / host_page, chunk = 64 * 8; // guest pages
    std::vector<PSAPI_WORKING_SET_EX_INFORMATION> host;
    for (uint64_t page = start / kPage, end = (start + size) / kPage; page < end;) {
        const uint64_t last = std::min(end, (page / chunk + 1) * chunk);
        if (background) {
            // The lock prefers the thread that runs: without a pause, a thread that
            // maps memory waits until the whole cache has been looked at.
            if (closing_) return true;
            std::this_thread::sleep_for(std::chrono::milliseconds(1));
        }
        host.clear();
        // A mapping that goes and one that takes its place wait for the marks.
        std::shared_lock lock(mutex_);
        for (; page < last; ++page) {
            const uint64_t word = resident_[page / 64].load(std::memory_order_relaxed);
            if (word == ~uint64_t{0}) { page |= 63; continue; }
            if (word >> (page % 64) & 1) continue;
            for (uint64_t i = 0; i < parts; ++i) host.push_back({ptr(page * kPage + i * host_page), {}});
        }
        page = last;
        if (host.empty()) continue;
        if (!QueryWorkingSetEx(GetCurrentProcess(), host.data(), DWORD(host.size() * sizeof host[0]))) return false;
        for (const auto& entry : host)
            if (entry.VirtualAttributes.Valid) {
                const uint64_t at = uint64_t(static_cast<uint8_t*>(entry.VirtualAddress) - base_) / kPage;
                resident_[at / 64].fetch_or(uint64_t{1} << (at % 64), std::memory_order_relaxed);
            }
    }
    return true;
#else
    (void)start; (void)size;
    return false;
#endif
}

bool GuestMemory::refresh_resident(bool shared_region) const {
    std::vector<std::pair<uint64_t, uint64_t>> own, shared;
    {
        std::shared_lock lock(mutex_);
        for (const auto& [start, region] : regions_) {
            if (region.sparse) continue; // touch_sparse already accounted for every committed page
            auto& list = region.shared_cache_file_id ? shared : own;
            if (!list.empty() && list.back().first + list.back().second == start) list.back().second += region.size;
            else list.emplace_back(start, region.size);
        }
    }
    for (const auto& [start, size] : own)
        if (!refresh_resident(start, size)) return false;
    if (!shared_region) return true;
    // Most of the 4 GiB of system code is never used, and what is used hardly
    // changes: after the first count, another thread looks for more of it.
    auto count = [this, shared = std::move(shared)](bool background) {
        for (const auto& [start, size] : shared)
            if (!refresh_resident(start, size, background)) return false;
        return true;
    };
    std::lock_guard refreshing(refresh_mutex_);
    const auto now = std::chrono::steady_clock::now();
    if (cache_refresh_ == std::chrono::steady_clock::time_point{}) {
        if (!count(false)) return false;
        cache_refresh_ = now;
    } else if (now - cache_refresh_ > std::chrono::seconds(10)) {
        cache_refresh_ = now;
        cache_refresh_task_ = std::async(std::launch::async, [count = std::move(count)] { count(true); });
    }
    return true;
}

bool GuestMemory::resident_size(uint64_t& virtual_size, uint64_t& resident) const {
#ifdef _WIN32
    // task.c::task_info has no host_statistics sampling window. Pages touched
    // since the last call are found now.
    if (!refresh_resident(false)) return false;
    std::shared_lock lock(mutex_);
    virtual_size = resident = 0;
    for (const auto& [start, region] : regions_) {
        // vm_map_adjusted_size excludes the nested shared region.
        if (region.tag.starts_with("dyld-cache") || region.tag.starts_with("commpage")) continue;
        virtual_size += region.size;
        resident += count_resident(start, region.size) * kPage;
    }
    return true;
#else
    (void)virtual_size; (void)resident;
    return false;
#endif
}

bool GuestMemory::count_vm_pages(VmPageCounts& counts) const {
#ifdef _WIN32
    if (!refresh_resident(true)) return false;
    std::shared_lock lock(mutex_);
    counts.zero_fills += zero_fills_ + sparse_zero_fills_.load(std::memory_order_relaxed);
    counts.purges += purges_;
    for (const auto& [start, region] : regions_) {
        const uint64_t end = start + region.size;
        const auto wired = wire_depth_.lower_bound(start), wired_end = wire_depth_.lower_bound(end);
        if (region.shared_cache_file_id) {
            auto& pages = counts.cache_pages[region.shared_cache_file_id];
            pages.present.resize((kCacheEnd - kCacheBase) / kPage / 64);
            pages.wired.resize(pages.present.size());
            for (uint64_t at = start; at < end; at += kPage) {
                const uint64_t index = (at - kCacheBase) / kPage;
                // Whole words where the file covers them.
                if (index % 64 == 0 && end - at >= 64 * kPage && at / kPage % 64 == 0) {
                    pages.present[index / 64] |= resident_[at / kPage / 64].load(std::memory_order_relaxed);
                    at += 63 * kPage;
                } else if (is_resident(at)) {
                    pages.present[index / 64] |= uint64_t{1} << (index % 64);
                }
            }
            for (auto w = wired; w != wired_end; ++w) {
                const uint64_t index = (w->first - kCacheBase) / kPage;
                pages.wired[index / 64] |= uint64_t{1} << (index % 64);
            }
            continue;
        }
        const bool volatile_object = region.purgeable_object && region.purgeable_object->state == 1;
        const auto file = file_pages_.lower_bound(start);
        if (!region.purgeable_object && !region.aliased && wired == wired_end && (file == file_pages_.end() || file->first >= end)) {
            const uint64_t pages = count_resident(start, region.size);
            counts.active += pages;
            if (volatile_object) counts.purgeable += pages;
            continue;
        }
        for (uint64_t at = start; at < end; at += kPage) {
            if (!is_resident(at)) continue;
            const bool is_wired = wire_depth_.contains(at);
            const auto page = file_pages_.find(at);
            const bool external = page != file_pages_.end();
            std::pair<const void*, uint64_t> object{};
            if (region.purgeable_object && region.purgeable_object->section)
                object = {region.purgeable_object.get(), at - region.object_origin};
            else if (external) object.first = page->second.get();
            else if (region.aliased && region.anonymous_section) object = {region.anonymous_section.get(), at - region.object_origin};
            else if (region.aliased) {
                if (const auto part = section_pages_.find(at); part != section_pages_.end())
                    object = {part->second.handle.get(), part->second.offset};
            }
            if (object.first) {
                // A shared page wired through any alias leaves the active queue.
                auto [seen, added] = counts.object_pages.emplace(object,
                    VmPageCounts::ObjectPage{is_wired, volatile_object && !is_wired});
                if (!added) {
                    if (is_wired && !seen->second.wired) {
                        seen->second.wired = true;
                        --counts.active;
                        if (external) --counts.external;
                        ++counts.wired;
                        if (seen->second.purgeable) { --counts.purgeable; seen->second.purgeable = false; }
                    }
                    continue;
                }
                if (external && !is_wired) ++counts.external;
            }
            if (is_wired) ++counts.wired;
            else ++counts.active;
            if (volatile_object && !is_wired) ++counts.purgeable;
        }
    }
    // Resident pages belong to the object even if a named entry is its only
    // reference, or this task maps only a slice. Canonical object keys avoid
    // charging physical pages again when another task counts an alias.
    std::set<std::shared_ptr<PurgeableObject>> objects;
    for (const auto& [_, region] : regions_)
        if (region.purgeable_object && region.purgeable_object->section) objects.insert(region.purgeable_object);
    for (const auto& weak : owned_purgeable_objects_)
        if (auto object = weak.lock(); object && object->section) objects.insert(std::move(object));
    for (const auto& object : objects) add_purgeable_object_pages(counts, object);
    std::set<std::shared_ptr<SharedAnonymousObject>> anonymous_objects;
    for (const auto& [start, region] : regions_) {
        if (region.anonymous_object) {
            observe_anonymous_pages(start, region.size);
            anonymous_objects.insert(region.anonymous_object);
        }
    }
    for (const auto& [at, page] : section_pages_) {
        if (page.anonymous_object) {
            observe_anonymous_pages(at, kPage);
            anonymous_objects.insert(page.anonymous_object);
        }
    }
    for (const auto& object : anonymous_objects) add_anonymous_object_pages(counts, object);
    return true;
#else
    (void)counts;
    return false;
#endif
}

void GuestMemory::add_cache_pages(VmPageCounts& counts) {
    std::vector<std::shared_ptr<PurgeableObject>> objects;
    std::vector<std::shared_ptr<SharedAnonymousObject>> anonymous_objects;
    {
        std::lock_guard registry(purgeable_registry_mutex);
        for (auto it = live_purgeable_objects.begin(); it != live_purgeable_objects.end();) {
            if (auto object = it->lock()) { objects.push_back(std::move(object)); ++it; }
            else it = live_purgeable_objects.erase(it);
        }
        for (auto it = live_anonymous_objects.begin(); it != live_anonymous_objects.end();) {
            if (auto object = it->second.lock()) { anonymous_objects.push_back(std::move(object)); ++it; }
            else it = live_anonymous_objects.erase(it);
        }
    }
    // A live memory-entry port can retain physical pages after its allocating
    // task has exited and before any other task maps the object.
    for (const auto& object : objects) add_purgeable_object_pages(counts, object);
    for (const auto& object : anonymous_objects) add_anonymous_object_pages(counts, object);
    for (const auto& [_, pages] : counts.cache_pages)
        for (size_t i = 0; i < pages.present.size(); ++i) {
            const uint64_t wired = pages.present[i] & pages.wired[i];
            counts.wired += uint64_t(std::popcount(wired));
            const auto active = uint64_t(std::popcount(pages.present[i] & ~wired));
            counts.active += active;
            counts.external += active;
        }
}

bool GuestMemory::count_purgeable_pages(VmPageCounts& counts) const {
#ifdef _WIN32
    struct Part { uint64_t start, size; };
    std::vector<Part> parts;
    {
        std::shared_lock lock(mutex_);
        for (const auto& [start, region] : regions_)
            if (region.purgeable_object && !region.sparse) parts.push_back({start, region.size});
    }
    for (const auto& part : parts)
        if (!refresh_resident(part.start, part.size)) return false;
    std::shared_lock lock(mutex_);
    for (const auto& [start, region] : regions_) {
        const auto& object = region.purgeable_object;
        if (!object) continue;
        const bool volatile_object = object->state == 1 || object->state == 2; // VOLATILE or EMPTY
        const uint64_t pages = count_resident(start, region.size) * kPage;
        // vm_map.c::vm_map_query_volatile visits writable offset-zero
        // entries. Its resident result covers the entire object, including
        // pages outside this entry; virtual/pmap describe just this entry.
        if (volatile_object && (region.prot & kProtWrite) && start - region.object_origin == 0) {
            counts.volatile_virtual += region.size;
            counts.volatile_pmap += pages;
            if (object->section) {
                std::lock_guard object_lock(object->mutex);
                counts.volatile_resident += object->committed_pages * kPage;
            } else {
                for (const auto& [other_start, other] : regions_)
                    if (other.purgeable_object == object)
                        counts.volatile_resident += count_resident(other_start, other.size) * kPage;
            }
        }
        if (object->section) continue; // the owner ledger is accounted below
        uint64_t wired = 0;
        for (auto w = wire_depth_.lower_bound(start); w != wire_depth_.end() && w->first < start + region.size; ++w)
            if (is_resident(w->first)) wired += kPage;
        // vm_object.c::vm_object_ownership_change: wired pages stay in the
        // nonvolatile ledger in every state.
        counts.ledger_volatile += volatile_object ? pages - wired : 0;
        counts.ledger_nonvolatile += volatile_object ? wired : pages;
    }
    // task.c reads the owner's purgeable ledger. Mapping the same object in
    // another task neither transfers that ownership nor charges it twice.
    for (const auto& weak : owned_purgeable_objects_) {
        const auto object = weak.lock();
        if (!object || !object->section) continue;
        std::lock_guard object_lock(object->mutex);
        const uint64_t pages = object->committed_pages * kPage;
        const uint64_t wired = uint64_t(object->wired_offsets.size()) * kPage;
        const bool is_volatile = object->state == 1 || object->state == 2;
        counts.ledger_volatile += is_volatile ? pages - wired : 0;
        counts.ledger_nonvolatile += is_volatile ? wired : pages;
    }
    return true;
#else
    (void)counts;
    return false;
#endif
}

bool GuestMemory::read(uint64_t addr, void* out, size_t n) const {
    std::shared_lock lock(mutex_);
    if (!covered(addr, n, kProtRead, true)) return false;
    std::memcpy(out, base_ + addr, n);
    return true;
}

bool GuestMemory::write(uint64_t addr, const void* in, size_t n) {
    std::shared_lock lock(mutex_);
    if (!covered(addr, n, kProtWrite, true)) return false;
    std::memcpy(base_ + addr, in, n);
    return true;
}

bool GuestMemory::write_force(uint64_t addr, const void* in, size_t n) {
    std::unique_lock lock(mutex_);
    if (!covered(addr, n, kProtNone, true)) return false;
    forget_code(addr, n);
    // Temporarily open every touched page for writing on the host side.
    const uint64_t s = page_floor(addr), e = page_ceil(addr + n);
    if (!host_protect(s, e - s, kProtRead | kProtWrite)) return false;
    std::memcpy(base_ + addr, in, n);
    for (uint64_t a = s; a < e;) {
        auto it = std::prev(regions_.upper_bound(a));
        const uint64_t re = std::min(it->second.start + it->second.size, e);
        host_protect(a, re - a, it->second.prot);
        a = re;
    }
    return true;
}

std::optional<std::string> GuestMemory::cstring(uint64_t addr, size_t max) const {
    std::shared_lock lock(mutex_);
    std::string out;
    while (out.size() < max) {
        // Validate one page at a time so long strings stay cheap.
        const uint64_t page_end = page_floor(addr) + kPage;
        if (!covered(addr, 1, kProtRead, true)) return std::nullopt;
        const size_t span = std::min(max - out.size(), static_cast<size_t>(page_end - addr));
        const void* nul = std::memchr(base_ + addr, 0, span);
        if (nul) {
            out.append(reinterpret_cast<const char*>(base_ + addr), static_cast<const uint8_t*>(nul) - (base_ + addr));
            return out;
        }
        out.append(reinterpret_cast<const char*>(base_ + addr), span);
        addr = page_end;
    }
    return std::nullopt;
}

}  // namespace ipa
