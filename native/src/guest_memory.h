// Guest address space backed by one host reservation.
//
// Guest address A lives at host address base()+A, so the JIT (dynarmic
// fastmem) and native system code read and write guest memory without
// copying. Host page protection mirrors guest read/write permission; guest
// execute permission is tracked here and checked when the JIT fetches code.
#pragma once

#include <atomic>
#include <chrono>
#include <cstddef>
#include <cstdint>
#include <functional>
#include <future>
#include <cstring>
#include <map>
#include <memory>
#include <mutex>
#include <optional>
#include <set>
#include <shared_mutex>
#include <string>
#include <vector>

namespace ipa {

class FilePage;

enum Prot : int { kProtNone = 0, kProtRead = 1, kProtWrite = 2, kProtExec = 4 };

struct SharedAnonymousObject {
    std::shared_ptr<void> section;
    mutable std::mutex mutex;
    // Optional offset-zero native view. IOSurface keeps this view to update
    // shared state even when no task currently maps the object.
    std::shared_ptr<void> host_view;
    uint64_t host_view_size = 0;
    // Sparse words indexed by physical object page / 64. Only pages actually
    // accessed or observed in a mapped view enter this bitmap.
    std::map<uint64_t, uint64_t> observed;
    std::map<uint64_t, unsigned> wired_offsets;
};

struct PurgeableObject {
    uint64_t base = 0; // address at object offset zero, even after clipping
    std::atomic<int> state{0}; // VM_PURGABLE_NONVOLATILE, shared across maps
    std::atomic<bool> ever_executable{false};
    // Named entries retain this object even when its original map is gone.
    // A purge replaces the section under every live GuestMemory's map lock.
    std::shared_ptr<void> section;
    uint64_t size = 0;
    mutable std::mutex mutex; // first faults and physical-page accounting
    std::vector<uint64_t> committed;
    uint64_t committed_pages = 0;
    std::map<uint64_t, unsigned> wired_offsets; // references from wired aliases
};

// A VM_SHARE named entry retains objects and their offsets, never source VAs.
// The entry list is independent of both the exporting map and the Mach port.
struct MemoryEntryBacking {
    struct Piece {
        uint64_t start = 0, size = 0; // relative to the entry list
        std::shared_ptr<void> section;
        uint64_t offset = 0;
        std::shared_ptr<PurgeableObject> purgeable;
        std::shared_ptr<SharedAnonymousObject> anonymous_object;
        bool readonly_file = false;
    };
    uint64_t size = 0;
    bool single_object = false; // vm_user.c: is_object, rather than VM_SHARE/is_copy
    std::vector<Piece> pieces;
};

struct Region {
    uint64_t start = 0;
    uint64_t size = 0;
    int prot = kProtNone;
    std::string tag;
    int max_prot = kProtRead | kProtWrite | kProtExec;
    uint8_t alias = 0;
    uint8_t behavior = 0; // xnu mach/vm_behavior.h VM_BEHAVIOR_DEFAULT
    // One state per VM_FLAGS_PURGABLE allocation, shared by its clipped entries.
    // State and storage belong to the object, including across different maps.
    std::shared_ptr<PurgeableObject> purgeable_object;
    bool permanent = false;
    bool immutable_submap_entry = false;
    uint64_t shared_cache_file_id = 0;
    // Object offset for a guest address A is A - object_origin (unsigned).
    // Region splits preserve the origin; a shared alias translates it.
    std::shared_ptr<void> anonymous_section;
    uint64_t object_origin = 0;
    bool sparse = false; // anonymous pages/views installed by checked access
    bool aliased = false; // remap_shared once gave its pages a second address
    std::shared_ptr<SharedAnonymousObject> anonymous_object;
    bool readonly_file_section = false;
};

// Says in the log when Windows has no memory left for `wanted` more bytes; `error`
// is what the failed call returned.
void report_host_memory(uint64_t wanted, unsigned long error = 0);

class GuestMemory {
public:
    static constexpr unsigned kAddressBits = 39;  // 512 GiB of guest VA
    static constexpr uint64_t kAddressLimit = uint64_t{1} << kAddressBits;
    static constexpr uint64_t kPage = 0x4000;    // iOS arm64 page size
    // Allocation hint for shared views, inside the ordinary 21D61 application map,
    // above the first thread stacks (libpthread asks for 0x380000000).
    static constexpr uint64_t kFileViewBase = 0x390000000;
    static constexpr uint64_t kFileViewEnd = 0x3d0000000;
    // The shared region. Its read-only mappings can be views of the cache files,
    // so that nothing is copied and every task shares one set of pages.
    static constexpr uint64_t kCacheBase = 0x180000000;
    static constexpr uint64_t kCacheEnd = 0x280000000;
    struct FileView { uint64_t addr, size; void* section; uint64_t offset; int prot, max_prot; uint64_t file_id; };
    // Before anything else is mapped in the shared region.
    bool map_cache_views(const std::vector<FileView>& views, const std::string& tag);
    // Whole host sections mapped into the guest, for memory the GPU reads in
    // place. Outside the ranges ordinary guest allocations grow into.
    static constexpr uint64_t kSectionBase = 0x1000000000;
    static constexpr uint64_t kSectionEnd = 0x1100000000;
    static constexpr uint64_t kSectionGranularity = 0x10000;
    std::optional<uint64_t> map_section(void* section, uint64_t size, std::string tag,
                                      std::shared_ptr<SharedAnonymousObject> object = {});
    bool unmap_section(uint64_t addr, uint64_t size);
    static std::shared_ptr<SharedAnonymousObject> shared_anonymous_object(
        std::shared_ptr<void> section, std::shared_ptr<void> host_view = {}, uint64_t host_view_size = 0);
    // Refresh live aliases and the optional native view, then count this
    // object's pages once. Results are bytes, restricted to the given range.
    static bool shared_object_residency(const std::shared_ptr<SharedAnonymousObject>& object,
                                       uint64_t offset, uint64_t size, uint64_t& resident, uint64_t& wired);
    bool map_file_pages(uint64_t addr, const std::vector<std::shared_ptr<FilePage>>& pages,
                        int prot, int max_prot, std::string tag);

