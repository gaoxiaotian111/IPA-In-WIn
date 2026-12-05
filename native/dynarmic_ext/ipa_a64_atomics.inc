// ipa-runner: inline x64 code for the ARMv8.1 LSE atomics. Installed into
// dynarmic by scripts/patch_dynarmic.py and included at the end of
// a64_emit_x64_memory.cpp, inside namespace Dynarmic::Backend::X64.
//
// Every form is a single locked host instruction (or a locked cmpxchg loop) on
// guest memory, which has at least the ordering of the AL variants. A host
// fault re-runs the whole operation through the UserCallbacks, where the guest
// permission is checked and a genuine fault is reported.

namespace {

template<typename T>
T AtomicCallbackRead(A64::UserCallbacks& cb, u64 vaddr) {
    if constexpr (sizeof(T) == 1) return cb.MemoryRead8(vaddr);
    else if constexpr (sizeof(T) == 2) return cb.MemoryRead16(vaddr);
    else if constexpr (sizeof(T) == 4) return cb.MemoryRead32(vaddr);
    else return cb.MemoryRead64(vaddr);
}

template<typename T>
bool AtomicCallbackWrite(A64::UserCallbacks& cb, u64 vaddr, T value, T expected) {
    if constexpr (sizeof(T) == 1) return cb.MemoryWriteExclusive8(vaddr, value, expected);
    else if constexpr (sizeof(T) == 2) return cb.MemoryWriteExclusive16(vaddr, value, expected);
    else if constexpr (sizeof(T) == 4) return cb.MemoryWriteExclusive32(vaddr, value, expected);
    else return cb.MemoryWriteExclusive64(vaddr, value, expected);
}

template<typename T>
T AtomicApply(u8 op, T old, T operand) {
    using S = std::make_signed_t<T>;
    switch (op) {
    case IR::IpaAtomicAdd: return T(old + operand);
    case IR::IpaAtomicClr: return T(old & ~operand);
    case IR::IpaAtomicEor: return T(old ^ operand);
    case IR::IpaAtomicSet: return T(old | operand);
    case IR::IpaAtomicSMax: return S(old) > S(operand) ? old : operand;
    case IR::IpaAtomicSMin: return S(old) < S(operand) ? old : operand;
    case IR::IpaAtomicUMax: return old > operand ? old : operand;
    case IR::IpaAtomicUMin: return old < operand ? old : operand;
    default: return operand;  // SWP
    }
}

template<typename T, u8 op>
u64 AtomicRMWFallback(A64::UserCallbacks* cb, u64 vaddr, u64 operand, volatile u32* halt_reason) {
    for (;;) {
        const T old = AtomicCallbackRead<T>(*cb, vaddr);
        if (AtomicCallbackWrite<T>(*cb, vaddr, AtomicApply<T>(op, old, T(operand)), old)) return old;
        if (Atomic::Load(halt_reason) & static_cast<u32>(HaltReason::MemoryAbort)) return old;
    }
}

template<typename T>
u64 AtomicCASFallback(A64::UserCallbacks* cb, u64 vaddr, u64 desired, u64 expected) {
    // Bounded only so that a faulting access, which the callbacks have already
    // reported, can return to the halt check.
    for (int attempt = 0; attempt < 1000; ++attempt) {
        const T old = AtomicCallbackRead<T>(*cb, vaddr);
        if (old != T(expected)) return old;
        if (AtomicCallbackWrite<T>(*cb, vaddr, T(desired), T(expected))) return old;
    }
    return T(expected);
}

template<typename T>
using AtomicRMWFunction = u64 (*)(A64::UserCallbacks*, u64, u64, volatile u32*);

template<typename T>
AtomicRMWFunction<T> SelectAtomicRMWFallback(u8 op) {
    switch (op) {
    case IR::IpaAtomicAdd: return &AtomicRMWFallback<T, IR::IpaAtomicAdd>;
    case IR::IpaAtomicClr: return &AtomicRMWFallback<T, IR::IpaAtomicClr>;
    case IR::IpaAtomicEor: return &AtomicRMWFallback<T, IR::IpaAtomicEor>;
    case IR::IpaAtomicSet: return &AtomicRMWFallback<T, IR::IpaAtomicSet>;
    case IR::IpaAtomicSMax: return &AtomicRMWFallback<T, IR::IpaAtomicSMax>;
    case IR::IpaAtomicSMin: return &AtomicRMWFallback<T, IR::IpaAtomicSMin>;
    case IR::IpaAtomicUMax: return &AtomicRMWFallback<T, IR::IpaAtomicUMax>;
    case IR::IpaAtomicUMin: return &AtomicRMWFallback<T, IR::IpaAtomicUMin>;
    default: return &AtomicRMWFallback<T, IR::IpaAtomicSwp>;
    }
}

template<size_t bitsize>
Xbyak::Address AtomicAddress(BlockOfCode& code, const Xbyak::RegExp& address) {
    if constexpr (bitsize == 8) return code.byte[address];
    else if constexpr (bitsize == 16) return word[address];
    else if constexpr (bitsize == 32) return dword[address];
    else return qword[address];
}

template<size_t bitsize>
Xbyak::Reg AtomicReg(Xbyak::Reg64 reg) {
    if constexpr (bitsize == 8) return reg.cvt8();
    else if constexpr (bitsize == 16) return reg.cvt16();
    else if constexpr (bitsize == 32) return reg.cvt32();
    else return reg;
}

}  // anonymous namespace

