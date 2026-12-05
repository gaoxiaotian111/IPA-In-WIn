"""Random ARM64 functions, run by two configurations of the translator.

Blocks that continue after conditional branches, keep comparisons in host flags
and store registers only where they leave must compute what the plain
translation of `--precise` runs computes. The functions are generated from a
fixed seed; a difference is narrowed down to one function.
"""
from __future__ import annotations

import argparse
import json
import random
import subprocess
import sys
import tempfile
from pathlib import Path

ROOT = Path(__file__).resolve().parents[1]
sys.path.insert(0, str(ROOT / "scripts"))
from build_native_samples import VARIANTS, clang, info_plist, run  # noqa: E402

RUNNER = ROOT / ".build/native/Release/ipa-runner.exe"
CONDITIONS = "eq ne cs cc mi pl vs vc hi ls ge lt gt le".split()

DRIVER = """
#include <stdint.h>
#include <string.h>
typedef struct { uint64_t x[17], nzcv; __attribute__((aligned(16))) uint64_t v[16]; uint8_t memory[1024]; } State;
extern void (*const random_functions[])(void);
extern const uint64_t random_function_count;
void random_enter(State *state, void (*function)(void));
static State state;
static uint64_t next(uint64_t *s) { *s ^= *s << 13; *s ^= *s >> 7; *s ^= *s << 17; return *s; }
static const uint64_t special[] = {0, 1, 2, ~0ull, 0x80000000, 0x7fffffff, 1ull << 63, ~0ull >> 1, 0xffffffff, 0x100000000, 0x80, 0xff, 0xffff};
static const float floats[] = {0, -0.0f, 1, -1, 0.5f, 3.25f, 1e20f, -1e-20f, 123456, -7};
__attribute__((used, visibility("default"))) uint64_t random_code(uint64_t from, uint64_t to, uint64_t rounds) {
    uint64_t hash = 0;
    for (uint64_t i = from; i < to && i < random_function_count; ++i)
        for (uint64_t round = 0; round < rounds; ++round) {
            uint64_t s = i * 1000003 + round * 77 + 12345;
            for (int k = 0; k < 8; ++k) next(&s);
            for (int k = 0; k < 17; ++k) { const uint64_t v = next(&s); state.x[k] = v & 3 ? (v >> 8) >> (v & 48) : special[(v >> 8) % 13]; }
            state.nzcv = next(&s) & 0xf0000000;
            for (int k = 0; k < 16; ++k) {
                const uint64_t v = next(&s);
                if (v & 1) { const double d = floats[(v >> 8) % 10]; memcpy(&state.v[k], &d, 8); }
                else memcpy(&state.v[k], &floats[(v >> 8) % 10], 4), memcpy((char *)&state.v[k] + 4, &floats[(v >> 16) % 10], 4);
            }
            for (int k = 0; k < 1024; k += 8) { const uint64_t v = next(&s); memcpy(state.memory + k, &v, 8); }
            random_enter(&state, random_functions[i]);
            const uint64_t *p = (const uint64_t *)&state;
            for (unsigned k = 0; k < sizeof state / 8; ++k) hash = (hash ^ p[k]) * 0x9E3779B97F4A7C15ull, hash ^= hash >> 29;
        }
    return hash;
}
/* One value of the state after a function, to compare what differs. */
__attribute__((used, visibility("default"))) uint64_t random_state(uint64_t function, uint64_t round, uint64_t word) {
    uint64_t s = 0; (void)s;
    random_code(function, function + 1, round + 1);
    return ((const uint64_t *)&state)[word];
}
int main(void) { return 0; }
__asm__(
".text\\n.p2align 2\\n.globl _random_enter\\n_random_enter:\\n"
"stp x29,x30,[sp,#-96]!\\nstp x19,x20,[sp,#16]\\nstp x21,x22,[sp,#32]\\nstp x23,x24,[sp,#48]\\nstr x0,[sp,#64]\\nstr x1,[sp,#72]\\n"
"mov x22,x0\\nadd x19,x0,#272\\n"
"ldp q0,q1,[x22,#144]\\nldp q2,q3,[x22,#176]\\nldp q4,q5,[x22,#208]\\nldp q6,q7,[x22,#240]\\n"
"ldr x9,[x22,#136]\\nmsr nzcv,x9\\nmov x21,x1\\nadd x20,x19,#256\\n"
"ldp x0,x1,[x22]\\nldp x2,x3,[x22,#16]\\nldp x4,x5,[x22,#32]\\nldp x6,x7,[x22,#48]\\nldp x8,x9,[x22,#64]\\nldp x10,x11,[x22,#80]\\nldp x12,x13,[x22,#96]\\nldp x14,x15,[x22,#112]\\n"
"blr x21\\n"
"mov x22,x0\\nldr x0,[sp,#64]\\nstr x22,[x0]\\nstr x1,[x0,#8]\\nstp x2,x3,[x0,#16]\\nstp x4,x5,[x0,#32]\\nstp x6,x7,[x0,#48]\\nstp x8,x9,[x0,#64]\\nstp x10,x11,[x0,#80]\\nstp x12,x13,[x0,#96]\\nstp x14,x15,[x0,#112]\\n"
"mrs x9,nzcv\\nstr x9,[x0,#136]\\nsub x20,x20,x19\\nstr x20,[x0,#128]\\n"
"stp q0,q1,[x0,#144]\\nstp q2,q3,[x0,#176]\\nstp q4,q5,[x0,#208]\\nstp q6,q7,[x0,#240]\\n"
"ldp x19,x20,[sp,#16]\\nldp x21,x22,[sp,#32]\\nldp x23,x24,[sp,#48]\\nldp x29,x30,[sp],#96\\nret\\n");
"""


