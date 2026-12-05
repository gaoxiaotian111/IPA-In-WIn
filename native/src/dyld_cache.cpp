#include "dyld_cache.h"

#include <algorithm>
#include <cstring>

#include "macho.h"

#ifdef _WIN32
#define WIN32_LEAN_AND_MEAN
#define NOMINMAX
#include <windows.h>
#else
#include <fcntl.h>
#include <sys/mman.h>
#include <sys/stat.h>
#include <unistd.h>
#endif

namespace ipa {

namespace {

template <typename T>
T rd(const uint8_t* p) {
    T v;
    std::memcpy(&v, p, sizeof(T));
    return v;
}

std::string utf8(const std::filesystem::path& p) {
    const auto s = p.u8string();  // std::u8string in C++20
    return std::string(reinterpret_cast<const char*>(s.data()), s.size());
}

std::string fixed(const uint8_t* p, size_t n) {
    size_t len = 0;
    while (len < n && p[len]) ++len;
    return std::string(reinterpret_cast<const char*>(p), len);
}

// dyld_cache_header field offsets (dyld-1042+, iOS 16/17).
constexpr size_t kMappingOffset = 0x10, kMappingCount = 0x14;
constexpr size_t kImagesOffsetOld = 0x18, kImagesCountOld = 0x1C;
constexpr size_t kUuid = 0x58;
constexpr size_t kPlatform = 0xD8;
constexpr size_t kSharedRegionStart = 0xE0, kSharedRegionSize = 0xE8;
constexpr size_t kMappingWithSlideOffset = 0x138, kMappingWithSlideCount = 0x13C;
constexpr size_t kOsVersion = 0x16C;
constexpr size_t kImagesOffset = 0x1C0, kImagesCount = 0x1C4;

}  // namespace

DyldCache::~DyldCache() {
    for (auto& f : files_) {
#ifdef _WIN32
        if (f.data) UnmapViewOfFile(f.data);
        if (f.map_handle) CloseHandle(f.map_handle);
        if (f.file_handle) CloseHandle(f.file_handle);
#else
        if (f.data) munmap(const_cast<uint8_t*>(f.data), f.size);
#endif
    }
}

bool DyldCache::map_file(const std::filesystem::path& p, File& out, std::string& error) {
    out.path = p;
#ifdef _WIN32
    HANDLE h = CreateFileW(p.wstring().c_str(), GENERIC_READ, FILE_SHARE_READ, nullptr, OPEN_EXISTING,
                           FILE_ATTRIBUTE_NORMAL, nullptr);
    if (h == INVALID_HANDLE_VALUE) {
        error = "cannot open " + utf8(p);
        return false;
    }
    LARGE_INTEGER size;
    GetFileSizeEx(h, &size);
    out.size = uint64_t(size.QuadPart);
    HANDLE m = CreateFileMappingW(h, nullptr, PAGE_READONLY, 0, 0, nullptr);
    if (!m) {
        CloseHandle(h);
        error = "cannot map cache file";
        return false;
    }
    out.data = static_cast<const uint8_t*>(MapViewOfFile(m, FILE_MAP_READ, 0, 0, 0));
    out.file_handle = h;
    out.map_handle = m;
    BY_HANDLE_FILE_INFORMATION info{};
    if (!GetFileInformationByHandle(h, &info)) { error = "cannot read cache file identity"; return false; }
    out.fs_id = info.dwVolumeSerialNumber;
    out.file_id = (uint64_t(info.nFileIndexHigh) << 32) | info.nFileIndexLow;
#else
    int fd = ::open(p.c_str(), O_RDONLY);
    if (fd < 0) {
        error = "cannot open cache file";
        return false;
    }
    struct stat st;
    fstat(fd, &st);
    out.size = uint64_t(st.st_size);
    out.fs_id = st.st_dev;
    out.file_id = st.st_ino;
    void* d = mmap(nullptr, out.size, PROT_READ, MAP_PRIVATE, fd, 0);
    ::close(fd);
    out.data = d == MAP_FAILED ? nullptr : static_cast<const uint8_t*>(d);
#endif
    if (!out.data) {
        error = "cannot map cache file view";
        return false;
    }
    return true;
}

bool DyldCache::read_header(int fi, bool is_main, std::string& error) {
    const File& f = files_[size_t(fi)];
    if (f.size < 0x200 || std::memcmp(f.data, "dyld_v1", 7) != 0) {
        error = "not a dyld cache: " + utf8(f.path);
        return false;
    }
    const uint8_t* h = f.data;
    const uint32_t mapping_offset = rd<uint32_t>(h + kMappingOffset);  // also = header size
    if (is_main) {
        magic = fixed(h, 16);
        std::memcpy(uuid, h + kUuid, 16);
        platform = rd<uint32_t>(h + kPlatform);
        shared_region_start = rd<uint64_t>(h + kSharedRegionStart);
        shared_region_size = rd<uint64_t>(h + kSharedRegionSize);
        // dyld-1122.1.2 cache-builder/dyld_cache_format.h: dyldInCacheMH/Entry.
        dyld_mh = rd<uint64_t>(h + 0x78);
        dyld_entry = rd<uint64_t>(h + 0x80);
        // dyld-1122.1.2 dyld_cache_header: after cacheSubType, ObjC opts and atlas.
        if (mapping_offset >= 0x200) {
            dynamic_data_address = shared_region_start + rd<uint64_t>(h + 0x1f0);
            dynamic_data_max_size = rd<uint64_t>(h + 0x1f8);
        }
        if (mapping_offset > kOsVersion) os_version = rd<uint32_t>(h + kOsVersion);
        uint32_t images_offset = rd<uint32_t>(h + kImagesOffsetOld), images_count = rd<uint32_t>(h + kImagesCountOld);
        if (mapping_offset > kImagesCount && images_count == 0) {
            images_offset = rd<uint32_t>(h + kImagesOffset);
            images_count = rd<uint32_t>(h + kImagesCount);
        }
        if (uint64_t(images_offset) + uint64_t(images_count) * 32 > f.size) {
            error = "image table outside cache file";
            return false;
        }
        for (uint32_t i = 0; i < images_count; ++i) {
            const uint8_t* e = h + images_offset + i * 32;
            const uint32_t path_off = rd<uint32_t>(e + 24);
            CacheImage img;
            img.address = rd<uint64_t>(e);
            if (path_off < f.size) img.path = fixed(h + path_off, size_t(std::min<uint64_t>(1024, f.size - path_off)));
            images_.push_back(std::move(img));
        }
    }
    const bool with_slide = mapping_offset > kMappingWithSlideCount && rd<uint32_t>(h + kMappingWithSlideCount) != 0;
    if (with_slide) {
        const uint32_t off = rd<uint32_t>(h + kMappingWithSlideOffset), count = rd<uint32_t>(h + kMappingWithSlideCount);
        for (uint32_t i = 0; i < count; ++i) {
            const uint8_t* e = h + off + i * 56;
            CacheMapping m;
            m.address = rd<uint64_t>(e);
            m.size = rd<uint64_t>(e + 8);
            m.file_offset = rd<uint64_t>(e + 16);
            m.slide_info_offset = rd<uint64_t>(e + 24);
            m.slide_info_size = rd<uint64_t>(e + 32);
            m.flags = rd<uint64_t>(e + 40);
            m.max_prot = rd<uint32_t>(e + 48);
            m.init_prot = rd<uint32_t>(e + 52);
            m.file = fi;
            mappings_.push_back(m);
        }
    } else {
        const uint32_t count = rd<uint32_t>(h + kMappingCount);
        for (uint32_t i = 0; i < count; ++i) {
            const uint8_t* e = h + mapping_offset + i * 32;
            CacheMapping m;
            m.address = rd<uint64_t>(e);
            m.size = rd<uint64_t>(e + 8);
            m.file_offset = rd<uint64_t>(e + 16);
            m.max_prot = rd<uint32_t>(e + 24);
            m.init_prot = rd<uint32_t>(e + 28);
            m.file = fi;
            mappings_.push_back(m);
        }
    }
    return true;
}

bool DyldCache::open(const std::filesystem::path& main_file, std::string& error) {
    File main;
    if (!map_file(main_file, main, error)) return false;
    files_.push_back(main);
    if (!read_header(0, true, error)) return false;
    // Subcaches: <main>.NN, <main>.NN.dylddata, <main>.NN.dyldlinkedit ...; the
    // local-symbols file (.symbols) is not needed at run time.
    const std::string stem = utf8(main_file.filename());
    std::vector<std::filesystem::path> subs;
    for (auto& e : std::filesystem::directory_iterator(main_file.parent_path())) {
        const std::string name = utf8(e.path().filename());
        if (name.size() <= stem.size() + 1 || name.compare(0, stem.size() + 1, stem + ".") != 0) continue;
        if (name.find(".symbols") != std::string::npos || name.find(".map") != std::string::npos ||
            name.find(".atlas") != std::string::npos)
            continue;
        subs.push_back(e.path());
    }
    std::sort(subs.begin(), subs.end());
    for (auto& p : subs) {
        File f;
        if (!map_file(p, f, error)) return false;
        files_.push_back(f);
        if (!read_header(int(files_.size() - 1), false, error)) return false;
    }
    std::sort(mappings_.begin(), mappings_.end(), [](auto& a, auto& b) { return a.address < b.address; });
    return true;
}

const CacheMapping* DyldCache::mapping_at(uint64_t addr) const {
    auto it = std::upper_bound(mappings_.begin(), mappings_.end(), addr,
                               [](uint64_t a, const CacheMapping& m) { return a < m.address; });
    if (it == mappings_.begin()) return nullptr;
    --it;
    if (addr >= it->address + it->size) return nullptr;
    return &*it;
}

const uint8_t* DyldCache::at(uint64_t addr, uint64_t size) const {
    const CacheMapping* m = mapping_at(addr);
    if (!m || size > m->address + m->size - addr) return nullptr;
    const File& f = files_[size_t(m->file)];
    const uint64_t off = m->file_offset + (addr - m->address);
    if (off > f.size || size > f.size - off) return nullptr;
    return f.data + off;
}

std::optional<std::vector<CacheSegment>> DyldCache::segments(const CacheImage& image) const {
    const uint8_t* h = at(image.address, 32);
    if (!h || rd<uint32_t>(h) != 0xFEEDFACF) return std::nullopt;
    const uint32_t ncmds = rd<uint32_t>(h + 16), sizeofcmds = rd<uint32_t>(h + 20);
    const uint8_t* lc = at(image.address + 32, sizeofcmds);
    if (!lc) return std::nullopt;
    std::vector<CacheSegment> out;
    uint32_t at_off = 0;
    for (uint32_t i = 0; i < ncmds && at_off + 8 <= sizeofcmds; ++i) {
        const uint32_t cmd = rd<uint32_t>(lc + at_off), size = rd<uint32_t>(lc + at_off + 4);
        if (size < 8 || at_off + size > sizeofcmds) break;
        if (cmd == 0x19) {  // LC_SEGMENT_64
            const uint8_t* c = lc + at_off;
            CacheSegment s;
            s.name = fixed(c + 8, 16);
            s.vmaddr = rd<uint64_t>(c + 24);
            s.vmsize = rd<uint64_t>(c + 32);
            s.fileoff = rd<uint64_t>(c + 40);
            s.maxprot = rd<uint32_t>(c + 56);
            s.initprot = rd<uint32_t>(c + 60);
            const uint32_t nsects = rd<uint32_t>(c + 64);
            for (uint32_t k = 0; k < nsects && 72 + (k + 1) * 80 <= size; ++k) {
                const uint8_t* sc = c + 72 + k * 80;
                CacheSection sec;
                sec.sectname = fixed(sc, 16);
                sec.segname = fixed(sc + 16, 16);
                sec.addr = rd<uint64_t>(sc + 32);
                sec.size = rd<uint64_t>(sc + 40);
                sec.flags = rd<uint32_t>(sc + 64);
                s.sections.push_back(std::move(sec));
            }
            out.push_back(std::move(s));
        }
        at_off += size;
    }
    return out;
}

std::optional<CacheImageDetails> DyldCache::details(const CacheImage& image) const {
    auto segs = segments(image);
    if (!segs) return std::nullopt;
    CacheImageDetails d;
    d.segments = std::move(*segs);
    const uint8_t* h = at(image.address, 32);
    const uint32_t ncmds = rd<uint32_t>(h + 16), sizeofcmds = rd<uint32_t>(h + 20);
    const uint8_t* lc = at(image.address + 32, sizeofcmds);
    uint64_t trie_off = 0, trie_size = 0;
    uint32_t at_off = 0;
    for (uint32_t i = 0; i < ncmds && at_off + 8 <= sizeofcmds; ++i) {
        const uint8_t* c = lc + at_off;
        const uint32_t cmd = rd<uint32_t>(c), size = rd<uint32_t>(c + 4);
        if (size < 8 || at_off + size > sizeofcmds) break;
        auto lcstr = [&](uint32_t o) {
            const uint32_t so = rd<uint32_t>(c + o);
            return so < size ? fixed(c + so, size - so) : std::string();
        };
        switch (cmd) {
        case 0xc: case 0x80000018: case 0x80000023: case 0x20:  // LOAD, WEAK, UPWARD, LAZY
            d.dylibs.push_back(lcstr(8));
            d.reexported.push_back(false);
            break;
        case 0x8000001f:  // LC_REEXPORT_DYLIB
            d.dylibs.push_back(lcstr(8));
            d.reexported.push_back(true);
            break;
        case 0xd: d.install_name = lcstr(8); break;
        case 0x80000033: trie_off = rd<uint32_t>(c + 8); trie_size = rd<uint32_t>(c + 12); break;
        case 0x22: case 0x80000022:
            if (!trie_size) { trie_off = rd<uint32_t>(c + 40); trie_size = rd<uint32_t>(c + 44); }
            break;
        default: break;
        }
        at_off += size;
    }
    if (trie_size) {
        for (auto& s : d.segments) {
            if (s.name != "__LINKEDIT") continue;
            d.exports_addr = s.vmaddr + (trie_off - s.fileoff);
            d.exports_size = trie_size;
        }
    }
    return d;
}

std::optional<uint64_t> DyldCache::find_export(int index, const std::string& symbol, int depth) const {
    if (index < 0 || size_t(index) >= images_.size() || depth > 16) return std::nullopt;
    auto d = details(images_[size_t(index)]);
    if (!d) return std::nullopt;
    const uint8_t* trie = d->exports_size ? at(d->exports_addr, d->exports_size) : nullptr;
    if (auto e = macho::lookup_export(trie, size_t(d->exports_size), symbol)) {
        if (e->flags & macho::EXPORT_SYMBOL_FLAGS_REEXPORT) {
            if (e->other == 0 || e->other > d->dylibs.size()) return std::nullopt;
            auto dep = image_index(d->dylibs[e->other - 1]);
            return dep ? find_export(*dep, e->import_name.empty() ? symbol : e->import_name, depth + 1) : std::nullopt;
        }
        if ((e->flags & macho::EXPORT_SYMBOL_FLAGS_KIND_MASK) == macho::EXPORT_SYMBOL_FLAGS_KIND_ABSOLUTE) return e->address;
        return images_[size_t(index)].address + e->address;
    }
    for (size_t k = 0; k < d->dylibs.size(); ++k) {
        if (!d->reexported[k]) continue;
        if (auto dep = image_index(d->dylibs[k]))
            if (auto r = find_export(*dep, symbol, depth + 1)) return r;
    }
    return std::nullopt;
}

std::optional<std::pair<int, uint64_t>> DyldCache::image_containing(uint64_t addr) const {
    std::lock_guard lock(ranges_mutex_);
    if (ranges_.empty()) {
        for (size_t i = 0; i < images_.size(); ++i)
            if (auto segs = segments(images_[i]))
                for (auto& s : *segs)
                    if (s.name != "__LINKEDIT" && s.vmsize) ranges_.emplace_back(s.vmaddr, s.vmaddr + s.vmsize, int(i));
        std::sort(ranges_.begin(), ranges_.end());
    }
    auto it = std::upper_bound(ranges_.begin(), ranges_.end(), std::make_tuple(addr, ~uint64_t(0), INT32_MAX));
    if (it == ranges_.begin()) return std::nullopt;
    --it;
    if (addr >= std::get<1>(*it)) return std::nullopt;
    const int i = std::get<2>(*it);
    return std::make_pair(i, addr - images_[size_t(i)].address);
}

std::optional<int> DyldCache::image_index(const std::string& p) const {
    for (size_t i = 0; i < images_.size(); ++i)
        if (images_[i].path == p) return int(i);
    for (size_t i = 0; i < images_.size(); ++i) {
        const auto& s = images_[i].path;
        if (s.size() >= p.size() && s.compare(s.size() - p.size(), p.size(), p) == 0) return int(i);
    }
    return std::nullopt;
}

}  // namespace ipa
