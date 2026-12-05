#include "file_page.h"
#include "guest_memory.h"
#include <stdexcept>
#ifdef _WIN32
#include <windows.h>
#else
#include <cstdio>
#include <sys/mman.h>
#include <unistd.h>
#endif

namespace ipa {
FilePage::FilePage() {
#ifdef _WIN32
    auto section = CreateFileMappingW(INVALID_HANDLE_VALUE, nullptr, PAGE_READWRITE, 0, GuestMemory::kPage, nullptr);
    if (!section) throw std::bad_alloc();
    data_ = static_cast<uint8_t*>(MapViewOfFile(section, FILE_MAP_WRITE, 0, 0, GuestMemory::kPage));
    if (!data_) { CloseHandle(section); throw std::bad_alloc(); }
    handle_ = reinterpret_cast<intptr_t>(section);
#else
    auto file = std::tmpfile();
    if (!file) throw std::bad_alloc();
    if (ftruncate(fileno(file), GuestMemory::kPage) == 0) {
        auto view = mmap(nullptr, GuestMemory::kPage, PROT_READ | PROT_WRITE, MAP_SHARED, fileno(file), 0);
        if (view != MAP_FAILED) data_ = static_cast<uint8_t*>(view);
    }
    if (!data_) { std::fclose(file); throw std::bad_alloc(); }
    handle_ = reinterpret_cast<intptr_t>(file);
#endif
}
FilePage::~FilePage() {
#ifdef _WIN32
    UnmapViewOfFile(data_);
    CloseHandle(reinterpret_cast<HANDLE>(handle_));
#else
    munmap(data_, GuestMemory::kPage);
    std::fclose(reinterpret_cast<FILE*>(handle_));
#endif
}
bool FilePage::attach(uint8_t* address) const {
#ifdef _WIN32
    return MapViewOfFile3(reinterpret_cast<HANDLE>(handle_), GetCurrentProcess(), address, 0,
                          GuestMemory::kPage, MEM_REPLACE_PLACEHOLDER, PAGE_READWRITE, nullptr, 0) == address;
#else
    return mmap(address, GuestMemory::kPage, PROT_READ | PROT_WRITE, MAP_FIXED | MAP_SHARED,
                fileno(reinterpret_cast<FILE*>(handle_)), 0) == address;
#endif
}
}
