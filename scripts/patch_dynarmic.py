"""Applies the ipa-runner extensions to .build/native-deps/dynarmic-a41c380.

Idempotent. Changes:
  1. decoder/a64.inc: enable the PAC, LSE and MSR (immediate) entries that are
     commented out upstream (hint-space PAC forms stay with HINT = NOP).
  2. translate/impl/system.cpp: MRS of CNTVCT_EL0, CNTVCTSS_EL0 and the Apple
     counter registers S3_4_C15_C10_5/6 read the same counter as CNTPCT_EL0.
  3. Copies native/dynarmic_ext/ipa_a64_ext.cpp into the translator and adds it
     to dynarmic's CMake source list.
  4. Routes scalar half-precision FCMP/FCMPE through the extended translator.
  5. Adds IR opcodes and inline x64 code for the LSE atomics, loads acquire with
     a plain move and drops the host fence of one-direction DMBs.
  6. Replaces the per-Jit code cache with code shared by all threads of a process
     that can be stored on disk (native/dynarmic_ext/shared_code_patch.py).
  7. Copies native/dynarmic_ext/superblocks over the result: blocks that go on
     after conditional branches, host flags from compare to branch, rarely used
     code apart from the rest. These are complete files; edit them there and in
     the tree alike. Checked by tests/verify_translator.py.
Run scripts/build_native.ps1 afterwards. To undo, re-extract the pristine
archive from .build/native-deps/dl/.
"""
from __future__ import annotations

import re
import shutil
import sys
from pathlib import Path

ROOT = Path(__file__).resolve().parents[1]
DYN = ROOT / ".build" / "native-deps" / "dynarmic-a41c380" / "src" / "dynarmic"
EXT = ROOT / "native" / "dynarmic_ext" / "ipa_a64_ext.cpp"
MARK = "ipa-runner patch"

ENABLE = [
    "XPAC_1", "PACIA_1", "PACIB_1", "AUTIA_1", "AUTIB_1", "PACDA", "PACDB", "AUTDA", "AUTDB", "PACGA",
    "BLRA", "BRA", "RETA", "LDRA", "MSR_imm",
    "CASP", "CASB", "CASH", "CAS",
    *[f"{op}{size}" for op in ("LDADD", "LDCLR", "LDEOR", "LDSET", "LDSMAX", "LDSMIN", "LDUMAX", "LDUMIN", "SWP")
      for size in ("B", "H", "")],
]

MRS_CASES = f"""    // {MARK}: virtual counter and Apple counter registers read the host counter.
    case static_cast<SystemRegisterEncoding>(0b11'1110'011'010'0000):  // CNTVCT_EL0
    case static_cast<SystemRegisterEncoding>(0b11'1110'011'110'0000):  // CNTVCTSS_EL0
    case static_cast<SystemRegisterEncoding>(0b11'1111'100'101'1010):  // S3_4_C15_C10_5
    case static_cast<SystemRegisterEncoding>(0b11'1111'100'110'1010):  // S3_4_C15_C10_6
        X(64, Rt, ir.GetCNTPCT());
        return true;
    case static_cast<SystemRegisterEncoding>(0b11'0100'011'101'0010):  // DIT: data-independent timing is off
        X(64, Rt, ir.Imm64(0));
        return true;
"""


def patch_decoder() -> int:
    path = DYN / "frontend" / "A64" / "decoder" / "a64.inc"
    lines = path.read_text(encoding="utf-8").splitlines(keepends=True)
    enabled = 0
    for i, line in enumerate(lines):
        m = re.match(r"//INST\((\w+),", line)
        if m and m.group(1) in ENABLE:
            lines[i] = line[2:]
            enabled += 1
    if enabled:
        path.write_text("".join(lines), encoding="utf-8")
    present = sum(1 for l in lines if re.match(r"INST\((\w+),", l) and re.match(r"INST\((\w+),", l).group(1) in ENABLE)
    if present != len(ENABLE):
        sys.exit(f"decoder: expected {len(ENABLE)} enabled entries, found {present}")
    return enabled


