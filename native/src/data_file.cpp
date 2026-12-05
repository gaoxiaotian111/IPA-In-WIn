#include "data_file.h"
#define WIN32_LEAN_AND_MEAN
#include <windows.h>
#include <winioctl.h>
#include <algorithm>
#include <stdexcept>
#include <string>

namespace ipa {
namespace {
[[noreturn]] void failed(const char* operation) {
    throw std::runtime_error(std::string("data file ") + operation + ": Windows " + std::to_string(GetLastError()));
}
void seek(void* handle, uint64_t offset) {
    LARGE_INTEGER position{}; position.QuadPart = offset;
    if (!SetFilePointerEx(handle, position, nullptr, FILE_BEGIN)) failed("seek");
}
}
DataFile::DataFile(const std::filesystem::path& path, bool create) {
    handle_ = CreateFileW(path.c_str(), GENERIC_READ | GENERIC_WRITE,
        FILE_SHARE_READ, nullptr, create ? CREATE_NEW : OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL, nullptr);
    if (handle_ == INVALID_HANDLE_VALUE) { handle_ = nullptr; failed("open"); }
    try {
        LARGE_INTEGER size;
        if (!GetFileSizeEx(handle_, &size)) failed("size");
        size_ = size.QuadPart;
        // Microsoft winioctl.h FSCTL_SET_SPARSE / FSCTL_SET_ZERO_DATA:
        // permit large zero-filled holes without allocating the entire file.
        DWORD returned = 0;
        if (!DeviceIoControl(handle_, FSCTL_SET_SPARSE, nullptr, 0, nullptr, 0, &returned, nullptr)) failed("sparse");
        dirty_ = create;
    } catch (...) { CloseHandle(handle_); handle_ = nullptr; throw; }
}
DataFile::~DataFile() { if (handle_) CloseHandle(handle_); }
void DataFile::read(uint64_t offset, uint8_t* out, uint64_t length) const {
    if (offset > size_ || length > size_ - offset) throw std::runtime_error("data file read beyond EOF");
    if (!length) return;
    seek(handle_, offset);
    while (length) {
        DWORD count = DWORD(std::min<uint64_t>(length, 1024 * 1024)), got = 0;
        if (!ReadFile(handle_, out, count, &got, nullptr)) failed("read");
        if (!got) throw std::runtime_error("data file unexpected EOF");
        out += got; length -= got;
    }
}
void DataFile::resize(uint64_t length) {
    if (length == size_) return;
    if (length > INT64_MAX) throw std::runtime_error("data file exceeds signed offsets");
    seek(handle_, length);
    if (!SetEndOfFile(handle_)) failed("truncate");
    if (length > size_) {
        FILE_ZERO_DATA_INFORMATION zero{};
        zero.FileOffset.QuadPart = size_; zero.BeyondFinalZero.QuadPart = length;
        DWORD returned = 0;
        if (!DeviceIoControl(handle_, FSCTL_SET_ZERO_DATA, &zero, sizeof zero, nullptr, 0, &returned, nullptr)) failed("zero extension");
    }
    size_ = length; dirty_ = true;
}
void DataFile::write(uint64_t offset, const uint8_t* in, uint64_t length) {
    if (!length) return;
    if (offset > INT64_MAX || length > INT64_MAX - offset) throw std::runtime_error("data file write overflow");
    if (offset + length > size_) resize(offset + length);
    seek(handle_, offset);
    while (length) {
        DWORD count = DWORD(std::min<uint64_t>(length, 1024 * 1024)), sent = 0;
        if (!WriteFile(handle_, in, count, &sent, nullptr)) failed("write");
        if (!sent) throw std::runtime_error("data file zero-length write");
        in += sent; length -= sent;
    }
    dirty_ = true;
}
void DataFile::flush() {
    if (dirty_ && !FlushFileBuffers(handle_)) failed("flush");
    dirty_ = false;
}
}