    // Called with the region lock held, before code in a range changes or goes.
    std::function<void(uint64_t start, uint64_t size)> executable_removed;

    GuestMemory();
    ~GuestMemory();
    GuestMemory(const GuestMemory&) = delete;
    GuestMemory& operator=(const GuestMemory&) = delete;

    uint8_t* base() const { return base_; }

    // All ranges must be page aligned. map() fails on overlap unless `fixed`
    // is set, in which case the overlapped part is replaced.
    bool map(uint64_t addr, uint64_t size, int prot, std::string tag, bool fixed = false, int max_prot = 7,
             uint8_t alias = 0, bool purgeable = false, bool permanent = false, int* mach_error = nullptr);
    // Maps the first free range at or above `hint` that ends below `limit`.
    // Searching and mapping are one step: other threads map at the same time.
    std::optional<uint64_t> map_anywhere(uint64_t size, uint64_t hint, uint64_t align, uint64_t limit, int prot,
                                         std::string tag, int max_prot = 7, uint8_t alias = 0, bool purgeable = false,
                                         bool permanent = false, int* mach_error = nullptr);
    // The iOS MAP_JIT entry is randomly placed, and only created once per map.
    int map_jit(uint64_t size, uint64_t low, uint64_t limit, int prot, uint8_t alias, uint64_t& address);
    int purgable_control(uint64_t address, int control, int& state, std::string& unsupported);
    bool unmap(uint64_t addr, uint64_t size, bool remove_shared_region = false, int* mach_error = nullptr);
    int permanent_overwrite(uint64_t addr, uint64_t size);
    bool mark_reusable(uint64_t addr, uint64_t size);
    std::optional<bool> advise_reusable(uint64_t start, uint64_t end, int advice);
    bool protect(uint64_t addr, uint64_t size, int prot, bool set_max = false);
    bool set_access_behavior(uint64_t start, uint64_t end, uint8_t behavior);
    bool will_need(uint64_t start, uint64_t end);
    std::optional<bool> free_pages(uint64_t start, uint64_t end);
    // Legacy mach_vm_remap, fixed destination, same-map private copy.
    // Returns a kern_return_t, or an explanation for an unsupported mapping.
    int remap_copy(uint64_t target, uint64_t source, uint64_t size, bool overwrite,
                   int& current, int& maximum, std::string& unsupported);
    int remap_shared(uint64_t& target, uint64_t source, uint64_t size, bool overwrite,
                     int& current, int& maximum, std::string& unsupported,
                     bool anywhere = false, bool random = false, uint64_t mask = 0, uint64_t limit = kAddressLimit);
    int export_memory_entry(uint64_t source, uint64_t size, int requested_prot, bool protection_is_mask,
                            std::shared_ptr<MemoryEntryBacking>& backing, int& allowed_prot,
                            std::string& unsupported, bool single_object = false);
    int map_memory_entry(uint64_t& target, uint64_t size, const std::shared_ptr<MemoryEntryBacking>& backing,
                         uint64_t object_offset, int current, int maximum, bool overwrite,
                         std::string& unsupported, bool anywhere = false, bool random = false,
                         uint64_t mask = 0, uint64_t limit = kAddressLimit, bool private_copy = false);
    // First free page-aligned range of `size` at or above `hint`. Another thread
    // can take it before it is mapped; use map_anywhere() once guest code runs.
    std::optional<uint64_t> find_free(uint64_t size, uint64_t hint, uint64_t align = kPage) const;

