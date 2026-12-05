/* This file is part of the dynarmic project.
 * Copyright (c) 2018 MerryMage
 * SPDX-License-Identifier: 0BSD
 */

#include "dynarmic/frontend/A64/translate/impl/impl.h"

namespace Dynarmic::A64 {

bool TranslatorVisitor::CanRepeatLoop(u64 target) const {
    return options.side_exits >= 3 && !repeated_loop && !ir.current_location->SingleStepping()
        && target == LocationDescriptor{ir.block.Location()}.PC()
        && ir.block.CycleCount() + 1 <= options.instructions / 2;
}

bool TranslatorVisitor::RepeatLoop() {
    // The second copy shares SSA values with the first. Preserve the normal
    // interrupt point between iterations, with register stores on its cold exit.
    repeated_loop = true;
    next_location = LocationDescriptor{ir.block.Location()};
    ir.ExitIfHalted(*next_location);
    options.side_exits -= 2;
    return true;
}

bool TranslatorVisitor::ContinueAfterExit(bool back) {
    if (!back && --options.side_exits && ir.block.CycleCount() < options.instructions) {
        return true;
    }
    ir.SetTerm(IR::Term::LinkBlockFast{ir.current_location->AdvancePC(4)});
    return false;
}

bool TranslatorVisitor::B_cond(Imm<19> imm19, Cond cond) {
    const s64 offset = concatenate(imm19, Imm<2>{0}).SignExtend<s64>();
    const u64 target = ir.PC() + offset;

    if (options.side_exits && cond != Cond::AL && cond != Cond::NV) {
        if (CanRepeatLoop(target)) {
            ir.ExitIf(static_cast<Cond>(static_cast<u8>(cond) ^ 1), ir.current_location->AdvancePC(4), false);
            return RepeatLoop();
        }
        ir.ExitIf(cond, ir.current_location->SetPC(target), offset <= 0);
        return ContinueAfterExit(offset <= 0);
    }

    const auto cond_pass = IR::Term::LinkBlock{ir.current_location->SetPC(target)};
    const auto cond_fail = IR::Term::LinkBlock{ir.current_location->AdvancePC(4)};
    ir.SetTerm(IR::Term::If{cond, cond_pass, cond_fail});
    return false;
}

bool TranslatorVisitor::B_uncond(Imm<26> imm26) {
    const s64 offset = concatenate(imm26, Imm<2>{0}).SignExtend<s64>();
    const u64 target = ir.PC() + offset;
    if (CanRepeatLoop(target)) return RepeatLoop();

    // Only ways back look for a halt request.
    if (offset > 0) {
        ir.SetTerm(IR::Term::LinkBlockFast{ir.current_location->SetPC(target)});
    } else {
        ir.SetTerm(IR::Term::LinkBlock{ir.current_location->SetPC(target)});
    }
    return false;
}

bool TranslatorVisitor::BL(Imm<26> imm26) {
    const s64 offset = concatenate(imm26, Imm<2>{0}).SignExtend<s64>();

    X(64, Reg::R30, ir.Imm64(ir.PC() + 4));
    ir.PushRSB(ir.current_location->AdvancePC(4));

    const u64 target = ir.PC() + offset;

    // Only ways back look for a halt request.
    if (offset > 0) {
        ir.SetTerm(IR::Term::LinkBlockFast{ir.current_location->SetPC(target)});
    } else {
        ir.SetTerm(IR::Term::LinkBlock{ir.current_location->SetPC(target)});
    }
    return false;
}

bool TranslatorVisitor::BLR(Reg Rn) {
    const auto target = X(64, Rn);

    X(64, Reg::R30, ir.Imm64(ir.PC() + 4));
    ir.PushRSB(ir.current_location->AdvancePC(4));

    ir.SetPC(target);
    ir.SetTerm(IR::Term::FastDispatchHint{});
    return false;
}

bool TranslatorVisitor::BR(Reg Rn) {
    const auto target = X(64, Rn);

    ir.SetPC(target);
    ir.SetTerm(IR::Term::FastDispatchHint{});
    return false;
}

bool TranslatorVisitor::RET(Reg Rn) {
    const auto target = X(64, Rn);

    ir.SetPC(target);
    ir.SetTerm(IR::Term::PopRSBHint{});
    return false;
}

bool TranslatorVisitor::CBZ(bool sf, Imm<19> imm19, Reg Rt) {
    const size_t datasize = sf ? 64 : 32;
    const s64 offset = concatenate(imm19, Imm<2>{0}).SignExtend<s64>();

    const IR::U32U64 operand1 = X(datasize, Rt);

    const u64 target = ir.PC() + offset;
    if (options.side_exits) {
        if (CanRepeatLoop(target)) {
            ir.ExitIfZero(operand1, true, ir.current_location->AdvancePC(4), false);
            return RepeatLoop();
        }
        ir.ExitIfZero(operand1, false, ir.current_location->SetPC(target), offset <= 0);
        return ContinueAfterExit(offset <= 0);
    }

    ir.SetCheckBit(ir.IsZero(operand1));
    const auto cond_pass = IR::Term::LinkBlock{ir.current_location->SetPC(target)};
    const auto cond_fail = IR::Term::LinkBlock{ir.current_location->AdvancePC(4)};
    ir.SetTerm(IR::Term::CheckBit{cond_pass, cond_fail});
    return false;
}

bool TranslatorVisitor::CBNZ(bool sf, Imm<19> imm19, Reg Rt) {
    const size_t datasize = sf ? 64 : 32;
    const s64 offset = concatenate(imm19, Imm<2>{0}).SignExtend<s64>();

    const IR::U32U64 operand1 = X(datasize, Rt);

    const u64 target = ir.PC() + offset;
    if (options.side_exits) {
        if (CanRepeatLoop(target)) {
            ir.ExitIfZero(operand1, false, ir.current_location->AdvancePC(4), false);
            return RepeatLoop();
        }
        ir.ExitIfZero(operand1, true, ir.current_location->SetPC(target), offset <= 0);
        return ContinueAfterExit(offset <= 0);
    }

    ir.SetCheckBit(ir.IsZero(operand1));
    const auto cond_pass = IR::Term::LinkBlock{ir.current_location->AdvancePC(4)};
    const auto cond_fail = IR::Term::LinkBlock{ir.current_location->SetPC(target)};
    ir.SetTerm(IR::Term::CheckBit{cond_pass, cond_fail});
    return false;
}

bool TranslatorVisitor::TBZ(Imm<1> b5, Imm<5> b40, Imm<14> imm14, Reg Rt) {
    const size_t datasize = b5 == 1 ? 64 : 32;
    const u8 bit_pos = concatenate(b5, b40).ZeroExtend<u8>();
    const s64 offset = concatenate(imm14, Imm<2>{0}).SignExtend<s64>();

    const auto operand = X(datasize, Rt);

    const u64 target = ir.PC() + offset;
    if (options.side_exits) {
        if (CanRepeatLoop(target)) {
            ir.ExitIfBit(operand, ir.Imm8(bit_pos), false, ir.current_location->AdvancePC(4), false);
            return RepeatLoop();
        }
        ir.ExitIfBit(operand, ir.Imm8(bit_pos), true, ir.current_location->SetPC(target), offset <= 0);
        return ContinueAfterExit(offset <= 0);
    }

    ir.SetCheckBit(ir.TestBit(operand, ir.Imm8(bit_pos)));
    const auto cond_1 = IR::Term::LinkBlock{ir.current_location->AdvancePC(4)};
    const auto cond_0 = IR::Term::LinkBlock{ir.current_location->SetPC(target)};
    ir.SetTerm(IR::Term::CheckBit{cond_1, cond_0});
    return false;
}

bool TranslatorVisitor::TBNZ(Imm<1> b5, Imm<5> b40, Imm<14> imm14, Reg Rt) {
    const size_t datasize = b5 == 1 ? 64 : 32;
    const u8 bit_pos = concatenate(b5, b40).ZeroExtend<u8>();
    const s64 offset = concatenate(imm14, Imm<2>{0}).SignExtend<s64>();

    const auto operand = X(datasize, Rt);

    const u64 target = ir.PC() + offset;
    if (options.side_exits) {
        if (CanRepeatLoop(target)) {
            ir.ExitIfBit(operand, ir.Imm8(bit_pos), true, ir.current_location->AdvancePC(4), false);
            return RepeatLoop();
        }
        ir.ExitIfBit(operand, ir.Imm8(bit_pos), false, ir.current_location->SetPC(target), offset <= 0);
        return ContinueAfterExit(offset <= 0);
    }

    ir.SetCheckBit(ir.TestBit(operand, ir.Imm8(bit_pos)));
    const auto cond_1 = IR::Term::LinkBlock{ir.current_location->SetPC(target)};
    const auto cond_0 = IR::Term::LinkBlock{ir.current_location->AdvancePC(4)};
    ir.SetTerm(IR::Term::CheckBit{cond_1, cond_0});
    return false;
}

}  // namespace Dynarmic::A64
