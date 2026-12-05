"""Translate a guest Metal source library into DXIL programs for the native runner."""
import hashlib
import json
from pathlib import Path
import re
import subprocess
import sys

from compile_native_msl import find_dxc, has_dxil
from msl_to_hlsl import Unsupported, closing, translate
import struct
import math


class CompilationError(ValueError):
    pass


SCALARS = {"float":(3,"f"), "half":(16,"e"), "int":(29,"i"), "uint":(33,"I"),
           "short":(37,"h"), "ushort":(41,"H"), "char":(45,"b"), "uchar":(49,"B"), "bool":(53,"?")}
CONSTANT = re.compile(r"\bconstant\s+(\w+)\s+(\w+)\s*\[\[\s*function_constant\s*\(\s*(\d+)\s*\)\s*\]\]\s*;")


def specialize(source, values, template):
    names, indices = set(), set()
    def replace(m):
        typ, name, index = m.groups()
        if typ not in SCALARS: raise Unsupported("Metal function constant type " + typ)
        if name in names or index in indices: raise CompilationError("duplicate function constant " + name)
        names.add(name)
        indices.add(index)
        expected, fmt = SCALARS[typ]
        entry = values.get("indexed",{}).get(index, values.get("named",{}).get(name))
        if template:
            return f"static const {typ} {name} = 0;"
        if entry is None: raise CompilationError("missing function constant " + name)
        if entry["type"] != expected: raise CompilationError("wrong function constant type for " + name)
        size = struct.calcsize("<"+fmt)
        value, = struct.unpack("<"+fmt,int(entry["bits"]).to_bytes(size,"little"))
        if typ in ("float","half") and not math.isfinite(value):
            raise Unsupported("nonfinite function constant " + name)
        token = ("true" if value else "false") if typ == "bool" else repr(value)
        if typ == "uint": token += "u"
        return f"static const {typ} {name} = {token};"
    result = CONSTANT.sub(replace,source)
    if "function_constant" in result:
        raise Unsupported("Metal function constant declaration or optional constant expression")
    return result


def stage_sources(source):
    # Preserve common types, functions and macros. Translate each entry with
    # only its own parameter/resource declarations in HLSL global scope.
    masked = re.sub(r"/\*.*?\*/|//[^\n]*", lambda m: re.sub(r"[^\n]", " ", m[0]), source, flags=re.S)
    functions = []
    for m in re.finditer(r"\b(vertex|fragment|kernel)\s+\w+\s+(\w+)\s*\(", masked):
        param_end = closing(masked, m.end()-1)
        brace = masked.find("{", param_end+1)
        if brace < 0: raise CompilationError("missing Metal function body")
        end = closing(masked, brace, "{", "}")+1
        functions.append((m.start(), end, m[2]))
    if not functions: raise Unsupported("Metal stage entry point")
    if len({name for _, _, name in functions}) != len(functions):
        raise CompilationError("duplicate Metal entry point")
    if len(functions) == 1:
        yield functions[0][2], source
        return
    pieces, cursor = [], 0
    for begin, end, _ in functions:
        pieces.append(source[cursor:begin])
        cursor = end
    pieces.append(source[cursor:])
    common = "\n".join(pieces)
    for begin, end, name in functions:
        yield name, common + "\n" + source[begin:end]


# D3D12 requires physical registers and component masks to agree at a stage
# boundary. MSL stage_in can omit or reorder the producer's user attributes.
INTERFACE_FIELD = re.compile(r"(?:(nointerpolation|linear|centroid|sample|noperspective)\s+)?"
                             r"(\w+)\s+(\w+)\s*:\s*(\w+)")


def struct_fields(hlsl, name):
    struct = re.search(r"\bstruct\s+" + re.escape(name) + r"\s*\{([^{}]*)\}\s*;", hlsl, re.S)
    if not struct:
        raise Unsupported("stage interface structure " + name)
    fields = []
    for declaration in struct[1].split(";"):
        if not declaration.strip():
            continue
        field = INTERFACE_FIELD.fullmatch(declaration.strip())
        if not field:
            raise Unsupported("stage interface field " + declaration.strip())
        modifier, typ, member, semantic = field.groups()
        fields.append((member, [modifier or "", typ, semantic.upper()]))
    return fields


