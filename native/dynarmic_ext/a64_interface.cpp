/* This file is part of the dynarmic project.
 * Copyright (c) 2016 MerryMage
 * SPDX-License-Identifier: 0BSD
 *
 * ipa-runner replacement for backend/x64/a64_interface.cpp (dynarmic a41c380):
 * Jit keeps only the guest register state. Code lives in a SharedCode that any
 * number of Jits on any number of threads use at the same time.
 */

#include <algorithm>
#include <array>
#include <atomic>
#include <cstring>
#include <fstream>
#include <memory>
#include <mutex>
#include <vector>

#include <mcl/assert.hpp>
#include <mcl/bit_cast.hpp>
#include <mcl/scope_exit.hpp>

#define WIN32_LEAN_AND_MEAN
#define NOMINMAX
#include <intrin.h>
#include <windows.h>

#include "dynarmic/backend/x64/a64_emit_x64.h"
#include "dynarmic/backend/x64/a64_jitstate.h"
#include "dynarmic/backend/x64/block_of_code.h"
#include "dynarmic/backend/x64/devirtualize.h"
#include "dynarmic/backend/x64/exclusive_monitor_friend.h"
#include "dynarmic/backend/x64/jitstate_info.h"
#include "dynarmic/common/atomic.h"
#include "dynarmic/common/x64_disassemble.h"
#include "dynarmic/frontend/A64/translate/a64_translate.h"
#include "dynarmic/interface/A64/a64.h"
#include "dynarmic/interface/A64/ipa_shared_code.h"
#include "dynarmic/ir/basic_block.h"
#include "dynarmic/ir/microinstruction.h"
#include "dynarmic/ir/opcodes.h"
#include "dynarmic/ir/opt/passes.h"

extern "C" std::atomic<void (*)(const void*, const void*, std::uint64_t)> ipa_block_hook;

namespace Dynarmic::A64 {

using namespace Backend::X64;

namespace {

/// Zero-filled memory that is only charged when touched.
template<typename T>
class LazyArray {
public:
    explicit LazyArray(size_t count)
            : data_(static_cast<T*>(VirtualAlloc(nullptr, count * sizeof(T), MEM_RESERVE | MEM_COMMIT, PAGE_READWRITE))) {
        if (!data_) throw std::bad_alloc();
    }
    ~LazyArray() { VirtualFree(data_, 0, MEM_RELEASE); }
    LazyArray(const LazyArray&) = delete;
    T* data() const { return data_; }
    T& operator[](size_t i) const { return data_[i]; }

private:
    T* data_;
};

/// Location -> code offset. Lookups take no lock; insertion and replacement are
/// serialized by SharedCode::mutex. Keys are never removed, values may become 0.
class Directory {
public:
    static constexpr size_t kCapacity = size_t(1) << 22;
    static constexpr u64 kUnverified = u64(1) << 63;  // low bits: index into SharedCode's block records

