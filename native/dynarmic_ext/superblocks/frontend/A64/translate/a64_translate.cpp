/* This file is part of the dynarmic project.
 * Copyright (c) 2018 MerryMage
 * SPDX-License-Identifier: 0BSD
 */

#include "dynarmic/frontend/A64/translate/a64_translate.h"

#include <array>

#include "dynarmic/frontend/A64/a64_location_descriptor.h"
#include "dynarmic/frontend/A64/decoder/a64.h"
#include "dynarmic/frontend/A64/translate/impl/impl.h"
#include "dynarmic/ir/basic_block.h"
#include "dynarmic/ir/terminal.h"

namespace Dynarmic::A64 {

static bool TryInlineLeaf(TranslatorVisitor& visitor, u32 instruction, const MemoryReadCodeFuncType& read_code,
                          bool& should_continue) {
    auto* range = visitor.options.inlined_leaf;
    if (!range || range->end || (instruction >> 26) != 0x25) return false; // BL immediate
    const auto caller = *visitor.ir.current_location;
    const u64 pc = caller.PC();
    const s64 displacement = (s64((instruction & 0x03ffffff) ^ 0x02000000) - 0x02000000) * 4;
    if (displacement == 0 || displacement < -256 || displacement > 256) return false;
    const u64 target = pc + displacement;
    std::array<u32, 5> words{};
    size_t count = 0;
    // Restrict lookahead to the caller's executable page and short integer
    // leaves. These encodings use Rd/Rt in bits 0..4 and have no writeback.
    for (; count < words.size(); ++count) {
        const auto address = target + count * 4;
        if ((address >> 12) != (pc >> 12)) return false;
        const auto word = read_code(address);
        if (!word) return false;
        if (*word == 0xd65f03c0) break; // RET X30
        const auto group = (*word >> 25) & 15;
        const bool integer = group == 5 || group == 13 || group == 8 || group == 9;
        const bool load = (*word & 0x3fc00000) == 0x39400000; // LDR (unsigned offset), integer
        if ((!integer && !load) || (*word & 31) == 30 || !Decode<TranslatorVisitor>(*word)) return false;
        words[count] = *word;
    }
    if (count == words.size()) return false;
    *range = {target, target + 4 * (count + 1)};
    visitor.X(64, Reg::R30, visitor.ir.Imm64(pc + 4));
    if (displacement < 0) visitor.ir.ExitIfHalted(caller.SetPC(target));
    for (size_t i = 0; i < count; ++i) {
        visitor.ir.current_location = caller.SetPC(target + i * 4);
        should_continue = Decode<TranslatorVisitor>(words[i])->get().call(visitor, words[i]);
        visitor.ir.block.CycleCount()++;
        if (!should_continue) break;
    }
    if (should_continue) visitor.ir.block.CycleCount()++; // RET
    visitor.ir.current_location = caller;
    return true;
}

IR::Block Translate(LocationDescriptor descriptor, MemoryReadCodeFuncType memory_read_code, TranslationOptions options) {
    const bool single_step = descriptor.SingleStepping();

    IR::Block block{descriptor};
    TranslatorVisitor visitor{block, descriptor, options};

    auto end_location = descriptor;
    bool should_continue = true;
    do {
        const u64 pc = visitor.ir.current_location->PC();

        if (const auto instruction = memory_read_code(pc)) {
            if (!single_step && TryInlineLeaf(visitor, *instruction, memory_read_code, should_continue)) {
                // Continue at the architectural link address after the leaf.
            } else if (auto decoder = Decode<TranslatorVisitor>(*instruction)) {
                should_continue = decoder->get().call(visitor, *instruction);
            } else {
                should_continue = visitor.InterpretThisInstruction();
            }
        } else if (block.CycleCount() && !single_step) {
            // The fault belongs to a block of its own, which may never be reached.
            visitor.ir.SetTerm(IR::Term::LinkBlock{*visitor.ir.current_location});
            break;
        } else {
            should_continue = visitor.RaiseException(Exception::NoExecuteFault);
        }

        visitor.ir.current_location = visitor.ir.current_location->AdvancePC(4);
        if (visitor.ir.current_location->PC() > end_location.PC()) end_location = *visitor.ir.current_location;
        if (visitor.next_location) {
            visitor.ir.current_location = visitor.next_location;
            visitor.next_location.reset();
        }
        block.CycleCount()++;
    } while (should_continue && !single_step);

    if (single_step && should_continue) {
        visitor.ir.SetTerm(IR::Term::LinkBlock{*visitor.ir.current_location});
    }

    ASSERT_MSG(block.HasTerminal(), "Terminal has not been set");

    block.SetEndLocation(end_location);

    return block;
}

bool TranslateSingleInstruction(IR::Block& block, LocationDescriptor descriptor, u32 instruction) {
    TranslatorVisitor visitor{block, descriptor, {}};

    bool should_continue = true;
    if (auto decoder = Decode<TranslatorVisitor>(instruction)) {
        should_continue = decoder->get().call(visitor, instruction);
    } else {
        should_continue = visitor.InterpretThisInstruction();
    }

    visitor.ir.current_location = visitor.ir.current_location->AdvancePC(4);
    block.CycleCount()++;

    block.SetEndLocation(*visitor.ir.current_location);

    return should_continue;
}

}  // namespace Dynarmic::A64