def patch_mrs() -> bool:
    path = DYN / "frontend" / "A64" / "translate" / "impl" / "system.cpp"
    text = path.read_text(encoding="utf-8")
    if "CNTVCT_EL0" in text and "DIT: data-independent" in text:
        return False
    if MARK in text:  # older patch without the DIT case: add just that case
        dit = MRS_CASES[MRS_CASES.index("    case static_cast<SystemRegisterEncoding>(0b11'0100"):]
        anchor = "    case SystemRegisterEncoding::CTR_EL0:\n"
        text = text.replace(anchor, dit + anchor, 1)
        path.write_text(text, encoding="utf-8")
        return True
    anchor = "    case SystemRegisterEncoding::CTR_EL0:\n        X(32, Rt, ir.GetCTR());"
    if text.count(anchor) != 1:
        sys.exit("system.cpp: MRS anchor not found")
    text = text.replace(anchor, MRS_CASES + anchor)
    path.write_text(text, encoding="utf-8")
    return True


def patch_ldapr() -> bool:
    """One LDAPR entry for all sizes (upstream LDAPR/LDAPRB/LDAPRH lack the size field)."""
    inc = DYN / "frontend" / "A64" / "decoder" / "a64.inc"
    hdr = DYN / "frontend" / "A64" / "translate" / "impl" / "impl.h"
    text, header = inc.read_text(encoding="utf-8"), hdr.read_text(encoding="utf-8")
    if "IPA_LDAPR" in text and "IPA_LDAPR" in header:
        return False
    anchor = "//INST(LDAPR,"
    line = 'INST(IPA_LDAPR,              "LDAPR (all sizes)",                         "zz11100010111111110000nnnnnttttt")\n'
    idx = text.index(anchor)
    text = text[:idx] + line + text[idx:]
    decl_anchor = "    bool LDAPR(Reg Rn, Reg Rt);\n"
    if header.count(decl_anchor) != 1:
        sys.exit("impl.h: LDAPR declaration not found")
    header = header.replace(decl_anchor, decl_anchor + "    bool IPA_LDAPR(Imm<2> sz, Reg Rn, Reg Rt);  // " + MARK + "\n")
    inc.write_text(text, encoding="utf-8")
    hdr.write_text(header, encoding="utf-8")
    return True


def install_ext() -> bool:
    dst = DYN / "frontend" / "A64" / "translate" / "impl" / "ipa_a64_ext.cpp"
    if not dst.exists() or dst.read_bytes() != EXT.read_bytes():
        shutil.copyfile(EXT, dst)
    cmake = DYN / "CMakeLists.txt"
    text = cmake.read_text(encoding="utf-8")
    entry = "frontend/A64/translate/impl/ipa_a64_ext.cpp"
    if entry in text:
        return False
    anchor = "        frontend/A64/translate/impl/impl.cpp\n"
    if text.count(anchor) != 1:
        sys.exit("dynarmic CMakeLists.txt: anchor not found")
    text = text.replace(anchor, anchor + f"        {entry}\n")
    cmake.write_text(text, encoding="utf-8")
    return True


def patch_user_data_tbi() -> bool:
    # xnu-10002.81.5 osfmk/arm64/proc_reg.h: the iPhone TCR has TBI0
    # and TBID0. Strip only the top byte of a data access at translation,
    # before fastmem and the exclusive monitor; keep the base register intact.
    path = DYN / "frontend/A64/a64_ir_emitter.cpp"
    text = path.read_text(encoding="utf-8")
    operand = "ImmCurrentLocationDescriptor(), vaddr,"
    masked = "ImmCurrentLocationDescriptor(), And(vaddr, Imm64(0x00ffffffffffffffULL)),"
    if text.count(masked) == 20 and operand not in text:
        return False
    if text.count(operand) != 20:
        sys.exit("A64 IR emitter: expected 20 ordinary/exclusive data accesses")
    path.write_text(text.replace(operand, masked), encoding="utf-8")
    return True


