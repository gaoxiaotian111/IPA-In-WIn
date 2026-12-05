"""Builds a test .metallib from samples/native/air/ without Apple's compiler.

Clang compiles OpenCL C to LLVM bitcode. OpenCL and AIR use the same address
spaces and vector layouts. This script adds the entry points and the "air.*"
metadata that Apple's front end writes, and packs one module per function.
"""
from __future__ import annotations

import hashlib
import struct
import sys
from pathlib import Path

sys.path.insert(0, str(Path(__file__).resolve().parent))
from build_native_samples import BIN, SAMPLES, VARIANTS, SDK, run  # noqa: E402

AIR = SAMPLES / "air"


def buffer(slot: int, access: str = "read", kind: str = "uint4") -> str:
    return f'!"air.buffer", !"air.location_index", i32 {slot}, i32 1, !"air.{access}", !"air.arg_type_name", !"{kind}"'


def texture(slot: int, kind: str) -> str:
    access = "air.write" if "write" in kind else "air.sample"
    return f'!"air.texture", !"air.location_index", i32 {slot}, i32 1, !"{access}", !"air.arg_type_name", !"{kind}"'


def sampler(slot: int) -> str:
    return f'!"air.sampler", !"air.location_index", i32 {slot}, i32 1, !"air.arg_type_name", !"sampler"'


def value(name: str, kind: str) -> str:
    return f'!"air.{name}", !"air.arg_type_name", !"{kind}"'


def attribute(slot: int, kind: str) -> str:
    return (f'!"air.vertex_input", !"air.location_index", i32 {slot}, i32 1, !"generated(x)", '
            f'!"air.arg_type_name", !"{kind}"')


def varying(name: str, kind: str, flat: bool = False) -> str:
    how = '!"air.flat"' if flat else '!"air.center", !"air.perspective"'
    return f'!"air.fragment_input", !"user({name})", {how}, !"air.arg_type_name", !"{kind}"'


TARGET = [('<4 x half>', 0, '!"air.render_target", i32 0, !"air.arg_type_name", !"half4"')]
F4, GLOBAL, CONST = "<4 x float>", "ptr addrspace(1)", "ptr addrspace(2)"
# name: (source, stage, body, arguments [(type, metadata)], results [(type, offset, metadata)], size of the result structure)
FUNCTIONS = {
    "probe": ("probe", "kernel", None, [(GLOBAL, buffer(0, "read_write")), (CONST, buffer(1)), (GLOBAL, buffer(2)),
                                        ("i32", value("thread_position_in_grid", "uint"))], [], 0),
    "groups": ("stages", "kernel", None, [
        (GLOBAL, buffer(0, "read_write")), (GLOBAL, buffer(1, "read_write")), ("i32", value("thread_position_in_grid", "uint")),
        ("i32", value("thread_index_in_threadgroup", "uint")), ("<3 x i32>", value("threadgroup_position_in_grid", "uint3")),
        ("<3 x i32>", value("threads_per_threadgroup", "uint3"))], [], 0),
    "image": ("stages", "kernel", None, [
        (GLOBAL, texture(0, "texture2d<float, sample>")), (GLOBAL, texture(1, "texture2d<float, write>")), (CONST, sampler(0)),
        ("<2 x i32>", value("thread_position_in_grid", "uint2"))], [], 0),
    "integer_pixels": ("stages", "kernel", None, [
        (GLOBAL, texture(0, "texture2d<uint, sample>")), (CONST, sampler(0)),
        (GLOBAL, buffer(0, "read_write")), ("i32", value("thread_position_in_grid", "uint"))], [], 0),
    "gradient_pixels": ("stages", "kernel", None, [
        (GLOBAL, texture(0, "texture2d<float, sample>")), (CONST, sampler(0)),
        (GLOBAL, buffer(0, "read_write", "float")), ("i32", value("thread_position_in_grid", "uint"))], [], 0),
    "point_vertex": ("stages", "vertex", "point_vertex_body", [("i32", value("vertex_id", "uint"))], [
        (F4, 0, '!"air.position", !"air.arg_type_name", !"float4"'),
        ("float", 16, '!"air.point_size", !"air.arg_type_name", !"float"'),
        ("float", 20, '!"air.vertex_output", !"user(tone)", !"air.arg_type_name", !"float"')], 32),
    "point_fragment": ("stages", "fragment", "point_fragment_body", [
        ("<2 x float>", value("point_coord", "float2")), ("float", varying("tone", "float"))], TARGET, 8),
    "vertex_main": ("stages", "vertex", "vertex_body", [
        ("<3 x float>", attribute(0, "float3")), ("<4 x half>", attribute(1, "half4")), (CONST, buffer(2, kind="float4")),
        ("i32", value("vertex_id", "uint")), ("i32", value("instance_id", "uint"))], [
        (F4, 0, '!"air.position", !"air.arg_type_name", !"float4"'),
        ("<2 x float>", 16, '!"air.vertex_output", !"user(uv)", !"air.arg_type_name", !"float2"'),
        ("<3 x float>", 32, '!"air.vertex_output", !"user(color)", !"air.arg_type_name", !"float3"'),
        ("i32", 48, '!"air.vertex_output", !"user(id)", !"air.arg_type_name", !"uint"')], 64),
    # The fragment functions take the varyings in another order, or not at all.
    "textured": ("stages", "fragment", "textured_body", [
        (F4, value("position", "float4")), ("<3 x float>", varying("color", "float3")), ("<2 x float>", varying("uv", "float2")),
        ("i32", varying("id", "uint", True)), (GLOBAL, texture(3, "texture2d<float, sample>")), (CONST, sampler(1)),
        (CONST, buffer(0, kind="float4"))], TARGET, 8),
    "blend": ("stages", "fragment", "blend_body", [
        ("<4 x half>", '!"air.render_target", i32 0, !"air.arg_type_name", !"half4"'), (CONST, buffer(0, kind="float4"))], TARGET, 8),
    "shadow": ("stages", "fragment", "shadow_body", [
        (F4, value("position", "float4")), (GLOBAL, texture(0, "depth2d<float, sample>")), (CONST, sampler(0))], TARGET, 8),
    "unlinked": ("stages", "fragment", "unlinked_body", [("<3 x float>", varying("missing", "float3"))], TARGET, 8),
}
# Threadgroup variables declared in a kernel.
SHARED = {"groups": ["[8 x i32]", "i32"]}
TYPES = {"vertex": 0, "fragment": 1, "kernel": 2}


