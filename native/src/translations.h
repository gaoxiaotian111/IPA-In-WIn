// Translated guest code of one process: shared by its threads and, for installed
// apps, kept between launches (see native/dynarmic_ext/ipa_shared_code.h).
#pragma once
#include <condition_variable>
#include <cstdint>
#include <filesystem>
#include <memory>
#include <mutex>
#include <thread>

namespace Dynarmic::A64 {
struct UserConfig;
class SharedCode;
}

namespace ipa {
class Translations {
public:
    ~Translations();
    // Set before the first guest thread starts. Empty: nothing is kept.
    void keep_in(const std::filesystem::path& file) { file_ = file; }
    std::shared_ptr<Dynarmic::A64::SharedCode> get(const Dynarmic::A64::UserConfig& config);
    // Guest code in this range is being replaced, unmapped or made writable.
    void invalidate(uint64_t start, uint64_t size);
    void finish(); // writes what is new and reports reuse

private:
    void save_periodically();
    std::mutex mutex_;
    std::shared_ptr<Dynarmic::A64::SharedCode> code_;
    std::filesystem::path file_;
    void* owner_ = nullptr; // exclusive handle: one writer per file
    uint64_t identity_ = 0;
    std::thread saver_;
    std::condition_variable wake_;
    bool stop_ = false;
};
} // namespace ipa