class Generator:
    def __init__(self, seed: int):
        self.r = random.Random(seed)

    def x(self, size=None):
        return f"{size or self.r.choice('xxw')}{self.r.randrange(16)}"

    def pair(self):
        """The size and three registers."""
        s = self.r.choice("xxw")
        return s, *(f"{s}{self.r.randrange(16)}" for _ in range(3))

    def flags(self):
        s, a, b, c = self.pair()
        r = self.r
        shift = r.choice(["", "", f", {r.choice(['lsl', 'lsr', 'asr'])} #{r.randrange(64 if s == 'x' else 32)}"])
        extend = f"w{r.randrange(16)}, {r.choice(['uxtb', 'uxth', 'uxtw', 'sxtb', 'sxth', 'sxtw'])} #{r.randrange(5)}"
        near = r.choice([0, 0, 1, 2, 255, 4095])
        return r.choice([
            lambda: f"cmp {a}, #{near}", lambda: f"cmn {a}, #{near}", lambda: f"cmp {a}, {b}{shift}", lambda: f"cmn {a}, {b}",
            lambda: f"subs {c}, {a}, {b}{shift}", lambda: f"adds {c}, {a}, {b}{shift}", lambda: f"subs {c}, {a}, #{near}", lambda: f"adds {c}, {a}, #{near}",
            lambda: f"tst {a}, {b}{shift}", lambda: f"tst {a}, #{r.choice([1, 3, 0x80, 0xff, 0xf0])}", lambda: f"ands {c}, {a}, {b}", lambda: f"bics {c}, {a}, {b}",
            lambda: f"ands {c}, {a}, #{r.choice([1, 7, 0xff00])}", lambda: f"cmp {a}, {extend}", lambda: f"cmp {a}, {a}",
            lambda: f"ccmp {a}, {b}, #{r.randrange(16)}, {r.choice(CONDITIONS)}", lambda: f"ccmn {a}, #{r.randrange(32)}, #{r.randrange(16)}, {r.choice(CONDITIONS)}",
            lambda: f"adcs {c}, {a}, {b}", lambda: f"sbcs {c}, {a}, {b}", lambda: f"adc {c}, {a}, {b}", lambda: f"sbc {c}, {a}, {b}", lambda: f"ngcs {c}, {a}",
            lambda: f"fcmp {self.fp()}", lambda: f"fcmpe {self.fp()}", lambda: f"fcmp {'sd'[r.randrange(2)]}{r.randrange(8)}, #0.0",
            lambda: f"mrs x{r.randrange(16)}, nzcv", lambda: f"and x16, x{r.randrange(16)}, #0xf0000000\nmsr nzcv, x16",
        ])()

    def fp(self):
        k = self.r.choice("sd")
        return f"{k}{self.r.randrange(8)}, {k}{self.r.randrange(8)}"

    def use_flags(self):
        s, a, b, c = self.pair()
        k = self.r.choice("sd")
        cond = self.r.choice(CONDITIONS)
        return self.r.choice([
            f"csel {a}, {b}, {c}, {cond}", f"csinc {a}, {b}, {c}, {cond}", f"csinv {a}, {b}, {c}, {cond}", f"csneg {a}, {b}, {c}, {cond}",
            f"cset {a}, {cond}", f"csetm {a}, {cond}", f"csel {a}, {b}, {s}zr, {cond}",
            f"fcsel {k}{self.r.randrange(8)}, {k}{self.r.randrange(8)}, {k}{self.r.randrange(8)}, {cond}"])

    def integer(self):
        s, a, b, c = self.pair()
        r = self.r
        bits = 64 if s == "x" else 32
        lsb = r.randrange(bits)
        width = r.randrange(1, bits - lsb + 1)
        n = r.randrange(16)
        return r.choice([
            f"add {a}, {b}, {c}", f"sub {a}, {b}, {c}", f"add {a}, {b}, #{r.randrange(4096)}", f"sub {a}, {b}, #{r.randrange(4096)}",
            f"add {a}, {b}, {c}, lsl #{r.randrange(bits)}", f"and {a}, {b}, {c}", f"orr {a}, {b}, {c}", f"eor {a}, {b}, {c}, ror #{r.randrange(bits)}",
            f"bic {a}, {b}, {c}", f"orn {a}, {b}, {c}", f"mul {a}, {b}, {c}", f"madd {a}, {b}, {c}, {a}", f"msub {a}, {b}, {c}, {a}",
            f"lsl {a}, {b}, {c}", f"lsr {a}, {b}, {c}", f"asr {a}, {b}, {c}", f"ror {a}, {b}, {c}", f"lsr {a}, {b}, #{lsb}", f"lsl {a}, {b}, #{lsb}",
            f"ubfx {a}, {b}, #{lsb}, #{width}", f"sbfx {a}, {b}, #{lsb}, #{width}", f"bfi {a}, {b}, #{lsb}, #{width}", f"bfxil {a}, {b}, #{lsb}, #{width}",
            f"ubfiz {a}, {b}, #{lsb}, #{width}", f"extr {a}, {b}, {c}, #{lsb}", f"clz {a}, {b}", f"rbit {a}, {b}", f"rev {a}, {b}",
            f"uxtb w{n}, w{r.randrange(16)}", f"sxtw x{n}, w{r.randrange(16)}", f"sxth x{n}, w{r.randrange(16)}", f"mov {a}, {b}", f"mov w{n}, w{r.randrange(16)}",
            f"mov {a}, #{r.randrange(65536)}", f"movk {a}, #{r.randrange(65536)}, lsl #16", f"mvn {a}, {b}", f"neg {a}, {b}",
            f"udiv {a}, {b}, {c}", f"sdiv {a}, {b}, {c}", f"umulh x{n}, x{r.randrange(16)}, x{r.randrange(16)}", f"smull x{n}, w{r.randrange(16)}, w{r.randrange(16)}"])

    def memory(self):
        r = self.r
        n = r.randrange(16)
        kind = r.choice([("ldr", "x", 8), ("str", "x", 8), ("ldr", "w", 4), ("str", "w", 4), ("ldrb", "w", 1), ("strb", "w", 1), ("ldrh", "w", 2), ("strh", "w", 2),
                         ("ldrsb", "x", 1), ("ldrsh", "w", 2), ("ldrsw", "x", 4), ("ldr", "s", 4), ("str", "s", 4), ("ldr", "d", 8), ("str", "d", 8), ("ldr", "q", 16), ("str", "q", 16)])
        op, size, width = kind
        reg = f"{size}{r.randrange(8) if size in 'sdq' else n}"
        form = r.randrange(6)
        if form < 3: return f"{op} {reg}, [x19, #{r.randrange(0, 240 // width) * width}]"
        if form == 3: return f"and x16, x{r.randrange(16)}, #0x78\n{op} {reg}, [x19, x16]"
        if form == 4:
            step = r.choice([width, -width]) if width < 16 else 16
            return f"{op} {reg}, [x20], #{step}\nsub x16, x20, x19\nand x16, x16, #0x1f0\nadd x20, x19, x16"
        o = r.randrange(0, 16) * 8
        return r.choice([f"ldp x{n}, x{(n + 1) % 16}, [x19, #{o}]", f"stp x{n}, x{(n + 5) % 16}, [x19, #{o}]", f"stp w{n}, w{(n + 5) % 16}, [x19, #{o}]",
                         f"stp d{r.randrange(8)}, d{r.randrange(8)}, [x19, #{o}]", f"ldp s0, s{r.randrange(1, 8)}, [x19, #{o}]"])

    def vector(self):
        r = self.r
        k = r.choice("sd")
        a, b, c = (r.randrange(8) for _ in range(3))
        i = {"s": "w", "d": "x"}[k]
        return r.choice([
            f"fadd {k}{a}, {k}{b}, {k}{c}", f"fsub {k}{a}, {k}{b}, {k}{c}", f"fmul {k}{a}, {k}{b}, {k}{c}", f"fdiv {k}{a}, {k}{b}, {k}{c}",
            f"fmadd {k}{a}, {k}{b}, {k}{c}, {k}{a}", f"fneg {k}{a}, {k}{b}", f"fabs {k}{a}, {k}{b}", f"fmov {k}{a}, {k}{b}", f"fmov {k}{a}, {i}{r.randrange(16)}",
            f"fmov {i}{r.randrange(16)}, {k}{b}", f"fmov {k}{a}, #1.5", f"fcvt d{a}, s{b}", f"fcvt s{a}, d{b}", f"scvtf {k}{a}, w{r.randrange(16)}", f"fcvtzs w{r.randrange(16)}, {k}{b}",
            f"fmin {k}{a}, {k}{b}, {k}{c}", f"fmax {k}{a}, {k}{b}, {k}{c}",
            f"fadd v{a}.4s, v{b}.4s, v{c}.4s", f"fmul v{a}.4s, v{b}.4s, v{c}.s[{r.randrange(4)}]", f"add v{a}.4s, v{b}.4s, v{c}.4s", f"eor v{a}.16b, v{b}.16b, v{c}.16b",
            f"mov v{a}.s[{r.randrange(4)}], w{r.randrange(16)}", f"mov v{a}.s[{r.randrange(4)}], v{b}.s[{r.randrange(4)}]", f"umov w{r.randrange(16)}, v{b}.b[{r.randrange(16)}]", f"dup v{a}.2d, x{r.randrange(16)}",
            f"movi v{a}.2d, #0", f"addp v{a}.16b, v{b}.16b, v{c}.16b", f"cmeq v{a}.16b, v{b}.16b, v{c}.16b", f"mov v{a}.16b, v{b}.16b", f"mov v{a}.d[1], v{b}.d[0]"])

    def branch(self, label):
        s = self.r.choice("xw")
        n = self.r.randrange(16)
        bit = self.r.randrange(64 if s == "x" else 32) if self.r.randrange(2) else self.r.randrange(4)
        return self.r.choice([f"b.{self.r.choice(CONDITIONS)} {label}"] * 4 + [f"cbz {s}{n}, {label}", f"cbnz {s}{n}, {label}", f"tbz {s}{n}, #{bit}, {label}", f"tbnz {s}{n}, #{bit}, {label}"])

    def function(self, index):
        r = self.r
        lines = [f".p2align 2\n_random_{index}:"]
        loop = r.randrange(4) == 0
        calls = index and r.randrange(3) == 0
        if calls: lines.append("stp x29, x30, [sp, #-16]!")
        if loop: lines.append(f"str x17, [sp, #-16]!\nmov x17, #{r.randrange(2, 6)}\nL{index}_loop:")
        size = r.choice([6, 12, 30, 60])
        pending = []
        for at in range(size):
            for p in [p for p in pending if p[0] <= at]:
                lines.append(f"L{index}_{p[1]}:")
                pending.remove(p)
            pick = r.randrange(100)
            if pick < 22: lines.append(self.flags())
            elif pick < 34: lines.append(self.use_flags())
            elif pick < 50:
                name = len(lines)
                if r.randrange(2): lines.append(self.flags())
                lines.append(self.branch(f"L{index}_{name}"))
                pending.append((at + r.randrange(1, 12), name))
            elif pick < 72: lines.append(self.integer())
            elif pick < 88: lines.append(self.memory())
            elif calls and pick < 91: lines.append(f"bl _random_{r.choice(self.leaves)}")
            else: lines.append(self.vector())
        for p in pending: lines.append(f"L{index}_{p[1]}:")
        if loop: lines.append(r.choice(["sub x17, x17, #1\ncbnz x17, ", "subs x17, x17, #1\nb.ne ", "subs w17, w17, #1\nb.gt "]) + f"L{index}_loop\nldr x17, [sp], #16")
        if calls: lines.append("ldp x29, x30, [sp], #16")
        else: self.leaves = (self.leaves + [index])[-20:]
        lines.append("ret")
        return "\n".join(lines)

    def program(self, count):
        self.leaves = [0]
        functions = []
        for i in range(count):
            functions.append(self.function(i))
        text = ".text\n" + "\n".join(functions) + "\n.section __DATA,__const\n.p2align 3\n.globl _random_functions\n_random_functions:\n"
        text += "".join(f".quad _random_{i}\n" for i in range(count)) + f".globl _random_function_count\n_random_function_count: .quad {count}\n"
        return functions, text


