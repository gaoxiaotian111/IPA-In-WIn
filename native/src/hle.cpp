#include "hle.h"

#include <cstdio>
#include <mutex>
#include <stdexcept>

#include "cpu.h"
#include "layout.h"

namespace ipa {

namespace {
constexpr uint64_t kStubBytes = 16;
}

Hle::Hle(GuestMemory& mem) : mem_(mem), data_next_(layout::kHleDataBase) {
    if (!mem_.map(layout::kHleStubBase, layout::kHleStubSize, kProtExec, "hle-stubs") ||
        !mem_.map(layout::kHleDataBase, layout::kHleDataSize, kProtRead | kProtWrite, "hle-data"))
        throw std::runtime_error("cannot map HLE areas");
    // Entry 0: return trap. Halting is done by the CPU when it sees this id.
    entries_.emplace_back();
    entries_.back().name = "<return-to-host>";
    ensure_stub(kReturnId);
}

uint64_t Hle::stub_address(uint64_t id) { return layout::kHleStubBase + id * kStubBytes; }

uint64_t Hle::ensure_stub(size_t id) {
    Entry& e = entries_[id];
    const uint64_t addr = stub_address(id);
    if (e.has_stub) return addr;
    if ((id + 1) * kStubBytes > layout::kHleStubSize) throw std::runtime_error("HLE stub area full");
    const uint32_t code[4] = {
        0xD2800000u | (uint32_t(id & 0xFFFF) << 5) | 16,          // movz x16, #lo
        0xF2A00000u | (uint32_t((id >> 16) & 0xFFFF) << 5) | 16,  // movk x16, #hi, lsl #16
        0xD4000001u | (kSvcImm << 5),                             // svc #0x1337
        0xD65F03C0u,                                              // ret
    };
    mem_.write_force(addr, code, sizeof code);
    e.has_stub = true;
    return addr;
}

void Hle::add_function(const std::string& symbol, HleFunction fn) {
    std::unique_lock lock(mutex_);
    auto it = functions_.find(symbol);
    if (it != functions_.end()) {
        entries_[it->second].fn = std::move(fn);
        return;
    }
    entries_.emplace_back();
    entries_.back().name = symbol;
    entries_.back().fn = std::move(fn);
    functions_[symbol] = entries_.size() - 1;
}

uint64_t Hle::make_stub(const std::string& label, HleFunction fn) {
    std::unique_lock lock(mutex_);
    entries_.emplace_back();
    entries_.back().name = label;
    entries_.back().fn = std::move(fn);
    return ensure_stub(entries_.size() - 1);
}

uint64_t Hle::add_data(const std::string& symbol, size_t size, const void* init, size_t align) {
    std::unique_lock lock(mutex_);
    if (auto it = data_.find(symbol); it != data_.end()) return it->second;
    const uint64_t addr = (data_next_ + align - 1) & ~uint64_t(align - 1);
    if (addr + size > layout::kHleDataBase + layout::kHleDataSize) throw std::runtime_error("HLE data area full");
    if (init) mem_.write_force(addr, init, size);
    data_next_ = addr + size;
    data_[symbol] = addr;
    return addr;
}

std::optional<uint64_t> Hle::lookup(const std::string&, const std::string& symbol) {
    std::unique_lock lock(mutex_);
    if (auto it = data_.find(symbol); it != data_.end()) return it->second;
    if (auto it = functions_.find(symbol); it != functions_.end()) return ensure_stub(it->second);
    return std::nullopt;
}

void Hle::dispatch(Cpu& cpu, uint64_t id) {
    Entry* e = nullptr;
    {
        std::shared_lock lock(mutex_);
        if (id < entries_.size()) e = &entries_[id];
    }
    if (!e || !e->fn) {
        cpu.fault("HLE dispatch to unknown id " + std::to_string(id), cpu.pc(), 0);
        return;
    }
    e->calls.fetch_add(1, std::memory_order_relaxed);
    if (trace) std::fprintf(stderr, "[hle] %s\n", e->name.c_str());
    e->fn(cpu);
}

std::optional<std::string> Hle::name_at(uint64_t addr) const {
    if (addr < layout::kHleStubBase || addr >= layout::kHleStubBase + layout::kHleStubSize) return std::nullopt;
    std::shared_lock lock(mutex_);
    const uint64_t id = (addr - layout::kHleStubBase) / kStubBytes;
    if (id >= entries_.size()) return std::nullopt;
    return entries_[id].name;
}

std::vector<Hle::CallCount> Hle::call_counts() const {
    std::shared_lock lock(mutex_);
    std::vector<CallCount> out;
    for (auto& e : entries_) {
        const uint64_t n = e.calls.load(std::memory_order_relaxed);
        if (n) out.push_back({e.name, n});
    }
    return out;
}

}  // namespace ipa
