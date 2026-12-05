/* This file is part of the dynarmic project.
 * Copyright (c) 2018 MerryMage
 * SPDX-License-Identifier: 0BSD
 */

#include "dynarmic/frontend/A64/translate/impl/impl.h"

namespace Dynarmic::A64 {
IR::U32 IPAHalfComparisonOperand(TranslatorVisitor&, Vec);

namespace {
bool FPCompare(TranslatorVisitor& v, Imm<2> type, Vec Vm, Cond cond, Vec Vn, Imm<4> nzcv, bool exc_on_qnan) {
    const auto datasize = FPGetDataSize(type);
    if (!datasize) {
        return v.UnallocatedEncoding();
    }
    // Arm ARM FCCMP/FCCMPE: ConditionHolds gates FPCompare itself. Select
    // zero operands on the untaken path so the host comparison cannot set
    // guest FPSR for a skipped NaN or denormal.
    auto operand = [&](Vec reg) -> IR::U32U64 {
        if (*datasize == 16)
            return v.ir.ConditionalSelect(cond, IPAHalfComparisonOperand(v, reg), v.ir.Imm32(0));
        const IR::U32U64 zero = *datasize == 32 ? IR::U32U64(v.ir.Imm32(0)) : IR::U32U64(v.ir.Imm64(0));
        return v.ir.ConditionalSelect(cond, IR::U32U64(v.V_scalar(*datasize, reg)), zero);
    };
    const auto lhs = operand(Vn);
    const auto rhs = operand(Vm);
    const auto then_flags = v.ir.FPCompare(lhs, rhs, exc_on_qnan);
    const auto else_flags = v.ir.NZCVFromPackedFlags(v.ir.Imm32(nzcv.ZeroExtend<u32>() << 28));
    v.ir.SetNZCV(v.ir.ConditionalSelect(cond, then_flags, else_flags));
    return true;
}
}  // Anonymous namespace

bool TranslatorVisitor::FCCMP_float(Imm<2> type, Vec Vm, Cond cond, Vec Vn, Imm<4> nzcv) {
    return FPCompare(*this, type, Vm, cond, Vn, nzcv, false);
}

bool TranslatorVisitor::FCCMPE_float(Imm<2> type, Vec Vm, Cond cond, Vec Vn, Imm<4> nzcv) {
    return FPCompare(*this, type, Vm, cond, Vn, nzcv, true);
}

}  // namespace Dynarmic::A64