def build(out: Path, seed: int, count: int):
    app = out / "NativeRandomCode.app"
    app.mkdir(parents=True, exist_ok=True)
    functions, text = Generator(seed).program(count)
    (out / "random_functions.s").write_text(text, encoding="utf-8")
    (out / "random_driver.c").write_text(DRIVER, encoding="utf-8")
    run(clang(VARIANTS["legacy"], "-Wl,-no_fixup_chains", "-fno-stack-protector", str(out / "random_driver.c"), str(out / "random_functions.s"), "-o", str(app / "NativeRandomCode")))
    info_plist(app, "NativeRandomCode")
    return app, functions


def verify_fp_conditions(out: Path):
    """Check both FP widths and all conditions against the ARM NZCV truth table."""
    app = out / "NativeFPConditions.app"
    app.mkdir(parents=True, exist_ok=True)
    assembly = [".text", ".globl _check_fp_conditions", "_check_fp_conditions:", "mov x0, #0"]
    number = 0
    for reg, bits, one, neg_one, neg_zero, nan, snan, inf in (
        ("s", "w", 0x3f800000, 0xbf800000, 1 << 31, 0x7fc00000, 0x7f800001, 0x7f800000),
        ("d", "x", 0x3ff0000000000000, 0xbff0000000000000, 1 << 63,
         0x7ff8000000000000, 0x7ff0000000000001, 0x7ff0000000000000),
    ):
        for lhs, rhs, nzcv in ((one, neg_one, 2), (neg_one, one, 8), (0, neg_zero, 6),
                               (inf, inf, 6), (nan, one, 3), (one, snan, 3)):
            for i, value in enumerate((lhs, rhs)):
                assembly.append(f"mov {bits}9, #{value & 0xffff}")
                for shift in range(16, 32 if bits == "w" else 64, 16):
                    assembly.append(f"movk {bits}9, #{(value >> shift) & 0xffff}, lsl #{shift}")
                assembly.append(f"fmov {reg}{i}, {bits}9")
            n, z, c, v = (bool(nzcv & mask) for mask in (8, 4, 2, 1))
            truth = (z, not z, c, not c, n, not n, v, not v, c and not z, not c or z,
                     n == v, n != v, not z and n == v, z or n != v)
            for cond, taken in zip(CONDITIONS, truth):
                number += 1
                # Capture NZCV on both exit paths, and check a select from a fresh compare.
                assembly.extend((f"mov x0, #{number}", f"fcmp {reg}0, {reg}1", f"b.{cond} 1f",
                                 "mov w10, #0", "b 2f", "1: mov w10, #1", "2: mrs x11, nzcv",
                                 "lsr x11, x11, #28", f"cmp w11, #{nzcv}", "b.ne 9f",
                                 f"cmp w10, #{int(taken)}", "b.ne 9f", f"fcmpe {reg}0, {reg}1",
                                 f"cset w10, {cond}", f"cmp w10, #{int(taken)}", "b.ne 9f"))
    assembly.extend(("mov x0, #0", "9: ret", ".globl _main", "_main: b _check_fp_conditions"))
    source = out / "fp_conditions.s"
    source.write_text("\n".join(assembly) + "\n", encoding="utf-8")
    run(clang(VARIANTS["legacy"], "-Wl,-no_fixup_chains", str(source), "-o", str(app / "NativeFPConditions")))
    info_plist(app, "NativeFPConditions")
    for mode in ((), ("--fast-faults",)):
        result = call(RUNNER, app, mode, "check_fp_conditions")
        if result != 0:
            raise RuntimeError(f"FP condition check {result} in {mode or 'precise'}")
    print(f"{number} floating-point condition cases passed in both modes", flush=True)