    u64 Find(u64 location) const {
        const u64 key = location + 1;
        for (size_t i = Hash(location);; i = (i + 1) & (kCapacity - 1)) {
            const u64 found = slots[i].key.load(std::memory_order_acquire);
            if (found == key) return slots[i].value.load(std::memory_order_acquire);
            if (!found) return 0;
        }
    }
    void Set(u64 location, u64 value) {
        const u64 key = location + 1;
        for (size_t i = Hash(location);; i = (i + 1) & (kCapacity - 1)) {
            const u64 found = slots[i].key.load(std::memory_order_relaxed);
            if (found == key) {
                slots[i].value.store(value, std::memory_order_release);
                return;
            }
            if (!found) {
                ASSERT_MSG(++used < kCapacity / 2, "translation directory is full");
                slots[i].value.store(value, std::memory_order_release);
                slots[i].key.store(key, std::memory_order_release);
                return;
            }
        }
    }

private:
    static size_t Hash(u64 location) { return size_t((location * 0x9E3779B97F4A7C15ULL) >> 42); }
    struct Slot {
        std::atomic<u64> key, value;
    };
    LazyArray<Slot> slots{kCapacity};
    size_t used = 0;
};

u64 HashBytes(const void* data, size_t size, u64 seed = 0xcbf29ce484222325ULL) {
    const u8* p = static_cast<const u8*>(data);
    u64 h = seed ^ size;
    for (; size >= 8; size -= 8, p += 8) {
        u64 word;
        std::memcpy(&word, p, 8);
        h = (h ^ word) * 0x9E3779B97F4A7C15ULL;
        h ^= h >> 32;
    }
    for (; size; --size, ++p) h = (h ^ *p) * 0x100000001b3ULL;
    return h;
}

// --- File format -------------------------------------------------------------
// FileHeader, then any number of segments. A segment holds everything emitted
// between two saves; an incomplete last segment is ignored.
constexpr u64 kFileMagic = 0x3330434854414E49ULL;     // format 03 (guest dependency range)
constexpr u64 kSegmentMagic = 0x3130474553435049ULL;
struct FileHeader {
    u64 magic, identity, layout, reserved;
};
struct SegmentHeader {
    u64 magic, checksum;
    u64 code_offset, code_size;
    u64 cold_offset, cold_size;
    u64 constant_first, constants;
    u64 call_first, calls;
    u64 blocks, accesses, links;
};

}  // namespace

/// With a mirrored fastmem window the host address computation keeps only the
/// low address bits. The explicit top-byte-ignore mask of ordinary accesses is
/// then redundant; the callbacks strip the tag themselves.
static void RemoveRedundantTagMasks(IR::Block& block) {
    constexpr u64 tag_mask = 0x00ffffffffffffffULL;
    for (auto& inst : block) {
        switch (inst.GetOpcode()) {
#define IPA_SIZES(name) case IR::Opcode::A64##name##8: case IR::Opcode::A64##name##16: case IR::Opcode::A64##name##32: case IR::Opcode::A64##name##64:
        IPA_SIZES(ReadMemory) IPA_SIZES(WriteMemory) IPA_SIZES(AtomicRMW) IPA_SIZES(AtomicCAS)
#undef IPA_SIZES
        case IR::Opcode::A64ReadMemory128:
        case IR::Opcode::A64WriteMemory128: {
            const IR::Value address = inst.GetArg(1);
            if (address.IsImmediate()) break;
            const IR::Inst* mask = address.GetInst();
            if (mask->GetOpcode() == IR::Opcode::And64 && mask->GetArg(1).IsImmediate() && mask->GetArg(1).GetU64() == tag_mask)
                inst.SetArg(1, mask->GetArg(0));
            break;
        }
        default:
            break;
        }
    }
}

static RunCodeCallbacks GenRunCodeCallbacks(const A64::UserConfig& conf, CodePtr (*LookupBlock)(void* lookup_block_arg)) {
    return RunCodeCallbacks{
        std::make_unique<ArgCallback>(LookupBlock, 0, offsetof(A64JitState, jit)),
        std::make_unique<ArgCallback>(Devirtualize<&A64::UserCallbacks::AddTicks>(conf.callbacks)),
        std::make_unique<ArgCallback>(Devirtualize<&A64::UserCallbacks::GetTicksRemaining>(conf.callbacks)),
        conf.enable_cycle_counting,
    };
}

static std::function<void(BlockOfCode&)> GenRCP(const A64::UserConfig& conf) {
    return [conf](BlockOfCode& code) {
        ASSERT_MSG(!conf.page_table, "page tables are not supported by the shared code backend");
        if (conf.fastmem_pointer) {
            code.mov(code.r13, code.qword[code.r15 + offsetof(A64JitState, fastmem_base)]);
            if (conf.silently_mirror_fastmem) code.mov(code.r14d, u32(conf.fastmem_address_space_bits));
        }
    };
}

static Optimization::PolyfillOptions GenPolyfillOptions(const BlockOfCode& code) {
    return Optimization::PolyfillOptions{
        .sha256 = !code.HasHostFeature(HostFeature::SHA),
        .vector_multiply_widen = true,
    };
}

class SharedCode {
public:
    SharedCode(UserConfig conf, CodePtr (*lookup)(void*), CodePtr (*link)(void*, u32))
            : conf(conf)
            , block_of_code(GenRunCodeCallbacks(conf, lookup), JitStateInfo{A64JitState{}}, conf.code_cache_size, GenRCP(conf))
            , emitter(block_of_code, conf, link, &mutex)
            , polyfill_options(GenPolyfillOptions(block_of_code)) {
        emitter.invalidate = [this](IR::LocationDescriptor location) { Retire(location.Value()); };
        saved_code = CodeOffset(block_of_code.getCurr());
        prelude_end = saved_code;
        saved_cold = block_of_code.ColdPosition();
        saved_constants = prelude_constants = block_of_code.Constants().Count();
        saved_calls = prelude_calls = block_of_code.HostCalls().size();
    }

    const u8* Base() const { return block_of_code.getCode(); }
    u64 CodeOffset(const void* pointer) const { return u64(static_cast<const u8*>(pointer) - Base()); }

    CodePtr Find(u64 location) const {
        const u64 value = directory.Find(location);
        return value && !(value & Directory::kUnverified) ? Base() + value : nullptr;
    }

    CodePtr Get(u64 location, UserCallbacks* callbacks) {
        u64 value = directory.Find(location);
        if (value & Directory::kUnverified) value = Verify(location, value & ~Directory::kUnverified, callbacks);
        while (!value) value = Compile(location, callbacks);
        // A block for an unreadable instruction is not kept, see Compile.
        if (directory.Find(location) == value) Remember(location, Base() + value);
        return Base() + value;
    }