def link_stage_interface(hlsl, meta, outputs):
    if not meta["profile"].startswith(("vs_", "ps_")):
        return hlsl
    name = meta["entry"]
    entry = re.search(r"\b(\w+)\s+(" + re.escape(name) + r")\s*\(([^()]*)\)\s*(:\s*\w+)?\s*\{", hlsl, re.S)
    if not entry:
        raise Unsupported("HLSL stage entry signature " + name)
    if meta["profile"].startswith("vs_"):
        meta["interface"] = [layout for _, layout in struct_fields(hlsl, entry[1])]
        return hlsl

    requested, arguments, assignments = {}, [], []
    for parameter in entry[3].split(","):
        if not parameter.strip():
            continue
        direct = INTERFACE_FIELD.fullmatch(parameter.strip())
        if direct:
            modifier, typ, member, semantic = direct.groups()
            fields = [(None, [modifier or "", typ, semantic.upper()])]
        else:
            pair = re.fullmatch(r"(\w+)\s+(\w+)", parameter.strip())
            if not pair:
                raise Unsupported("HLSL fragment parameter " + parameter.strip())
            typ, member = pair.groups()
            fields = struct_fields(hlsl, typ)
        # Bind wrapper arguments by semantics, independent of MSL member names.
        local = f"ipa_arg{len(arguments)}"
        arguments.append(local)
        assignments.append(f"  {typ} {local};")
        for field, layout in fields:
            semantic = layout[2]
            if semantic in requested:
                raise Unsupported("duplicate fragment semantic " + semantic)
            dest = local if field is None else local + "." + field
            requested[semantic] = layout
            assignments.append(f"  {dest} = ipa_input.ipa_{semantic};")
    meta["interface"] = list(requested.values())
    if outputs is None:
        return hlsl
    combined = list(outputs)
    producer = {f[2]: f for f in combined}
    for semantic, (_, typ, _) in requested.items():
        if semantic not in producer:
            if semantic != "SV_ISFRONTFACE":
                raise CompilationError("vertex stage does not produce " + semantic)
            combined.append(requested[semantic])
        elif producer[semantic][1] != typ:
            raise CompilationError("incompatible stage types for " + semantic)
    declarations = []
    for modifier, typ, semantic in combined:
        if (modifier not in ("", "nointerpolation", "linear", "centroid", "sample", "noperspective")
                or not re.fullmatch(r"(?:uint|int|float|half|bool)[1-4]?", typ)
                or not re.fullmatch(r"[A-Z_]\w*", semantic, re.ASCII)):
            raise Unsupported("vertex output declaration for fragment linkage")
        mode = requested.get(semantic, [modifier])[0]
        declarations.append(f"  {mode} {typ} ipa_{semantic} : {semantic};")
    helper = "ipa_fragment_body_" + name
    hlsl = hlsl[:entry.start(2)] + helper + hlsl[entry.end(2):]
    return (hlsl + "\nstruct IPAStageLink {\n" + "\n".join(declarations) + "\n};\n" +
            f"{entry[1]} {name}(IPAStageLink ipa_input) {entry[4] or ''} {{\n" + "\n".join(assignments) +
            f"\n  return {helper}(" + ", ".join(arguments) + ");\n}\n")


