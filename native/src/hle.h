// Host-implemented system symbols.
//
// Every imported function the host provides gets a 16-byte guest stub:
//     movz x16, #id_lo ; movk x16, #id_hi, lsl #16 ; svc #0x1337 ; ret
// The SVC exits the JIT block, the host reads x16 and runs the function on
// the calling thread's CPU, then the stub's `ret` returns to the caller.
// Data symbols get real guest storage, never a stub.
#pragma once

#include <atomic>
#include <cstdint>
#include <deque>
#include <functional>
#include <optional>
#include <shared_mutex>
#include <string>
#include <unordered_map>

#include "guest_memory.h"
#include "loader.h"

namespace ipa {

class Cpu;
using HleFunction = std::function<void(Cpu&)>;

class Hle : public SystemSymbols {
public:
    static constexpr uint32_t kSvcImm = 0x1337;
    // Entry 0 is the return trap used when the host calls guest code.
    static constexpr uint64_t kReturnId = 0;

    explicit Hle(GuestMemory& mem);

    void add_function(const std::string& symbol, HleFunction fn);
    // Allocates guest storage for a data symbol. Returns its address.
    uint64_t add_data(const std::string& symbol, size_t size, const void* init = nullptr, size_t align = 16);
    // Anonymous stub (internal trampolines).
    uint64_t make_stub(const std::string& label, HleFunction fn);

    std::optional<uint64_t> lookup(const std::string& library, const std::string& symbol) override;
    void dispatch(Cpu& cpu, uint64_t id);

    uint64_t return_trap() const { return stub_address(kReturnId); }
    std::optional<std::string> name_at(uint64_t addr) const;
    bool trace = false;

    struct CallCount {
        std::string name;
        uint64_t calls;
    };
    std::vector<CallCount> call_counts() const;

private:
    struct Entry {
        std::string name;
        HleFunction fn;
        bool has_stub = false;
        std::atomic<uint64_t> calls{0};
    };
    static uint64_t stub_address(uint64_t id);
    uint64_t ensure_stub(size_t id);

    GuestMemory& mem_;
    mutable std::shared_mutex mutex_;
    std::deque<Entry> entries_;
    std::unordered_map<std::string, size_t> functions_;
    std::unordered_map<std::string, uint64_t> data_;
    uint64_t data_next_;
};

}  // namespace ipa