    CodePtr Link(u32 index, UserCallbacks* callbacks, A64JitState& state) {
        A64EmitX64::LinkSite site;
        {
            std::lock_guard lock{mutex};
            site = emitter.link_sites[index];
        }
        state.pc = A64::LocationDescriptor{IR::LocationDescriptor{site.target}}.PC();
        const CodePtr target = Get(site.target, callbacks);
        if (Find(site.target) != target) return target;
        // The displacement is naturally aligned: other threads fetch either the
        // stub or the new target, both of which are valid.
        const u8* next_instruction = Base() + site.displacement + 4;
        const auto displacement = static_cast<s32>(static_cast<const u8*>(target) - next_instruction);
        reinterpret_cast<std::atomic<s32>*>(const_cast<u8*>(Base() + site.displacement))->store(displacement, std::memory_order_release);
        return target;
    }

    void Invalidate(u64 start, u64 length) {
        std::lock_guard lock{mutex};
        ++invalidation_epoch;
        const auto overlaps = [&](const A64EmitX64::BlockRecord& block) {
            const u64 pc = A64::LocationDescriptor{IR::LocationDescriptor{block.location}}.PC() + block.guest_start_delta;
            return pc < start + length && pc + block.guest_bytes > start;
        };
        for (const auto& block : emitter.blocks)
            if (overlaps(block)) RetireLocked(block);
    }

    bool Load(const std::filesystem::path& path, u64 identity);
    bool Save(const std::filesystem::path& path, u64 identity);

    SharedCodeStatistics Statistics() const {
        return {translated.load(), loaded.load(), reused.load(), rejected.load(), CodeOffset(block_of_code.getCurr())};
    }

    const UserConfig conf;
    mutable std::mutex mutex;  // emission, block records and patching of retired blocks
    BlockOfCode block_of_code;
    A64EmitX64 emitter;
    LazyArray<A64EmitX64::FastDispatchEntry> dispatch_table{A64EmitX64::fast_dispatch_table_size};

private:
    u64 GuestHash(u64 location, u32 bytes, UserCallbacks* callbacks) const {
        const u64 pc = A64::LocationDescriptor{IR::LocationDescriptor{location}}.PC();
        u64 h = bytes;
        if (bytes % sizeof(u32)) return 0;
        std::array<u32, 64> words;
        for (u32 offset = 0; offset < bytes;) {
            const size_t count = std::min<size_t>((bytes - offset) / sizeof(u32), words.size());
            if (!callbacks->MemoryReadCodeWords(pc + offset, words.data(), count)) return 0;
            for (size_t i = 0; i < count; ++i) {
                h = (h ^ words[i]) * 0x9E3779B97F4A7C15ULL;
                h ^= h >> 29;
            }
            offset += static_cast<u32>(count * sizeof(u32));
        }
        return h | 1;
    }

    u64 Verify(u64 location, u64 index, UserCallbacks* callbacks) {
        A64EmitX64::BlockRecord block;
        {
            std::lock_guard lock{mutex};
            block = emitter.blocks[index];
        }
        const bool matches = GuestHash(location + block.guest_start_delta, block.guest_bytes, callbacks) == block.guest_hash;
        std::lock_guard lock{mutex};
        const u64 current = directory.Find(location);
        if (!(current & Directory::kUnverified)) return current;
        (matches ? reused : rejected).fetch_add(1, std::memory_order_relaxed);
        directory.Set(location, matches ? block.code : 0);
        return matches ? block.code : 0;
    }