template<size_t bitsize>
void A64EmitX64::EmitAtomicRMW(A64EmitContext& ctx, IR::Inst* inst) {
    using T = mcl::unsigned_integer_of_size<bitsize>;
    auto args = ctx.reg_alloc.GetArgumentInfo(inst);
    const u8 op = args[3].GetImmediateU8();
    const bool exchange = op == IR::IpaAtomicAdd || op == IR::IpaAtomicSwp;
    const auto marker = ShouldFastmem(ctx, inst);
    ASSERT_MSG(marker, "LSE atomics require fastmem");

    if (!exchange) ctx.reg_alloc.ScratchGpr(HostLoc::RAX);
    const Xbyak::Reg64 vaddr = ctx.reg_alloc.UseGpr(args[1]);
    const Xbyak::Reg64 operand = exchange ? ctx.reg_alloc.UseScratchGpr(args[2]) : ctx.reg_alloc.UseGpr(args[2]);
    const Xbyak::Reg64 next = exchange ? operand : ctx.reg_alloc.ScratchGpr();
    const Xbyak::Reg64 result = exchange ? operand : rax;

    SharedLabel abort = GenSharedLabel(), end = GenSharedLabel();
    bool require_abort_handling = false;
    const auto pointer = EmitFastmemVAddr(code, ctx, *abort, vaddr, require_abort_handling);
    const auto memory = AtomicAddress<bitsize>(code, pointer);

    std::array<const void*, 2> accesses{};
    if (exchange) {
        accesses[0] = code.getCurr();
        if (op == IR::IpaAtomicAdd) {
            code.lock();
            code.xadd(memory, AtomicReg<bitsize>(operand));
        } else {
            code.xchg(memory, AtomicReg<bitsize>(operand));
        }
    } else {
        Xbyak::Label retry;
        accesses[0] = EmitReadMemoryMov<bitsize>(code, rax.getIdx(), pointer, false);
        code.L(retry);
        switch (op) {
        case IR::IpaAtomicClr:
            code.mov(next, operand);
            code.not_(next);
            code.and_(next, rax);
            break;
        case IR::IpaAtomicEor:
            code.mov(next, rax);
            code.xor_(next, operand);
            break;
        case IR::IpaAtomicSet:
            code.mov(next, rax);
            code.or_(next, operand);
            break;
        default:
            code.mov(next, rax);
            code.cmp(AtomicReg<bitsize>(next), AtomicReg<bitsize>(operand));
            if (op == IR::IpaAtomicSMax) code.cmovl(next, operand);
            else if (op == IR::IpaAtomicSMin) code.cmovg(next, operand);
            else if (op == IR::IpaAtomicUMax) code.cmovb(next, operand);
            else code.cmova(next, operand);
            break;
        }
        accesses[1] = code.getCurr();
        code.lock();
        code.cmpxchg(memory, AtomicReg<bitsize>(next));
        code.jnz(retry);
    }
    code.L(*end);
    const u64 resume = mcl::bit_cast<u64>(code.getCurr());
    if constexpr (bitsize == 8) code.movzx(result.cvt32(), result.cvt8());
    else if constexpr (bitsize == 16) code.movzx(result.cvt32(), result.cvt16());

    const auto fallback = SelectAtomicRMWFallback<T>(op);
    ctx.deferred_emits.emplace_back([=, this] {
        Xbyak::Label thunk;
        code.L(*abort);
        code.call(thunk);
        code.jmp(*end, code.T_NEAR);
        code.L(thunk);
        const u64 thunk_address = mcl::bit_cast<u64>(code.getCurr());
        ABI_PushCallerSaveRegistersAndAdjustStackExcept(code, HostLocRegIdx(result.getIdx()));
        code.push(operand);
        code.push(vaddr);
        code.pop(code.ABI_PARAM2);
        code.pop(code.ABI_PARAM3);
        code.lea(code.ABI_PARAM4, ptr[r15 + offsetof(A64JitState, halt_reason)]);
        code.mov(code.ABI_PARAM1, qword[r15 + offsetof(A64JitState, callbacks)]);
        code.CallFunction(fallback);
        if (result.getIdx() != code.ABI_RETURN.getIdx()) code.mov(result, code.ABI_RETURN);
        ABI_PopCallerSaveRegistersAndAdjustStackExcept(code, HostLocRegIdx(result.getIdx()));
        code.ret();
        for (const void* access : accesses)
            if (access) fastmem_patch_info.emplace(mcl::bit_cast<u64>(access), FastmemPatchInfo{resume, thunk_address, *marker, false});
    });

    ctx.reg_alloc.DefineValue(inst, result);
    EmitCheckMemoryAbort(ctx, inst);
}