def patch_half_compare() -> bool:
    path = DYN / "frontend/A64/translate/impl/floating_point_compare.cpp"
    text = path.read_text(encoding="utf-8")
    if "IPAHalfComparisonOperand" in text:
        return False
    guard = "    if (!datasize || *datasize == 16) {"
    namespace = "namespace Dynarmic::A64 {\n"
    if text.count(guard) != 1 or text.count(namespace) != 1:
        sys.exit("floating_point_compare.cpp: expected FCMP/FCMPE translator")
    text = text.replace(namespace, namespace + "IR::U32 IPAHalfComparisonOperand(TranslatorVisitor&, Vec);\n")
    text = text.replace(guard, """    if (datasize && *datasize == 16) {
        const auto lhs = IPAHalfComparisonOperand(v, Vn);
        const auto rhs = cmp_with_zero ? v.ir.Imm32(0) : IPAHalfComparisonOperand(v, Vm);
        v.ir.SetNZCV(v.ir.FPCompare(lhs, rhs, exc_on_qnan));
        return true;
    }
    if (!datasize) {""")
    path.write_text(text, encoding="utf-8")
    return True


def replace_once(path: Path, old: str, new: str, done: str) -> bool:
    text = path.read_text(encoding="utf-8")
    if done in text:
        return False
    if text.count(old) != 1:
        sys.exit(f"{path.name}: anchor not found: {old.strip()[:60]}")
    path.write_text(text.replace(old, new), encoding="utf-8")
    return True