    u64 Compile(u64 location, UserCallbacks* callbacks) {
        // Translation to IR and its passes need no shared state.
        const u64 epoch = invalidation_epoch.load();
        const A64::LocationDescriptor descriptor{IR::LocationDescriptor{location}};
        bool complete = true;
        const auto get_code = [&](u64 vaddr) {
            const auto word = callbacks->MemoryReadCode(vaddr);
            complete = complete && (word.has_value() || vaddr != descriptor.PC());
            return word;
        };
        A64::TranslationOptions options{conf.define_unpredictable_behaviour, conf.wall_clock_cntpct};
        // A block goes on after a conditional branch that is not taken. Without
        // the elimination pass every exit would find all registers stored anyway.
        A64::TranslationOptions::LeafRange leaf;
        if (conf.HasOptimization(OptimizationFlag::GetSetElimination) && !conf.check_halt_on_memory_access) {
            options.side_exits = kSideExits;
            if (!conf.enable_cycle_counting) options.inlined_leaf = &leaf;
        }
        IR::Block ir_block = A64::Translate(descriptor, get_code, options);
        const u64 guest_start = leaf.end ? std::min(descriptor.PC(), leaf.begin) : descriptor.PC();
        const u64 guest_end = std::max(A64::LocationDescriptor{ir_block.EndLocation()}.PC(), leaf.end);
        const u32 guest_bytes = u32(guest_end - guest_start);
        if (conf.fastmem_pointer && conf.silently_mirror_fastmem) RemoveRedundantTagMasks(ir_block);
        Optimization::PolyfillPass(ir_block, polyfill_options);
        Optimization::A64CallbackConfigPass(ir_block, conf);
        Optimization::NamingPass(ir_block);
        if (conf.HasOptimization(OptimizationFlag::GetSetElimination) && !conf.check_halt_on_memory_access) {
            Optimization::A64GetSetElimination(ir_block);
            Optimization::DeadCodeElimination(ir_block);
        }
        if (conf.HasOptimization(OptimizationFlag::ConstProp)) {
            Optimization::ConstantPropagation(ir_block);
            Optimization::DeadCodeElimination(ir_block);
        }
        if (conf.HasOptimization(OptimizationFlag::MiscIROpt)) {
            Optimization::A64MergeInterpretBlocksPass(ir_block, callbacks);
        }
        const u64 guest_hash = GuestHash(guest_start, guest_bytes, callbacks);

        std::lock_guard lock{mutex};
        // Another thread may have compiled it meanwhile. An instruction fetch
        // that faulted is reported, and not remembered: the address can become
        // executable later.
        if (const u64 value = directory.Find(location); value && !(value & Directory::kUnverified)) return value;
        // A caller or its inline dependency may have changed while the code
        // and hash were read. Retry before publishing either to other threads.
        if (epoch != invalidation_epoch.load()) return 0;
        constexpr size_t minimum_space = 1024 * 1024;
        ASSERT_MSG(block_of_code.SpaceRemaining() >= minimum_space, "translation buffer is full");
        block_of_code.EnsureMemoryCommitted(minimum_space);
        block_of_code.UseColdRegion(true);
        block_of_code.EnsureMemoryCommitted(minimum_space);
        block_of_code.UseColdRegion(false);
        emitter.find_block = [this](IR::LocationDescriptor next) { return Find(next.Value()); };
        const auto emitted = emitter.Emit(ir_block);
        const u64 offset = CodeOffset(emitted.entrypoint);
        auto& record = emitter.blocks.back();
        record.guest_bytes = complete ? guest_bytes : 0;
        record.guest_start_delta = s32(s64(guest_start) - s64(descriptor.PC()));
        record.guest_hash = complete ? guest_hash : 0;
        translated.fetch_add(1, std::memory_order_relaxed);
        if (complete) directory.Set(location, offset);
        return offset;
    }

    /// Publishes the block in the table used by the emitted indirect branches.
    void Remember(u64 location, CodePtr code) {
        auto& entry = dispatch_table[A64EmitX64::DispatchIndex(location)];
        Write(entry, location + 1, code);
    }
    static void Write(A64EmitX64::FastDispatchEntry& entry, u64 key, CodePtr code) {
        auto* target = reinterpret_cast<volatile long long*>(&entry);
        long long expected[2] = {target[0], target[1]};
        while (!_InterlockedCompareExchange128(target, reinterpret_cast<long long>(code), static_cast<long long>(key), expected)) {}
    }

    void Retire(u64 location) {
        for (auto it = emitter.blocks.rbegin(); it != emitter.blocks.rend(); ++it) {
            if (it->location == location && !it->retired) {
                RetireLocked(*it);
                return;
            }
        }
    }
    void RetireLocked(const A64EmitX64::BlockRecord& block) {
        const u64 value = directory.Find(block.location);
        if (value == block.code || (value & Directory::kUnverified)) directory.Set(block.location, 0);
        auto& entry = dispatch_table[A64EmitX64::DispatchIndex(block.location)];
        if (entry.location_descriptor == block.location + 1) Write(entry, 0, nullptr);
        if (block.retired) return;
        const_cast<A64EmitX64::BlockRecord&>(block).retired = 1;
        // Direct links and return predictions may still point at the old code.
        emitter.RedirectRetiredBlock(block);
    }

    Optimization::PolyfillOptions polyfill_options;
    Directory directory;
    std::atomic<u64> invalidation_epoch{0};
    std::atomic<size_t> translated{0}, loaded{0}, reused{0}, rejected{0};

    static constexpr size_t kSideExits = 8;

    u64 prelude_end = 0, saved_code = 0, saved_cold = 0;
    size_t prelude_constants = 0, prelude_calls = 0;
    size_t saved_constants = 0, saved_calls = 0, saved_blocks = 0, saved_accesses = 0, saved_links = 0;

