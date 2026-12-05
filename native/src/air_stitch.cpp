#include "air_stitch.h"
#include <functional>
#include <stdexcept>
#include <map>
#include <tuple>

namespace ipa::air {
namespace {
[[noreturn]] void fail(const std::string& text) { throw std::runtime_error("Metal stitching: " + text); }
struct Imported { uint32_t types, values, functions, metadata; };

// Each function has a separate local value namespace. Move every local past
// the combined global table; do not confuse a local id with a later module's
// global. Metadata and constant-expression operands have their own remapping.
Module merge(const std::vector<Module>& sources, std::vector<Imported>& ids) {
    Module m;
    uint32_t total = 0;
    for (const auto& s : sources) total += uint32_t(s.values.size());
    for (const auto& s : sources) {
        Imported base{uint32_t(m.types.size()), uint32_t(m.values.size()),
                      uint32_t(m.functions.size()), uint32_t(m.metadata.size())};
        ids.push_back(base);
        const auto type = [&](uint32_t n) { return n == kNone ? n : n + base.types; };
        const auto value = [&](uint32_t n) { return n == kNone ? n : n < s.values.size() ? n + base.values : n - uint32_t(s.values.size()) + total; };
        const auto meta = [&](uint32_t n) { return n == kNone ? n : n + base.metadata; };
        const auto constant = [&](Constant c) {
            c.type = type(c.type); c.pointee = type(c.pointee);
            if (c.kind == Constant::Global) c.bits += m.globals.size();
            if (c.kind == Constant::Function) c.bits += base.functions;
            if (c.kind == Constant::Aggregate || c.kind == Constant::Cast || c.kind == Constant::Gep)
                for (auto& n : c.items) n = value(uint32_t(n));
            return c;
        };
        for (auto t : s.types) {
            t.element = type(t.element);
            for (auto& n : t.members) n = type(n);
            m.types.push_back(std::move(t));
        }
        for (const auto& c : s.values) m.values.push_back(constant(c));
        // Copy local constants before appending globals, whose index offset is
        // used by the same remapper above.
        for (auto f : s.functions) {
            f.type = type(f.type); f.first_argument = value(f.first_argument); f.first_constant = value(f.first_constant);
            for (auto& c : f.constants) c = constant(c);
            for (auto& b : f.blocks) for (auto& i : b.code) {
                i.type = type(i.type); i.result = value(i.result);
                for (auto& n : i.args) n = value(n);
                if (i.op == Op::Call) i.code = value(i.code);
                else if (i.op == Op::Gep || i.op == Op::Alloca || i.op == Op::Store || i.op == Op::Switch) i.code = type(i.code);
            }
            m.functions.push_back(std::move(f));
        }
        for (auto g : s.globals) { g.type = type(g.type); g.initializer = value(g.initializer); m.globals.push_back(std::move(g)); }
        for (auto n : s.metadata) {
            n.type = type(n.type); n.value = value(n.value);
            for (auto& v : n.items) v = meta(v);
            m.metadata.push_back(std::move(n));
        }
    }
    return m;
}
}

Module stitch_kernel(const std::string& name, const std::vector<Module>& sources, const std::vector<StitchNode>& nodes) {
    if (nodes.empty() || nodes.size() > 4096) fail("empty or oversized graph");
    std::vector<uint8_t> state(nodes.size());
    std::vector<uint32_t> order;
    std::function<void(uint32_t)> visit = [&](uint32_t id) {
        if (id >= nodes.size()) fail("node reference out of range");
        if (state[id] == 1) fail("cyclic graph");
        if (state[id] == 2) return;
        state[id] = 1;
        for (auto dep : nodes[id].dependencies) visit(dep);
        for (const auto& arg : nodes[id].arguments) if (arg.kind == StitchInput::Node) visit(arg.index);
        state[id] = 2; order.push_back(id);
    };
    for (uint32_t id = 0; id < nodes.size(); ++id) visit(id);

    std::vector<Imported> bases;
    Module m = merge(sources, bases);
    const auto md = [&](Metadata n) { m.metadata.push_back(std::move(n)); return uint32_t(m.metadata.size() - 1); };
    const auto text = [&](std::string s) { Metadata n; n.kind = Metadata::String; n.text = std::move(s); return md(std::move(n)); };
    const auto list = [&](std::vector<uint32_t> items) { Metadata n; n.kind = Metadata::Node; n.items = std::move(items); return md(std::move(n)); };
    const auto mv = [&](uint32_t v) { Metadata n; n.kind = Metadata::Value; n.value = v; n.type = m.values.at(v).type; return md(std::move(n)); };
    // Constants added to the global table would overlap imported local ids.
    // Reserve their slots before merge by relocating those locals once here.
    const uint32_t old_globals = uint32_t(m.values.size());
    const uint32_t i32 = m.integer_type(32), u8 = m.integer_type(8), ptr = m.pointer_type(2, u8);
    uint32_t void_type = kNone;
    for (uint32_t i = 0; i < m.types.size(); ++i) if (m.types[i].kind == Type::Void) { void_type = i; break; }
    if (void_type == kNone) { Type t; t.kind = Type::Void; void_type = uint32_t(m.types.size()); m.types.push_back(t); }
    const auto integer = [&](uint64_t v) {
        Constant c; c.kind = Constant::Integer; c.type = i32; c.bits = v;
        m.values.push_back(c); return mv(uint32_t(m.values.size() - 1));
    };
    struct NodeInfo {
        uint32_t callee, result;
        std::vector<uint32_t> types, params;
        std::vector<StitchInput> arguments;
        std::vector<std::vector<uint32_t>> paths;
    };
    std::vector<NodeInfo> info(nodes.size());
    std::vector<uint32_t> parameters, metadata;
    for (uint32_t id : order) {
        const auto& node = nodes[id];
        if (node.module >= sources.size()) fail("function module out of range");
        const auto& source = sources[node.module];
        const auto& base = bases[node.module];
        const Metadata* entry = nullptr;
        if (auto entries = source.find_named("air.visible")) for (auto e : *entries) {
            const auto& n = source.node(e);
            const auto& c = source.values.at(source.value(n, 0));
            if (c.kind == Constant::Function && source.functions.at(size_t(c.bits)).name == node.function) entry = &n;
        }
        if (!entry) fail("visible function missing: " + node.function);
        auto& ni = info[id];
        ni.callee = source.value(*entry, 0) + base.values;
        const auto& f = m.functions.at(size_t(m.values.at(ni.callee).bits));
        const auto& ft = m.types.at(f.type);
        ni.types = ft.members; ni.result = ft.element;
        // AIR lowers by-value record parameters into their fields. The graph
        // still names one logical input. Match the actual signature recursively
        // and extract the corresponding fields from the producer's SSA result.
        std::function<bool(uint32_t,uint32_t)> same = [&](uint32_t a, uint32_t b) {
            const auto& x = m.types.at(a); const auto& y = m.types.at(b);
            if (x.kind != y.kind || x.bits != y.bits || x.count != y.count || x.packed != y.packed) return false;
            if (x.kind == Type::Pointer) return true;
            if ((x.kind == Type::Vector || x.kind == Type::Array) && !same(x.element,y.element)) return false;
            if (x.members.size() != y.members.size()) return false;
            for (size_t j=0;j<x.members.size();++j) if (!same(x.members[j],y.members[j])) return false;
            return true;
        };
        for (const auto& arg : node.arguments) {
            std::function<void(uint32_t,std::vector<uint32_t>)> expand = [&](uint32_t type, std::vector<uint32_t> path) {
                const size_t k = ni.arguments.size();
                if (k < ni.types.size() && (type == kNone || same(type,ni.types[k]))) {
                    ni.arguments.push_back(arg); ni.paths.push_back(std::move(path)); return;
                }
                if (type == kNone || m.types.at(type).kind != Type::Struct) fail("argument ABI: " + node.function);
                const auto& fields = m.types.at(type).members;
                for (uint32_t j=0;j<fields.size();++j) {
                    auto child = path; child.push_back(j); expand(fields[j],std::move(child));
                }
            };
            expand(arg.kind == StitchInput::Node ? info.at(arg.index).result : kNone, {});
        }
        if (ni.types.size() != ni.arguments.size()) fail("argument count: " + node.function);
        const Metadata* stitching = nullptr;
        for (size_t k = 3; k < entry->items.size(); ++k) {
            const auto& n = source.node(entry->items[k]);
            if (source.text(n, 0) == "air.stitching_info") stitching = &n;
        }
        for (size_t k = 0; k < ni.types.size(); ++k) {
            const auto& arg = ni.arguments[k];
            if (arg.kind == StitchInput::Node) { ni.params.push_back(kNone); continue; }
            const auto index = uint32_t(parameters.size());
            ni.params.push_back(index);
            parameters.push_back(arg.kind == StitchInput::Buffer ? ptr : ni.types[k]);
            std::vector<uint32_t> row{integer(index)};
            if (arg.kind == StitchInput::GridPosition) row.push_back(text("air.thread_position_in_grid"));
            else {
                row.push_back(text(arg.kind == StitchInput::Buffer ? "air.buffer" : arg.kind == StitchInput::Texture ? "air.texture" : "air.sampler"));
                row.insert(row.end(), {text("air.location_index"), integer(arg.index), integer(1)});
                if (arg.kind == StitchInput::Buffer) {
                    if (arg.index >= 31) fail("buffer binding out of range");
                    row.push_back(text("air.read"));
                } else if (arg.kind == StitchInput::Texture) {
                    if (arg.index >= 128 || !stitching) fail("texture binding or type metadata missing");
                    const auto& a = source.node(stitching->items.at(k + 2));
                    const auto& traits = source.node(a.items.at(1));
                    const auto& t = source.node(traits.items.at(1));
                    std::string kind(source.text(t, 0));
                    const std::map<std::string, std::string> names = {
                        {"air.texture_1d_type", "texture1d"}, {"air.texture_2d_type", "texture2d"},
                        {"air.texture_3d_type", "texture3d"}, {"air.texture_cube_type", "texturecube"},
                        {"air.texture_2d_array_type", "texture2d_array"}};
                    auto found = names.find(kind);
                    if (found == names.end()) fail("texture type " + kind);
                    const auto& scalar = source.node(t.items.at(4));
                    const std::string component(source.text(scalar, 0)), access(source.text(t, 5));
                    if (access != "read" && access != "write" && access != "read_write" && access != "sample") fail("texture access " + access);
                    std::string element = component == "air.half_type" ? "half" : component == "air.float_type" ? "float" :
                        component == "air.int_type" ? "int" : component == "air.uint_type" ? "uint" : "";
                    if (element.empty()) fail("texture component " + component);
                    row.insert(row.end(), {text("air." + (access == "sample" ? std::string("read") : access)),
                        text("air.arg_type_name"), text(found->second + "<" + element + ">")});
                } else if (arg.index >= 16) fail("sampler binding out of range");
            }
            metadata.push_back(list(std::move(row)));
        }
    }
    Type ft; ft.kind = Type::Function; ft.element = void_type; ft.members = parameters;
    const uint32_t ftype = uint32_t(m.types.size()); m.types.push_back(ft);
    Constant fc; fc.kind = Constant::Function; fc.type = m.pointer_type(0, ftype); fc.bits = m.functions.size();
    const uint32_t fid = uint32_t(m.values.size()); m.values.push_back(fc);
    const uint32_t delta = uint32_t(m.values.size()) - old_globals;
    const auto local = [&](uint32_t v) { return v != kNone && v >= old_globals ? v + delta : v; };
    for (auto& f : m.functions) {
        f.first_argument += delta; f.first_constant += delta;
        for (auto& c : f.constants) if (c.kind == Constant::Aggregate || c.kind == Constant::Cast || c.kind == Constant::Gep)
            for (auto& v : c.items) v = local(uint32_t(v));
        for (auto& b : f.blocks) for (auto& i : b.code) {
            i.result = local(i.result);
            for (auto& v : i.args) v = local(v);
        }
    }
    Function wrapper; wrapper.name = name; wrapper.type = ftype;
    wrapper.first_argument = uint32_t(m.values.size());
    wrapper.first_constant = wrapper.first_argument + uint32_t(parameters.size());
    // Byte offsets are function-local constants.
    std::map<uint64_t, uint32_t> offsets;
    for (const auto& node : nodes) for (const auto& arg : node.arguments) if (arg.kind == StitchInput::Buffer) {
        if (arg.offset > UINT32_MAX) fail("buffer offset exceeds address range");
        if (!offsets.contains(arg.offset)) {
            offsets[arg.offset] = wrapper.first_constant + uint32_t(wrapper.constants.size());
            Constant c; c.kind = Constant::Integer; c.type = i32; c.bits = arg.offset; wrapper.constants.push_back(c);
        }
    }
    uint32_t next = wrapper.first_constant + uint32_t(wrapper.constants.size());
    wrapper.blocks.emplace_back();
    std::vector<uint32_t> results(nodes.size(), kNone), early_blocks;
    const auto emit = [&](Instruction i) {
        if (i.type != kNone && m.types.at(i.type).kind != Type::Void) i.result = next++;
        auto result = i.result; wrapper.blocks.back().code.push_back(std::move(i)); return result;
    };
    for (uint32_t id : order) {
        const auto& node = nodes[id]; const auto& ni = info[id];
        std::vector<uint32_t> args;
        for (size_t k = 0; k < ni.arguments.size(); ++k) {
            const auto& a = ni.arguments[k];
            uint32_t v;
            if (a.kind == StitchInput::Node) {
                v = results.at(a.index);
                if (v == kNone) fail("void node used as argument");
                if (!ni.paths[k].empty()) {
                    Instruction extract{Op::ExtractValue}; extract.type = ni.types[k];
                    extract.args = {v}; extract.extra = ni.paths[k]; v = emit(std::move(extract));
                }
            } else {
                v = wrapper.first_argument + ni.params[k];
                if (a.kind == StitchInput::Buffer) {
                    Instruction gep{Op::Gep}; gep.type = ptr; gep.code = u8; gep.args = {v, offsets.at(a.offset)}; v = emit(gep);
                    if (a.dereference) { Instruction load{Op::Load}; load.type = ni.types[k]; load.args = {v}; v = emit(load); }
                    else if (m.types.at(ni.types[k]).kind != Type::Pointer) fail("buffer address requires pointer parameter");
                }
            }
            args.push_back(v);
        }
        Instruction call{Op::Call}; call.code = ni.callee; call.type = ni.result; call.args = std::move(args);
        results[id] = emit(std::move(call));
        if (node.early_return) {
            const auto& t = m.types.at(ni.result);
            if (t.kind != Type::Int || t.bits != 1) fail("early return must return bool");
            Instruction branch{Op::Branch}; branch.args = {results[id]}; branch.extra = {0, uint32_t(wrapper.blocks.size())};
            early_blocks.push_back(uint32_t(wrapper.blocks.size() - 1)); emit(branch); wrapper.blocks.emplace_back();
        }
    }
    emit(Instruction{Op::Return});
    if (!early_blocks.empty()) {
        const auto end = uint32_t(wrapper.blocks.size());
        for (auto b : early_blocks) wrapper.blocks[b].code.back().extra[0] = end;
        wrapper.blocks.push_back({{Instruction{Op::Return}}});
    }
    m.functions.push_back(std::move(wrapper));
    m.named.push_back({"air.kernel", {list({mv(fid), list({}), list(metadata)})}});
    return m;
}
}
