// ipa-runner shared code
/* This file is part of the dynarmic project.
 * Copyright (c) 2016 MerryMage
 * SPDX-License-Identifier: 0BSD
 */

#include "dynarmic/backend/x64/a64_emit_x64.h"

#include <fmt/format.h>
#include <fmt/ostream.h>
#include <mcl/assert.hpp>
#include <mcl/scope_exit.hpp>
#include <mcl/stdint.hpp>
#include <mcl/type_traits/integer_of_size.hpp>

#include "dynarmic/backend/x64/a64_jitstate.h"
#include "dynarmic/backend/x64/abi.h"
#include "dynarmic/backend/x64/block_of_code.h"
#include "dynarmic/backend/x64/devirtualize.h"
#include "dynarmic/backend/x64/emit_x64.h"
#include "dynarmic/backend/x64/nzcv_util.h"
#include "dynarmic/backend/x64/perf_map.h"
#include "dynarmic/backend/x64/stack_layout.h"
#include "dynarmic/frontend/A64/a64_location_descriptor.h"
#include "dynarmic/frontend/A64/a64_types.h"
#include "dynarmic/ir/basic_block.h"
#include "dynarmic/ir/cond.h"
#include "dynarmic/ir/microinstruction.h"
#include "dynarmic/ir/opcodes.h"

// TODO: Have ARM flags in host flags and not have them use up GPR registers unless necessary.
// TODO: Actually implement that proper instruction selector you've always wanted to sweetheart.

#include <atomic>
#include <cstring>
extern "C" std::atomic<void (*)(const void*, const void*, std::uint64_t)> ipa_block_hook;