    u64 Layout() const {
        // Everything besides the host executable that shapes emitted code.
        const u64 fields[] = {prelude_end, prelude_constants, prelude_calls, u64(block_of_code.HostFeatures()),
                              conf.check_halt_on_memory_access, conf.fastmem_address_space_bits, conf.fastmem_exclusive_access,
                              conf.silently_mirror_fastmem, conf.recompile_on_fastmem_failure, u64(conf.optimizations),
                              conf.unsafe_optimizations, conf.cntfrq_el0, conf.ctr_el0, conf.dczid_el0, conf.hook_isb,
                              conf.hook_hint_instructions, conf.hook_data_cache_operations, conf.define_unpredictable_behaviour,
                              conf.enable_cycle_counting, conf.wall_clock_cntpct, sizeof(A64JitState), kSideExits, conf.code_cache_size,
                              GetExclusiveMonitorProcessorCount(conf.global_monitor), sizeof(A64EmitX64::BlockRecord)};
        return HashBytes(fields, sizeof fields);
    }
};

bool SharedCode::Load(const std::filesystem::path& path, u64 identity) {
    std::lock_guard lock{mutex};
    ASSERT_MSG(emitter.blocks.empty(), "translations must be loaded before any block is compiled");
    const HANDLE file = CreateFileW(path.c_str(), GENERIC_READ, FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE, nullptr,
                                    OPEN_EXISTING, FILE_FLAG_SEQUENTIAL_SCAN, nullptr);
    if (file == INVALID_HANDLE_VALUE) return false;
    SCOPE_EXIT { CloseHandle(file); };
    LARGE_INTEGER size;
    if (!GetFileSizeEx(file, &size) || size_t(size.QuadPart) < sizeof(FileHeader)) return false;
    const HANDLE mapping = CreateFileMappingW(file, nullptr, PAGE_READONLY, 0, 0, nullptr);
    if (!mapping) return false;
    SCOPE_EXIT { CloseHandle(mapping); };
    const u8* bytes = static_cast<const u8*>(MapViewOfFile(mapping, FILE_MAP_READ, 0, 0, 0));
    if (!bytes) return false;
    SCOPE_EXIT { UnmapViewOfFile(bytes); };
    FileHeader header;
    std::memcpy(&header, bytes, sizeof header);
    if (header.magic != kFileMagic || header.identity != identity || header.layout != Layout()) return false;

    const u64 executable = reinterpret_cast<u64>(GetModuleHandleW(nullptr));
    size_t at = sizeof header;
    const size_t end = size_t(size.QuadPart);
    while (end - at >= sizeof(SegmentHeader)) {
        SegmentHeader s;
        std::memcpy(&s, bytes + at, sizeof s);
        const u64 payload = s.code_size + s.cold_size + s.constants * 16 + s.calls * 8 + s.blocks * sizeof(A64EmitX64::BlockRecord) +
                            s.accesses * sizeof(A64EmitX64::AccessRecord) + s.links * sizeof(A64EmitX64::LinkSite);
        if (s.magic != kSegmentMagic || payload > end - at - sizeof s || s.code_offset != saved_code || s.cold_offset != saved_cold ||
            s.constant_first != saved_constants || s.call_first != saved_calls) break;
        const u8* p = bytes + at + sizeof s;
        if (HashBytes(p, size_t(payload)) != s.checksum) break;
        if (std::max(s.code_size, s.cold_size) > block_of_code.SpaceRemaining() / 2) break;

        block_of_code.EnsureMemoryCommitted(size_t(s.code_size) + 1024 * 1024);
        u8* code = const_cast<u8*>(Base() + s.code_offset);
        std::memcpy(code, p, size_t(s.code_size));
        block_of_code.SetCodePtr(code + s.code_size);
        p += s.code_size;
        block_of_code.UseColdRegion(true);
        block_of_code.EnsureMemoryCommitted(size_t(s.cold_size) + 1024 * 1024);
        std::memcpy(const_cast<u8*>(Base() + s.cold_offset), p, size_t(s.cold_size));
        block_of_code.UseColdRegion(false);
        block_of_code.SetColdPosition(size_t(s.cold_offset + s.cold_size));
        p += s.cold_size;
        block_of_code.Constants().Append(p, size_t(s.constants));
        p += s.constants * 16;
        for (u64 i = 0; i < s.calls; ++i, p += 8) {
            u64 rva;
            std::memcpy(&rva, p, 8);
            block_of_code.AddHostCall(executable + rva);
        }
        const size_t first_block = emitter.blocks.size();
        const auto append = [&p](auto& vector, u64 count) {
            const size_t old = vector.size();
            vector.resize(old + size_t(count));
            std::memcpy(vector.data() + old, p, size_t(count) * sizeof(vector[0]));
            p += count * sizeof(vector[0]);
        };
        append(emitter.blocks, s.blocks);
        append(emitter.accesses, s.accesses);
        append(emitter.link_sites, s.links);
        for (size_t i = first_block; i < emitter.blocks.size(); ++i)
            if (!emitter.blocks[i].retired && emitter.blocks[i].guest_hash)
                directory.Set(emitter.blocks[i].location, Directory::kUnverified | i);
        saved_code = CodeOffset(block_of_code.getCurr());
        saved_cold = block_of_code.ColdPosition();
        saved_constants = block_of_code.Constants().Count();
        saved_calls = block_of_code.HostCalls().size();
        at += sizeof s + size_t(payload);
    }
    saved_blocks = emitter.blocks.size();
    saved_accesses = emitter.accesses.size();
    saved_links = emitter.link_sites.size();
    loaded = saved_blocks;
    if (const auto hook = ipa_block_hook.load())
        for (const auto& block : emitter.blocks) {
            hook(Base() + block.code, Base() + block.code + block.code_bytes, block.location);
            if (block.cold_bytes) hook(Base() + block.cold_code, Base() + block.cold_code + block.cold_bytes, block.location);
        }
    return saved_blocks != 0;
}

bool SharedCode::Save(const std::filesystem::path& path, u64 identity) {
    std::vector<u8> segment;
    SegmentHeader s{};
    const u64 executable = reinterpret_cast<u64>(GetModuleHandleW(nullptr));
    bool first;
    {
        std::lock_guard lock{mutex};
        s.code_offset = saved_code;
        s.code_size = CodeOffset(block_of_code.getCurr()) - saved_code;
        s.cold_offset = saved_cold;
        s.cold_size = block_of_code.ColdPosition() - saved_cold;
        s.constant_first = saved_constants;
        s.constants = block_of_code.Constants().Count() - saved_constants;
        s.call_first = saved_calls;
        s.calls = block_of_code.HostCalls().size() - saved_calls;
        s.blocks = emitter.blocks.size() - saved_blocks;
        s.accesses = emitter.accesses.size() - saved_accesses;
        s.links = emitter.link_sites.size() - saved_links;
        if (!s.blocks) return true;
        first = saved_code == prelude_end;
        const u64 payload = s.code_size + s.cold_size + s.constants * 16 + s.calls * 8 + s.blocks * sizeof(A64EmitX64::BlockRecord) +
                            s.accesses * sizeof(A64EmitX64::AccessRecord) + s.links * sizeof(A64EmitX64::LinkSite);
        segment.resize(sizeof s + size_t(payload));
        u8* p = segment.data() + sizeof s;
        u8* const code = p;
        std::memcpy(p, Base() + saved_code, size_t(s.code_size));
        p += s.code_size;
        u8* const cold = p;
        std::memcpy(p, Base() + saved_cold, size_t(s.cold_size));
        p += s.cold_size;
        block_of_code.Constants().Copy(p, saved_constants, size_t(s.constants));
        p += s.constants * 16;
        for (size_t i = saved_calls; i < block_of_code.HostCalls().size(); ++i, p += 8) {
            const u64 rva = block_of_code.HostCalls()[i] - executable;
            std::memcpy(p, &rva, 8);
        }
        const auto store = [&p](const auto& vector, size_t from) {
            const size_t n = (vector.size() - from) * sizeof(vector[0]);
            std::memcpy(p, vector.data() + from, n);
            p += n;
        };
        store(emitter.blocks, saved_blocks);
        store(emitter.accesses, saved_accesses);
        store(emitter.link_sites, saved_links);
        // Each block is verified on its own after a reload, so direct links
        // start from their stubs again, and retired blocks keep their no-op.
        for (size_t i = saved_links; i < emitter.link_sites.size(); ++i) {
            const auto& site = emitter.link_sites[i];
            const s32 displacement = s32(site.stub) - s32(site.displacement + 4);
            u8* const copy = site.displacement >= saved_cold ? cold + (site.displacement - saved_cold) : code + (site.displacement - saved_code);
            std::memcpy(copy, &displacement, 4);
        }
        saved_code += s.code_size;
        saved_cold += s.cold_size;
        saved_constants += size_t(s.constants);
        saved_calls += size_t(s.calls);
        saved_blocks += size_t(s.blocks);
        saved_accesses += size_t(s.accesses);
        saved_links += size_t(s.links);
    }
    s.magic = kSegmentMagic;
    s.checksum = HashBytes(segment.data() + sizeof s, segment.size() - sizeof s);
    std::memcpy(segment.data(), &s, sizeof s);

    std::error_code ec;
    std::filesystem::create_directories(path.parent_path(), ec);
    std::ofstream out(path, std::ios::binary | (first ? std::ios::trunc : std::ios::app));
    if (first) {
        const FileHeader header{kFileMagic, identity, Layout(), 0};
        out.write(reinterpret_cast<const char*>(&header), sizeof header);
    }
    out.write(reinterpret_cast<const char*>(segment.data()), std::streamsize(segment.size()));
    return bool(out.flush());
}

struct Jit::Impl final {
public:
    Impl(Jit*, UserConfig conf)
            : conf(conf)
            , shared(conf.shared_code ? conf.shared_code : CreateSharedCode(conf)) {
        ASSERT_MSG(!shared->conf.enable_cycle_counting || !conf.shared_code, "shared code cannot count cycles");
        jit_state.jit = this;
        jit_state.callbacks = conf.callbacks;
        jit_state.tpidr = conf.tpidr_el0;
        jit_state.tpidrro = conf.tpidrro_el0;
        jit_state.fastmem_base = conf.fastmem_pointer.value_or(0);
        jit_state.dispatch_table = shared->dispatch_table.data();
        if (conf.global_monitor) {
            jit_state.monitor_lock = const_cast<int*>(GetExclusiveMonitorLockPointer(conf.global_monitor));
            jit_state.monitor_addresses = GetExclusiveMonitorAddressPointer(conf.global_monitor, 0);
            jit_state.monitor_address = GetExclusiveMonitorAddressPointer(conf.global_monitor, conf.processor_id);
            conf.global_monitor->Activate(conf.processor_id);
            jit_state.monitor_active = GetExclusiveMonitorActivePointer(conf.global_monitor);
            jit_state.monitor_value = GetExclusiveMonitorValuePointer(conf.global_monitor, conf.processor_id);
        }
        jit_state.user_config = &this->conf;
    }

