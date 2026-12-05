#include "translations.h"

#include <algorithm>
#include <chrono>
#include <cstdio>
#include <cstring>
#include <fstream>
#include <vector>

#include <dynarmic/interface/A64/config.h>
#include <dynarmic/interface/A64/ipa_shared_code.h>

#define WIN32_LEAN_AND_MEAN
#define NOMINMAX
#include <windows.h>

namespace ipa {
namespace {
// Emitted code refers to functions of this exact executable.
uint64_t executable_identity() {
    static const uint64_t value = [] {
        std::wstring path(32768, 0);
        const auto length = GetModuleFileNameW(nullptr, path.data(), DWORD(path.size()));
        path.resize(length);
        std::ifstream in(std::filesystem::path(path), std::ios::binary | std::ios::ate);
        if (!in) return uint64_t(0);
        std::vector<char> bytes(size_t(in.tellg()));
        in.seekg(0);
        in.read(bytes.data(), std::streamsize(bytes.size()));
        uint64_t h = bytes.size();
        for (size_t i = 0; i + 8 <= bytes.size(); i += 8) {
            uint64_t word;
            std::memcpy(&word, bytes.data() + i, 8);
            h = (h ^ word) * 0x9E3779B97F4A7C15ull;
            h ^= h >> 31;
        }
        return h;
    }();
    return value;
}
constexpr uintmax_t kLargestFile = uintmax_t(900) << 20;
} // namespace

std::shared_ptr<Dynarmic::A64::SharedCode> Translations::get(const Dynarmic::A64::UserConfig& config) {
    std::lock_guard lock(mutex_);
    if (code_) return code_;
    code_ = Dynarmic::A64::CreateSharedCode(config);
    if (file_.empty() || !(identity_ = executable_identity())) return code_;
    std::error_code ec;
    std::filesystem::create_directories(file_.parent_path(), ec);
    const auto start = std::chrono::steady_clock::now();
    auto owner = file_;
    owner += L".lock";
    const HANDLE handle = CreateFileW(owner.c_str(), GENERIC_WRITE, 0, nullptr, CREATE_ALWAYS, FILE_FLAG_DELETE_ON_CLOSE, nullptr);
    if (handle != INVALID_HANDLE_VALUE) owner_ = handle;
    if (owner_ && std::filesystem::file_size(file_, ec) > kLargestFile && !ec) std::filesystem::remove(file_, ec);
    const bool loaded = Dynarmic::A64::LoadSharedCode(*code_, file_, identity_);
    const auto s = Dynarmic::A64::GetSharedCodeStatistics(*code_);
    std::fprintf(stderr, "[translations] %s: %zu blocks, %.0f MiB%s, %.0f ms\n", loaded ? "loaded" : "none stored", s.loaded,
                 double(s.code_bytes) / 1048576.0, owner_ ? "" : " (in use by another process, not saved)",
                 std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - start).count());
    if (owner_) saver_ = std::thread([this] { save_periodically(); });
    return code_;
}

void Translations::save_periodically() {
    SetThreadPriority(GetCurrentThread(), THREAD_PRIORITY_BELOW_NORMAL);
    size_t saved = 0;
    std::unique_lock lock(mutex_);
    while (!wake_.wait_for(lock, std::chrono::seconds(3), [&] { return stop_; })) {
        const auto translated = Dynarmic::A64::GetSharedCodeStatistics(*code_).translated;
        // Every save writes the whole file.
        if (translated < saved + std::max<size_t>(256, saved / 8)) continue;
        saved = translated;
        auto code = code_;
        lock.unlock();
        Dynarmic::A64::SaveSharedCode(*code, file_, identity_);
        lock.lock();
    }
}

void Translations::invalidate(uint64_t start, uint64_t size) {
    std::shared_ptr<Dynarmic::A64::SharedCode> code;
    {
        std::lock_guard lock(mutex_);
        code = code_;
    }
    if (code) Dynarmic::A64::InvalidateSharedCode(*code, start, size);
}

void Translations::finish() {
    {
        std::lock_guard lock(mutex_);
        stop_ = true;
        wake_.notify_all();
    }
    if (saver_.joinable()) saver_.join();
    if (!code_) return;
    if (owner_) {
        Dynarmic::A64::SaveSharedCode(*code_, file_, identity_);
        CloseHandle(owner_);
        owner_ = nullptr;
    }
    const auto s = Dynarmic::A64::GetSharedCodeStatistics(*code_);
    if (!file_.empty())
        std::fprintf(stderr, "[translations] %zu compiled, %zu of %zu stored blocks used, %zu outdated, %.0f MiB\n", s.translated,
                     s.reused, s.loaded, s.rejected, double(s.code_bytes) / 1048576.0);
}

Translations::~Translations() {
    {
        std::lock_guard lock(mutex_);
        stop_ = true;
        wake_.notify_all();
    }
    if (saver_.joinable()) saver_.join();
    if (owner_) CloseHandle(owner_);
}
} // namespace ipa