namespace Dynarmic::Backend::X64 {

using namespace Xbyak::util;

A64EmitContext::A64EmitContext(const A64::UserConfig& conf, RegAlloc& reg_alloc, IR::Block& block)
        : EmitContext(reg_alloc, block), conf(conf) {}

A64::LocationDescriptor A64EmitContext::Location() const {
    return A64::LocationDescriptor{block.Location()};
}

bool A64EmitContext::IsSingleStep() const {
    return Location().SingleStepping();
}

FP::FPCR A64EmitContext::FPCR(bool fpcr_controlled) const {
    return fpcr_controlled ? Location().FPCR() : Location().FPCR().ASIMDStandardValue();
}

A64EmitX64::A64EmitX64(BlockOfCode& code, A64::UserConfig conf, LinkFunction link, std::mutex* mutex)
        : EmitX64(code), conf(conf), link(link), mutex(mutex) {
    ASSERT_MSG(code.HasHostFeature(HostFeature::SSE42), "SSE4.2 is required");
    blocks.reserve(1 << 19);
    accesses.reserve(1 << 21);
    link_sites.reserve(1 << 20);
    GenMemory128Accessors();
    GenFastmemFallbacks();
    GenTerminalHandlers();
    code.PreludeComplete();

    exception_handler.SetFastmemCallback([this](u64 rip_) {
        return FastmemCallback(rip_);
    });
}

A64EmitX64::~A64EmitX64() = default;

/// Instructions whose host code leaves the host flags alone.
static bool KeepsHostFlags(const IR::Inst& inst) {
    switch (inst.GetOpcode()) {
    case IR::Opcode::Void:
    case IR::Opcode::Identity:
    case IR::Opcode::A64GetW:
    case IR::Opcode::A64GetX:
    case IR::Opcode::A64GetS:
    case IR::Opcode::A64GetD:
    case IR::Opcode::A64GetQ:
    case IR::Opcode::A64GetSP:
    case IR::Opcode::A64SetW:
    case IR::Opcode::A64SetX:
    case IR::Opcode::A64SetS:
    case IR::Opcode::A64SetD:
    case IR::Opcode::A64SetQ:
    case IR::Opcode::A64SetSP:
    case IR::Opcode::A64SetNZCV:
    case IR::Opcode::A64ExitIf:
    case IR::Opcode::SelectIf32:
    case IR::Opcode::SelectIf64:
    case IR::Opcode::LeastSignificantWord:
    case IR::Opcode::ZeroExtendByteToWord:
    case IR::Opcode::ZeroExtendHalfToWord:
    case IR::Opcode::ZeroExtendByteToLong:
    case IR::Opcode::ZeroExtendHalfToLong:
    case IR::Opcode::ZeroExtendWordToLong:
        return true;
    default:
        return inst.IsSideExitStore();
    }
}

/// Finds the comparisons whose flags are used at once, by a branch or a select,
/// and never as a value.
static void FindFlagsOnly(IR::Block& block, EmitContext& ctx) {
    for (auto iter = block.begin(); iter != block.end(); ++iter) {
        if (iter->GetOpcode() != IR::Opcode::GetNZCVFromOp || !iter->HasUses()) continue;
        const IR::Inst* const nzcv = &*iter;
        size_t uses = 0;
        const auto is_value = [&](const IR::Inst& inst, size_t arg) {
            const IR::Value value = inst.GetArg(arg);
            return !value.IsImmediate() && value.GetInst() == nzcv;
        };
        for (auto next = std::next(iter); next != block.end() && KeepsHostFlags(*next); ++next) {
            switch (next->GetOpcode()) {
            case IR::Opcode::A64ExitIf: uses += is_value(*next, 1); break;
            case IR::Opcode::SelectIf32:
            case IR::Opcode::SelectIf64: uses += is_value(*next, 3); break;
            case IR::Opcode::A64ExitSetNZCV: uses += is_value(*next, 0); break;
            default: break;
            }
            // The flags of another comparison are loaded into the host flags.
            if ((next->GetOpcode() == IR::Opcode::A64ExitIf && !is_value(*next, 1))
                || ((next->GetOpcode() == IR::Opcode::SelectIf32 || next->GetOpcode() == IR::Opcode::SelectIf64) && !is_value(*next, 3))) break;
        }
        if (uses == nzcv->UseCount()) ctx.flags_only.insert(nzcv);
    }
}

// UCOMI sets ZF/PF/CF to 111 for unordered. In particular, x86 ZF
// alone cannot implement ARM EQ. Use the original emitter for those cases.
struct FPCondition {
    u8 code;
    bool reverse;
};

static std::optional<FPCondition> DirectFPCondition(IR::Cond cond) {
    using C = IR::Cond;
    switch (cond) {
    case C::GT: return FPCondition{7, false}; // above
    case C::GE: return FPCondition{3, false}; // above or equal
    case C::LT: return FPCondition{2, false}; // below, including unordered
    case C::LE: return FPCondition{6, false}; // below or equal
    case C::VS: return FPCondition{10, false}; // parity (unordered)
    case C::VC: return FPCondition{11, false};
    case C::MI: case C::CC: return FPCondition{7, true};
    case C::LS: return FPCondition{3, true};
    case C::HI: return FPCondition{2, true};
    case C::PL: case C::CS: return FPCondition{6, true};
    default: return std::nullopt;
    }
}

void A64EmitX64::EmitFPCompare(A64EmitContext& ctx, IR::Inst* inst, bool single) {
    auto next = std::next(IR::Block::iterator(inst));
    for (; next != ctx.block.end() && KeepsHostFlags(*next); ++next) {
        const auto op = next->GetOpcode();
        const bool branch = op == IR::Opcode::A64ExitIf;
        if (!branch && op != IR::Opcode::SelectIf32 && op != IR::Opcode::SelectIf64) continue;
        const auto value = next->GetArg(branch ? 1 : 3);
        const auto condition = DirectFPCondition(next->GetArg(0).GetCond());
        if (value.IsImmediate() || value.GetInst() != inst || !condition) break;

        auto args = ctx.reg_alloc.GetArgumentInfo(inst);
        const auto lhs = ctx.reg_alloc.UseXmm(args[condition->reverse ? 1 : 0]);
        const auto rhs = ctx.reg_alloc.UseXmm(args[condition->reverse ? 0 : 1]);
        const bool signal_qnan = args[2].GetImmediateU1();
        if (single) {
            if (signal_qnan) code.comiss(lhs, rhs); else code.ucomiss(lhs, rhs);
        } else {
            if (signal_qnan) code.comisd(lhs, rhs); else code.ucomisd(lhs, rhs);
        }
        ctx.flags = {inst, false, &*next, condition->code};
        if (inst->UseCount() > 1) {
            // Preserve EFLAGS for the branch while producing the ordinary
            // packed NZCV value for state stores or subsequent consumers.
            const auto packed = ctx.reg_alloc.ScratchGpr().cvt32();
            code.mov(packed, condition->reverse ? 0x8000 : 0x0100);
            code.cmovb(packed, code.Constants().GetConstant(dword, condition->reverse ? 0x0100 : 0x8000));
            code.cmove(packed, code.Constants().GetConstant(dword, 0x4100));
            code.cmovp(packed, code.Constants().GetConstant(dword, 0x0101));
            ctx.reg_alloc.DefineValue(inst, packed.cvt64());
        }
        return;
    }
    if (single) EmitX64::EmitFPCompare32(ctx, inst);
    else EmitX64::EmitFPCompare64(ctx, inst);
}

A64EmitX64::BlockDescriptor A64EmitX64::Emit(IR::Block& block) {
    if (conf.very_verbose_debugging_output) {
        std::puts(IR::DumpBlock(block).c_str());
    }

    code.EnableWriting();
    SCOPE_EXIT {
        code.DisableWriting();
    };

    const std::vector<HostLoc> gpr_order = [this] {
        std::vector<HostLoc> gprs{any_gpr};
        if (conf.page_table || (conf.fastmem_pointer && conf.silently_mirror_fastmem)) {
            gprs.erase(std::find(gprs.begin(), gprs.end(), HostLoc::R14));
        }
        if (conf.fastmem_pointer) {
            gprs.erase(std::find(gprs.begin(), gprs.end(), HostLoc::R13));
        }
        return gprs;
    }();

    RegAlloc reg_alloc{code, gpr_order, any_xmm};
    A64EmitContext ctx{conf, reg_alloc, block};

    // Start emitting.
    code.align();
    const u8* const entrypoint = code.getCurr();
    // One five-byte no-op: the jump that RedirectRetiredBlock puts here.
    for (u8 byte : {0x0F, 0x1F, 0x44, 0x00, 0x00}) code.db(byte);
    const u32 first_access = u32(accesses.size());
    pending_links.clear();
    pending_halts.clear();
    FindFlagsOnly(block, ctx);

    ASSERT(block.GetCondition() == IR::Cond::AL);

    for (auto iter = block.begin(); iter != block.end(); ++iter) {
        IR::Inst* inst = &*iter;
        if (!KeepsHostFlags(*inst) && ctx.flags.nzcv != inst) ctx.flags = {};
        reg_alloc.keep_flags = ctx.flags.nzcv != nullptr;

        // Call the relevant Emit* member function.
        switch (inst->GetOpcode()) {
#define OPCODE(name, type, ...)            \
    case IR::Opcode::name:                 \
        A64EmitX64::Emit##name(ctx, inst); \
        break;
#define A32OPC(...)
#define A64OPC(name, type, ...)               \
    case IR::Opcode::A64##name:               \
        A64EmitX64::EmitA64##name(ctx, inst); \
        break;
#include "dynarmic/ir/opcodes.inc"
#undef OPCODE
#undef A32OPC
#undef A64OPC

        default:
            ASSERT_MSG(false, "Invalid opcode: {}", inst->GetOpcode());
            break;
        }

        if (ctx.flags.fp_consumer == inst) ctx.flags = {};
        ctx.reg_alloc.EndOfAllocScope();

        if (conf.very_verbose_debugging_output) {
            EmitVerboseDebuggingOutput(reg_alloc);
        }
    }

    reg_alloc.AssertNoMoreUses();

    if (conf.enable_cycle_counting) {
        EmitAddCycles(block.CycleCount());
    }
    EmitX64::EmitTerminal(block.GetTerminal(), ctx.Location().SetSingleStepping(false), ctx.IsSingleStep());

    const size_t size = static_cast<size_t>(code.getCurr() - entrypoint);
    code.UseColdRegion(true);
    const u8* const cold = code.getCurr();
    for (auto& deferred_emit : ctx.deferred_emits) {
        deferred_emit();
    }
    for (const auto& halt : pending_halts) {
        code.L(*halt.label);
        code.mov(rax, A64::LocationDescriptor{IR::LocationDescriptor{halt.target}}.PC());
        code.mov(qword[r15 + offsetof(A64JitState, pc)], rax);
        code.ForceReturnFromRunCode();
    }
    EmitLinkStubs();
    const size_t cold_size = static_cast<size_t>(code.getCurr() - cold);

    const u32 offset = u32(entrypoint - code.getCode());
    blocks.push_back({block.Location().Value(), 0, offset, u32(size), 0, u32(cold - code.getCode()), u32(cold_size), first_access, u32(accesses.size()) - first_access, 0});
    if (const auto hook = ipa_block_hook.load(std::memory_order_relaxed)) {
        hook(entrypoint, entrypoint + size, block.Location().Value());
        if (cold_size) hook(cold, cold + cold_size, block.Location().Value());
    }
    code.UseColdRegion(false);
    return BlockDescriptor{entrypoint, size};
}

void A64EmitX64::AccessRecorder::emplace(u64 location, FastmemPatchInfo info) {
    const u64 base = mcl::bit_cast<u64>(emitter.code.getCode());
    emitter.accesses.push_back({u32(location - base), u32(info.resume_rip - base), u32(info.callback - base),
                                std::get<1>(info.marker), info.recompile});
}

/// `opcode` and a 32-bit displacement within eight aligned bytes, so that it can be
/// changed with a single store while other threads execute it.
void A64EmitX64::EmitLink(std::initializer_list<u8> opcode, IR::LocationDescriptor target) {
    const size_t offset = (mcl::bit_cast<u64>(code.getCurr()) + opcode.size()) & 7;
    if (offset > 4) code.nop(8 - offset);
    for (u8 byte : opcode) code.db(byte);
    pending_links.push_back({u32(code.getCurr() - code.getCode()), target.Value()});
    code.dd(0);
}

void A64EmitX64::EmitLinkUnlessHalted(IR::LocationDescriptor target) {
    pending_halts.push_back({std::make_shared<Xbyak::Label>(), target.Value()});
    code.cmp(dword[r15 + offsetof(A64JitState, halt_reason)], 0);
    EmitLink({0x0F, 0x84}, target);  // jz
    code.jmp(*pending_halts.back().label, code.T_NEAR);
}

static void EmitConditionalJump(BlockOfCode& code, u8 condition, Xbyak::Label& label, Xbyak::CodeGenerator::LabelType type) {
    switch (condition) {
    case 0x0: code.jo(label, type); break;
    case 0x1: code.jno(label, type); break;
    case 0x2: code.jc(label, type); break;
    case 0x3: code.jnc(label, type); break;
    case 0x4: code.jz(label, type); break;
    case 0x5: code.jnz(label, type); break;
    case 0x6: code.jna(label, type); break;
    case 0x7: code.ja(label, type); break;
    case 0x8: code.js(label, type); break;
    case 0x9: code.jns(label, type); break;
    case 0xA: code.jp(label, type); break;
    case 0xB: code.jnp(label, type); break;
    case 0xC: code.jl(label, type); break;
    case 0xD: code.jge(label, type); break;
    case 0xE: code.jle(label, type); break;
    case 0xF: code.jg(label, type); break;
    default: UNREACHABLE();
    }
}

void A64EmitX64::EmitExit(A64EmitContext& ctx, IR::Inst* inst, u8 condition, u64 target, bool back) {
    const auto next = std::next(IR::Block::iterator(inst));
    if (next != ctx.block.end() && next->IsSideExitStore()) {
        ctx.side_exit = std::make_shared<A64EmitContext::SideExit>();
        ctx.side_exit->target = target;
        ctx.side_exit->back = back;
        EmitConditionalJump(code, condition, ctx.side_exit->label, code.T_NEAR);
        ctx.deferred_emits.emplace_back([this, exit = ctx.side_exit, &reg_alloc = ctx.reg_alloc] {
            code.L(exit->label);
            EmitExitStores(*exit, reg_alloc);
            if (exit->back) {
                EmitLinkUnlessHalted(IR::LocationDescriptor{exit->target});
            } else {
                EmitLink({0xE9}, IR::LocationDescriptor{exit->target});
            }
        });
    } else if (back) {
        Xbyak::Label stay;
        EmitConditionalJump(code, condition ^ 1, stay, code.T_SHORT);
        EmitLinkUnlessHalted(IR::LocationDescriptor{target});
        code.L(stay);
    } else {
        EmitLink({0x0F, u8(0x80 | condition)}, IR::LocationDescriptor{target});
    }
}

void A64EmitX64::EmitExitStores(const A64EmitContext::SideExit& exit, RegAlloc& reg_alloc) {
    using Op = IR::Opcode;
    const auto is_vector = [](const auto& store) { return store.op == Op::A64ExitSetS || store.op == Op::A64ExitSetD || store.op == Op::A64ExitSetQ; };
    const auto address = [&](const auto& store) -> size_t {
        if (is_vector(store)) return offsetof(A64JitState, vec) + sizeof(u64) * 2 * store.index;
        if (store.op == Op::A64ExitSetSP) return offsetof(A64JitState, sp);
        if (store.op == Op::A64ExitSetNZCV) return offsetof(A64JitState, cpsr_nzcv);
        return offsetof(A64JitState, reg) + sizeof(u64) * store.index;
    };

    // Nothing up to the flags changes them, and a register is free once all
    // values in it are stored: whole registers, then parts of them.
    for (const auto& store : exit.stores) {
        if (store.immediate) {
            if (*store.immediate == u64(s64(s32(*store.immediate)))) {
                code.mov(qword[r15 + address(store)], *store.immediate);
            }
        } else if (store.op == Op::A64ExitSetX || store.op == Op::A64ExitSetSP) {
            if (HostLocIsGPR(store.location)) code.mov(qword[r15 + address(store)], HostLocToReg64(store.location));
            if (HostLocIsXMM(store.location)) code.movq(qword[r15 + address(store)], HostLocToXmm(store.location));
        } else if (store.op == Op::A64ExitSetNZCV) {
            if (HostLocIsGPR(store.location)) code.mov(dword[r15 + address(store)], HostLocToReg64(store.location).cvt32());
            if (HostLocIsXMM(store.location)) code.movd(dword[r15 + address(store)], HostLocToXmm(store.location));
        } else if (store.op == Op::A64ExitSetQ) {
            if (HostLocIsXMM(store.location)) code.movaps(xword[r15 + address(store)], HostLocToXmm(store.location));
        }
    }
    for (const auto& store : exit.stores) {
        if (store.immediate || HostLocIsSpill(store.location)) continue;
        if (store.op == Op::A64ExitSetW) {
            if (HostLocIsGPR(store.location)) {
                const Xbyak::Reg64 value = HostLocToReg64(store.location);
                code.mov(value.cvt32(), value.cvt32());
                code.mov(qword[r15 + address(store)], value);
            } else {
                code.pxor(xmm0, xmm0);
                code.movss(xmm0, HostLocToXmm(store.location));
                code.movq(qword[r15 + address(store)], xmm0);
            }
        } else if (store.op == Op::A64ExitSetD) {
            code.movq(xmm0, HostLocToXmm(store.location));
            code.movaps(xword[r15 + address(store)], xmm0);
        } else if (store.op == Op::A64ExitSetS) {
            code.pxor(xmm0, xmm0);
            code.movss(xmm0, HostLocToXmm(store.location));
            code.movaps(xword[r15 + address(store)], xmm0);
        }
    }
    if (exit.flags) {
        code.mov(eax, 0);
        if (exit.carry_inverted) code.cmc();
        code.lahf();
        code.seto(al);
        code.mov(dword[r15 + offsetof(A64JitState, cpsr_nzcv)], eax);
    }
    for (const auto& store : exit.stores) {
        if (store.immediate) {
            if (*store.immediate != u64(s64(s32(*store.immediate)))) {
                code.mov(rax, *store.immediate);
                code.mov(qword[r15 + address(store)], rax);
            }
        } else if (HostLocIsSpill(store.location)) {
            Xbyak::Address from = reg_alloc.SpillAddress(store.location);
            if (is_vector(store)) {
                if (store.op == Op::A64ExitSetQ) {
                    code.movaps(xmm0, from);
                } else {
                    from.setBit(store.op == Op::A64ExitSetD ? 64 : 32);
                    if (store.op == Op::A64ExitSetD) code.movq(xmm0, from);
                    else code.movss(xmm0, from);
                }
                code.movaps(xword[r15 + address(store)], xmm0);
            } else {
                const bool word = store.op == Op::A64ExitSetW || store.op == Op::A64ExitSetNZCV;
                from.setBit(word ? 32 : 64);
                if (word) code.mov(eax, from);
                else code.mov(rax, from);
                if (store.op == Op::A64ExitSetNZCV) code.mov(dword[r15 + address(store)], eax);
                else code.mov(qword[r15 + address(store)], rax);
            }
        }
    }
}

void A64EmitX64::EmitExitStore(A64EmitContext& ctx, IR::Inst* inst) {
    auto args = ctx.reg_alloc.GetArgumentInfo(inst);
    const size_t last = inst->NumArgs() - 1;
    size_t index = 0;
    if (last) {
        const IR::Value reg = inst->GetArg(0);
        index = reg.GetType() == IR::Type::A64Reg ? A64::RegNumber(reg.GetA64RegRef()) : A64::VecNumber(reg.GetA64VecRef());
    }
    const IR::Value value = inst->GetArg(last);
    auto& exit = *ctx.side_exit;
    if (value.IsImmediate()) {
        exit.stores.push_back({inst->GetOpcode(), index, value.GetImmediateAsU64(), {}});
    } else if (ctx.flags_only.count(value.GetInst())) {
        ASSERT(ctx.flags.nzcv == value.GetInst());
        exit.flags = true;
        exit.carry_inverted = ctx.flags.carry_inverted;
    } else {
        exit.stores.push_back({inst->GetOpcode(), index, std::nullopt, ctx.reg_alloc.LocationOf(value.GetInst())});
    }
}

void A64EmitX64::EmitA64ExitSetW(A64EmitContext& ctx, IR::Inst* inst) { EmitExitStore(ctx, inst); }
void A64EmitX64::EmitA64ExitSetX(A64EmitContext& ctx, IR::Inst* inst) { EmitExitStore(ctx, inst); }
void A64EmitX64::EmitA64ExitSetS(A64EmitContext& ctx, IR::Inst* inst) { EmitExitStore(ctx, inst); }
void A64EmitX64::EmitA64ExitSetD(A64EmitContext& ctx, IR::Inst* inst) { EmitExitStore(ctx, inst); }
void A64EmitX64::EmitA64ExitSetQ(A64EmitContext& ctx, IR::Inst* inst) { EmitExitStore(ctx, inst); }
void A64EmitX64::EmitA64ExitSetSP(A64EmitContext& ctx, IR::Inst* inst) { EmitExitStore(ctx, inst); }
void A64EmitX64::EmitA64ExitSetNZCV(A64EmitContext& ctx, IR::Inst* inst) { EmitExitStore(ctx, inst); }

void A64EmitX64::EmitA64ExitIfFlags(A64EmitContext& ctx, IR::Inst* inst) {
    auto args = ctx.reg_alloc.GetArgumentInfo(inst);
    const u8 condition = ctx.UseCondition(code, args[0].GetImmediateCond(), nullptr, args[0]);
    EmitExit(ctx, inst, condition, args[1].GetImmediateU64(), args[2].GetImmediateU8() & 2);
}

void A64EmitX64::EmitA64ExitIfHalted(A64EmitContext& ctx, IR::Inst* inst) {
    auto args = ctx.reg_alloc.GetArgumentInfo(inst);
    const auto pc = A64::LocationDescriptor{IR::LocationDescriptor{args[0].GetImmediateU64()}}.PC();
    auto exit = ctx.side_exit = std::make_shared<A64EmitContext::SideExit>();
    code.cmp(dword[r15 + offsetof(A64JitState, halt_reason)], 0);
    code.jne(exit->label, code.T_NEAR);
    ctx.deferred_emits.emplace_back([this, exit, pc, &reg_alloc = ctx.reg_alloc] {
        code.L(exit->label);
        EmitExitStores(*exit, reg_alloc);
        code.mov(rax, pc);
        code.mov(qword[r15 + offsetof(A64JitState, pc)], rax);
        code.jmp(code.GetForceReturnFromRunCodeAddress());
    });
}

void A64EmitX64::EmitA64ExitIf(A64EmitContext& ctx, IR::Inst* inst) {
    auto args = ctx.reg_alloc.GetArgumentInfo(inst);
    const u8 condition = ctx.UseCondition(code, args[0].GetImmediateCond(), inst->GetArg(1).GetInst(), args[1]);
    EmitExit(ctx, inst, condition, args[2].GetImmediateU64(), args[3].GetImmediateU8() & 2);
}

template<size_t bitsize>
void A64EmitX64::EmitExitIfZero(A64EmitContext& ctx, IR::Inst* inst) {
    auto args = ctx.reg_alloc.GetArgumentInfo(inst);
    const Xbyak::Reg value = ctx.reg_alloc.UseGpr(args[0]).changeBit(bitsize);
    const u8 mode = args[2].GetImmediateU8();
    code.test(value, value);
    EmitExit(ctx, inst, mode & 1 ? 0x5 : 0x4, args[1].GetImmediateU64(), mode & 2);
}

void A64EmitX64::EmitA64ExitIfZero32(A64EmitContext& ctx, IR::Inst* inst) { EmitExitIfZero<32>(ctx, inst); }
void A64EmitX64::EmitA64ExitIfZero64(A64EmitContext& ctx, IR::Inst* inst) { EmitExitIfZero<64>(ctx, inst); }

template<size_t bitsize>
void A64EmitX64::EmitExitIfBit(A64EmitContext& ctx, IR::Inst* inst) {
    auto args = ctx.reg_alloc.GetArgumentInfo(inst);
    const Xbyak::Reg64 value = ctx.reg_alloc.UseGpr(args[0]);
    const u8 bit = args[1].GetImmediateU8(), mode = args[3].GetImmediateU8();
    u8 condition;
    if (bit < 8) {
        code.test(value.cvt8(), u8(1 << bit));
        condition = 0x5;
    } else if (bit < 32) {
        code.test(value.cvt32(), u32(1) << bit);
        condition = 0x5;
    } else {
        code.bt(value, bit);
        condition = 0x2;
    }
    EmitExit(ctx, inst, mode & 1 ? condition ^ 1 : condition, args[2].GetImmediateU64(), mode & 2);
}

void A64EmitX64::EmitA64ExitIfBit32(A64EmitContext& ctx, IR::Inst* inst) { EmitExitIfBit<32>(ctx, inst); }
void A64EmitX64::EmitA64ExitIfBit64(A64EmitContext& ctx, IR::Inst* inst) { EmitExitIfBit<64>(ctx, inst); }

void A64EmitX64::EmitLinkStubs() {
    for (const auto& pending : pending_links) {
        const u32 stub = u32(code.getCurr() - code.getCode());
        code.mov(eax, u32(link_sites.size()));
        code.jmp(terminal_handler_link, code.T_NEAR);
        link_sites.push_back({pending.displacement, stub, pending.target});
        const CodePtr known = find_block ? find_block(IR::LocationDescriptor{pending.target}) : nullptr;
        const u8* const target = known ? static_cast<const u8*>(known) : code.getCode() + stub;
        const s32 displacement = static_cast<s32>(target - (code.getCode() + pending.displacement + 4));
        std::memcpy(const_cast<u8*>(code.getCode()) + pending.displacement, &displacement, 4);
    }
}

void A64EmitX64::RedirectRetiredBlock(const BlockRecord& block) {
    code.UseColdRegion(true);
    SCOPE_EXIT { code.UseColdRegion(false); };
    code.EnsureMemoryCommitted(64);
    const u8* const stub = code.getCurr();
    code.mov(rax, A64::LocationDescriptor{IR::LocationDescriptor{block.location}}.PC());
    code.mov(qword[r15 + offsetof(A64JitState, pc)], rax);
    code.jmp(code.GetReturnFromRunCodeAddress());
    // Entry points are 16-byte aligned: replace the no-op with one store.
    auto* const entry = reinterpret_cast<std::atomic<u64>*>(const_cast<u8*>(code.getCode()) + block.code);
    const u32 displacement = static_cast<u32>(stub - (reinterpret_cast<const u8*>(entry) + 5));
    const u64 rest = entry->load() & 0xFFFFFF0000000000ULL;
    entry->store(rest | (u64(displacement) << 8) | 0xE9);
}

void A64EmitX64::ClearCache() {
    ASSERT_FALSE("shared code is invalidated by address range");
}

// This calculation has to match up with A64::LocationDescriptor::UniqueHash.
// SetFpcr precomputes the FPCR portion for returns and indirect jumps.
void A64EmitX64::EmitLocationDescriptor() {
    code.mov(rbx, A64::LocationDescriptor::pc_mask);
    code.and_(rbx, qword[r15 + offsetof(A64JitState, pc)]);
    code.or_(rbx, qword[r15 + offsetof(A64JitState, dispatch_fpcr)]);
}

// Every indirect branch of the guest has its own copy, so that the host
// predicts each from its own history. rbx: location descriptor.
void A64EmitX64::EmitDispatch(bool in_prelude) {
    if (!conf.HasOptimization(OptimizationFlag::FastDispatch)) {
        code.jmp(code.GetReturnFromRunCodeAddress());
        return;
    }
    // Direct branches only look for a halt request on the way back.
    code.cmp(dword[r15 + offsetof(A64JitState, halt_reason)], 0);
    code.jne(code.GetForceReturnFromRunCodeAddress());
    code.mov(r12, qword[r15 + offsetof(A64JitState, dispatch_table)]);
    code.xor_(ebp, ebp);
    code.crc32(rbp, rbx);
    code.and_(ebp, u32(fast_dispatch_table_size - 1));
    code.shl(ebp, 4);
    code.add(rbp, r12);
    code.add(rbx, 1);
    // Entries are replaced as a whole by other threads: the location read
    // again after the pointer proves that both belong together.
    Xbyak::Label miss;
    const auto on_miss = [&] {
        if (in_prelude) code.jne(miss);
        else code.jne(terminal_handler_dispatch_miss);
    };
    code.cmp(rbx, qword[rbp + offsetof(FastDispatchEntry, location_descriptor)]);
    on_miss();
    code.mov(rax, qword[rbp + offsetof(FastDispatchEntry, code_ptr)]);
    code.cmp(rbx, qword[rbp + offsetof(FastDispatchEntry, location_descriptor)]);
    on_miss();
    code.jmp(rax);
    if (in_prelude) {
        code.L(miss);
        code.LookupBlock();
        code.jmp(rax);
    }
}

void A64EmitX64::GenTerminalHandlers() {
    code.align();
    terminal_handler_rsb_miss = code.getCurr<const void*>();
    EmitDispatch(true);

    if (conf.HasOptimization(OptimizationFlag::FastDispatch)) {
        code.align();
        terminal_handler_dispatch_miss = code.getCurr<const void*>();
        code.LookupBlock();
        code.jmp(rax);
    }

    // eax: index into link_sites. The link function stores the PC, and returns
    // the dispatcher's exit when a halt was requested.
    code.align();
    terminal_handler_link = code.getCurr<const void*>();
    code.mov(code.ABI_PARAM2.cvt32(), eax);
    code.mov(code.ABI_PARAM1, qword[r15 + offsetof(A64JitState, jit)]);
    code.CallFunction(link);
    code.jmp(rax);
}

void A64EmitX64::EmitPushRSB(EmitContext& ctx, IR::Inst* inst) {
    if (!conf.HasOptimization(OptimizationFlag::ReturnStackBuffer)) {
        return;
    }

    auto args = ctx.reg_alloc.GetArgumentInfo(inst);
    const IR::LocationDescriptor target{args[0].GetImmediateU64()};
    ctx.reg_alloc.ScratchGpr(HostLoc::RCX);
    const Xbyak::Reg64 descriptor = ctx.reg_alloc.ScratchGpr();
    const Xbyak::Reg64 index = ctx.reg_alloc.ScratchGpr();
    code.mov(index.cvt32(), dword[r15 + offsetof(A64JitState, rsb_ptr)]);
    code.mov(descriptor, target.Value());
    EmitLink({0x48, 0x8D, 0x0D}, target);  // lea rcx, [rip + displacement]
    code.mov(qword[r15 + index * 8 + offsetof(A64JitState, rsb_location_descriptors)], descriptor);
    code.mov(qword[r15 + index * 8 + offsetof(A64JitState, rsb_codeptrs)], rcx);
    code.add(index.cvt32(), 1);
    code.and_(index.cvt32(), u32(A64JitState::RSBPtrMask));
    code.mov(dword[r15 + offsetof(A64JitState, rsb_ptr)], index.cvt32());
}

void A64EmitX64::EmitA64SetCheckBit(A64EmitContext& ctx, IR::Inst* inst) {
    auto args = ctx.reg_alloc.GetArgumentInfo(inst);
    const Xbyak::Reg8 to_store = ctx.reg_alloc.UseGpr(args[0]).cvt8();
    code.mov(code.byte[rsp + ABI_SHADOW_SPACE + offsetof(StackLayout, check_bit)], to_store);
}

void A64EmitX64::EmitA64GetCFlag(A64EmitContext& ctx, IR::Inst* inst) {
    const Xbyak::Reg32 result = ctx.reg_alloc.ScratchGpr().cvt32();
    code.mov(result, dword[r15 + offsetof(A64JitState, cpsr_nzcv)]);
    code.shr(result, NZCV::x64_c_flag_bit);
    code.and_(result, 1);
    ctx.reg_alloc.DefineValue(inst, result);
}

void A64EmitX64::EmitA64GetNZCVRaw(A64EmitContext& ctx, IR::Inst* inst) {
    const Xbyak::Reg32 nzcv_raw = ctx.reg_alloc.ScratchGpr().cvt32();

    code.mov(nzcv_raw, dword[r15 + offsetof(A64JitState, cpsr_nzcv)]);

    if (code.HasHostFeature(HostFeature::FastBMI2)) {
        const Xbyak::Reg32 tmp = ctx.reg_alloc.ScratchGpr().cvt32();
        code.mov(tmp, NZCV::x64_mask);
        code.pext(nzcv_raw, nzcv_raw, tmp);
        code.shl(nzcv_raw, 28);
    } else {
        code.and_(nzcv_raw, NZCV::x64_mask);
        code.imul(nzcv_raw, nzcv_raw, NZCV::from_x64_multiplier);
        code.and_(nzcv_raw, NZCV::arm_mask);
    }

    ctx.reg_alloc.DefineValue(inst, nzcv_raw);
}

void A64EmitX64::EmitA64SetNZCVRaw(A64EmitContext& ctx, IR::Inst* inst) {
    auto args = ctx.reg_alloc.GetArgumentInfo(inst);
    const Xbyak::Reg32 nzcv_raw = ctx.reg_alloc.UseScratchGpr(args[0]).cvt32();

    code.shr(nzcv_raw, 28);
    if (code.HasHostFeature(HostFeature::FastBMI2)) {
        const Xbyak::Reg32 tmp = ctx.reg_alloc.ScratchGpr().cvt32();
        code.mov(tmp, NZCV::x64_mask);
        code.pdep(nzcv_raw, nzcv_raw, tmp);
    } else {
        code.imul(nzcv_raw, nzcv_raw, NZCV::to_x64_multiplier);
        code.and_(nzcv_raw, NZCV::x64_mask);
    }
    code.mov(dword[r15 + offsetof(A64JitState, cpsr_nzcv)], nzcv_raw);
}

void A64EmitX64::EmitA64SetNZCV(A64EmitContext& ctx, IR::Inst* inst) {
    auto args = ctx.reg_alloc.GetArgumentInfo(inst);
    const Xbyak::Reg32 to_store = ctx.reg_alloc.UseGpr(args[0]).cvt32();
    code.mov(dword[r15 + offsetof(A64JitState, cpsr_nzcv)], to_store);
}

void A64EmitX64::EmitA64GetW(A64EmitContext& ctx, IR::Inst* inst) {
    const A64::Reg reg = inst->GetArg(0).GetA64RegRef();
    const Xbyak::Reg32 result = ctx.reg_alloc.ScratchGpr().cvt32();

    code.mov(result, dword[r15 + offsetof(A64JitState, reg) + sizeof(u64) * static_cast<size_t>(reg)]);
    ctx.reg_alloc.DefineValue(inst, result);
}

void A64EmitX64::EmitA64GetX(A64EmitContext& ctx, IR::Inst* inst) {
    const A64::Reg reg = inst->GetArg(0).GetA64RegRef();
    const Xbyak::Reg64 result = ctx.reg_alloc.ScratchGpr();

    code.mov(result, qword[r15 + offsetof(A64JitState, reg) + sizeof(u64) * static_cast<size_t>(reg)]);
    ctx.reg_alloc.DefineValue(inst, result);
}

void A64EmitX64::EmitA64GetS(A64EmitContext& ctx, IR::Inst* inst) {
    const A64::Vec vec = inst->GetArg(0).GetA64VecRef();
    const auto addr = qword[r15 + offsetof(A64JitState, vec) + sizeof(u64) * 2 * static_cast<size_t>(vec)];

    const Xbyak::Xmm result = ctx.reg_alloc.ScratchXmm();
    code.movd(result, addr);
    ctx.reg_alloc.DefineValue(inst, result);
}

void A64EmitX64::EmitA64GetD(A64EmitContext& ctx, IR::Inst* inst) {
    const A64::Vec vec = inst->GetArg(0).GetA64VecRef();
    const auto addr = qword[r15 + offsetof(A64JitState, vec) + sizeof(u64) * 2 * static_cast<size_t>(vec)];

    const Xbyak::Xmm result = ctx.reg_alloc.ScratchXmm();
    code.movq(result, addr);
    ctx.reg_alloc.DefineValue(inst, result);
}

void A64EmitX64::EmitA64GetQ(A64EmitContext& ctx, IR::Inst* inst) {
    const A64::Vec vec = inst->GetArg(0).GetA64VecRef();
    const auto addr = xword[r15 + offsetof(A64JitState, vec) + sizeof(u64) * 2 * static_cast<size_t>(vec)];

    const Xbyak::Xmm result = ctx.reg_alloc.ScratchXmm();
    code.movaps(result, addr);
    ctx.reg_alloc.DefineValue(inst, result);
}

void A64EmitX64::EmitA64GetSP(A64EmitContext& ctx, IR::Inst* inst) {
    const Xbyak::Reg64 result = ctx.reg_alloc.ScratchGpr();
    code.mov(result, qword[r15 + offsetof(A64JitState, sp)]);
    ctx.reg_alloc.DefineValue(inst, result);
}

void A64EmitX64::EmitA64GetFPCR(A64EmitContext& ctx, IR::Inst* inst) {
    const Xbyak::Reg32 result = ctx.reg_alloc.ScratchGpr().cvt32();
    code.mov(result, dword[r15 + offsetof(A64JitState, fpcr)]);
    ctx.reg_alloc.DefineValue(inst, result);
}

static u32 GetFPSRImpl(A64JitState* jit_state) {
    return jit_state->GetFpsr();
}

void A64EmitX64::EmitA64GetFPSR(A64EmitContext& ctx, IR::Inst* inst) {
    ctx.reg_alloc.HostCall(inst);
    code.mov(code.ABI_PARAM1, code.r15);
    code.stmxcsr(code.dword[code.r15 + offsetof(A64JitState, guest_MXCSR)]);
    code.CallFunction(GetFPSRImpl);
}

void A64EmitX64::EmitA64SetW(A64EmitContext& ctx, IR::Inst* inst) {
    auto args = ctx.reg_alloc.GetArgumentInfo(inst);
    const A64::Reg reg = inst->GetArg(0).GetA64RegRef();
    const auto addr = qword[r15 + offsetof(A64JitState, reg) + sizeof(u64) * static_cast<size_t>(reg)];
    if (args[1].FitsInImmediateS32()) {
        code.mov(addr, args[1].GetImmediateS32());
    } else {
        // TODO: zext tracking, xmm variant
        const Xbyak::Reg64 to_store = ctx.reg_alloc.UseScratchGpr(args[1]);
        code.mov(to_store.cvt32(), to_store.cvt32());
        code.mov(addr, to_store);
    }
}

void A64EmitX64::EmitA64SetX(A64EmitContext& ctx, IR::Inst* inst) {
    auto args = ctx.reg_alloc.GetArgumentInfo(inst);
    const A64::Reg reg = inst->GetArg(0).GetA64RegRef();
    const auto addr = qword[r15 + offsetof(A64JitState, reg) + sizeof(u64) * static_cast<size_t>(reg)];
    if (args[1].FitsInImmediateS32()) {
        code.mov(addr, args[1].GetImmediateS32());
    } else if (args[1].IsInXmm()) {
        const Xbyak::Xmm to_store = ctx.reg_alloc.UseXmm(args[1]);
        code.movq(addr, to_store);
    } else {
        const Xbyak::Reg64 to_store = ctx.reg_alloc.UseGpr(args[1]);
        code.mov(addr, to_store);
    }
}

void A64EmitX64::EmitA64SetS(A64EmitContext& ctx, IR::Inst* inst) {
    auto args = ctx.reg_alloc.GetArgumentInfo(inst);
    const A64::Vec vec = inst->GetArg(0).GetA64VecRef();
    const auto addr = xword[r15 + offsetof(A64JitState, vec) + sizeof(u64) * 2 * static_cast<size_t>(vec)];

    const Xbyak::Xmm to_store = ctx.reg_alloc.UseXmm(args[1]);
    const Xbyak::Xmm tmp = ctx.reg_alloc.ScratchXmm();
    // TODO: Optimize
    code.pxor(tmp, tmp);
    code.movss(tmp, to_store);
    code.movaps(addr, tmp);
}

void A64EmitX64::EmitA64SetD(A64EmitContext& ctx, IR::Inst* inst) {
    auto args = ctx.reg_alloc.GetArgumentInfo(inst);
    const A64::Vec vec = inst->GetArg(0).GetA64VecRef();
    const auto addr = xword[r15 + offsetof(A64JitState, vec) + sizeof(u64) * 2 * static_cast<size_t>(vec)];

    const Xbyak::Xmm to_store = ctx.reg_alloc.UseScratchXmm(args[1]);
    code.movq(to_store, to_store);  // TODO: Remove when able
    code.movaps(addr, to_store);
}

void A64EmitX64::EmitA64SetQ(A64EmitContext& ctx, IR::Inst* inst) {
    auto args = ctx.reg_alloc.GetArgumentInfo(inst);
    const A64::Vec vec = inst->GetArg(0).GetA64VecRef();
    const auto addr = xword[r15 + offsetof(A64JitState, vec) + sizeof(u64) * 2 * static_cast<size_t>(vec)];

    const Xbyak::Xmm to_store = ctx.reg_alloc.UseXmm(args[1]);
    code.movaps(addr, to_store);
}

void A64EmitX64::EmitA64SetSP(A64EmitContext& ctx, IR::Inst* inst) {
    auto args = ctx.reg_alloc.GetArgumentInfo(inst);
    const auto addr = qword[r15 + offsetof(A64JitState, sp)];
    if (args[0].FitsInImmediateS32()) {
        code.mov(addr, args[0].GetImmediateS32());
    } else if (args[0].IsInXmm()) {
        const Xbyak::Xmm to_store = ctx.reg_alloc.UseXmm(args[0]);
        code.movq(addr, to_store);
    } else {
        const Xbyak::Reg64 to_store = ctx.reg_alloc.UseGpr(args[0]);
        code.mov(addr, to_store);
    }
}

static void SetFPCRImpl(A64JitState* jit_state, u32 value) {
    jit_state->SetFpcr(value);
}

void A64EmitX64::EmitA64SetFPCR(A64EmitContext& ctx, IR::Inst* inst) {
    auto args = ctx.reg_alloc.GetArgumentInfo(inst);
    ctx.reg_alloc.HostCall(nullptr, {}, args[0]);
    code.mov(code.ABI_PARAM1, code.r15);
    code.CallFunction(SetFPCRImpl);
    code.ldmxcsr(code.dword[code.r15 + offsetof(A64JitState, guest_MXCSR)]);
}

static void SetFPSRImpl(A64JitState* jit_state, u32 value) {
    jit_state->SetFpsr(value);
}

void A64EmitX64::EmitA64SetFPSR(A64EmitContext& ctx, IR::Inst* inst) {
    auto args = ctx.reg_alloc.GetArgumentInfo(inst);
    ctx.reg_alloc.HostCall(nullptr, {}, args[0]);
    code.mov(code.ABI_PARAM1, code.r15);
    code.CallFunction(SetFPSRImpl);
    code.ldmxcsr(code.dword[code.r15 + offsetof(A64JitState, guest_MXCSR)]);
}

void A64EmitX64::EmitA64SetPC(A64EmitContext& ctx, IR::Inst* inst) {
    auto args = ctx.reg_alloc.GetArgumentInfo(inst);
    const auto addr = qword[r15 + offsetof(A64JitState, pc)];
    if (args[0].FitsInImmediateS32()) {
        code.mov(addr, args[0].GetImmediateS32());
    } else if (args[0].IsInXmm()) {
        const Xbyak::Xmm to_store = ctx.reg_alloc.UseXmm(args[0]);
        code.movq(addr, to_store);
    } else {
        const Xbyak::Reg64 to_store = ctx.reg_alloc.UseGpr(args[0]);
        code.mov(addr, to_store);
    }
}

void A64EmitX64::EmitA64CallSupervisor(A64EmitContext& ctx, IR::Inst* inst) {
    ctx.reg_alloc.HostCall(nullptr);
    auto args = ctx.reg_alloc.GetArgumentInfo(inst);
    ASSERT(args[0].IsImmediate());
    const u32 imm = args[0].GetImmediateU32();
    Devirtualize<&A64::UserCallbacks::CallSVC>(conf.callbacks).EmitCall(code, [&](RegList param) {
        code.mov(param[0], imm);
    });
    // The kernel would have to execute ERET to get here, which would clear exclusive state.
    code.mov(code.byte[r15 + offsetof(A64JitState, exclusive_state)], u8(0));
}

void A64EmitX64::EmitA64ExceptionRaised(A64EmitContext& ctx, IR::Inst* inst) {
    ctx.reg_alloc.HostCall(nullptr);
    auto args = ctx.reg_alloc.GetArgumentInfo(inst);
    ASSERT(args[0].IsImmediate() && args[1].IsImmediate());
    const u64 pc = args[0].GetImmediateU64();
    const u64 exception = args[1].GetImmediateU64();
    Devirtualize<&A64::UserCallbacks::ExceptionRaised>(conf.callbacks).EmitCall(code, [&](RegList param) {
        code.mov(param[0], pc);
        code.mov(param[1], exception);
    });
}

void A64EmitX64::EmitA64DataCacheOperationRaised(A64EmitContext& ctx, IR::Inst* inst) {
    auto args = ctx.reg_alloc.GetArgumentInfo(inst);
    ctx.reg_alloc.HostCall(nullptr, {}, args[1], args[2]);
    Devirtualize<&A64::UserCallbacks::DataCacheOperationRaised>(conf.callbacks).EmitCall(code);
}

void A64EmitX64::EmitA64InstructionCacheOperationRaised(A64EmitContext& ctx, IR::Inst* inst) {
    auto args = ctx.reg_alloc.GetArgumentInfo(inst);
    ctx.reg_alloc.HostCall(nullptr, {}, args[0], args[1]);
    Devirtualize<&A64::UserCallbacks::InstructionCacheOperationRaised>(conf.callbacks).EmitCall(code);
}

void A64EmitX64::EmitA64DataSynchronizationBarrier(A64EmitContext&, IR::Inst*) {
    code.mfence();
    code.lfence();
}

void A64EmitX64::EmitA64DataMemoryBarrier(A64EmitContext&, IR::Inst*) {
    code.mfence();
}

void A64EmitX64::EmitA64InstructionSynchronizationBarrier(A64EmitContext& ctx, IR::Inst*) {
    if (!conf.hook_isb) {
        return;
    }

    ctx.reg_alloc.HostCall(nullptr);
    Devirtualize<&A64::UserCallbacks::InstructionSynchronizationBarrierRaised>(conf.callbacks).EmitCall(code);
}

void A64EmitX64::EmitA64GetCNTFRQ(A64EmitContext& ctx, IR::Inst* inst) {
    const Xbyak::Reg32 result = ctx.reg_alloc.ScratchGpr().cvt32();
    code.mov(result, conf.cntfrq_el0);
    ctx.reg_alloc.DefineValue(inst, result);
}

void A64EmitX64::EmitA64GetCNTPCT(A64EmitContext& ctx, IR::Inst* inst) {
    ctx.reg_alloc.HostCall(inst);
    if (!conf.wall_clock_cntpct) {
        code.UpdateTicks();
    }
    Devirtualize<&A64::UserCallbacks::GetCNTPCT>(conf.callbacks).EmitCall(code);
}

void A64EmitX64::EmitA64GetCTR(A64EmitContext& ctx, IR::Inst* inst) {
    const Xbyak::Reg32 result = ctx.reg_alloc.ScratchGpr().cvt32();
    code.mov(result, conf.ctr_el0);
    ctx.reg_alloc.DefineValue(inst, result);
}

void A64EmitX64::EmitA64GetDCZID(A64EmitContext& ctx, IR::Inst* inst) {
    const Xbyak::Reg32 result = ctx.reg_alloc.ScratchGpr().cvt32();
    code.mov(result, conf.dczid_el0);
    ctx.reg_alloc.DefineValue(inst, result);
}

void A64EmitX64::EmitA64GetTPIDR(A64EmitContext& ctx, IR::Inst* inst) {
    const Xbyak::Reg64 result = ctx.reg_alloc.ScratchGpr();
    if (conf.tpidr_el0) {
        code.mov(result, qword[r15 + offsetof(A64JitState, tpidr)]);
        code.mov(result, qword[result]);
    } else {
        code.xor_(result.cvt32(), result.cvt32());
    }
    ctx.reg_alloc.DefineValue(inst, result);
}

void A64EmitX64::EmitA64GetTPIDRRO(A64EmitContext& ctx, IR::Inst* inst) {
    const Xbyak::Reg64 result = ctx.reg_alloc.ScratchGpr();
    if (conf.tpidrro_el0) {
        code.mov(result, qword[r15 + offsetof(A64JitState, tpidrro)]);
        code.mov(result, qword[result]);
    } else {
        code.xor_(result.cvt32(), result.cvt32());
    }
    ctx.reg_alloc.DefineValue(inst, result);
}

void A64EmitX64::EmitA64SetTPIDR(A64EmitContext& ctx, IR::Inst* inst) {
    auto args = ctx.reg_alloc.GetArgumentInfo(inst);
    const Xbyak::Reg64 value = ctx.reg_alloc.UseGpr(args[0]);
    const Xbyak::Reg64 addr = ctx.reg_alloc.ScratchGpr();
    if (conf.tpidr_el0) {
        code.mov(addr, qword[r15 + offsetof(A64JitState, tpidr)]);
        code.mov(qword[addr], value);
    }
}

std::string A64EmitX64::LocationDescriptorToFriendlyName(const IR::LocationDescriptor& ir_descriptor) const {
    const A64::LocationDescriptor descriptor{ir_descriptor};
    return fmt::format("a64_{:016X}_fpcr{:08X}",
                       descriptor.PC(),
                       descriptor.FPCR().Value());
}

void A64EmitX64::EmitTerminalImpl(IR::Term::Interpret terminal, IR::LocationDescriptor, bool) {
    code.SwitchMxcsrOnExit();
    Devirtualize<&A64::UserCallbacks::InterpreterFallback>(conf.callbacks).EmitCall(code, [&](RegList param) {
        code.mov(param[0], A64::LocationDescriptor{terminal.next}.PC());
        code.mov(qword[r15 + offsetof(A64JitState, pc)], param[0]);
        code.mov(param[1].cvt32(), terminal.num_instructions);
    });
    code.ReturnFromRunCode(true);  // TODO: Check cycles
}

void A64EmitX64::EmitTerminalImpl(IR::Term::ReturnToDispatch, IR::LocationDescriptor, bool) {
    code.ReturnFromRunCode();
}

void A64EmitX64::EmitTerminalImpl(IR::Term::LinkBlock terminal, IR::LocationDescriptor, bool is_single_step) {
    if (!conf.HasOptimization(OptimizationFlag::BlockLinking) || is_single_step) {
        code.mov(rax, A64::LocationDescriptor{terminal.next}.PC());
        code.mov(qword[r15 + offsetof(A64JitState, pc)], rax);
        code.ReturnFromRunCode();
        return;
    }

    ASSERT(!conf.enable_cycle_counting);
    EmitLinkUnlessHalted(terminal.next);
}

void A64EmitX64::EmitTerminalImpl(IR::Term::LinkBlockFast terminal, IR::LocationDescriptor, bool is_single_step) {
    if (!conf.HasOptimization(OptimizationFlag::BlockLinking) || is_single_step) {
        code.mov(rax, A64::LocationDescriptor{terminal.next}.PC());
        code.mov(qword[r15 + offsetof(A64JitState, pc)], rax);
        code.ReturnFromRunCode();
        return;
    }

    EmitLink({0xE9}, terminal.next);  // jmp
}

void A64EmitX64::EmitTerminalImpl(IR::Term::PopRSBHint, IR::LocationDescriptor, bool is_single_step) {
    if (!conf.HasOptimization(OptimizationFlag::ReturnStackBuffer) || is_single_step) {
        code.ReturnFromRunCode();
        return;
    }

    EmitLocationDescriptor();
    code.mov(eax, dword[r15 + offsetof(A64JitState, rsb_ptr)]);
    code.sub(eax, 1);
    code.and_(eax, u32(A64JitState::RSBPtrMask));
    code.mov(dword[r15 + offsetof(A64JitState, rsb_ptr)], eax);
    code.cmp(rbx, qword[r15 + offsetof(A64JitState, rsb_location_descriptors) + rax * sizeof(u64)]);
    code.jne(terminal_handler_rsb_miss);
    code.jmp(qword[r15 + offsetof(A64JitState, rsb_codeptrs) + rax * sizeof(u64)]);
}

void A64EmitX64::EmitTerminalImpl(IR::Term::FastDispatchHint, IR::LocationDescriptor, bool is_single_step) {
    if (!conf.HasOptimization(OptimizationFlag::FastDispatch) || is_single_step) {
        code.ReturnFromRunCode();
        return;
    }

    EmitLocationDescriptor();
    EmitDispatch(false);
}

void A64EmitX64::EmitTerminalImpl(IR::Term::If terminal, IR::LocationDescriptor initial_location, bool is_single_step) {
    switch (terminal.if_) {
    case IR::Cond::AL:
    case IR::Cond::NV:
        EmitTerminal(terminal.then_, initial_location, is_single_step);
        break;
    default:
        Xbyak::Label pass = EmitCond(terminal.if_);
        EmitTerminal(terminal.else_, initial_location, is_single_step);
        code.L(pass);
        EmitTerminal(terminal.then_, initial_location, is_single_step);
        break;
    }
}

void A64EmitX64::EmitTerminalImpl(IR::Term::CheckBit terminal, IR::LocationDescriptor initial_location, bool is_single_step) {
    Xbyak::Label fail;
    code.cmp(code.byte[rsp + ABI_SHADOW_SPACE + offsetof(StackLayout, check_bit)], u8(0));
    code.jz(fail);
    EmitTerminal(terminal.then_, initial_location, is_single_step);
    code.L(fail);
    EmitTerminal(terminal.else_, initial_location, is_single_step);
}

void A64EmitX64::EmitTerminalImpl(IR::Term::CheckHalt terminal, IR::LocationDescriptor initial_location, bool is_single_step) {
    code.cmp(dword[r15 + offsetof(A64JitState, halt_reason)], 0);
    code.jne(code.GetForceReturnFromRunCodeAddress());
    EmitTerminal(terminal.else_, initial_location, is_single_step);
}

void A64EmitX64::EmitPatchJg(const IR::LocationDescriptor&, CodePtr) { ASSERT_FALSE("see EmitLink"); }
void A64EmitX64::EmitPatchJz(const IR::LocationDescriptor&, CodePtr) { ASSERT_FALSE("see EmitLink"); }
void A64EmitX64::EmitPatchJmp(const IR::LocationDescriptor&, CodePtr) { ASSERT_FALSE("see EmitLink"); }
void A64EmitX64::EmitPatchMovRcx(CodePtr) { ASSERT_FALSE("see EmitLink"); }

}  // namespace Dynarmic::Backend::X64