    ~Impl() = default;

    HaltReason Run() {
        ASSERT(!is_executing);
        is_executing = true;
        SCOPE_EXIT {
            this->is_executing = false;
        };

        const CodePtr current_code_ptr = [this] {
            // RSB optimization
            const u32 new_rsb_ptr = (jit_state.rsb_ptr - 1) & A64JitState::RSBPtrMask;
            if (jit_state.GetUniqueHash() == jit_state.rsb_location_descriptors[new_rsb_ptr]) {
                jit_state.rsb_ptr = new_rsb_ptr;
                return reinterpret_cast<CodePtr>(jit_state.rsb_codeptrs[new_rsb_ptr]);
            }

            return GetCurrentBlock();
        }();

        return shared->block_of_code.RunCode(&jit_state, current_code_ptr);
    }

    HaltReason Step() {
        ASSERT_FALSE("single stepping is not used by ipa-runner");
    }

    void ClearCache() {
        shared->Invalidate(0, ~u64(0) >> 1);
    }

    void InvalidateCacheRange(u64 start_address, size_t length) {
        shared->Invalidate(start_address, length);
    }

    void Reset() {
        ASSERT(!is_executing);
        const A64JitState fresh{};
        jit_state.reg = fresh.reg;
        jit_state.sp = jit_state.pc = 0;
        jit_state.cpsr_nzcv = 0;
        jit_state.vec = fresh.vec;
        jit_state.guest_MXCSR = fresh.guest_MXCSR;
        jit_state.asimd_MXCSR = fresh.asimd_MXCSR;
        jit_state.halt_reason = 0;
        jit_state.exclusive_state = 0;
        jit_state.rsb_ptr = 0;
        jit_state.ResetRSB();
        jit_state.fpsr_exc = jit_state.fpsr_qc = 0;
        jit_state.SetFpcr(0);
    }

