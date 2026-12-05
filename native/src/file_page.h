#pragma once
#include <cstdint>

namespace ipa {
// The vnode and every MAP_SHARED alias hold the same 16 KiB backing page.
class FilePage {
public:
    FilePage();
    ~FilePage();
    FilePage(const FilePage&) = delete;
    FilePage& operator=(const FilePage&) = delete;
    uint8_t* data() const { return data_; }
    bool attach(uint8_t* address) const;
private:
    intptr_t handle_ = 0;
    uint8_t* data_ = nullptr;
};
}
