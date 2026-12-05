// ipa-runner shared code
/* This file is part of the dynarmic project.
 * Copyright (c) 2016 MerryMage
 * SPDX-License-Identifier: 0BSD
 */

#pragma once

#include <array>
#include <functional>
#include <initializer_list>
#include <intrin.h>
#include <map>
#include <mutex>
#include <memory>
#include <optional>
#include <tuple>

#include "dynarmic/backend/block_range_information.h"
#include "dynarmic/backend/x64/a64_jitstate.h"
#include "dynarmic/backend/x64/emit_x64.h"
#include "dynarmic/frontend/A64/a64_location_descriptor.h"
#include "dynarmic/interface/A64/a64.h"
#include "dynarmic/interface/A64/config.h"
#include "dynarmic/ir/terminal.h"

namespace Dynarmic::Backend::X64 {

class RegAlloc;

struct A64EmitContext final : public EmitContext {
    A64EmitContext(const A64::UserConfig& conf, RegAlloc& reg_alloc, IR::Block& block);

    A64::LocationDescriptor Location() const;
    bool IsSingleStep() const;
    FP::FPCR FPCR(bool fpcr_controlled = true) const override;

    bool HasOptimization(OptimizationFlag flag) const override {
        return conf.HasOptimization(flag);
    }

    const A64::UserConfig& conf;

    /// A branch out of the middle of the block. Its code stores the guest state
    /// that the rest of the block keeps in host registers.
    struct SideExit {
        Xbyak::Label label;
        u64 target;
        bool back;
        struct Store {
            IR::Opcode op;
            size_t index;
            std::optional<u64> immediate;
            HostLoc location;
        };
        std::vector<Store> stores;
        bool flags = false, carry_inverted = false;  // NZCV is in the host flags
    };
    std::shared_ptr<SideExit> side_exit;
};

class A64EmitX64 final : public EmitX64 {
public:
    struct BlockRecord {
        u64 location, guest_hash;
        u32 code, code_bytes, guest_bytes;
        u32 cold_code, cold_bytes;
        u32 first_access, accesses;
        u32 retired;
        s32 guest_start_delta = 0; // a nearby inlined leaf can precede the block entry
    };
    struct AccessRecord {  // a host instruction that may fault, as offsets from the start of the buffer
        u32 rip, resume, callback;
        u32 name : 31, recompile : 1;
    };
    struct LinkSite {  // a 32-bit displacement that leads to `stub` until `target` is compiled
        u32 displacement, stub;
        u64 target;
    };
    struct FastDispatchEntry {
        u64 location_descriptor;  // plus one; 0 is empty
        const void* code_ptr;
    };
    static_assert(sizeof(FastDispatchEntry) == 0x10);
    static constexpr size_t fast_dispatch_table_size = 0x100000;
    static size_t DispatchIndex(u64 location) { return size_t(_mm_crc32_u64(0, location)) & (fast_dispatch_table_size - 1); }

    using LinkFunction = CodePtr (*)(void* jit, u32 site);
    A64EmitX64(BlockOfCode& code, A64::UserConfig conf, LinkFunction link, std::mutex* mutex);

    // Guarded by the owner's mutex, which Emit's caller holds.
    std::vector<BlockRecord> blocks;
    std::vector<AccessRecord> accesses;
    std::vector<LinkSite> link_sites;
    std::function<CodePtr(IR::LocationDescriptor)> find_block;
    std::function<void(IR::LocationDescriptor)> invalidate;
    void RedirectRetiredBlock(const BlockRecord& block);
    ~A64EmitX64() override;

    /**
     * Emit host machine code for a basic block with intermediate representation `block`.
     * @note block is modified.
     */
    BlockDescriptor Emit(IR::Block& block);

    void ClearCache() override;


protected:
    const A64::UserConfig conf;
    LinkFunction link;
    std::mutex* mutex;

    struct PendingLink {
        u32 displacement;
        u64 target;
    };
    std::vector<PendingLink> pending_links;
    void EmitLink(std::initializer_list<u8> opcode, IR::LocationDescriptor target);
    void EmitLinkStubs();

    struct PendingHalt {
        std::shared_ptr<Xbyak::Label> label;
        u64 target;
    };
    std::vector<PendingHalt> pending_halts;
    /// Go to `target` unless a halt was requested.
    void EmitLinkUnlessHalted(IR::LocationDescriptor target);
    void EmitExit(A64EmitContext& ctx, IR::Inst* inst, u8 condition, u64 target, bool back);
    void EmitExitStores(const A64EmitContext::SideExit& exit, RegAlloc& reg_alloc);
    void EmitExitStore(A64EmitContext& ctx, IR::Inst* inst);
    template<size_t bitsize>
    void EmitExitIfZero(A64EmitContext& ctx, IR::Inst* inst);
    template<size_t bitsize>
    void EmitExitIfBit(A64EmitContext& ctx, IR::Inst* inst);

    void (*memory_read_128)();
    void (*memory_write_128)();
    void (*memory_exclusive_write_128)();
    void GenMemory128Accessors();

