// ipa-runner extensions to the dynarmic A64 frontend (dynarmic a41c380).
// Installed into dynarmic by scripts/patch_dynarmic.py; the decoder entries
// for these instructions are commented out upstream.
//
// Pointer authentication (ARMv8.3) runs with PAC disabled: PAC* and AUT*
// leave the value unchanged and the authenticated branches/loads behave like
// their plain forms. The loader writes every authenticated pointer of the
// shared cache unsigned, so signing and authenticating stay consistent.
//
// LSE atomics (ARMv8.1) become inline locked host instructions on guest memory
// (ipa_a64_atomics.inc), atomic with respect to other guest threads and to
// LDXR/STXR (fastmem cmpxchg). The 128-bit CASP exits the JIT with
// CallSupervisor(kHostAtomicSvc); the host re-reads the instruction at PC-4.
#include "dynarmic/frontend/A64/translate/impl/impl.h"
#include "dynarmic/ir/opcodes.h"

namespace Dynarmic::A64 {

namespace {

constexpr u32 kHostAtomicSvc = 0x10000;  // outside the 16-bit SVC immediate range

bool HostAtomic(TranslatorVisitor& v) {
    v.ir.SetPC(v.ir.Imm64(v.ir.current_location->PC() + 4));
    v.ir.CallSupervisor(kHostAtomicSvc);
    v.ir.SetTerm(IR::Term::CheckHalt{IR::Term::ReturnToDispatch{}});
    return false;
}

}  // namespace

// Arm ARM FCMP/FCMPE (scalar), FPCompare and FPUnpack. Build operands for
// Dynarmic's FPCompare32 without quieting an sNaN during FP conversion.
// Only order, equality and NaN class matter here. Extending the exponent
// from E to (E << 3) | 7 keeps finite magnitudes ordered, maps 31 to 255
// and lets half subnormals compare as ordinary numbers even with FPCR.FZ.
// The quiet/signaling payload bit retains its position below the exponent.
IR::U32 IPAHalfComparisonOperand(TranslatorVisitor& v, Vec reg) {
    auto& ir = v.ir;
    const auto bits = ir.ZeroExtendHalfToWord(v.V_scalar(16, reg));
    const auto sign_exponent = ir.LogicalShiftLeft(ir.And(bits, ir.Imm32(0xfc00)), ir.Imm8(16));
    const auto fraction = ir.LogicalShiftLeft(ir.And(bits, ir.Imm32(0x03ff)), ir.Imm8(13));
    const auto encoded = ir.Or(ir.Or(sign_exponent, ir.Imm32(7u << 23)), fraction);
    // Both signed zeros compare equal. FPUnpack also treats half subnormals
    // as zero when FZ16 is set, without an input denormal exception.
    const auto magnitude = ir.And(bits, ir.Imm32(ir.current_location->FPCR().FZ16() ? 0x7c00 : 0x7fff));
    const auto nonzero_mask = ir.ArithmeticShiftRight(ir.Sub(ir.Imm32(0), magnitude), ir.Imm8(31));
    return ir.And(encoded, nonzero_mask);
}

// --- PAC, data-processing forms: no-ops with PAC disabled -------------------
bool TranslatorVisitor::PACIA_1(bool, Reg, Reg) { return true; }
bool TranslatorVisitor::PACIB_1(bool, Reg, Reg) { return true; }
bool TranslatorVisitor::AUTIA_1(bool, Reg, Reg) { return true; }
bool TranslatorVisitor::AUTIB_1(bool, Reg, Reg) { return true; }
bool TranslatorVisitor::PACDA(bool, Reg, Reg) { return true; }
bool TranslatorVisitor::PACDB(bool, Reg, Reg) { return true; }
bool TranslatorVisitor::AUTDA(bool, Reg, Reg) { return true; }
bool TranslatorVisitor::AUTDB(bool, Reg, Reg) { return true; }
bool TranslatorVisitor::XPAC_1(bool, Reg) { return true; }

// Generic authentication code: any deterministic function of (Xn, Xm|SP)
// keeps "compute twice and compare" users consistent. Low 32 bits are zero.
bool TranslatorVisitor::PACGA(Reg Rm, Reg Rn, Reg Rd) {
    const IR::U64 n = X(64, Rn);
    const IR::U64 m = Rm == Reg::SP ? IR::U64(SP(64)) : IR::U64(X(64, Rm));
    const IR::U64 h = ir.Eor(ir.Mul(n, ir.Imm64(0x9E3779B97F4A7C15ULL)), ir.Mul(m, ir.Imm64(0xC2B2AE3D27D4EB4FULL)));
    X(64, Rd, ir.And(h, ir.Imm64(0xFFFFFFFF00000000ULL)));
    return true;
}

// --- PAC branches ------------------------------------------------------------
bool TranslatorVisitor::BRA(bool, bool, Reg Rn, Reg) {
    ir.SetPC(X(64, Rn));
    ir.SetTerm(IR::Term::FastDispatchHint{});
    return false;
}

bool TranslatorVisitor::BLRA(bool, bool, Reg Rn, Reg) {
    const auto target = X(64, Rn);
    X(64, Reg::R30, ir.Imm64(ir.PC() + 4));
    ir.PushRSB(ir.current_location->AdvancePC(4));
    ir.SetPC(target);
    ir.SetTerm(IR::Term::FastDispatchHint{});
    return false;
}

bool TranslatorVisitor::RETA(bool) {
    ir.SetPC(X(64, Reg::R30));
    ir.SetTerm(IR::Term::PopRSBHint{});
    return false;
}

// LDRAA/LDRAB Xt, [Xn|SP, #simm10*8]{!}
bool TranslatorVisitor::LDRA(bool, bool S, Imm<9> imm9, bool W, Reg Rn, Reg Rt) {
    if (W && Rn == Rt && Rn != Reg::R31) return UnpredictableInstruction();
    const s64 offset = concatenate(Imm<1>{S ? 1u : 0u}, imm9).SignExtend<s64>() << 3;
    const IR::U64 base = Rn == Reg::SP ? IR::U64(SP(64)) : IR::U64(X(64, Rn));
    const IR::U64 address = ir.Add(base, ir.Imm64(static_cast<u64>(offset)));
    X(64, Rt, Mem(address, 8, IR::AccType::NORMAL));
    if (W) {
        if (Rn == Reg::SP) SP(64, address);
        else X(64, Rn, address);
    }
    return true;
}

// --- LDAPR{B,H} (RCpc load-acquire, ARMv8.3): an ordered load is at least as strong.
// Added as one decoder entry over all sizes (upstream's per-size entries lack the size field).
bool TranslatorVisitor::IPA_LDAPR(Imm<2> sz, Reg Rn, Reg Rt) {
    const size_t size = sz.ZeroExtend<size_t>();
    const size_t dbytes = size_t(1) << size;
    const size_t regsize = size == 3 ? 64 : 32;
    const IR::U64 address = Rn == Reg::SP ? IR::U64(SP(64)) : IR::U64(X(64, Rn));
    const IR::UAny data = Mem(address, dbytes, IR::AccType::ORDERED);
    X(regsize, Rt, ZeroExtend(data, regsize));
    return true;
}

// --- MSR (immediate): user-visible PSTATE fields -------------------------
bool TranslatorVisitor::MSR_imm(Imm<3> op1, Imm<4>, Imm<3> op2) {
    const u32 a = op1.ZeroExtend(), b = op2.ZeroExtend();
    // DIT (3,2), SSBS (3,1), TCO (3,4): no timing/speculation/tag state is emulated.
    if (a == 3 && (b == 1 || b == 2 || b == 4)) return true;
    return InterpretThisInstruction();
}

// --- LSE atomics ---------------------------------------------------------------
namespace {

IR::U64 AtomicAddress(TranslatorVisitor& v, Reg Rn) {
    return Rn == Reg::SP ? IR::U64(v.SP(64)) : IR::U64(v.X(64, Rn));
}

bool AtomicRMW(TranslatorVisitor& v, size_t bits, Reg Rs, Reg Rn, Reg Rt, u8 op) {
    const IR::U64 address = AtomicAddress(v, Rn);
    const IR::UAny old = v.ir.AtomicRMW(bits, address, v.X(bits, Rs), op);
    const size_t regsize = bits == 64 ? 64 : 32;
    v.X(regsize, Rt, v.ZeroExtend(old, regsize));
    return true;
}

bool AtomicCAS(TranslatorVisitor& v, size_t bits, Reg Rs, Reg Rn, Reg Rt) {
    const IR::U64 address = AtomicAddress(v, Rn);
    const IR::UAny old = v.ir.AtomicCAS(bits, address, v.X(bits, Rs), v.X(bits, Rt));
    const size_t regsize = bits == 64 ? 64 : 32;
    v.X(regsize, Rs, v.ZeroExtend(old, regsize));
    return true;
}

}  // namespace

bool TranslatorVisitor::CASP(bool, bool, Reg, bool, Reg, Reg) { return HostAtomic(*this); }
bool TranslatorVisitor::CASB(bool, Reg Rs, bool, Reg Rn, Reg Rt) { return AtomicCAS(*this, 8, Rs, Rn, Rt); }
bool TranslatorVisitor::CASH(bool, Reg Rs, bool, Reg Rn, Reg Rt) { return AtomicCAS(*this, 16, Rs, Rn, Rt); }
bool TranslatorVisitor::CAS(bool sz, bool, Reg Rs, bool, Reg Rn, Reg Rt) { return AtomicCAS(*this, sz ? 64 : 32, Rs, Rn, Rt); }

#define IPA_LSE(name, op) \
    bool TranslatorVisitor::name##B(bool, bool, Reg Rs, Reg Rn, Reg Rt) { return AtomicRMW(*this, 8, Rs, Rn, Rt, IR::op); } \
    bool TranslatorVisitor::name##H(bool, bool, Reg Rs, Reg Rn, Reg Rt) { return AtomicRMW(*this, 16, Rs, Rn, Rt, IR::op); } \
    bool TranslatorVisitor::name(bool sz, bool, bool, Reg Rs, Reg Rn, Reg Rt) { return AtomicRMW(*this, sz ? 64 : 32, Rs, Rn, Rt, IR::op); }
IPA_LSE(LDADD, IpaAtomicAdd)
IPA_LSE(LDCLR, IpaAtomicClr)
IPA_LSE(LDEOR, IpaAtomicEor)
IPA_LSE(LDSET, IpaAtomicSet)
IPA_LSE(LDSMAX, IpaAtomicSMax)
IPA_LSE(LDSMIN, IpaAtomicSMin)
IPA_LSE(LDUMAX, IpaAtomicUMax)
IPA_LSE(LDUMIN, IpaAtomicUMin)
IPA_LSE(SWP, IpaAtomicSwp)
#undef IPA_LSE

}  // namespace Dynarmic::A64