def module(ir: str, name: str) -> str:
    _, stage, body, arguments, results, size = FUNCTIONS[name]
    # Keep one entry point; the optimizer drops the others.
    ir = ir.replace("define dso_local spir_func", "define internal spir_func").replace("dso_local ", "")
    ir = "\n".join(line for line in ir.splitlines() if not line.startswith(("!opencl", "target triple")) and
                   not (line.startswith("declare") and ("@any4" in line or "@all4" in line))) + "\n"
    for kind in ("any", "all"): # OpenCL C has no vectors of bool
        if f"@{kind}4(" in ir:
            ir += (f"declare i1 @air.{kind}.v4i1(<4 x i1>)\ndefine internal spir_func i32 @{kind}4(<4 x i32> %m) {{\n"
                   f"  %b = icmp ne <4 x i32> %m, zeroinitializer\n  %r = call i1 @air.{kind}.v4i1(<4 x i1> %b)\n"
                   "  %i = zext i1 %r to i32\n  ret i32 %i\n}\n")
    signature = ", ".join(f"{t} %a{i}" for i, (t, _) in enumerate(arguments))
    passed = ", ".join(f"{t} %a{i}" for i, (t, _) in enumerate(arguments))
    result = "<{ " + ", ".join(t for t, _, _ in results) + " }>" if results else "void"
    for i, kind in enumerate(SHARED.get(name, [])):
        ir += f"@shared{i} = internal addrspace(3) global {kind} undef, align 4\n"
        passed += f", ptr addrspace(3) @shared{i}"
    if body:
        ir += f"define {result} @{name}_air({signature}) {{\n  %r = alloca [{size} x i8], align 16\n"
        ir += f"  call spir_func void @{body}(ptr %r, {passed})\n"
        last = "undef"
        for i, (t, offset, _) in enumerate(results):
            ir += f"  %p{i} = getelementptr i8, ptr %r, i64 {offset}\n  %v{i} = load {t}, ptr %p{i}, align 8\n"
            ir += f"  %s{i} = insertvalue {result} {last}, {t} %v{i}, {i}\n"
            last = f"%s{i}"
        ir += f"  ret {result} {last}\n}}\n"
    else:
        ir += f"define void @{name}_air({signature}) {{\n  call spir_func void @{name}({passed})\n  ret void\n}}\n"
    nodes: list[str] = []

    def node(text: str) -> str:
        nodes.append(text)
        return f"!{9000 + len(nodes) - 1}"
    inputs = node("!{" + ", ".join([node(f"!{{i32 {i}, {text}}}") for i, (_, text) in enumerate(arguments)]) + "}")
    outputs = node("!{" + ", ".join([node("!{" + text + "}") for _, _, text in results]) + "}")
    entry = node(f"!{{ptr @{name}_air, {outputs}, {inputs}}}")
    return (ir + f"!air.{stage} = !{{{entry}}}\n!air.version = !{{{node('!{i32 2, i32 5, i32 0}')}}}\n" +
            "".join(f"!{9000 + i} = {text}\n" for i, text in enumerate(nodes)))