def patch_inline_atomics() -> int:
    """LSE atomics as IR instructions (native/dynarmic_ext/ipa_a64_atomics.inc)."""
    changed = 0
    # Decoder: capture the size bit of the word/doubleword forms.
    inc = DYN / "frontend/A64/decoder/a64.inc"
    text = inc.read_text(encoding="utf-8")
    sized = re.sub(r'(?m)^(INST\((?:LDADD|LDCLR|LDEOR|LDSET|LDSMAX|LDSMIN|LDUMAX|LDUMIN|SWP),.*")1-111000AR1', r"\g<1>1z111000AR1", text)
    if sized != text:
        inc.write_text(sized, encoding="utf-8")
        changed += 1
    hdr = DYN / "frontend/A64/translate/impl/impl.h"
    text = hdr.read_text(encoding="utf-8")
    sized = re.sub(r"(?m)^(    bool (?:LDADD|LDCLR|LDEOR|LDSET|LDSMAX|LDSMIN|LDUMAX|LDUMIN|SWP)\()bool A,", r"\g<1>bool sz, bool A,", text)
    if sized != text:
        hdr.write_text(sized, encoding="utf-8")
        changed += 1
    # IR opcodes: (location, vaddr, operand, operation) and (location, vaddr, expected, desired) -> old value.
    opcodes = "".join(f"A64OPC(AtomicRMW{n}, U{n}, U64, U64, U{n}, U8)\nA64OPC(AtomicCAS{n}, U{n}, U64, U64, U{n}, U{n})\n" for n in (8, 16, 32, 64))
    changed += replace_once(DYN / "ir/opcodes.inc", "// A64 Memory access\n", "// A64 Memory access\n" + opcodes, "A64OPC(AtomicRMW8,")
    changed += replace_once(DYN / "ir/opcodes.h", "enum class Opcode {",
        "// " + MARK + ": operation operand of the A64AtomicRMW opcodes.\n"
        "enum IpaAtomicOperation : u8 {\n    IpaAtomicAdd, IpaAtomicClr, IpaAtomicEor, IpaAtomicSet, IpaAtomicSMax, IpaAtomicSMin,\n"
        "    IpaAtomicUMax, IpaAtomicUMin, IpaAtomicSwp\n};\n\nenum class Opcode {", "IpaAtomicOperation")
    cases = "".join(f"    case Opcode::A64AtomicRMW{n}:\n    case Opcode::A64AtomicCAS{n}:\n" for n in (8, 16, 32, 64))
    changed += replace_once(DYN / "ir/microinstruction.cpp", "    case Opcode::A64WriteMemory8:\n",
                            cases + "    case Opcode::A64WriteMemory8:\n", "A64AtomicRMW8")
    anchor = "    IR::U32 ExclusiveWriteMemory128(const IR::U64& vaddr, const IR::U128& value, IR::AccType acc_type);\n"
    changed += replace_once(DYN / "frontend/A64/a64_ir_emitter.h", anchor, anchor +
        "    IR::UAny AtomicRMW(size_t bitsize, const IR::U64& vaddr, const IR::UAny& operand, u8 operation);  // " + MARK + "\n"
        "    IR::UAny AtomicCAS(size_t bitsize, const IR::U64& vaddr, const IR::UAny& expected, const IR::UAny& desired);\n", "AtomicRMW")
    def emitter(name: str, third: str, fourth: str, fourth_value: str) -> str:
        rows = "".join(f"    case {n}: return Inst<IR::U{n}>(Opcode::A64{name}{n}, ImmCurrentLocationDescriptor(), address, IR::U{n}{{{third}}}, "
                       + (f"IR::U{n}{{{fourth_value}}}" if name == "AtomicCAS" else fourth_value) + ");\n" for n in (8, 16, 32))
        last = f"IR::U64{{{fourth_value}}}" if name == "AtomicCAS" else fourth_value
        return (f"IR::UAny IREmitter::{name}(size_t bitsize, const IR::U64& vaddr, const IR::UAny& {third}, {fourth}) {{\n"
                "    const IR::U64 address = And(vaddr, Imm64(0x00ffffffffffffffULL));\n    switch (bitsize) {\n" + rows +
                f"    default: return Inst<IR::U64>(Opcode::A64{name}64, ImmCurrentLocationDescriptor(), address, IR::U64{{{third}}}, {last});\n    }}\n}}\n\n")
    anchor = "IR::U32 IREmitter::GetW(Reg reg) {"
    body = (emitter("AtomicRMW", "operand", "u8 operation", "Imm8(operation)") +
            emitter("AtomicCAS", "expected", "const IR::UAny& desired", "desired"))
    changed += replace_once(DYN / "frontend/A64/a64_ir_emitter.cpp", anchor, body + anchor, "IREmitter::AtomicRMW")
    # Emitter.
    target = DYN / "backend/x64/ipa_a64_atomics.inc"
    source = ROOT / "native/dynarmic_ext/ipa_a64_atomics.inc"
    memory = DYN / "backend/x64/a64_emit_x64_memory.cpp"
    if not target.exists() or target.read_bytes() != source.read_bytes():
        shutil.copyfile(source, target)
        memory.touch()
        changed += 1
    anchor = "}  // namespace Dynarmic::Backend::X64"
    changed += replace_once(memory, anchor, '#include "dynarmic/backend/x64/ipa_a64_atomics.inc"  // ' + MARK + "\n\n" + anchor,
                            "ipa_a64_atomics.inc")
    anchor = '#include "dynarmic/backend/x64/perf_map.h"\n'
    changed += replace_once(memory, anchor, anchor + '#include "dynarmic/common/atomic.h"\n#include "dynarmic/interface/halt_reason.h"\n#include "dynarmic/ir/opcodes.h"\n',
                            'dynarmic/ir/opcodes.h')
    anchor = "    // Memory access helpers\n"
    changed += replace_once(DYN / "backend/x64/a64_emit_x64.h", anchor, anchor +
        "    template<std::size_t bitsize>\n    void EmitAtomicRMW(A64EmitContext& ctx, IR::Inst* inst);\n"
        "    template<std::size_t bitsize>\n    void EmitAtomicCAS(A64EmitContext& ctx, IR::Inst* inst);\n", "EmitAtomicRMW")
    return changed


def patch_host_ordering() -> int:
    """x86-TSO already provides acquire loads, load-load, load-store and store-store order.
    Store-release stays a locked exchange, so LDAR after STLR remains ordered; DMB LD/ST
    need no host instruction. A locked RMW load would also demand write permission."""
    changed = replace_once(DYN / "backend/x64/emit_x64_memory.h",
        "const void* EmitReadMemoryMov(BlockOfCode& code, int value_idx, const Xbyak::RegExp& addr, bool ordered) {\n    if (ordered) {",
        "const void* EmitReadMemoryMov(BlockOfCode& code, int value_idx, const Xbyak::RegExp& addr, bool ordered) {\n"
        "    if (ordered && bitsize == 128) {  // " + MARK + ": mov is a load-acquire on x64", "mov is a load-acquire")
    changed += replace_once(DYN / "frontend/A64/translate/impl/system.cpp",
        "bool TranslatorVisitor::DMB(Imm<4> /*CRm*/) {\n    ir.DataMemoryBarrier();",
        "bool TranslatorVisitor::DMB(Imm<4> CRm) {\n    // " + MARK + ": CRm<1:0> 01 = LD, 10 = ST.\n"
        "    const u32 types = CRm.ZeroExtend() & 3;\n    if (types == 1 || types == 2) return true;\n    ir.DataMemoryBarrier();",
        "CRm<1:0> 01 = LD")
    return changed


