// Read-only iOS root volume backed by a tar archive of the device's sealed
// system volume (rootfs.tar next to the dyld cache).
//
// The archive is kept as-is rather than extracted to Windows: it preserves
// symlinks, modes, owners and case-sensitive names. File contents stay in a
// read-only file mapping and are handed to the guest without copying. The
// directory, built once from the 512-byte tar headers, is stored next to the
// archive and mapped by later launches (rootfs.index).
#pragma once

#include <cstdint>
#include <filesystem>
#include <optional>
#include <string>
#include <string_view>
#include <vector>

namespace ipa {

class RootVolume {
public:
    enum class Type : uint8_t { File, Directory, Symlink };
    struct Entry {
        Type type = Type::File;
        uint64_t offset = 0;   // file data offset in the archive
        uint64_t size = 0;
        uint32_t mode = 0;     // permission bits from the archive (no type bits)
        uint32_t uid = 0, gid = 0;
        int64_t mtime = 0;
        uint64_t inode = 0;    // stable per path within this volume
        std::string_view link; // symlink target, exactly as stored
    private:
        friend class RootVolume;
        uint32_t path_offset = 0, path_size = 0, first_child = 0, children = 0;
    };

    RootVolume() = default;
    ~RootVolume();
    RootVolume(const RootVolume&) = delete;
    RootVolume& operator=(const RootVolume&) = delete;

    bool open(const std::filesystem::path& tar, std::string& error);

    // Exact, already-normalized absolute path ("/System/Library"); no symlink resolution.
    std::optional<Entry> find(const std::string& path) const;
    const uint8_t* data(const Entry& e) const { return base_ + e.offset; }
    // Names directly inside a directory.
    std::vector<std::string_view> children(const std::string& dir) const;
    size_t entry_count() const { return count_; }
    uint64_t archive_bytes() const { return size_; }

private:
    struct Scan; // the directory while the tar headers are read
    struct Header;
    bool use_index(const std::filesystem::path& file);
    bool attach(const uint8_t* bytes, uint64_t size);

    const uint8_t* base_ = nullptr;
    uint64_t size_ = 0;
    void* file_handle_ = nullptr;
    void* map_handle_ = nullptr;
    uint64_t stamp_ = 0; // archive modification time
    void* index_handle_ = nullptr;
    const uint8_t* index_view_ = nullptr;
    std::vector<uint8_t> index_memory_; // when the index could not be stored
    // Pointers into the index. Entries keep their link targets there too, so
    // they are decoded on use.
    const uint8_t* records_ = nullptr;
    const uint32_t* slots_ = nullptr;
    const uint32_t* child_indices_ = nullptr;
    const char* text_ = nullptr;
    uint64_t count_ = 0, slot_mask_ = 0, text_size_ = 0;
};

}  // namespace ipa