    // Permission check for [addr, addr+size). Lock-free fast path is not
    // needed: the JIT only asks when fastmem faulted or for code fetch.
    // check() prepares checked native access, including first-touch commitment.
    bool check(uint64_t addr, uint64_t size, int need) const;
    bool permits(uint64_t addr, uint64_t size, int need) const;
    struct LockedAccess {
        std::shared_lock<std::shared_mutex> lock;
        uint8_t* data = nullptr;
    };
    std::optional<LockedAccess> lock_access(uint64_t addr, uint64_t size, int need) const;
    std::optional<uint64_t> read_atomic(uint64_t addr, size_t width) const;
    std::optional<Region> region_at(uint64_t addr) const;
    std::optional<Region> next_region(uint64_t addr) const; // at the address or after it
    std::vector<Region> regions(uint64_t start = 0, uint64_t end = kAddressLimit) const;
    uint64_t mapped_bytes() const;
    int wire_pages(uint64_t address, uint64_t size, bool wiring);
    struct TaskUsage {
        uint64_t internal = 0, external = 0, regions = 0, virtual_size = 0;
        uint64_t available_memory() const;
    };
    TaskUsage task_usage() const;
    struct VmPageCounts {
        uint64_t active = 0, wired = 0, external = 0, purgeable = 0, zero_fills = 0, purges = 0;
        uint64_t volatile_virtual = 0, volatile_resident = 0, volatile_pmap = 0;
        uint64_t ledger_volatile = 0, ledger_nonvolatile = 0;
        // Pages of each shared cache file, one bit for every page of the shared region.
        struct CachePages { std::vector<uint64_t> present, wired; };
        std::map<uint64_t, CachePages> cache_pages;
        // Pages with more than one address count once: the object, the offset in it
        // and whether any address wired it.
        struct ObjectPage { bool wired = false, purgeable = false; };
        std::map<std::pair<const void*, uint64_t>, ObjectPage> object_pages;
    };
    // Adds the pages of this task. After the last task, add_cache_pages() adds
    // shared-cache pages and live named objects with no remaining task mapping.
    bool count_vm_pages(VmPageCounts& counts) const;
    static void add_cache_pages(VmPageCounts& counts);
    bool count_purgeable_pages(VmPageCounts& counts) const;
    bool fetch_instructions(uint64_t addr, uint32_t* words, size_t count) const;
    // The sizes in task_info, without the shared region.
    bool resident_size(uint64_t& virtual_size, uint64_t& resident) const;
    // One mincore(2) byte per page.
    std::optional<std::vector<uint8_t>> residency(uint64_t addr, uint64_t size, uint64_t* wired_bytes = nullptr) const;
    void add_vm_events(uint64_t& zero_fills, uint64_t& purges) const;

    // Raw host pointer, no checks. Callers must have validated the range.
    uint8_t* ptr(uint64_t addr) const { return base_ + addr; }

    // Checked accessors for native system code. They return false/nullopt on
    // a guest fault instead of crashing the host.
    bool read(uint64_t addr, void* out, size_t n) const;
    bool write(uint64_t addr, const void* in, size_t n);
    // Loader/host writes that ignore guest write protection (still require
    // the range to be mapped).
    bool write_force(uint64_t addr, const void* in, size_t n);
    template <typename T>
    std::optional<T> load(uint64_t addr) const {
        T v;
        if (!read(addr, &v, sizeof(T))) return std::nullopt;
        return v;
    }
    template <typename T>
    bool store(uint64_t addr, T v) { return write(addr, &v, sizeof(T)); }
    std::optional<std::string> cstring(uint64_t addr, size_t max = 1 << 20) const;