    void HaltExecution(HaltReason hr) {
        Atomic::Or(&jit_state.halt_reason, static_cast<u32>(hr));
    }

    void ClearHalt(HaltReason hr) {
        Atomic::And(&jit_state.halt_reason, ~static_cast<u32>(hr));
    }

    u64 GetSP() const { return jit_state.sp; }
    void SetSP(u64 value) { jit_state.sp = value; }
    u64 GetPC() const { return jit_state.pc; }
    void SetPC(u64 value) { jit_state.pc = value; }

    u64 GetRegister(size_t index) const {
        if (index == 31)
            return GetSP();
        return jit_state.reg.at(index);
    }

    void SetRegister(size_t index, u64 value) {
        if (index == 31)
            return SetSP(value);
        jit_state.reg.at(index) = value;
    }

    std::array<u64, 31> GetRegisters() const { return jit_state.reg; }
    void SetRegisters(const std::array<u64, 31>& value) { jit_state.reg = value; }

    Vector GetVector(size_t index) const {
        return {jit_state.vec.at(index * 2), jit_state.vec.at(index * 2 + 1)};
    }

    void SetVector(size_t index, Vector value) {
        jit_state.vec.at(index * 2) = value[0];
        jit_state.vec.at(index * 2 + 1) = value[1];
    }

    std::array<Vector, 32> GetVectors() const {
        std::array<Vector, 32> ret;
        static_assert(sizeof(ret) == sizeof(jit_state.vec));
        std::memcpy(ret.data(), jit_state.vec.data(), sizeof(jit_state.vec));
        return ret;
    }

    void SetVectors(const std::array<Vector, 32>& value) {
        static_assert(sizeof(value) == sizeof(jit_state.vec));
        std::memcpy(jit_state.vec.data(), value.data(), sizeof(jit_state.vec));
    }

    u32 GetFpcr() const { return jit_state.GetFpcr(); }
    void SetFpcr(u32 value) { jit_state.SetFpcr(value); }
    u32 GetFpsr() const { return jit_state.GetFpsr(); }
    void SetFpsr(u32 value) { jit_state.SetFpsr(value); }
    u32 GetPstate() const { return jit_state.GetPstate(); }
    void SetPstate(u32 value) { jit_state.SetPstate(value); }
    void ClearExclusiveState() { jit_state.exclusive_state = 0; }
    bool IsExecuting() const { return is_executing; }