template<size_t bitsize>
void A64EmitX64::EmitAtomicCAS(A64EmitContext& ctx, IR::Inst* inst) {
    using T = mcl::unsigned_integer_of_size<bitsize>;
    auto args = ctx.reg_alloc.GetArgumentInfo(inst);
    const auto marker = ShouldFastmem(ctx, inst);
    ASSERT_MSG(marker, "LSE atomics require fastmem");

    ctx.reg_alloc.UseScratch(args[2], HostLoc::RAX);
    const Xbyak::Reg64 vaddr = ctx.reg_alloc.UseGpr(args[1]);
    const Xbyak::Reg64 desired = ctx.reg_alloc.UseGpr(args[3]);

    SharedLabel abort = GenSharedLabel(), end = GenSharedLabel();
    bool require_abort_handling = false;
    const auto pointer = EmitFastmemVAddr(code, ctx, *abort, vaddr, require_abort_handling);
    const void* access = code.getCurr();
    code.lock();
    code.cmpxchg(AtomicAddress<bitsize>(code, pointer), AtomicReg<bitsize>(desired));
    code.L(*end);
    const u64 resume = mcl::bit_cast<u64>(code.getCurr());
    if constexpr (bitsize == 8) code.movzx(eax, al);
    else if constexpr (bitsize == 16) code.movzx(eax, ax);
    else if constexpr (bitsize == 32) code.mov(eax, eax);

    ctx.deferred_emits.emplace_back([=, this] {
        Xbyak::Label thunk;
        code.L(*abort);
        code.call(thunk);
        code.jmp(*end, code.T_NEAR);
        code.L(thunk);
        const u64 thunk_address = mcl::bit_cast<u64>(code.getCurr());
        ABI_PushCallerSaveRegistersAndAdjustStackExcept(code, HostLoc::RAX);
        code.push(rax);
        code.push(desired);
        code.push(vaddr);
        code.pop(code.ABI_PARAM2);
        code.pop(code.ABI_PARAM3);
        code.pop(code.ABI_PARAM4);
        code.mov(code.ABI_PARAM1, qword[r15 + offsetof(A64JitState, callbacks)]);
        code.CallFunction(&AtomicCASFallback<T>);
        ABI_PopCallerSaveRegistersAndAdjustStackExcept(code, HostLoc::RAX);
        code.ret();
        fastmem_patch_info.emplace(mcl::bit_cast<u64>(access), FastmemPatchInfo{resume, thunk_address, *marker, false});
    });

    ctx.reg_alloc.DefineValue(inst, rax);
    EmitCheckMemoryAbort(ctx, inst);
}

void A64EmitX64::EmitA64AtomicRMW8(A64EmitContext& ctx, IR::Inst* inst) { EmitAtomicRMW<8>(ctx, inst); }
void A64EmitX64::EmitA64AtomicRMW16(A64EmitContext& ctx, IR::Inst* inst) { EmitAtomicRMW<16>(ctx, inst); }
void A64EmitX64::EmitA64AtomicRMW32(A64EmitContext& ctx, IR::Inst* inst) { EmitAtomicRMW<32>(ctx, inst); }
void A64EmitX64::EmitA64AtomicRMW64(A64EmitContext& ctx, IR::Inst* inst) { EmitAtomicRMW<64>(ctx, inst); }
void A64EmitX64::EmitA64AtomicCAS8(A64EmitContext& ctx, IR::Inst* inst) { EmitAtomicCAS<8>(ctx, inst); }
void A64EmitX64::EmitA64AtomicCAS16(A64EmitContext& ctx, IR::Inst* inst) { EmitAtomicCAS<16>(ctx, inst); }
void A64EmitX64::EmitA64AtomicCAS32(A64EmitContext& ctx, IR::Inst* inst) { EmitAtomicCAS<32>(ctx, inst); }
void A64EmitX64::EmitA64AtomicCAS64(A64EmitContext& ctx, IR::Inst* inst) { EmitAtomicCAS<64>(ctx, inst); }
