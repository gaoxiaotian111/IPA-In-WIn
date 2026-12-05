"""Translate the Metal stage, resource and expression forms emitted by Unity.

Constant buffers retain Metal offsets. HLSL uses raw buffer loads for those
members so DXIL's constant-buffer packing cannot silently change the ABI.
Resource register spaces separate textures, buffers, and immutable samplers.
"""
from dataclasses import dataclass
import re


class Unsupported(ValueError):
    pass


def closing(text, start, left="(", right=")"):
    depth = 0
    for i in range(start, len(text)):
        if text[i] == left:
            depth += 1
        elif text[i] == right:
            depth -= 1
            if not depth:
                return i
    raise Unsupported(f"unterminated {left} at {start}")


def split_args(text):
    depth, start, result = 0, 0, []
    for i, c in enumerate(text):
        if c in "([":
            depth += 1
        elif c in ")]":
            depth -= 1
        elif c == "," and not depth:
            result.append(text[start:i].strip())
            start = i + 1
    result.append(text[start:].strip())
    return result


@dataclass
class Layout:
    size: int
    alignment: int
    fields: dict


def layouts(source):
    types = {}
    for base, size in (("float", 4), ("half", 2), ("int", 4), ("uint", 4), ("bool", 1)):
        for n in range(1, 5):
            width = size * (4 if n == 3 else n)
            types[base + (str(n) if n > 1 else "")] = Layout(width, width, {})
    # Metal Shading Language Specification, matrix types and alignment:
    # float4x4 consists of four float4 columns, each aligned to 16 bytes.
    types["float4x4"] = Layout(64, 16, {})
    for name, body in re.findall(r"struct\s+(\w+)\s*\{([^}]*)\}\s*;", source):
        if "[[" in body:
            continue
        fields, at, align = {}, 0, 1
        for field in body.split(";"):
            if not field.strip():
                continue
            m = re.fullmatch(r"\s*(\w+)\s+(\w+)\s*(?:\[(\d+)\])?\s*", field)
            if not m or m[1] not in types:
                raise Unsupported(f"Metal buffer field {field.strip()}")
            t = types[m[1]]
            at = (at + t.alignment - 1) // t.alignment * t.alignment
            fields[m[2]] = (at, m[1], int(m[3]) if m[3] else None)
            at += t.size * (int(m[3]) if m[3] else 1)
            align = max(align, t.alignment)
        types[name] = Layout((at + align - 1) // align * align, align, fields)
    return types


def constant_reads(body, binding, root_type, types):
    matcher = re.compile(r"\b" + re.escape(binding) + r"\b")
    parts, end = [], 0
    for hit in matcher.finditer(body):
        if hit.start() < end:
            continue
        parts.append(body[end:hit.start()])
        pos, typ, offset, indices = hit.end(), root_type, 0, []
        while types[typ].fields:
            field = re.match(r"\s*\.\s*(\w+)", body[pos:])
            if not field or field[1] not in types[typ].fields:
                raise Unsupported(f"whole struct read or unknown field in {binding}")
            delta, typ, count = types[typ].fields[field[1]]
            offset += delta
            pos += field.end()
            if count is not None:
                if pos >= len(body) or body[pos] != "[":
                    raise Unsupported(f"whole array read in {binding}.{field[1]}")
                stop = closing(body, pos, "[", "]")
                index = constant_reads(body[pos + 1:stop], binding, root_type, types)
                indices.append(f"({index}) * {types[typ].size}")
                pos = stop + 1
        address = " + ".join([str(offset), *indices])
        resource = "ipa_" + binding
        if typ.startswith("bool"):
            lanes = int(typ[-1]) if typ[-1].isdigit() else 1
            expr = [f"(({resource}.Load((({address}) + {n}) & ~3u) >> (((({address}) + {n}) & 3u) * 8)) & 255u) != 0"
                    for n in range(lanes)]
            parts.append(f"{typ}({', '.join(expr)})")
        else:
            parts.append(f"{resource}.Load<{typ}>({address})")
        end = pos
    parts.append(body[end:])
    return "".join(parts)


def calls(source, array_textures):
    # Metal as_type is a same-size bit cast. The 32-bit HLSL intrinsics
    # preserve each lane; a numeric cast would change the bits.
    source = re.sub(r"\bas_type<\s*(float|int|uint)[234]?\s*>\s*\(", r"as\1(", source)
    source = re.sub(r"\bvec<\s*(\w+)\s*,\s*(\w+)\s*>\s*\(([^(),]+)\)",
                    r"((vector<\1, \2>)(\3))", source)
    source = re.sub(r"\bvec<", "vector<", source)
    pattern = re.compile(r"(?:\b(\w+)\s*\.\s*(sample_compare|sample|write|read)|\b(select|(?:half|float|int|uint|bool)[234]))\s*\(")
    pieces, end = [], 0
    while hit := pattern.search(source, end):
        stop = closing(source, hit.end() - 1)
        args = [calls(a, array_textures) for a in split_args(source[hit.end():stop])]
        obj, op, intrinsic = hit.groups()
        if intrinsic == "select" and len(args) == 3:
            expr = f"select({args[2]}, {args[1]}, {args[0]})"
        elif intrinsic:
            expr = f"(({intrinsic})({args[0]}))" if len(args) == 1 else f"{intrinsic}({', '.join(args)})"
        elif op == "sample":
            method = "Sample"
            if obj in array_textures:
                if len(args) < 3:
                    raise Unsupported("texture2d_array.sample missing slice")
                args[1:3] = [f"float3({args[1]}, (uint)({args[2]}))"]
            if len(args) == 3:
                mode = re.fullmatch(r"(level|bias)\((.*)\)", args[2], re.S)
                if not mode:
                    raise Unsupported(f"texture sample modifier {args[2]}")
                method = "SampleLevel" if mode[1] == "level" else "SampleBias"
                args[2] = mode[2]
            if len(args) not in (2, 3):
                raise Unsupported("texture sample arity")
            expr = f"{obj}.{method}({', '.join(args)})"
        elif op == "sample_compare":
            method = "SampleCmp"
            if len(args) == 4:
                if not re.fullmatch(r"level\(0(?:\.0*)?\)", args.pop()):
                    raise Unsupported("comparison sampling at nonzero explicit level")
                method = "SampleCmpLevelZero"
            expr = f"{obj}.{method}({', '.join(args)})"
        elif op == "write" and len(args) == 2:
            expr = f"{obj}[{args[1]}] = {args[0]}"
        elif op == "read" and len(args) in (1, 2):
            expr = f"{obj}.Load(int3({args[0]}, {args[1] if len(args) == 2 else 0}))"
        else:
            raise Unsupported(f"texture method {op}")
        pieces.extend([source[end:hit.start()], expr])
        end = stop + 1
    pieces.append(source[end:])
    return "".join(pieces)


def lower_designated_returns(body, result):
    # MSL aggregate return with member designators. HLSL supports assigning
    # struct members but DXC rejects the C-style compound literal.
    pattern = re.compile(r"\breturn\s*\(\s*" + re.escape(result) + r"\s*\)\s*\{")
    cursor = 0
    while match := pattern.search(body, cursor):
        end = closing(body, match.end()-1, "{", "}")
        statements = [f"{result} ipa_result = ({result})0;"]
        for part in split_args(body[match.end():end]):
            field = re.fullmatch(r"\s*\.(\w+)\s*=\s*(.+?)\s*", part, flags=re.S)
            if not field:
                raise Unsupported("non-designated field in compound return")
            statements.append(f"ipa_result.{field[1]} = {field[2]};")
        statements.append("return ipa_result;")
        replacement = "{ " + " ".join(statements) + " }"
        body = body[:match.start()] + replacement + body[end+1:]
        cursor = match.start() + len(replacement)
    return body


def translate(source, threadgroup=None, *, nonuniform=False, wave_size=0):
    if isinstance(source, bytes):
        if source.startswith(b"MTLB"):
            raise Unsupported("precompiled .metallib is unsupported")
        source = source.decode("utf-8")
    # MSL permits these identifiers; DXC parses them as parameter modifiers.
    for keyword in ("in", "out", "inout"):
        if not re.search(r"\b" + keyword + r"\b", source): continue
        target = "ipa_msl_" + keyword
        while re.search(r"\b" + target + r"\b", source): target += "_"
        source = re.sub(r"\b" + keyword + r"\b", target, source)
    source = re.sub(r"^#include\s*<(?:metal_stdlib|metal_texture)>\s*$|^using namespace metal;\s*$", "", source, flags=re.M)
    stage = re.search(r"\b(vertex|fragment|kernel)\s+(\w+)\s+(\w+)\s*\(", source)
    if not stage:
        raise Unsupported("Metal stage entry point")
    kind, result, name = stage.groups()
    end = closing(source, stage.end() - 1)
    before, params, body = source[:stage.start()], source[stage.end():end], source[end + 1:]
    types = layouts(before)
    signature, globals_, static_samplers, resources = [], [], [], []
    buffer_strides, comparison_samplers = {}, []
    array_textures = set()
    kernel_inputs = []
    varying_structs = {result} if kind == "vertex" else set()
    # Each Metal argument has a closing attribute pair; the type can include
    # template commas, so separate arguments at ]] rather than at those commas.
    args = re.split(r"(?<=\]\])\s*,", params.strip()) if params.strip() else []
    for arg in args:
        attr = re.fullmatch(r"\s*(.*?)\s*\[\[\s*(\w+)\s*(?:\((\d+)\))?\s*\]\]\s*", arg, re.S)
        if not attr:
            raise Unsupported(f"stage argument {arg}")
        decl, attribute, idx = attr.groups()
        ident = re.search(r"(\w+)$", decl)[1]
        if attribute == "stage_in":
            signature.append(decl)
            if kind == "fragment":
                varying_structs.add(decl.split()[0])
        elif kind == "fragment" and attribute == "position":
            signature.append(f"{decl} : SV_Position")
        elif attribute in ("instance_id", "base_instance", "thread_position_in_grid", "threadgroup_position_in_grid", "thread_position_in_threadgroup", "front_facing"):
            semantic = {"instance_id": "SV_InstanceID", "base_instance": "SV_StartInstanceLocation",
                        "thread_position_in_grid": "SV_DispatchThreadID", "threadgroup_position_in_grid": "SV_GroupID",
                        "thread_position_in_threadgroup": "SV_GroupThreadID", "front_facing": "SV_IsFrontFace"}[attribute]
            signature.append(f"{decl} : {semantic}")
        elif kind == "kernel" and attribute == "threads_per_simdgroup":
            if not re.fullmatch(r"(uint|ushort)\s+\w+", decl):
                raise Unsupported(f"threads_per_simdgroup argument {decl}")
            kernel_inputs.append(f"{decl} = WaveGetLaneCount();")
        elif attribute == "buffer":
            m = re.fullmatch(r"(const\s+)?(constant|device)\s+(\w+)\s*([&*])\s*\w+", decl)
            if not m or m[3] not in types:
                raise Unsupported(f"buffer declaration {decl}")
            if m[4] == "&" and m[2] == "constant":
                prefix, register = "ByteAddressBuffer", "t"
                body = constant_reads(body, ident, m[3], types)
                binding_name = "ipa_" + ident
            elif m[4] == "*":
                rw = m[2] == "device" and not m[1]
                prefix, register = ("RW" if rw else "") + f"StructuredBuffer<{m[3]}>", "u" if rw else "t"
                binding_name = ident
                layout = types[m[3]]
                buffer_strides[idx] = layout.size
                # StructuredBuffer layout is tightly packed for the scalar/vec4
                # array records in this corpus. Reject incompatible pointees.
                def packed_size(t):
                    if not types[t].fields:
                        if t.startswith("bool") or t.endswith("3"):
                            raise Unsupported(f"structured buffer packing for {t}")
                        return types[t].size
                    total = 0
                    for delta, field_type, count in types[t].fields.values():
                        if delta != total:
                            raise Unsupported(f"structured buffer padding in {t}")
                        total += packed_size(field_type) * (count or 1)
                    return total
                if packed_size(m[3]) != layout.size:
                    raise Unsupported(f"structured buffer stride for {m[3]}")
            else:
                raise Unsupported(decl)
            globals_.append(f"{prefix} {binding_name} : register({register}{idx}, space1);")
            resources.append([attribute, int(idx), register, 1, ident])
        elif attribute == "sampler":
            compare = bool(re.search(r"\.\s*sample_compare\s*\(\s*" + re.escape(ident) + r"\s*,", body))
            if compare:
                comparison_samplers.append(int(idx))
            globals_.append(f"{'SamplerComparisonState' if compare else 'SamplerState'} {ident} : register(s{idx});")
            resources.append([attribute, int(idx), "s", 0, ident])
        elif attribute == "texture":
            # Metal texture templates default to access::sample when the
            # second argument is omitted. Only explicit access::write needs a UAV.
            m = re.fullmatch(r"(texture|depth)(2d_array|2d|3d|cube)\s*<\s*(\w+)"
                             r"(?:\s*,\s*access::(sample|write))?\s*>\s*\w+", decl)
            if not m:
                raise Unsupported(f"texture declaration {decl}")
            dim = {"2d_array":"2DArray", "2d":"2D", "3d":"3D", "cube":"Cube"}[m[2]]
            if dim == "2DArray":
                array_textures.add(ident)
            rw = m[4] == "write"
            data = m[3] if m[1] == "depth" else m[3] + "4"
            register = "u" if rw else "t"
            globals_.append(f"{'RW' if rw else ''}Texture{dim}<{data}> {ident} : register({register}{idx});")
            resources.append([attribute, int(idx), register, 0, ident])
        else:
            raise Unsupported(f"stage argument attribute {attribute}")

    def immutable_sampler(m):
        sampler, config = m.groups()
        compare = "compare_func::" in config
        slot = len(static_samplers)
        static_samplers.append([sampler, slot, config])
        globals_.append(f"{'SamplerComparisonState' if compare else 'SamplerState'} {sampler} : register(s{slot}, space2);")
        return ""
    pattern = r"constexpr\s+sampler\s+(\w+)\s*\(([^;]+)\)\s*;"
    before, body = re.sub(pattern, immutable_sampler, before), re.sub(pattern, immutable_sampler, body)
    remap = re.search(r"#define\s+XLT_REMAP_O\s+\{([\d,\s]+)\}", before)
    colors = list(map(int, remap[1].split(","))) if remap else []
    before = re.sub(r"#ifndef XLT_REMAP_O.*?#endif\s*constexpr constant uint xlt_remap_o\[\] = XLT_REMAP_O;", "", before, flags=re.S)
    def semantic(m):
        value = m[1].strip()
        if value == "position": return ": SV_Position"
        if value == "front_facing": return ": SV_IsFrontFace"
        if value == "depth(any)": return ": SV_Depth"
        if item := re.fullmatch(r"attribute\((\d+)\)", value): return ": ATTR" + item[1]
        if item := re.fullmatch(r"user\((\w+)\)", value): return ": USR_" + item[1]
        if item := re.fullmatch(r"color\((\d+)\)", value): return ": SV_Target" + item[1]
        if item := re.fullmatch(r"color\(xlt_remap_o\[(\d+)\]\)", value): return ": SV_Target" + str(colors[int(item[1])])
        raise Unsupported(f"stage field attribute {value}")
    before = re.sub(r"([^;{}\n]+?)\s*\[\[\s*flat\s*\]\]", r"nointerpolation \1", before)
    # The input assembler expands R8_UINT/R8G8_UINT/R8G8B8A8_UINT to uint lanes
    # in the vertex signature. Keep byte types in buffer storage separate.
    before = re.sub(r"\buchar([234]?)\b(?=\s+\w+\s*\[\[\s*attribute\()", r"uint\1", before)
    before = re.sub(r"\[\[(.*?)\]\]", semantic, before)
    # MSL stage_in matches an unannotated user field by its member name.
    for struct in varying_structs:
        pattern = r"(\bstruct\s+" + re.escape(struct) + r"\s*\{)([^{}]*)(\})"
        def add_implicit_semantics(match):
            members = []
            for declaration in match[2].split(";"):
                field = re.fullmatch(r"(\s*(?:nointerpolation\s+)?\w+\s+(\w+))\s*", declaration)
                members.append(f"{field[1]} : USR_{field[2]}" if field else declaration)
            return match[1] + ";".join(members) + match[3]
        before = re.sub(pattern, add_implicit_semantics, before)
    before = re.sub(r"(?m)^constant\s+", "static const ", before)
    head = ""
    if kind == "kernel":
        if not threadgroup or len(threadgroup) != 3: raise Unsupported("compute threadgroup dimensions required")
        head = "[numthreads(%d,%d,%d)]\n" % tuple(threadgroup)
        if wave_size:
            head = f"[WaveSize({wave_size})]\n" + head
        if kernel_inputs:
            brace = body.index("{") + 1
            body = body[:brace] + "\n" + "\n".join(kernel_inputs) + "\n" + body[brace:]
        if nonuniform:
            # D3D12 dispatches whole groups. For independent invocations,
            # mask lanes outside Metal's exact grid before running user code.
            if re.search(r"\b(?:threadgroup\b|threadgroup_barrier|simd\w*|quad_\w+)", source):
                raise Unsupported("nonuniform compute group with shared memory or lane operations")
            if re.search(r"\b(?:ipa_dispatch_id|ipa_grid_size|IPAGridBounds)\b", source):
                raise Unsupported("compute grid wrapper name collision")
            aliases = ""
            for i, param in enumerate(signature):
                if not param.endswith(" : SV_DispatchThreadID"): continue
                m = re.fullmatch(r"(uint[23]?|ushort[23]?)\s+(\w+) : SV_DispatchThreadID", param)
                if not m: raise Unsupported("nonuniform grid position type " + param)
                components = {"2": "xy", "3": "xyz"}.get(m[1][-1], "x")
                aliases = f"{m[1]} {m[2]} = ({m[1]})ipa_dispatch_id.{components};\n"
                del signature[i]
                break
            signature.append("uint3 ipa_dispatch_id : SV_DispatchThreadID")
            globals_.append("cbuffer IPAGridBounds : register(b0,space3) { uint3 ipa_grid_size; };")
            brace = body.index("{") + 1
            body = body[:brace] + "\nif (any(ipa_dispatch_id >= ipa_grid_size)) return;\n" + aliases + body[brace:]
    before = calls(before, array_textures)
    body = calls(body, array_textures)
    body = lower_designated_returns(body, result)
    for metal, hlsl in (("fract", "frac"), ("rint", "round"), ("dfdx", "ddx"), ("dfdy", "ddy")):
        body = re.sub(r"\b" + metal + r"\(", hlsl + "(", body)
    body = re.sub(r"\bdiscard_fragment\(\)", "discard", body)
    profile = {"vertex": "vs", "fragment": "ps", "kernel": "cs"}[kind] + "_6_8"
    target = " : SV_Target0" if kind == "fragment" and re.fullmatch(r"(?:float|half|uint|int)[1-4]?", result) else ""
    hlsl = before + "\n" + "\n".join(globals_) + "\n" + head + result + " " + name + "(\n" + ",\n".join(signature) + ")" + target + "\n" + body
    if re.search(r"\bfloat4x4\b", hlsl):
        # HLSL's built-in * is component-wise. Explicit columns also give
        # ByteAddressBuffer.Load the same storage order as an MSL uniform.
        matrix_type = "IPAFloat4x4"
        while re.search(r"\b" + matrix_type + r"\b", hlsl):
            matrix_type += "_"
        hlsl = re.sub(r"\bfloat4x4\b", matrix_type, hlsl)
        hlsl = f"""struct {matrix_type} {{
    float4 columns[4];
    float4 operator[](uint i) {{ return columns[i]; }}
    float4 operator*(float4 v) {{
        return columns[0]*v.x + columns[1]*v.y + columns[2]*v.z + columns[3]*v.w;
    }}
    {matrix_type} operator*(float s) {{
        {matrix_type} result;
        for (uint i = 0; i < 4; ++i) result.columns[i] = columns[i]*s;
        return result;
    }}
    {matrix_type} operator*({matrix_type} rhs) {{
        {matrix_type} result;
        for (uint i = 0; i < 4; ++i) result.columns[i] = operator*(rhs.columns[i]);
        return result;
    }}
}};
""" + hlsl
    meta = dict(entry=name, profile=profile, resources=resources, static_samplers=static_samplers)
    if buffer_strides:
        meta["buffer_strides"] = buffer_strides
    if comparison_samplers:
        meta["comparison_samplers"] = comparison_samplers
    return hlsl, meta
