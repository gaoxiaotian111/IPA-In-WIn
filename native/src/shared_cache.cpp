#include "shared_cache.h"
#include "code_signature.h"

#include <algorithm>
#include <atomic>
#include <chrono>
#include <cstdlib>
#include <cstring>
#include <fstream>
#include <map>
#include <mutex>
#include <thread>
#include <vector>

#include "layout.h"

namespace ipa {

namespace {

template <typename T>
T rd(const uint8_t* p) {
    T v;
    std::memcpy(&v, p, sizeof(T));
    return v;
}

int guest_prot(uint32_t vm_prot) {
    int p = kProtNone;
    if (vm_prot & 1) p |= kProtRead;
    if (vm_prot & 2) p |= kProtWrite;
    if (vm_prot & 4) p |= kProtExec;
    return p;
}

// dyld_cache_slide_info3 (arm64e, iOS 12-17).
bool apply_slide_v3(GuestMemory& mem, const CacheMapping& m, const uint8_t* si, uint64_t si_size,
                    SharedCacheStats& st, std::string& error) {
    const uint32_t page_size = rd<uint32_t>(si + 4), count = rd<uint32_t>(si + 8);
    const uint64_t auth_value_add = rd<uint64_t>(si + 16);
    if (24 + uint64_t(count) * 2 > si_size) {
        error = "slide info v3 truncated";
        return false;
    }
    for (uint32_t i = 0; i < count; ++i) {
        const uint16_t start = rd<uint16_t>(si + 24 + i * 2);
        if (start == 0xFFFF) continue;  // DYLD_CACHE_SLIDE_V3_PAGE_ATTR_NO_REBASE
        uint64_t loc = m.address + uint64_t(i) * page_size + start;
        for (;;) {
            if (loc + 8 > m.address + m.size) {
                error = "slide chain leaves mapping";
                return false;
            }
            uint8_t* p = mem.ptr(loc);
            const uint64_t raw = rd<uint64_t>(p);
            const uint64_t next = (raw >> 51) & 0x7FF;
            uint64_t value;
            if (raw >> 63) {  // authenticated: offset from cache base, PAC dropped
                value = auth_value_add + (raw & 0xFFFFFFFF);
                ++st.auth_pointers;
            } else {
                const uint64_t v51 = raw & 0x0007FFFFFFFFFFFFull;
                value = ((v51 & 0x0007F80000000000ull) << 13) | (v51 & 0x000007FFFFFFFFFFull);
                ++st.plain_pointers;
            }
            std::memcpy(p, &value, 8);
            if (!next) break;
            loc += next * 8;
        }
    }
    return true;
}

// dyld_cache_slide_info5 (arm64e, iOS 18): DYLD_CHAINED_PTR_ARM64E_SHARED_CACHE.
bool apply_slide_v5(GuestMemory& mem, const CacheMapping& m, const uint8_t* si, uint64_t si_size,
                    SharedCacheStats& st, std::string& error) {
    const uint32_t page_size = rd<uint32_t>(si + 4), count = rd<uint32_t>(si + 8);
    const uint64_t value_add = rd<uint64_t>(si + 16);
    if (24 + uint64_t(count) * 2 > si_size) {
        error = "slide info v5 truncated";
        return false;
    }
    for (uint32_t i = 0; i < count; ++i) {
        const uint16_t start = rd<uint16_t>(si + 24 + i * 2);
        if (start == 0xFFFF) continue;
        uint64_t loc = m.address + uint64_t(i) * page_size + start;
        for (;;) {
            if (loc + 8 > m.address + m.size) {
                error = "slide chain leaves mapping";
                return false;
            }
            uint8_t* p = mem.ptr(loc);
            const uint64_t raw = rd<uint64_t>(p);
            const uint64_t next = (raw >> 52) & 0x7FF;
            uint64_t value = value_add + (raw & 0x3FFFFFFFFull);
            if (raw >> 63) {
                ++st.auth_pointers;
            } else {
                value |= ((raw >> 34) & 0xFF) << 56;
                ++st.plain_pointers;
            }
            std::memcpy(p, &value, 8);
            if (!next) break;
            loc += next * 8;
        }
    }
    return true;
}

}  // namespace

namespace {
// Runs work(i) for i in [0, count) on the host's processors.
template<class Work>
void in_parallel(size_t count, Work work) {
    std::atomic<size_t> next{0};
    const auto run = [&] { for (size_t i; (i = next.fetch_add(1)) < count;) work(i); };
    std::vector<std::thread> threads;
    const size_t helpers = std::min<size_t>(count, std::clamp(std::thread::hardware_concurrency(), 1u, 16u)) - (count ? 1 : 0);
    for (size_t i = 0; i < helpers; ++i) threads.emplace_back(run);
    run();
    for (auto& t : threads) t.join();
}

// The page hashes of a cache file are checked once for as long as the file
// stays the same. The kernel also validates a page when it is first read.
struct VerifiedFiles {
    std::mutex mutex;
    std::map<std::string, uint64_t> limits; // identity -> end of the covered range
};
std::string file_stamp(const DyldCache::File& file) {
    std::error_code ec;
    const auto time = std::filesystem::last_write_time(file.path, ec);
    return file.path.filename().string() + " " + std::to_string(file.size) + " " +
           std::to_string(ec ? 0 : time.time_since_epoch().count()) + " " + std::to_string(file.file_id);
}

bool verify_files(const DyldCache& cache, SignaturePolicy policy, std::vector<uint64_t>& limits, std::string& error) {
    static VerifiedFiles known;
    std::lock_guard lock(known.mutex); // the second task of this launch reuses the result
    const auto record = cache.files().front().path.parent_path() / "verified-pages.txt";
    if (known.limits.empty() && policy == SignaturePolicy::Development) {
        std::ifstream in(record);
        std::string line;
        while (std::getline(in, line))
            if (const auto tab = line.find('\t'); tab != line.npos) known.limits[line.substr(0, tab)] = std::strtoull(line.c_str() + tab + 1, nullptr, 10);
    }
    const auto& files = cache.files();
    limits.assign(files.size(), 0);
    std::vector<std::string> errors(files.size());
    std::atomic<bool> added{false}, mismatch{false};
    std::mutex results;
    in_parallel(files.size(), [&](size_t i) {
        const auto& file = files[i];
        const auto stamp = file_stamp(file);
        if (policy == SignaturePolicy::Development) {
            std::lock_guard guard(results);
            if (const auto it = known.limits.find(stamp); it != known.limits.end()) { limits[i] = it->second; return; }
        }
        if (file.size < 56) { errors[i] = "truncated cache signature fields"; return; }
        std::string why;
        const auto verified = verify_code_signature({file.data, size_t(file.size)}, rd<uint64_t>(file.data + 40),
                                                    rd<uint64_t>(file.data + 48), why, policy);
        if (!verified) { errors[i] = file.path.filename().string() + ": " + why; return; }
        std::lock_guard guard(results);
        report_signature_pages(file.path.filename().string(), *verified);
        limits[i] = verified->code_limit;
        if (verified->mismatches.empty()) { known.limits[stamp] = limits[i]; added = true; }
        else mismatch = true;
    });
    for (auto& e : errors) if (!e.empty()) { error = e; return false; }
    if (added && !mismatch && policy == SignaturePolicy::Development) {
        std::ofstream out(record, std::ios::trunc);
        for (const auto& file : files) {
            const auto stamp = file_stamp(file);
            if (const auto it = known.limits.find(stamp); it != known.limits.end()) out << stamp << '\t' << it->second << '\n';
        }
    }
    return true;
}
} // namespace

bool map_shared_cache(GuestMemory& mem, const DyldCache& cache, SharedCacheStats& st, std::string& error,
                      SignaturePolicy policy) {
    const auto t0 = std::chrono::steady_clock::now();
    // dyld-1122.1.2 cache-builder/dyld_cache_format.h: each file has its own
    // codeSignatureOffset/Size. Check the original file pages before sliding.
    std::vector<uint64_t> limits;
    if (!verify_files(cache, policy, limits, error)) return false;
    std::vector<GuestMemory::FileView> views;
    std::vector<const CacheMapping*> copied;
    for (const auto& m : cache.mappings()) {
        if (m.size == 0) continue;
        const auto& f = cache.files()[size_t(m.file)];
        const auto limit = limits.at(size_t(m.file));
        if (m.file_offset > limit || m.size > limit - m.file_offset) {
            error = "cache mapping outside verified code range"; return false;
        }
        if (m.file_offset > f.size || m.size > f.size - m.file_offset) {
            error = "cache mapping outside its file"; return false;
        }
        st.bytes += m.size;
        ++st.mappings;
        const int init = guest_prot(m.init_prot), max = guest_prot(m.max_prot);
        const bool aligned = !((m.address | m.size | m.file_offset) & (GuestMemory::kPage - 1));
#ifdef _WIN32
        if (aligned && !m.slide_info_size && !((init | max) & kProtWrite) && f.map_handle) {
            views.push_back({m.address, m.size, f.map_handle, m.file_offset, init, max, f.file_id});
            continue;
        }
#endif
        (void)aligned;
        copied.push_back(&m);
    }
    if (!views.empty() && !mem.map_cache_views(views, "dyld-cache")) { error = "cannot map shared cache file views"; return false; }
    // Private copies: pages with pointers that the slide information rewrites.
    for (const auto* m : copied) {
        const uint64_t start = GuestMemory::page_floor(m->address), end = GuestMemory::page_ceil(m->address + m->size);
        if (!mem.map(start, end - start, kProtRead | kProtWrite, "dyld-cache", false, guest_prot(m->max_prot))) {
            error = "cannot map shared cache range at 0x" + std::to_string(m->address);
            return false;
        }
    }
    struct Piece { const CacheMapping* mapping; uint64_t offset, size; };
    std::vector<Piece> pieces;
    for (const auto* m : copied)
        for (uint64_t at = 0; at < m->size; at += 8 << 20) pieces.push_back({m, at, std::min<uint64_t>(8 << 20, m->size - at)});
    in_parallel(pieces.size(), [&](size_t i) {
        const auto& piece = pieces[i];
        std::memcpy(mem.ptr(piece.mapping->address + piece.offset),
                    cache.files()[size_t(piece.mapping->file)].data + piece.mapping->file_offset + piece.offset, size_t(piece.size));
    });
    std::vector<SharedCacheStats> stats(copied.size());
    std::vector<std::string> errors(copied.size());
    in_parallel(copied.size(), [&](size_t i) {
        const auto& m = *copied[i];
        if (!m.slide_info_size) return;
        const auto& f = cache.files()[size_t(m.file)];
        if (m.slide_info_offset + m.slide_info_size > f.size) { errors[i] = "slide info outside its file"; return; }
        const uint8_t* si = f.data + m.slide_info_offset;
        const uint32_t version = rd<uint32_t>(si);
        stats[i].slide_info_version = version;
        if (version == 3) apply_slide_v3(mem, m, si, m.slide_info_size, stats[i], errors[i]);
        else if (version == 5) apply_slide_v5(mem, m, si, m.slide_info_size, stats[i], errors[i]);
        else errors[i] = "unsupported shared cache slide info version " + std::to_string(version);
    });
    for (size_t i = 0; i < copied.size(); ++i) {
        if (!errors[i].empty()) { error = errors[i]; return false; }
        st.plain_pointers += stats[i].plain_pointers;
        st.auth_pointers += stats[i].auth_pointers;
        if (stats[i].slide_info_version) st.slide_info_version = stats[i].slide_info_version;
        const uint64_t start = GuestMemory::page_floor(copied[i]->address), end = GuestMemory::page_ceil(copied[i]->address + copied[i]->size);
        mem.protect(start, end - start, guest_prot(copied[i]->init_prot));
    }
    // The pre-installed shared region also contains an anonymous dynamic
    // config page. dyld-1122.1.2 SharedCacheRuntime.cpp configureDynamicData()
    // supplies it; xnu-10002.81.5 bsd/vm/vm_unix.c shared_region_map_and_slide_2_np
    // accepts sf_fd=-1 and copies this page into the shared region read-only.
    // Use the actual backing cache file identity, shared with future stat calls.
    if (cache.dynamic_data_max_size) {
        if (cache.dynamic_data_max_size < 32 || !mem.map(cache.dynamic_data_address, GuestMemory::kPage,
            kProtRead | kProtWrite, "dyld-cache-dynamic-data", false, kProtRead)) {
            error = "cannot map shared cache dynamic data"; return false;
        }
        uint8_t data[32] = {};
        std::memcpy(data, "dyld_data    v0", 15);
        std::memcpy(data + 16, &cache.files().front().fs_id, 8);
        std::memcpy(data + 24, &cache.files().front().file_id, 8);
        mem.write(cache.dynamic_data_address, data, sizeof data);
        mem.protect(cache.dynamic_data_address, GuestMemory::kPage, kProtRead);
    }
    st.ms = std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - t0).count();
    return true;
}