def call(runner: Path, app: Path, options, symbol: str, *args: int):
    with tempfile.TemporaryDirectory() as directory:
        report = Path(directory) / "report.json"
        result = subprocess.run([str(runner), str(app), "--report", str(report), "--no-init", *options, "--call", symbol, *map(str, args)], capture_output=True,
                                timeout=300, creationflags=getattr(subprocess, "CREATE_NO_WINDOW", 0))
        try:
            outcome = json.loads(report.read_text(encoding="utf-8"))["result"]
        except (OSError, KeyError, ValueError):
            return f"runner stopped with {result.returncode:#x}: " + result.stderr.decode("utf-8", "replace")[-300:]
    if "call" in outcome and "result" in outcome["call"]:
        return outcome["call"]["result"]
    return "fault: " + str(outcome.get("fault", {}).get("what"))


def names():
    yield from (f"x{i}" for i in range(16))
    yield from ("x20", "nzcv")
    yield from (f"v{i // 2}.{'hl'[i % 2 == 0]}" for i in range(16))
    yield from (f"memory+{i * 8}" for i in range(128))


def compare(app: Path, count: int, rounds: int, plain=(), fast=("--fast-faults",), reference=None) -> list[dict]:
    reference = reference or RUNNER
    """The functions with a different result, most often none."""
    def same(a, b):
        expected = call(reference, app, plain, "random_code", a, b, rounds)
        actual = call(RUNNER, app, fast, "random_code", a, b, rounds)
        if isinstance(expected, str) or isinstance(actual, str):
            raise RuntimeError(f"functions [{a}, {b}): precise={expected}, fast={actual}")
        return expected == actual
    if same(0, count):
        return []
    found = []
    ranges = [(0, count)]
    while ranges and len(found) < 4:
        low, high = ranges.pop()
        if high - low == 1:
            found.append(low)
            continue
        middle = (low + high) // 2
        ranges += [r for r in ((middle, high), (low, middle)) if not same(*r)]
    out = []
    for function in found:
        entry = {"function": function}
        for round_ in range(rounds):
            a, b = call(reference, app, plain, "random_code", function, function + 1, round_ + 1), call(RUNNER, app, fast, "random_code", function, function + 1, round_ + 1)
            if a != b:
                entry |= {"round": round_, "plain": a, "fast": b}
                if not isinstance(b, str):
                    values = [(name, call(reference, app, plain, "random_state", function, round_, i), call(RUNNER, app, fast, "random_state", function, round_, i)) for i, name in enumerate(names()) if i < 34]
                    entry["differs"] = {name: f"{x:#x} {y:#x}" for name, x, y in values if x != y}
                break
        out.append(entry)
    return out


def main() -> int:
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--seed", type=int, default=1)
    parser.add_argument("--count", type=int, default=2000)
    parser.add_argument("--rounds", type=int, default=20)
    parser.add_argument("--seeds", type=int, default=1, help="number of programs, with consecutive seeds")
    parser.add_argument("--runner", type=Path, help="another build under test")
    args = parser.parse_args()
    global RUNNER
    RUNNER = (args.runner or RUNNER).resolve()
    out = ROOT / ".build/native-tests/random"
    verify_fp_conditions(out)
    for seed in range(args.seed, args.seed + args.seeds):
        app, functions = build(out, seed, args.count)
        different = compare(app, args.count, args.rounds)
        print(f"seed {seed}: {'same results' if not different else 'DIFFERENT'}", flush=True)
        for entry in different:
            print(functions[entry["function"]])
            print(json.dumps(entry, indent=1))
        if different:
            return 1
    return 0


if __name__ == "__main__":
    raise SystemExit(main())