def patch_block_hook() -> int:
    """Report emitted blocks to the profiler instead of formatting perf-map names."""
    return replace_once(DYN / "backend/x64/emit_x64.cpp",
        "    PerfMapRegister(entrypoint, code.getCurr(), LocationDescriptorToFriendlyName(descriptor));\n",
        "    if (const auto hook = ipa_block_hook.load(std::memory_order_relaxed)) hook(entrypoint, code.getCurr(), descriptor.Value());  // " + MARK + "\n",
        "ipa_block_hook.load") + replace_once(DYN / "backend/x64/emit_x64.cpp",
        "namespace Dynarmic::Backend::X64 {\n",
        "#include <atomic>\nextern \"C\" std::atomic<void (*)(const void*, const void*, std::uint64_t)> ipa_block_hook;\n"
        "std::atomic<void (*)(const void*, const void*, std::uint64_t)> ipa_block_hook{nullptr};\n\nnamespace Dynarmic::Backend::X64 {\n",
        'extern "C" std::atomic')


def patch_shared_code() -> int:
    sys.path.insert(0, str(ROOT / "native/dynarmic_ext"))
    import shared_code_patch
    return shared_code_patch.apply(DYN, ROOT / "native/dynarmic_ext")


def install_superblocks() -> int:
    source = ROOT / "native" / "dynarmic_ext" / "superblocks"
    changed = int(replace_once(DYN / "interface/A64/config.h",
        "    // Reads through these callbacks may not be aligned.",
        """    // Read executable words for the persistent block hash, with the same permissions as MemoryReadCode.
    virtual bool MemoryReadCodeWords(VAddr address, std::uint32_t* out, std::size_t count) {
        for (std::size_t i = 0; i < count; ++i) {
            const auto word = MemoryReadCode(address + i * sizeof(*out));
            if (!word) return false;
            out[i] = *word;
        }
        return true;
    }

    // Reads through these callbacks may not be aligned.""", "virtual bool MemoryReadCodeWords("))
    for file in sorted(f for f in source.rglob("*") if f.is_file()):
        target = DYN / file.relative_to(source)
        if target.read_bytes() != file.read_bytes():
            shutil.copyfile(file, target)
            changed += 1
    interface = EXT.parent / "a64_interface.cpp"
    target = DYN / "backend" / "x64" / "a64_interface.cpp"
    if target.read_bytes() != interface.read_bytes():
        shutil.copyfile(interface, target)
        changed += 1
    return changed


def main() -> None:
    if not DYN.exists():
        sys.exit(f"missing {DYN}")
    # The complete files of step 7 contain the results of the steps before.
    if "IsSideExit" in (DYN / "ir" / "microinstruction.h").read_text(encoding="utf-8"):
        print(f"blocks with side exits: {install_superblocks()} file(s)")
        return
    print(f"decoder entries newly enabled: {patch_decoder()} (total wanted {len(ENABLE)})")
    print(f"MRS counter cases added: {patch_mrs()}")
    print(f"LDAPR entry added: {patch_ldapr()}")
    print(f"extension source registered: {install_ext()} (file copied)")
    print(f"EL0 top-byte ignore for data accesses: {patch_user_data_tbi()}")
    print(f"scalar FP16 compare: {patch_half_compare()}")
    print(f"inline LSE atomics: {patch_inline_atomics()} file(s)")
    print(f"emitted block hook: {patch_block_hook()} file(s)")
    print(f"host memory ordering: {patch_host_ordering()} file(s)")
    print(f"code shared by threads and launches: {patch_shared_code()} file(s)")
    print(f"blocks with side exits: {install_superblocks()} file(s)")


if __name__ == "__main__":
    main()
