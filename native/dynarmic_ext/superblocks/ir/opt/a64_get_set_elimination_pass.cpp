/* This file is part of the dynarmic project.
 * Copyright (c) 2016 MerryMage
 * SPDX-License-Identifier: 0BSD
 */

#include <array>
#include <optional>
#include <vector>

#include <mcl/stdint.hpp>

#include "dynarmic/frontend/A64/a64_types.h"
#include "dynarmic/ir/basic_block.h"
#include "dynarmic/ir/opcodes.h"
#include "dynarmic/ir/opt/passes.h"
#include "dynarmic/ir/value.h"

namespace Dynarmic::Optimization {

static std::optional<IR::Opcode> ExitStoreFor(IR::Opcode set) {
    switch (set) {
    case IR::Opcode::A64SetW: return IR::Opcode::A64ExitSetW;
    case IR::Opcode::A64SetX: return IR::Opcode::A64ExitSetX;
    case IR::Opcode::A64SetS: return IR::Opcode::A64ExitSetS;
    case IR::Opcode::A64SetD: return IR::Opcode::A64ExitSetD;
    case IR::Opcode::A64SetQ: return IR::Opcode::A64ExitSetQ;
    case IR::Opcode::A64SetSP: return IR::Opcode::A64ExitSetSP;
    case IR::Opcode::A64SetNZCV: return IR::Opcode::A64ExitSetNZCV;
    default: return std::nullopt;
    }
}

void A64GetSetElimination(IR::Block& block) {
    using Iterator = IR::Block::iterator;

    // Side exits so far. A store that the rest of the block does not need is
    // only made by the exits between it and the next store of that register.
    std::vector<Iterator> exits;

    enum class TrackingType {
        W,
        X,
        S,
        D,
        Q,
        SP,
        NZCV,
        NZCVRaw,
    };
    struct RegisterInfo {
        IR::Value register_value;
        TrackingType tracking_type;
        bool set_instruction_present = false;
        Iterator last_set_instruction;
        size_t exits_before_set = 0;
        IR::Value converted{};  // the register read with the other width
    };
    std::array<RegisterInfo, 31> reg_info;
    std::array<RegisterInfo, 32> vec_info;
    RegisterInfo sp_info;
    RegisterInfo nzcv_info;

    const auto do_set = [&](RegisterInfo& info, IR::Value value, Iterator set_inst, TrackingType tracking_type) {
        if (info.set_instruction_present) {
            const auto set = info.last_set_instruction;
            const bool needed = info.exits_before_set != exits.size();
            const auto exit_store = ExitStoreFor(set->GetOpcode());
            if (!needed || exit_store) {
                for (size_t i = info.exits_before_set; i < exits.size(); ++i) {
                    if (set->NumArgs() == 1) {
                        block.PrependNewInst(std::next(exits[i]), *exit_store, {set->GetArg(0)});
                    } else {
                        block.PrependNewInst(std::next(exits[i]), *exit_store, {set->GetArg(0), set->GetArg(1)});
                    }
                }
                set->Invalidate();
                block.Instructions().erase(set);
            }
        }

        info.register_value = value;
        info.tracking_type = tracking_type;
        info.set_instruction_present = true;
        info.last_set_instruction = set_inst;
        info.exits_before_set = exits.size();
        info.converted = {};
    };

    const auto do_get = [&block](RegisterInfo& info, Iterator get_inst, TrackingType tracking_type) {
        const auto do_nothing = [&] {
            info = {};
            info.register_value = IR::Value(&*get_inst);
            info.tracking_type = tracking_type;
        };

        if (info.register_value.IsEmpty()) {
            do_nothing();
            return;
        }

        if (info.tracking_type == tracking_type) {
            get_inst->ReplaceUsesWith(info.register_value);
            return;
        }

        // The same register with another width.
        const auto convert = [&](IR::Opcode op) {
            if (info.converted.IsEmpty()) {
                info.converted = IR::Value(&*block.PrependNewInst(get_inst, op, {info.register_value}));
            }
            get_inst->ReplaceUsesWith(info.converted);
        };
        if (tracking_type == TrackingType::W && info.tracking_type == TrackingType::X) {
            convert(IR::Opcode::LeastSignificantWord);
            return;
        }
        if (tracking_type == TrackingType::X && info.tracking_type == TrackingType::W && info.set_instruction_present) {
            // Writing W clears the rest, reading it tells nothing about the rest.
            convert(IR::Opcode::ZeroExtendWordToLong);
            return;
        }
        if ((tracking_type == TrackingType::D && info.tracking_type == TrackingType::Q)
            || (tracking_type == TrackingType::Q && info.tracking_type == TrackingType::D && info.set_instruction_present)) {
            convert(IR::Opcode::VectorZeroUpper);
            return;
        }

        do_nothing();
    };

    for (auto inst = block.begin(); inst != block.end(); ++inst) {
        switch (inst->GetOpcode()) {
        case IR::Opcode::A64GetW: {
            const size_t index = A64::RegNumber(inst->GetArg(0).GetA64RegRef());
            do_get(reg_info.at(index), inst, TrackingType::W);
            break;
        }
        case IR::Opcode::A64GetX: {
            const size_t index = A64::RegNumber(inst->GetArg(0).GetA64RegRef());
            do_get(reg_info.at(index), inst, TrackingType::X);
            break;
        }
        case IR::Opcode::A64GetS: {
            const size_t index = A64::VecNumber(inst->GetArg(0).GetA64VecRef());
            do_get(vec_info.at(index), inst, TrackingType::S);
            break;
        }
        case IR::Opcode::A64GetD: {
            const size_t index = A64::VecNumber(inst->GetArg(0).GetA64VecRef());
            do_get(vec_info.at(index), inst, TrackingType::D);
            break;
        }
        case IR::Opcode::A64GetQ: {
            const size_t index = A64::VecNumber(inst->GetArg(0).GetA64VecRef());
            do_get(vec_info.at(index), inst, TrackingType::Q);
            break;
        }
        case IR::Opcode::A64GetSP: {
            do_get(sp_info, inst, TrackingType::SP);
            break;
        }
        case IR::Opcode::A64GetNZCVRaw: {
            do_get(nzcv_info, inst, TrackingType::NZCVRaw);
            break;
        }
        case IR::Opcode::A64SetW: {
            const size_t index = A64::RegNumber(inst->GetArg(0).GetA64RegRef());
            do_set(reg_info.at(index), inst->GetArg(1), inst, TrackingType::W);
            break;
        }
        case IR::Opcode::A64SetX: {
            const size_t index = A64::RegNumber(inst->GetArg(0).GetA64RegRef());
            do_set(reg_info.at(index), inst->GetArg(1), inst, TrackingType::X);
            break;
        }
        case IR::Opcode::A64SetS: {
            const size_t index = A64::VecNumber(inst->GetArg(0).GetA64VecRef());
            do_set(vec_info.at(index), inst->GetArg(1), inst, TrackingType::S);
            break;
        }
        case IR::Opcode::A64SetD: {
            const size_t index = A64::VecNumber(inst->GetArg(0).GetA64VecRef());
            do_set(vec_info.at(index), inst->GetArg(1), inst, TrackingType::D);
            break;
        }
        case IR::Opcode::A64SetQ: {
            const size_t index = A64::VecNumber(inst->GetArg(0).GetA64VecRef());
            do_set(vec_info.at(index), inst->GetArg(1), inst, TrackingType::Q);
            break;
        }
        case IR::Opcode::A64SetSP: {
            do_set(sp_info, inst->GetArg(0), inst, TrackingType::SP);
            break;
        }
        case IR::Opcode::A64SetNZCV: {
            do_set(nzcv_info, inst->GetArg(0), inst, TrackingType::NZCV);
            break;
        }
        case IR::Opcode::A64SetNZCVRaw: {
            do_set(nzcv_info, inst->GetArg(0), inst, TrackingType::NZCVRaw);
            break;
        }
        // Readers of the flags: use the value, so that it does not have to be stored.
        case IR::Opcode::A64ExitIfFlags: {
            if (nzcv_info.register_value.IsEmpty() || nzcv_info.tracking_type != TrackingType::NZCV) {
                nzcv_info = {};
                exits.push_back(inst);
                break;
            }
            exits.push_back(block.PrependNewInst(inst, IR::Opcode::A64ExitIf, {inst->GetArg(0), nzcv_info.register_value, inst->GetArg(1), inst->GetArg(2)}));
            inst->Invalidate();
            break;
        }
        case IR::Opcode::A64ExitIfHalted:
        case IR::Opcode::A64ExitIfZero32:
        case IR::Opcode::A64ExitIfZero64:
        case IR::Opcode::A64ExitIfBit32:
        case IR::Opcode::A64ExitIfBit64:
            exits.push_back(inst);
            break;
        case IR::Opcode::ConditionalSelect32:
        case IR::Opcode::ConditionalSelect64:
        case IR::Opcode::ConditionalSelectNZCV: {
            if (nzcv_info.register_value.IsEmpty() || nzcv_info.tracking_type != TrackingType::NZCV) {
                nzcv_info = {};
                break;
            }
            const IR::Opcode op = inst->GetOpcode() == IR::Opcode::ConditionalSelect32 ? IR::Opcode::SelectIf32
                                : inst->GetOpcode() == IR::Opcode::ConditionalSelect64 ? IR::Opcode::SelectIf64
                                                                                       : IR::Opcode::SelectIfNZCV;
            const auto select = block.PrependNewInst(inst, op, {inst->GetArg(0), inst->GetArg(1), inst->GetArg(2), nzcv_info.register_value});
            inst->ReplaceUsesWith(IR::Value(&*select));
            break;
        }
        case IR::Opcode::A64GetCFlag: {
            if (nzcv_info.register_value.IsEmpty() || nzcv_info.tracking_type != TrackingType::NZCV) {
                nzcv_info = {};
                break;
            }
            const auto carry = block.PrependNewInst(inst, IR::Opcode::GetCFlagFromNZCV, {nzcv_info.register_value});
            inst->ReplaceUsesWith(IR::Value(&*carry));
            break;
        }
        default: {
            if (inst->ReadsFromCPSR() || inst->WritesToCPSR()) {
                nzcv_info = {};
            }
            if (inst->ReadsFromCoreRegister() || inst->WritesToCoreRegister()) {
                reg_info = {};
                vec_info = {};
                sp_info = {};
            }
            break;
        }
        }
    }
}

}  // namespace Dynarmic::Optimization
