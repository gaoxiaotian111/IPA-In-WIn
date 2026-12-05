// Read-only view of an iOS dyld shared cache (main file + subcaches).
//
// Every cache file is mapped read-only with the host OS (nothing is copied).
// Addresses are the cache's own unslid VM addresses; at() translates one to
// a host pointer through the mapping tables of all files.
#pragma once

#include <cstdint>
#include <filesystem>
#include <mutex>
#include <tuple>
#include <optional>
#include <string>
#include <vector>

namespace ipa {

struct CacheMapping {
    uint64_t address = 0, size = 0, file_offset = 0;
    uint64_t slide_info_offset = 0, slide_info_size = 0, flags = 0;
    uint32_t max_prot = 0, init_prot = 0;
    int file = 0;  // index into DyldCache::files()
};

struct CacheSection {
    std::string segname, sectname;
    uint64_t addr = 0, size = 0;
    uint32_t flags = 0;
};

struct CacheSegment {
    std::string name;
    uint64_t vmaddr = 0, vmsize = 0, fileoff = 0;
    uint32_t initprot = 0, maxprot = 0;
    std::vector<CacheSection> sections;
};

struct CacheImage {
    std::string path;
    uint64_t address = 0;  // mach header
};

struct CacheImageDetails {
    std::vector<CacheSegment> segments;
    std::vector<std::string> dylibs;    // dependency install names, ordinal = index + 1
    std::vector<bool> reexported;       // per dylib: LC_REEXPORT_DYLIB
    uint64_t exports_addr = 0, exports_size = 0;  // export trie (VM address in __LINKEDIT)
    std::string install_name;
};

class DyldCache {
public:
    DyldCache() = default;
    ~DyldCache();
    DyldCache(const DyldCache&) = delete;
    DyldCache& operator=(const DyldCache&) = delete;

    // `main_file` is dyld_shared_cache_<arch>; subcaches next to it are found by name.
    bool open(const std::filesystem::path& main_file, std::string& error);

    struct File {
        std::filesystem::path path;
        const uint8_t* data = nullptr;
        uint64_t size = 0;
        void* file_handle = nullptr;
        void* map_handle = nullptr;
        uint64_t fs_id = 0, file_id = 0;
    };
    const std::vector<File>& files() const { return files_; }
    const std::vector<CacheMapping>& mappings() const { return mappings_; }
    const std::vector<CacheImage>& images() const { return images_; }

    std::string magic;
    uint8_t uuid[16] = {};
    uint32_t platform = 0, os_version = 0;
    uint64_t shared_region_start = 0, shared_region_size = 0;
    uint64_t dyld_mh = 0, dyld_entry = 0;
    uint64_t dynamic_data_address = 0, dynamic_data_max_size = 0;

    // Host pointer for [addr, addr+size) if it lies inside one mapping's file bytes.
    const uint8_t* at(uint64_t addr, uint64_t size) const;
    const CacheMapping* mapping_at(uint64_t addr) const;
    // Segments/sections of an image, from its in-cache Mach-O header.
    std::optional<std::vector<CacheSegment>> segments(const CacheImage& image) const;
    std::optional<CacheImageDetails> details(const CacheImage& image) const;
    // Exported symbol address (follows re-exports); nullopt if not exported.
    std::optional<uint64_t> find_export(int image, const std::string& symbol, int depth = 0) const;
    // Image whose segments contain addr, and the offset from its mach header.
    std::optional<std::pair<int, uint64_t>> image_containing(uint64_t addr) const;
    std::optional<int> image_index(const std::string& path_or_suffix) const;

private:
    bool map_file(const std::filesystem::path& p, File& out, std::string& error);
    bool read_header(int file_index, bool is_main, std::string& error);

    std::vector<File> files_;
    std::vector<CacheMapping> mappings_;
    std::vector<CacheImage> images_;
    mutable std::vector<std::tuple<uint64_t, uint64_t, int>> ranges_;  // lazily built, sorted
    mutable std::mutex ranges_mutex_;
};

}  // namespace ipa