    void DumpDisassembly() const {
        const size_t size = reinterpret_cast<const char*>(shared->block_of_code.getCurr()) - reinterpret_cast<const char*>(shared->block_of_code.GetCodeBegin());
        Common::DumpDisassembledX64(shared->block_of_code.GetCodeBegin(), size);
    }

    std::vector<std::string> Disassemble() const {
        const size_t size = reinterpret_cast<const char*>(shared->block_of_code.getCurr()) - reinterpret_cast<const char*>(shared->block_of_code.GetCodeBegin());
        return Common::DisassembleX64(shared->block_of_code.GetCodeBegin(), size);
    }

    static CodePtr GetCurrentBlockThunk(void* thisptr) {
        return static_cast<Jit::Impl*>(thisptr)->GetCurrentBlock();
    }

    /// A direct branch was taken whose destination is not linked yet.
    static CodePtr LinkThunk(void* thisptr, u32 link_site) {
        auto* this_ = static_cast<Jit::Impl*>(thisptr);
        const CodePtr target = this_->shared->Link(link_site, this_->conf.callbacks, this_->jit_state);
        if (Atomic::Load(&this_->jit_state.halt_reason)) return this_->shared->block_of_code.GetForceReturnFromRunCodeAddress();
        return target;
    }

private:
    CodePtr GetCurrentBlock() {
        return shared->Get(jit_state.GetUniqueHash(), conf.callbacks);
    }

    bool is_executing = false;

    const UserConfig conf;
    std::shared_ptr<SharedCode> shared;
    A64JitState jit_state;
};

std::shared_ptr<SharedCode> CreateSharedCode(const UserConfig& conf) {
    return std::make_shared<SharedCode>(conf, &Jit::GetCurrentBlockEntry, &Jit::LinkEntry);
}

const void* Jit::GetCurrentBlockEntry(void* impl) { return Impl::GetCurrentBlockThunk(impl); }
const void* Jit::LinkEntry(void* impl, std::uint32_t site) { return Impl::LinkThunk(impl, site); }

void InvalidateSharedCode(SharedCode& code, u64 start, u64 length) { code.Invalidate(start, length); }
SharedCodeStatistics GetSharedCodeStatistics(const SharedCode& code) { return code.Statistics(); }
bool LoadSharedCode(SharedCode& code, const std::filesystem::path& file, u64 identity) { return code.Load(file, identity); }
bool SaveSharedCode(SharedCode& code, const std::filesystem::path& file, u64 identity) { return code.Save(file, identity); }

Jit::Jit(UserConfig conf)
        : impl(std::make_unique<Jit::Impl>(this, conf)) {}

Jit::~Jit() = default;

HaltReason Jit::Run() { return impl->Run(); }
HaltReason Jit::Step() { return impl->Step(); }
void Jit::ClearCache() { impl->ClearCache(); }
void Jit::InvalidateCacheRange(u64 start_address, size_t length) { impl->InvalidateCacheRange(start_address, length); }
void Jit::Reset() { impl->Reset(); }
void Jit::HaltExecution(HaltReason hr) { impl->HaltExecution(hr); }
void Jit::ClearHalt(HaltReason hr) { impl->ClearHalt(hr); }
u64 Jit::GetSP() const { return impl->GetSP(); }
void Jit::SetSP(u64 value) { impl->SetSP(value); }
u64 Jit::GetPC() const { return impl->GetPC(); }
void Jit::SetPC(u64 value) { impl->SetPC(value); }
u64 Jit::GetRegister(size_t index) const { return impl->GetRegister(index); }
void Jit::SetRegister(size_t index, u64 value) { impl->SetRegister(index, value); }
std::array<u64, 31> Jit::GetRegisters() const { return impl->GetRegisters(); }
void Jit::SetRegisters(const std::array<u64, 31>& value) { impl->SetRegisters(value); }
Vector Jit::GetVector(size_t index) const { return impl->GetVector(index); }
void Jit::SetVector(size_t index, Vector value) { impl->SetVector(index, value); }
std::array<Vector, 32> Jit::GetVectors() const { return impl->GetVectors(); }
void Jit::SetVectors(const std::array<Vector, 32>& value) { impl->SetVectors(value); }
u32 Jit::GetFpcr() const { return impl->GetFpcr(); }
void Jit::SetFpcr(u32 value) { impl->SetFpcr(value); }
u32 Jit::GetFpsr() const { return impl->GetFpsr(); }
void Jit::SetFpsr(u32 value) { impl->SetFpsr(value); }
u32 Jit::GetPstate() const { return impl->GetPstate(); }
void Jit::SetPstate(u32 value) { impl->SetPstate(value); }
void Jit::ClearExclusiveState() { impl->ClearExclusiveState(); }
bool Jit::IsExecuting() const { return impl->IsExecuting(); }
void Jit::DumpDisassembly() const { return impl->DumpDisassembly(); }
std::vector<std::string> Jit::Disassemble() const { return impl->Disassemble(); }

}  // namespace Dynarmic::A64