def pack(functions: list[tuple[str, int, bytes]]) -> bytes:
    """The container read by native/src/metallib.cpp."""
    entries, code = b"", b""
    for name, kind, bitcode in functions:
        def field(tag: bytes, data: bytes) -> bytes:
            return tag + struct.pack("<H", len(data)) + data
        body = (field(b"NAME", name.encode() + b"\0") + field(b"TYPE", bytes([kind])) +
                field(b"HASH", hashlib.sha256(bitcode).digest()) + field(b"MDSZ", struct.pack("<Q", len(bitcode))) +
                field(b"OFFT", struct.pack("<QQQ", 0, 0, len(code))) + field(b"VERS", struct.pack("<HHHH", 2, 5, 3, 0)) + b"ENDT")
        entries += struct.pack("<I", len(body) + 4) + body
        code += bitcode + b"\0" * (-len(bitcode) % 16)
    listing = struct.pack("<I", len(functions)) + entries
    start = 88 + len(listing)
    start += -start % 16
    header = b"MTLB" + bytes([1, 0x80, 2, 0, 7, 0, 0, 0x82, 16, 0, 0, 0])
    header += struct.pack("<9Q", start + len(code), 88, len(listing), start, 0, start, 0, start, len(code))
    return (header + listing).ljust(start, b"\0") + code


def build(out: Path, work: Path) -> Path:
    """Writes the library to `out`. `work` keeps the intermediate files."""
    work.mkdir(parents=True, exist_ok=True)
    compiler = str(BIN / "clang.exe")
    sources = {}
    for name in ("probe", "stages"):
        run([compiler, "-x", "cl", "-cl-std=CL2.0", "-target", "spir64", "-Xclang", "-finclude-default-header", "-O2", "-Wall",
             "-ffp-contract=off", "-S", "-emit-llvm", str(AIR / f"{name}.cl"), "-o", str(work / f"{name}.ll")])
        sources[name] = (work / f"{name}.ll").read_text(encoding="utf-8")
    functions = []
    for name, (source, stage, *_) in FUNCTIONS.items():
        path, bitcode = work / f"{name}.air.ll", work / f"{name}.bc"
        path.write_text(module(sources[source], name), encoding="utf-8")
        run([compiler, "-x", "ir", "-target", "spir64", "-O1", "-Wno-override-module", "-c", "-emit-llvm", str(path), "-o", str(bitcode)])
        functions.append((name, TYPES[stage], bitcode.read_bytes()))
    out.write_bytes(pack(functions))
    return out


def build_cpu_object(out: Path) -> Path:
    """probe.cl for the guest CPU, to compare with the GPU's results."""
    run([str(BIN / "clang.exe"), "-x", "cl", "-cl-std=CL2.0", "-target", VARIANTS["legacy"]["target"], "-isysroot", str(SDK),
         "-Xclang", "-cl-ext=+cl_khr_fp16", "-Xclang", "-finclude-default-header", "-O2", "-Wall", "-ffp-contract=off", "-c", str(AIR / "probe.cl"), "-o", str(out)])
    return out


if __name__ == "__main__":
    from build_native_samples import OUT
    OUT.mkdir(parents=True, exist_ok=True)
    print(build(OUT / "probe.metallib", OUT / "air"))
    print(build_cpu_object(OUT / "air" / "probe_cpu.o"))
