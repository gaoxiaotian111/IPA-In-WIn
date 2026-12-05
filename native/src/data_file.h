#pragma once
#include <cstdint>
#include <filesystem>

namespace ipa {
// A data-volume payload, addressed by an opaque name, never a guest path.
// The vnode table serializes access. Bytes are read on demand by the OS.
class DataFile {
public:
    DataFile(const std::filesystem::path&, bool create);
    ~DataFile();
    DataFile(const DataFile&) = delete;
    DataFile& operator=(const DataFile&) = delete;
    uint64_t size() const { return size_; }
    void read(uint64_t offset, uint8_t* out, uint64_t length) const;
    void write(uint64_t offset, const uint8_t* in, uint64_t length);
    void resize(uint64_t length);
    void flush();
private:
    void* handle_ = nullptr;
    uint64_t size_ = 0;
    bool dirty_ = false;
};
}