    std::map<std::tuple<bool, size_t, int, int>, void (*)()> read_fallbacks;
    std::map<std::tuple<bool, size_t, int, int>, void (*)()> write_fallbacks;
    std::map<std::tuple<bool, size_t, int, int>, void (*)()> exclusive_write_fallbacks;
    void GenFastmemFallbacks();

    const void* terminal_handler_rsb_miss = nullptr;
    const void* terminal_handler_dispatch_miss = nullptr;
    const void* terminal_handler_link = nullptr;
    void EmitLocationDescriptor();
    void EmitDispatch(bool in_prelude);
    void GenTerminalHandlers();

    // Microinstruction emitters
    void EmitPushRSB(EmitContext& ctx, IR::Inst* inst);
    void EmitFPCompare(A64EmitContext& ctx, IR::Inst* inst, bool single);
    void EmitFPCompare32(A64EmitContext& ctx, IR::Inst* inst) { EmitFPCompare(ctx, inst, true); }
    void EmitFPCompare64(A64EmitContext& ctx, IR::Inst* inst) { EmitFPCompare(ctx, inst, false); }
#define OPCODE(...)
#define A32OPC(...)
#define A64OPC(name, type, ...) void EmitA64##name(A64EmitContext& ctx, IR::Inst* inst);
#include "dynarmic/ir/opcodes.inc"
#undef OPCODE
#undef A32OPC
#undef A64OPC

    // Helpers
    std::string LocationDescriptorToFriendlyName(const IR::LocationDescriptor&) const override;

    // Fastmem information
    using DoNotFastmemMarker = std::tuple<IR::LocationDescriptor, unsigned>;
    struct FastmemPatchInfo {
        u64 resume_rip;
        u64 callback;
        DoNotFastmemMarker marker;
        bool recompile;
    };
    struct AccessRecorder {
        A64EmitX64& emitter;
        void emplace(u64 location, FastmemPatchInfo info);
    } fastmem_patch_info{*this};
    std::set<DoNotFastmemMarker> do_not_fastmem;
    std::optional<DoNotFastmemMarker> ShouldFastmem(A64EmitContext& ctx, IR::Inst* inst) const;
    FakeCall FastmemCallback(u64 rip);

    // Memory access helpers
    template<std::size_t bitsize>
    void EmitAtomicRMW(A64EmitContext& ctx, IR::Inst* inst);
    template<std::size_t bitsize>
    void EmitAtomicCAS(A64EmitContext& ctx, IR::Inst* inst);
    void EmitCheckMemoryAbort(A64EmitContext& ctx, IR::Inst* inst, Xbyak::Label* end = nullptr);
    template<std::size_t bitsize, auto callback>
    void EmitMemoryRead(A64EmitContext& ctx, IR::Inst* inst);
    template<std::size_t bitsize, auto callback>
    void EmitMemoryWrite(A64EmitContext& ctx, IR::Inst* inst);
    template<std::size_t bitsize, auto callback>
    void EmitExclusiveReadMemory(A64EmitContext& ctx, IR::Inst* inst);
    template<std::size_t bitsize, auto callback>
    void EmitExclusiveWriteMemory(A64EmitContext& ctx, IR::Inst* inst);
    template<std::size_t bitsize, auto callback>
    void EmitExclusiveReadMemoryInline(A64EmitContext& ctx, IR::Inst* inst);
    template<std::size_t bitsize, auto callback>
    void EmitExclusiveWriteMemoryInline(A64EmitContext& ctx, IR::Inst* inst);

    // Terminal instruction emitters
    void EmitTerminalImpl(IR::Term::Interpret terminal, IR::LocationDescriptor initial_location, bool is_single_step) override;
    void EmitTerminalImpl(IR::Term::ReturnToDispatch terminal, IR::LocationDescriptor initial_location, bool is_single_step) override;
    void EmitTerminalImpl(IR::Term::LinkBlock terminal, IR::LocationDescriptor initial_location, bool is_single_step) override;
    void EmitTerminalImpl(IR::Term::LinkBlockFast terminal, IR::LocationDescriptor initial_location, bool is_single_step) override;
    void EmitTerminalImpl(IR::Term::PopRSBHint terminal, IR::LocationDescriptor initial_location, bool is_single_step) override;
    void EmitTerminalImpl(IR::Term::FastDispatchHint terminal, IR::LocationDescriptor initial_location, bool is_single_step) override;
    void EmitTerminalImpl(IR::Term::If terminal, IR::LocationDescriptor initial_location, bool is_single_step) override;
    void EmitTerminalImpl(IR::Term::CheckBit terminal, IR::LocationDescriptor initial_location, bool is_single_step) override;
    void EmitTerminalImpl(IR::Term::CheckHalt terminal, IR::LocationDescriptor initial_location, bool is_single_step) override;

    // Patching
    void EmitPatchJg(const IR::LocationDescriptor& target_desc, CodePtr target_code_ptr = nullptr) override;
    void EmitPatchJz(const IR::LocationDescriptor& target_desc, CodePtr target_code_ptr = nullptr) override;
    void EmitPatchJmp(const IR::LocationDescriptor& target_desc, CodePtr target_code_ptr = nullptr) override;
    void EmitPatchMovRcx(CodePtr target_code_ptr = nullptr) override;
};

}  // namespace Dynarmic::Backend::X64