def compile_library(request_dir, shader_model=0x68, wave_size=0):
    source = (request_dir/"source.metal").read_text(encoding="utf8")
    options = json.loads((request_dir/"options.json").read_text(encoding="utf8"))
    # Guest text must not instruct DXC's preprocessor to read host files.
    for line in source.replace("\\\r\n", "").replace("\\\n", "").splitlines():
        if re.match(r"\s*#\s*(include|import)", line) and not re.fullmatch(
                r"\s*#include\s*<(metal_stdlib|metal_texture)>\s*", line):
            raise Unsupported("MSL include directive")
    defines = options.get("macros", {})
    for key, value in defines.items():
        if not re.fullmatch(r"[A-Za-z_]\w*", key) or not re.fullmatch(r"[\w .,{}+\-]*", str(value)):
            raise Unsupported("MTLCompileOptions preprocessor macro " + key)
    template = "function_constant" in source and "specialize" not in options
    compiler = find_dxc()
    compiler_id = hashlib.sha256(compiler.read_bytes()).hexdigest().encode()
    dll_id = hashlib.sha256(compiler.with_name("dxcompiler.dll").read_bytes()).hexdigest().encode()
    offline_cache = Path(__file__).resolve().parents[1]/".build/native-dxil/programs"
    functions = []
    for name, metal in stage_sources(source):
        if "specialize" in options and name != options["specialize"]: continue
        if "linkEntry" in options and name != options["linkEntry"]: continue
        if "computeEntry" in options and name != options["computeEntry"]: continue
        i = len(functions)
        prefix = "\n".join(f"#define {k} {int(v) if isinstance(v,bool) else v}" for k,v in defines.items())
        metal = specialize(metal, options.get("values",{}), template) if "function_constant" in metal else metal
        # Metal chooses this shape on dispatch. A 1x1x1 variant type-checks
        # the library and is executable only for that exact group shape.
        group = options.get("threadsPerThreadgroup", [1, 1, 1])
        if (len(group) != 3 or any(type(n) is not int or n <= 0 for n in group)
                or group[2] > 64 or math.prod(group) > 1024):
            raise Unsupported("D3D12 compute threadgroup dimensions " + str(group))
        hlsl, meta = translate(prefix + "\n" + metal if prefix else metal, group,
                               nonuniform=options.get("partialGroups", False), wave_size=wave_size)
        # Existing directly compatible DXIL remains usable if an unfamiliar
        # signature cannot be described. Requesting linkage is always explicit.
        try:
            hlsl = link_stage_interface(hlsl, meta, options.get("vertexOutputs"))
        except Unsupported:
            if "vertexOutputs" in options:
                raise
        if not 0x62 <= shader_model <= 0x68:
            raise Unsupported(f"D3D12 shader model 0x{shader_model:x}")
        meta["profile"] = meta["profile"].split("_", 1)[0] + f"_6_{shader_model & 15}"
        if name != meta["entry"]:
            meta["metal_name"] = name
        # Reject any file include left after translation, including an
        # obfuscated directive. DXC sees generated text only.
        cleaned = re.sub(r"/\*.*?\*/|//[^\n]*", " ", hlsl.replace("\\\n",""), flags=re.S)
        if re.search(r"#\s*(?:include|import)", cleaned):
            raise Unsupported("HLSL include directive")
        file = request_dir / f"{i}.hlsl"
        file.write_bytes(hlsl.encode("utf8"))
        output = file.with_suffix(".dxil")
        stamp = hashlib.sha256(hlsl.encode("utf8") + json.dumps(meta,sort_keys=True).encode() +
            compiler_id + dll_id + b"|-HV2021|-enable-16bit-types|-O3|-Ges").hexdigest()
        cached = offline_cache / hashlib.sha256(metal.encode("utf8")).hexdigest()
        if options.get("fastMath",True) and cached.with_suffix(".json").is_file() and cached.with_suffix(".dxil").is_file():
            prior = json.loads(cached.with_suffix(".json").read_text(encoding="utf8"))
            if prior.get("stamp") == stamp:
                data = cached.with_suffix(".dxil").read_bytes()
                if has_dxil(data) and hashlib.sha256(data).hexdigest() == prior.get("dxil_sha256"):
                    output.write_bytes(data)
                    functions.append(dict(meta, template=template, dxil_sha256=prior["dxil_sha256"]))
                    continue
        cmd = [str(compiler), "-HV", "2021", "-enable-16bit-types", "-O3", "-Ges",
               "-T", meta["profile"], "-E", meta["entry"], "-Fo", str(output), str(file)]
        if not options.get("fastMath", True):
            cmd.insert(1, "-Gis")
        proc = subprocess.run(cmd, capture_output=True, timeout=40, creationflags=getattr(subprocess, "CREATE_NO_WINDOW", 0))
        if proc.returncode:
            raise CompilationError(proc.stderr.decode("utf8","replace")[:4096])
        data = output.read_bytes()
        if not has_dxil(data): raise CompilationError("DXC output lacks DXIL")
        functions.append(dict(meta, template=template, dxil_sha256=hashlib.sha256(data).hexdigest()))
    return {"functions": functions, "compiler": [str(compiler), str(compiler.with_name("dxcompiler.dll"))]}


def main():
    folder = Path(sys.argv[1])
    try:
        result = compile_library(folder, *map(int, sys.argv[2:]))
    except Unsupported as e:
        result = {"unsupported": str(e)}
    except (CompilationError, ValueError, UnicodeError) as e:
        result = {"error": str(e)}
    (folder/"result.json").write_text(json.dumps(result), encoding="utf8")


if __name__ == "__main__":
    main()