    static uint64_t page_floor(uint64_t a) { return a & ~(kPage - 1); }
    static uint64_t page_ceil(uint64_t a) { return (a + kPage - 1) & ~(kPage - 1); }

private:
    bool isolate_range(uint64_t addr, uint64_t size);
    bool host_commit(uint64_t addr, uint64_t size, int prot, bool fresh = false);
    bool host_protect(uint64_t addr, uint64_t size, int prot);
    bool host_decommit(uint64_t addr, uint64_t size);
    void forget_code(uint64_t addr, uint64_t size);
    void carve(uint64_t addr, uint64_t size);  // remove [addr,addr+size) from table
    int check_permanent_overwrite(uint64_t addr, uint64_t size); // caller holds mutex_
    void split_at(uint64_t address);
    std::optional<uint64_t> find_free_locked(uint64_t size, uint64_t hint, uint64_t align) const;
    bool map_locked(uint64_t addr, uint64_t size, int prot, std::string tag, bool fixed, int max_prot, uint8_t alias,
                    bool purgeable, bool permanent, int* mach_error);
    bool covered(uint64_t addr, uint64_t size, int need, bool touch = false) const;
    bool touch_sparse(const Region& region, uint64_t addr, uint64_t end) const;
    bool protect_region(const Region& region, uint64_t addr, uint64_t size, int prot);
    void account_purgeable_wire(uint64_t address, bool added);
    void observe_anonymous_pages(uint64_t address, uint64_t size) const;
    void bind_anonymous_object(const std::shared_ptr<SharedAnonymousObject>& object);
    mutable std::mutex sparse_mutex_; // serialize faults in the same placeholder
    mutable std::atomic<uint64_t> sparse_zero_fills_{0};

    bool jit_entry_exists_ = false; // vm_map.c leaves this set after deallocation
    uint8_t* base_ = nullptr;
    mutable std::shared_mutex mutex_;
    std::map<uint64_t, Region> regions_;  // keyed by start
    // XNU purgeable ledgers belong to the allocating task, not every alias.
    // Weak references leave storage lifetime to maps and named entries.
    std::vector<std::weak_ptr<PurgeableObject>> owned_purgeable_objects_;
    // For every 4 MiB of address space, at least the pages of the longest free
    // range that starts there. First-fit searches skip chunks with it.
    static constexpr uint64_t kGapChunk = 4 << 20;
    mutable std::vector<uint32_t> gaps_ = std::vector<uint32_t>(size_t(kAddressLimit / kGapChunk), UINT32_MAX);
    void note_gap(uint64_t address); // after the region at the address was removed
    // One bit for every guest page that was seen in host memory since it was mapped.
    // A page stays resident as long as it is mapped, since a guest has no swap, so
    // only the others are asked for. Cleared with mutex_ held alone, set with it shared.
    std::atomic<uint64_t>* resident_ = nullptr;
    mutable std::mutex refresh_mutex_;
    mutable std::chrono::steady_clock::time_point cache_refresh_{};
    std::atomic<bool> closing_ = false;
    mutable std::future<void> cache_refresh_task_; // joined before the members above go
    bool refresh_resident(bool shared_region) const;
    bool refresh_resident(uint64_t start, uint64_t size, bool background = false) const;
    void forget_resident(uint64_t start, uint64_t size);
    bool is_resident(uint64_t address) const {
        return resident_[address / kPage / 64].load(std::memory_order_relaxed) >> (address / kPage % 64) & 1;
    }
    uint64_t count_resident(uint64_t start, uint64_t size) const;
    std::map<uint64_t, std::shared_ptr<FilePage>> file_pages_;
#ifdef _WIN32
    // Up to one page-file section per original allocation. Each alias holds
    // a reference independent of the source address and maps the same offset.
    struct SectionPage {
        std::shared_ptr<void> handle;
        uint64_t offset;
        std::shared_ptr<SharedAnonymousObject> anonymous_object;
    };
    std::map<uint64_t, SectionPage> section_pages_;
    struct CacheFileBacking {
        uint64_t start, size, offset, file_id;
        std::shared_ptr<void> section;
    };
    std::vector<CacheFileBacking> cache_file_backings_;
    bool attach_page(uint64_t address, const SectionPage& page, int prot);
    bool map_section_pages(uint64_t address, uint64_t size, int prot);
#endif
    std::map<uint64_t, unsigned> wire_depth_;
    uint64_t zero_fills_ = 0, purges_ = 0;
};

}  // namespace ipa