bool map_commpage(GuestMemory& mem, std::string& error) {
    // Layout from xnu-10002.81.5 osfmk/arm/cpu_capabilities.h (iOS 17): a
    // read/write-for-kernel page at 0xFFFFFC000 and a read-only page at
    // 0xFFFFF4000 (_COMM_PAGE_LAYOUT_VERSION >= 1). Unlisted fields stay 0:
    // no kdebug, no approximate time, no dyld flags, timebase offset 0.
    const unsigned ncpu = std::max(1u, std::min(8u, std::thread::hardware_concurrency()));
    const uint64_t caps = layout::kCpuCapabilities | 0x40 /* 128-byte lines */ | (uint64_t(ncpu) << 16);
    static uint8_t rw[GuestMemory::kPage], ro[GuestMemory::kPage];
    std::memset(rw, 0, sizeof rw);
    std::memset(ro, 0, sizeof ro);
    std::memcpy(rw + 0x000, "commpage 64-bit", 16);  // _COMM_PAGE_SIGNATURE
    std::memcpy(rw + 0x010, &caps, 8);                 // _COMM_PAGE_CPU_CAPABILITIES64
    const uint32_t caps32 = uint32_t(caps);
    std::memcpy(rw + 0x020, &caps32, 4);               // _COMM_PAGE_CPU_CAPABILITIES (legacy)
    const uint16_t version = 3;
    std::memcpy(rw + 0x01E, &version, 2);              // _COMM_PAGE_VERSION
    rw[0x022] = uint8_t(ncpu);                         // _COMM_PAGE_NCPUS
    rw[0x024] = rw[0x025] = 14;                        // USER_PAGE_SHIFT_32/64 (legacy copies)
    const uint16_t line = 128;
    std::memcpy(rw + 0x026, &line, 2);                 // _COMM_PAGE_CACHE_LINESIZE
    rw[0x02F] = 1;                                     // _COMM_PAGE_CPU_CLUSTERS
    rw[0x034] = rw[0x035] = rw[0x036] = uint8_t(ncpu); // ACTIVE / PHYSICAL / LOGICAL CPUs
    rw[0x037] = 14;                                    // KERNEL_PAGE_SHIFT (legacy)
    const uint64_t memsize = uint64_t(6) << 30;        // virtual device: 6 GiB
    std::memcpy(rw + 0x038, &memsize, 8);              // _COMM_PAGE_MEMORY_SIZE
    rw[0x090] = 1;                                     // _COMM_PAGE_USER_TIMEBASE = USER_TIMEBASE_SPEC
    ro[0x024] = ro[0x025] = 14;                        // _COMM_PAGE_USER_PAGE_SHIFT_32/64
    ro[0x037] = 14;                                    // _COMM_PAGE_KERNEL_PAGE_SHIFT
    for (auto [addr, data] : {std::pair<uint64_t, const uint8_t*>{layout::kCommPage, rw}, {layout::kCommPageRO, ro}}) {
        if (!mem.map(addr, GuestMemory::kPage, kProtRead | kProtWrite, "commpage") ||
            !mem.write(addr, data, GuestMemory::kPage) || !mem.protect(addr, GuestMemory::kPage, kProtRead)) {
            error = "cannot map commpage";
            return false;
        }
    }
    return true;
}
std::optional<uint64_t> SharedCacheSymbols::lookup(const std::string& library, const std::string& symbol) {
    const std::string lib = library.empty() ? "/usr/lib/libSystem.B.dylib" : library;
    auto idx = cache_.image_index(lib);
    if (!idx) return std::nullopt;
    return cache_.find_export(*idx, symbol);
}

}  // namespace ipa
