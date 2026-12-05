// AIR (Apple's LLVM based shader IR) to DXIL (Microsoft's). Both describe the
// same SSA control flow graph. Vectors become scalars, air.* intrinsics become
// dx.op.* operations and pointers become a resource plus a byte offset.
// DXIL rules: microsoft/DirectXShaderCompiler docs/DXIL.rst.
#include "air_to_dxil.h"
#include <algorithm>
#include <bit>
#include <cmath>
#include <cstdio>
#include <cstring>
#include <map>
#include <set>
#include <stdexcept>
#include <unordered_map>

namespace ipa::air {
namespace {
[[noreturn]] void unsupported(const std::string& what) { throw std::runtime_error("AIR " + what + " is not supported"); }

// Scalar codes: b i1, c i8 (kept in an i32, upper bits zero), s i16, i i32,
// l i64 (only the low 32 bits, see binary()), h half, f float.
bool is_float(char code) { return code == 'h' || code == 'f'; }
unsigned scalar_size(char code) {
    switch (code) { case 'b': case 'c': return 1; case 's': case 'h': return 2; case 'l': return 8; default: return 4; }
}
std::string str(int64_t v) { return std::to_string(v); }
bool literal(const std::string& v) { return !v.empty() && v[0] != '%' && v[0] != '@'; }
std::string float_literal(float v) {
    const double wide = v;
    char text[24];
    std::snprintf(text, sizeof text, "0x%016llX", static_cast<unsigned long long>(std::bit_cast<uint64_t>(wide)));
    return text;
}
uint16_t to_half(float f) {
    const auto x = std::bit_cast<uint32_t>(f);
    const uint16_t sign = uint16_t(x >> 16 & 0x8000);
    const int exponent = int(x >> 23 & 255) - 112;
    uint32_t mantissa = x & 0x7fffff;
    if ((x >> 23 & 255) == 255) return uint16_t(sign | 0x7c00 | (mantissa ? 0x200 : 0));
    if (exponent >= 31) return uint16_t(sign | 0x7c00);
    if (exponent <= 0) {
        if (exponent < -10) return sign;
        mantissa |= 0x800000;
        const unsigned shift = unsigned(14 - exponent);
        uint32_t half = mantissa >> shift;
        const uint32_t rest = mantissa & ((1u << shift) - 1), middle = 1u << (shift - 1);
        if (rest > middle || (rest == middle && (half & 1))) ++half;
        return uint16_t(sign | half);
    }
    uint32_t half = uint32_t(exponent) << 10 | mantissa >> 13;
    const uint32_t rest = mantissa & 0x1fff;
    if (rest > 0x1000 || (rest == 0x1000 && (half & 1))) ++half;
    return uint16_t(sign | half);
}
std::string bits_literal(char code, uint64_t bits) {
    char text[24];
    switch (code) {
    case 'b': return bits & 1 ? "true" : "false";
    case 'c': return str(int64_t(bits & 255));
    case 's': return str(int16_t(bits));
    case 'h': std::snprintf(text, sizeof text, "0xH%04X", unsigned(bits & 0xffff)); return text;
    case 'f': return float_literal(std::bit_cast<float>(uint32_t(bits)));
    default: return str(int32_t(bits));
    }
}
std::string number(char code, double v) {
    return code == 'h' ? bits_literal('h', to_half(float(v))) : float_literal(float(v));
}

struct Value {
    std::vector<std::string> c; // flattened scalars
    int root = -1;              // pointer: memory object, byte offset = dynamic + offset
    std::string dynamic;
    int64_t offset = 0;
    struct Pointer { int root; std::string dynamic; int64_t offset; };
    std::map<size_t, Pointer> pointers; // pointer leaves inside SSA aggregates
};

struct TextureShape {
    unsigned kind = 0, coordinates = 0, offsets = 0;
    bool array = false, samples = false;
    // DXIL resource kind to D3D_SRV_DIMENSION
    unsigned dimension() const { constexpr unsigned map[] = {0, 2, 4, 6, 8, 9, 3, 5, 7, 10, 1}; return map[kind]; }
};

struct Root {
    enum Kind { Buffer, Texture, Sampler, Array } kind;
    // Buffer, Texture, Sampler
    unsigned slot = 0;
    bool writable = false, comparison = false;
    std::string handle;  // created on first use
    TextureShape shape;
    char component = 'f'; // f, i, u
    std::string name;
    // Array: thread-local, threadgroup or constant memory as an array of one scalar type
    char cell = 0;
    uint64_t cells = 0;
    unsigned space = 0;
    bool constant = false;
    bool integer_sampler = false;
};

class Translator {
public:
    Translator(Module& module, const TranslateOptions& options) : m_(module), options_(options) {}
    Translation run();
private:
    Module& m_;
    const TranslateOptions& options_;
    Translation out_;

    // Function text. Phi operands are known only after the whole function.
    std::vector<std::string> code_;
    std::string prologue_, legacy_handles_;
    std::string label_ = "entry";
    unsigned next_ = 0;
    std::map<std::string, std::string> declarations_;
    std::string globals_;
    std::map<std::string, std::string> types_;
    bool uses_half_ = false, uses_raw_ = false, uses_uav_ = false, loads_uav_ = false;
    std::vector<Root> roots_;
    std::unordered_map<uint32_t, int> global_roots_;
    std::vector<int> srvs_, uavs_, samplers_;
    std::string constants_handle_;
    unsigned constants_size_ = 0;
    std::vector<std::string> metadata_;
    unsigned depth_ = 0;

    struct Frame {
        const Function* function = nullptr;
        unsigned id = 0;
        std::vector<Value> values;      // from first_argument
        std::vector<char> known;
        std::vector<std::string> exits; // label that holds the block's terminator
    };
    struct PendingPhi { size_t chunk; const Instruction* instruction; size_t component; std::string type; };

    // --- types ---
    char code(uint32_t id) {
        const auto& t = m_.types.at(id);
        switch (t.kind) {
        case Type::Half: return 'h';
        case Type::Float: return 'f';
        case Type::Int:
            switch (t.bits) { case 1: return 'b'; case 8: return 'c'; case 16: return 's'; case 32: return 'i'; case 64: return 'l'; }
            unsupported(str(t.bits) + "-bit integer");
        case Type::Vector: return code(t.element);
        case Type::Double: unsupported("double");
        default: unsupported("value type");
        }
    }
    uint64_t lanes(uint32_t id) const { const auto& t = m_.types.at(id); return t.kind == Type::Vector ? t.count : 1; }
    bool is_pointer(uint32_t id) const { return m_.types.at(id).kind == Type::Pointer; }
    struct Leaf { char code; uint64_t offset; };
    void leaves(uint32_t id, uint64_t at, std::vector<Leaf>& out) {
        const auto t = m_.types.at(id);
        if (t.kind == Type::Struct) {
            for (size_t i = 0; i < t.members.size(); ++i) leaves(t.members[i], at + m_.field(id, i), out);
        } else if (t.kind == Type::Array || t.kind == Type::Vector) {
            if (t.count > 65536) unsupported("large aggregate value");
            for (uint64_t i = 0; i < t.count; ++i) leaves(t.element, at + i * m_.size(t.element), out);
        } else if (t.kind == Type::Pointer) unsupported("pointer stored in memory");
        else out.push_back({code(id), at});
    }
    size_t leaf_count(uint32_t id) {
        const auto& t = m_.types.at(id);
        if (t.kind == Type::Struct) { size_t n = 0; for (auto member : t.members) n += leaf_count(member); return n; }
        if (t.kind == Type::Array || t.kind == Type::Vector) return size_t(t.count) * leaf_count(t.element);
        return 1;
    }
    const char* ll(char code) {
        switch (code) {
        case 'b': return "i1";
        case 's': uses_half_ = true; return "i16";
        case 'h': uses_half_ = true; return "half";
        case 'f': return "float";
        default: return "i32";
        }
    }
    static const char* overload(char code) {
        switch (code) { case 'b': return "i1"; case 's': return "i16"; case 'h': return "f16"; case 'f': return "f32"; default: return "i32"; }
    }

    // --- emission ---
    void line(std::string text) { code_.push_back("  " + std::move(text) + "\n"); }
    std::string name() { return "%v" + std::to_string(next_++); }
    std::string emit(std::string text) {
        auto result = name();
        code_.push_back("  " + result + " = " + std::move(text) + "\n");
        return result;
    }
    void start(const std::string& label) { code_.push_back(label + ":\n"); label_ = label; }

    enum Effects { Pure, Reads, Writes, Duplicate };
    // A dx.op call. `type` is the result type, `signature` the parameter types.
    std::string op(const char* function, const std::string& type, int opcode, Effects effects, const std::string& arguments) {
        auto& declaration = declarations_[function];
        if (declaration.empty()) {
            // Parameter types follow from the argument list "type value, type value".
            std::string parameters = "i32";
            for (size_t at = 0; at < arguments.size();) {
                auto end = arguments.find(", ", at);
                if (end == std::string::npos) end = arguments.size();
                const auto item = arguments.substr(at, end - at);
                parameters += ", " + item.substr(0, item.rfind(' '));
                at = end + 2;
            }
            declaration = "declare " + type + " @dx.op." + function + "(" + parameters + ") #" + std::to_string(int(effects)) + "\n";
        }
        auto call = "call " + type + " @dx.op." + function + "(i32 " + std::to_string(opcode) +
                    (arguments.empty() ? "" : ", " + arguments) + ")";
        if (type == "void") { line(std::move(call)); return {}; }
        return emit(std::move(call));
    }
    std::string typed(char code, const std::string& v) { return std::string(ll(code)) + " " + v; }
    std::string unary(int opcode, char code, const std::string& x) {
        return op((std::string("unary.") + overload(code)).c_str(), ll(code), opcode, Pure, typed(code, x));
    }
    std::string binary_op(int opcode, char code, const std::string& x, const std::string& y) {
        return op((std::string("binary.") + overload(code)).c_str(), ll(code), opcode, Pure, typed(code, x) + ", " + typed(code, y));
    }
    std::string arithmetic(const char* operation, char code, const std::string& x, const std::string& y) {
        return emit(std::string(operation) + " " + ll(code) + " " + x + ", " + y);
    }
    std::string add(const std::string& x, const std::string& y) {
        if (x == "0") return y;
        if (y == "0") return x;
        if (literal(x) && literal(y)) return str(int32_t(uint32_t(std::stoll(x)) + uint32_t(std::stoll(y))));
        return arithmetic("add", 'i', x, y);
    }
    std::string multiply(const std::string& x, uint64_t factor) {
        if (factor == 1) return x;
        if (literal(x)) return str(int32_t(uint32_t(std::stoll(x)) * uint32_t(factor)));
        if (std::has_single_bit(factor)) return arithmetic("shl", 'i', x, str(std::countr_zero(factor)));
        return arithmetic("mul", 'i', x, str(int64_t(factor)));
    }
    std::string shift_right(const std::string& x, unsigned by) {
        if (!by) return x;
        if (literal(x)) return str(int32_t(uint32_t(std::stoll(x)) >> by));
        return arithmetic("lshr", 'i', x, str(by));
    }
    std::string mask(const std::string& x, uint32_t bits) {
        if (literal(x)) return str(int32_t(uint32_t(std::stoll(x)) & bits));
        return arithmetic("and", 'i', x, str(int32_t(bits)));
    }
    std::string cast(const char* operation, char from, const std::string& v, char to) {
        return emit(std::string(operation) + " " + ll(from) + " " + v + " to " + ll(to));
    }

    // --- scalar conversions ---
    std::string to_i32(char code, const std::string& v, bool is_signed) {
        switch (code) {
        case 'b':
            if (literal(v)) return v == "true" ? (is_signed ? "-1" : "1") : "0";
            return cast(is_signed ? "sext" : "zext", 'b', v, 'i');
        case 'c':
            if (!is_signed) return v;
            if (literal(v)) return str(int8_t(std::stoll(v)));
            return arithmetic("ashr", 'i', arithmetic("shl", 'i', v, "24"), "24");
        case 's':
            if (literal(v)) return str(is_signed ? int32_t(int16_t(std::stoll(v))) : int32_t(uint16_t(std::stoll(v))));
            return cast(is_signed ? "sext" : "zext", 's', v, 'i');
        default: return v;
        }
    }
    std::string from_i32(const std::string& v, char code) {
        switch (code) {
        case 'b':
            if (literal(v)) return std::stoll(v) & 1 ? "true" : "false";
            return cast("trunc", 'i', v, 'b');
        case 'c': return mask(v, 255);
        case 's': if (literal(v)) return str(int16_t(std::stoll(v))); return cast("trunc", 'i', v, 's');
        default: return v;
        }
    }
    std::string float_to_half(const std::string& v) {
        // Metal Language Specification §1.6.3: the default float-to-float
        // conversion rounds to nearest, ties to even. A native DXIL fptrunc
        // on WARP can round toward zero instead.
        const auto bits = cast("bitcast", 'f', v, 'i');
        const auto magnitude = mask(bits, 0x7fffffff);
        const auto sign = mask(shift_right(bits, 16), 0x8000);
        const auto retained_lsb = mask(shift_right(magnitude, 13), 1);
        const auto rounded = shift_right(add(add(magnitude, str(0xfff)), retained_lsb), 13);
        auto encoded = arithmetic("sub", 'i', rounded, str(112 << 10));

        // At 0.5 the binary32 spacing equals one binary16 subnormal unit.
        // Adding the magnitude there performs the tie-even rounding in fp32.
        const auto abs_float = cast("bitcast", 'i', magnitude, 'f');
        const auto biased = arithmetic("fadd", 'f', abs_float, float_literal(0.5f));
        const auto small = arithmetic("sub", 'i', cast("bitcast", 'f', biased, 'i'), str(0x3f000000));
        encoded = select('i', compare("ult", 'i', magnitude, str(0x38800000)), small, encoded);
        encoded = select('i', compare("uge", 'i', magnitude, str(0x477ff000)), str(0x7c00), encoded);
        encoded = select('i', compare("ugt", 'i', magnitude, str(0x7f800000)), str(0x7e00), encoded);
        return cast("bitcast", 's', from_i32(arithmetic("or", 'i', sign, encoded), 's'), 'h');
    }
    std::string convert(char from, bool from_signed, const std::string& v, char to, bool to_signed) {
        if (is_float(from) && is_float(to)) {
            if (from == to) return v;
            return from == 'h' ? cast("fpext", from, v, to) : float_to_half(v);
        }
        if (is_float(from)) {
            if (to == 'l') unsupported("floating point to 64-bit integer conversion");
            if (to == 'b') return emit(std::string("fcmp une ") + ll(from) + " " + v + ", " + number(from, 0));
            if (to == 'c') return mask(cast(to_signed ? "fptosi" : "fptoui", from, v, 'i'), 255);
            return cast(to_signed ? "fptosi" : "fptoui", from, v, to);
        }
        if (is_float(to)) {
            if (from == 'l') unsupported("64-bit integer to floating point conversion");
            if (from == 'c') return cast(from_signed ? "sitofp" : "uitofp", 'i', to_i32('c', v, from_signed), to);
            return cast(from_signed ? "sitofp" : "uitofp", from, v, to);
        }
        if (from == to) return v;
        return from_i32(to_i32(from, v, from_signed), to);
    }
    // Reinterpret bits. Different lane widths go through little-endian bytes in i32 words.
    std::vector<std::string> bitcast(char from, const std::vector<std::string>& v, char to, size_t count) {
        if (from == to && v.size() == count) return v;
        const unsigned a = scalar_size(from), b = scalar_size(to);
        if (from == 'b' || to == 'b' || from == 'l' || to == 'l' || a * v.size() != b * count) unsupported("bit cast");
        std::vector<std::string> out;
        if (a == b) {
            for (const auto& x : v) out.push_back(from == to ? x : cast("bitcast", from, x, to));
            return out;
        }
        const auto word = [&](char code, const std::string& x) { // value as an integer in an i32
            switch (code) {
            case 'h': return to_i32('s', cast("bitcast", 'h', x, 's'), false);
            case 'f': return cast("bitcast", 'f', x, 'i');
            default: return to_i32(code, x, false);
            }
        };
        const auto unword = [&](const std::string& x, char code) {
            switch (code) {
            case 'h': return cast("bitcast", 's', from_i32(x, 's'), 'h');
            case 'f': return cast("bitcast", 'i', x, 'f');
            default: return from_i32(x, code);
            }
        };
        if (a < b) {
            for (size_t i = 0; i < v.size(); i += b / a) {
                auto packed = word(from, v[i]);
                for (unsigned k = 1; k < b / a; ++k)
                    packed = arithmetic("or", 'i', packed, multiply(word(from, v[i + k]), uint64_t(1) << (8 * a * k)));
                out.push_back(unword(packed, to));
            }
        } else {
            for (const auto& x : v) {
                const auto wide = word(from, x);
                for (unsigned k = 0; k < a / b; ++k) out.push_back(unword(shift_right(wide, 8 * b * k), to));
            }
        }
        return out;
    }

    // --- constants ---
    Value zero(uint32_t id) {
        Value v;
        if (is_pointer(id)) return v;
        const auto& t = m_.types.at(id);
        if (t.kind == Type::Struct || t.kind == Type::Array) {
            const size_t count = t.kind == Type::Struct ? t.members.size() : size_t(t.count);
            for (size_t k=0;k<count;++k) {
                auto child = zero(t.kind == Type::Struct ? t.members[k] : t.element);
                const auto type = t.kind == Type::Struct ? t.members[k] : t.element;
                append_value(v, child, type);
            }
            return v;
        }
        std::vector<Leaf> list;
        leaves(id, 0, list);
        for (auto& leaf : list) v.c.push_back(bits_literal(leaf.code, 0));
        return v;
    }
    void append_value(Value& v, const Value& child, uint32_t type) {
        const size_t first = v.c.size();
        if (is_pointer(type)) {
            v.c.push_back("0");
            v.pointers[first] = {child.root,child.dynamic,child.offset};
        } else {
            v.c.insert(v.c.end(),child.c.begin(),child.c.end());
            for (const auto& [k,p] : child.pointers) v.pointers[first+k] = p;
        }
    }
    Value constant(const Constant& c, const Frame* frame) {
        switch (c.kind) {
        case Constant::Null: case Constant::Undef: return zero(c.type);
        case Constant::Integer: return {{bits_literal(code(c.type), c.bits)}};
        case Constant::Real: return {{bits_literal(code(c.type), c.bits)}};
        case Constant::Data: {
            Value v;
            const char element = code(m_.types.at(c.type).element);
            for (auto item : c.items) v.c.push_back(bits_literal(element, item));
            return v;
        }
        case Constant::Aggregate: {
            Value v;
            for (auto item : c.items) {
                auto part = value(frame, uint32_t(item));
                append_value(v, part, value_type(frame, uint32_t(item)));
            }
            return v;
        }
        case Constant::Global: {
            Value v;
            v.root = global_root(uint32_t(c.bits));
            return v;
        }
        case Constant::Gep: {
            std::vector<Value> indices;
            std::vector<uint32_t> types;
            for (size_t i = 1; i < c.items.size(); ++i) {
                indices.push_back(value(frame, uint32_t(c.items[i])));
                types.push_back(value_type(frame, uint32_t(c.items[i])));
            }
            return address(value(frame, uint32_t(c.items[0])), c.pointee, indices, types);
        }
        case Constant::Cast:
            if (c.opcode == 11 && is_pointer(c.type)) return value(frame, uint32_t(c.items[0]));
            unsupported("constant cast " + str(c.opcode));
        default: unsupported("constant record " + str(c.opcode));
        }
    }
    const Constant* as_constant(const Frame* frame, uint32_t id) const {
        if (id < m_.values.size()) return &m_.values[id];
        if (!frame || id < frame->function->first_constant) return nullptr;
        const auto index = id - frame->function->first_constant;
        return index < frame->function->constants.size() ? &frame->function->constants[index] : nullptr;
    }
    Value value(const Frame* frame, uint32_t id) {
        if (auto* c = as_constant(frame, id)) return constant(*c, frame);
        if (!frame || id - frame->function->first_argument >= frame->values.size() ||
            !frame->known[id - frame->function->first_argument]) unsupported("value order");
        return frame->values[id - frame->function->first_argument];
    }
    uint32_t value_type(const Frame* frame, uint32_t id) const {
        if (auto* c = as_constant(frame, id)) return c->type;
        const auto& f = *frame->function;
        const auto& parameters = m_.types[f.type].members;
        if (id - f.first_argument < parameters.size()) return parameters[id - f.first_argument];
        const auto it = result_types_.find({&f, id});
        if (it == result_types_.end()) unsupported("value order");
        return it->second;
    }
    std::map<std::pair<const Function*, uint32_t>, uint32_t> result_types_;

    // --- memory ---
    // Bytes of a constant initializer.
    void image(uint32_t id, uint64_t at, std::vector<uint8_t>& bytes) {
        const auto& c = m_.values.at(id);
        if (c.kind == Constant::Null || c.kind == Constant::Undef) return;
        if (c.kind == Constant::Aggregate) {
            const auto t = m_.types.at(c.type);
            for (size_t i = 0; i < c.items.size(); ++i)
                image(uint32_t(c.items[i]), at + (t.kind == Type::Struct ? m_.field(c.type, i) : i * m_.size(t.element)), bytes);
            return;
        }
        const auto put = [&](uint32_t type, uint64_t where, uint64_t bits) {
            const auto size = m_.size(type);
            if (where + size > bytes.size() || size > 8) unsupported("constant initializer");
            std::memcpy(bytes.data() + where, &bits, size_t(size));
        };
        if (c.kind == Constant::Integer || c.kind == Constant::Real) put(c.type, at, c.bits);
        else if (c.kind == Constant::Data) {
            const auto element = m_.types.at(c.type).element;
            for (size_t i = 0; i < c.items.size(); ++i) put(element, at + i * m_.size(element), c.items[i]);
        } else unsupported("constant initializer");
    }
    int new_array(uint32_t type, unsigned space, uint64_t repeat = 1) {
        Root root{Root::Array};
        std::vector<Leaf> list;
        const auto t = m_.types.at(type);
        // A single element decides the cell of a large array.
        uint32_t sample = type;
        while (m_.types[sample].kind == Type::Array) sample = m_.types[sample].element;
        leaves(sample, 0, list);
        if (list.empty()) unsupported("empty memory object");
        root.cell = list[0].code;
        for (const auto& leaf : list) {
            if (leaf.code == root.cell) continue;
            root.cell = scalar_size(leaf.code) == 4 && scalar_size(root.cell) == 4 ? 'i' : 'w';
        }
        if (root.cell == 'b' || root.cell == 'c' || root.cell == 'l' || root.cell == 'w') root.cell = 'i';
        root.cells = (m_.size(type) * repeat + scalar_size(root.cell) - 1) / scalar_size(root.cell);
        root.space = space;
        root.name = (space == 3 ? "@g" : space == 2 ? "@c" : "%a") + std::to_string(roots_.size());
        roots_.push_back(root);
        return int(roots_.size() - 1);
    }
    std::string array_type(const Root& r) { return "[" + std::to_string(r.cells) + " x " + ll(r.cell) + "]"; }
    int global_root(uint32_t index) {
        if (auto it = global_roots_.find(index); it != global_roots_.end()) return it->second;
        const auto& g = m_.globals.at(index);
        if (m_.types.at(g.type).kind == Type::Pointer || m_.types.at(g.type).kind == Type::Opaque) unsupported("global " + g.name);
        if (g.address_space != 2 && g.address_space != 3) unsupported("global variable " + g.name);
        const int id = new_array(g.type, g.address_space);
        global_roots_[index] = id;
        auto& root = roots_[id];
        if (g.address_space == 3) {
            globals_ += root.name + " = external addrspace(3) global " + array_type(root) + ", align " + str(scalar_size(root.cell)) + "\n";
            return id;
        }
        if (g.initializer == kNone) unsupported("external constant " + g.name);
        root.constant = true;
        std::vector<uint8_t> bytes(size_t(root.cells * scalar_size(root.cell)));
        image(g.initializer, 0, bytes);
        std::string items;
        for (uint64_t i = 0; i < root.cells; ++i) {
            uint64_t bits = 0;
            std::memcpy(&bits, bytes.data() + i * scalar_size(root.cell), scalar_size(root.cell));
            items += (i ? ", " : "") + typed(root.cell, bits_literal(root.cell, bits));
        }
        globals_ += root.name + " = internal unnamed_addr constant " + array_type(root) + " [" + items + "], align " +
                    str(scalar_size(root.cell)) + "\n";
        return id;
    }
    Value address(Value pointer, uint32_t pointee, const std::vector<Value>& indices, const std::vector<uint32_t>& types) {
        uint32_t t = pointee;
        for (size_t i = 0; i < indices.size(); ++i) {
            const auto& index = indices[i].c.at(0);
            if (i) {
                const auto& aggregate = m_.types.at(t);
                if (aggregate.kind == Type::Struct) {
                    if (!literal(index)) unsupported("dynamic structure index");
                    const auto field = size_t(std::stoll(index));
                    pointer.offset += int64_t(m_.field(t, field));
                    t = aggregate.members.at(field);
                    continue;
                }
                if (aggregate.kind != Type::Array && aggregate.kind != Type::Vector) unsupported("address computation");
                t = aggregate.element;
            }
            const auto stride = m_.size(t);
            if (literal(index)) { pointer.offset += std::stoll(index) * int64_t(stride); continue; }
            const auto step = multiply(to_i32(code(types[i]), index, true), stride);
            pointer.dynamic = pointer.dynamic.empty() ? step : add(pointer.dynamic, step);
        }
        return pointer;
    }
    std::string at(const Value& p, uint64_t more = 0) {
        const auto offset = str(int32_t(p.offset + int64_t(more)));
        return p.dynamic.empty() ? offset : add(p.dynamic, offset);
    }
    Root& memory(const Value& p) {
        if (p.root < 0) unsupported("null or unknown pointer access");
        return roots_[p.root];
    }
    std::string cell_pointer(const Root& r, const std::string& index) {
        const std::string space = r.space == 3 ? " addrspace(3)*" : "*";
        return std::string(ll(r.cell)) + space + " " + emit("getelementptr " + array_type(r) + ", " + array_type(r) + space + " " + r.name +
                    ", i32 0, i32 " + index);
    }
    std::string load_cell(const Root& r, const std::string& index) {
        return emit(std::string("load ") + ll(r.cell) + ", " + cell_pointer(r, index) + ", align " + str(scalar_size(r.cell)));
    }
    std::string load_array(const Root& r, char code, const std::string& offset) {
        const unsigned want = scalar_size(code), have = scalar_size(r.cell);
        const auto index = shift_right(offset, unsigned(std::countr_zero(have)));
        if (want == have) return bitcast(r.cell, {load_cell(r, index)}, code, 1)[0];
        if (want > have) {
            std::vector<std::string> parts;
            for (unsigned i = 0; i < want / have; ++i) parts.push_back(load_cell(r, add(index, str(i))));
            if (code == 'l') return load_array(r, 'i', offset);
            return bitcast(r.cell, parts, code, 1)[0];
        }
        if (code == 'l') unsupported("64-bit memory access");
        auto wide = bitcast(r.cell, {load_cell(r, index)}, have == 4 ? 'i' : 's', 1)[0];
        if (have == 2) wide = to_i32('s', wide, false);
        const auto shift = multiply(mask(offset, have - 1), 8);
        auto part = literal(shift) ? shift_right(wide, unsigned(std::stoll(shift))) : arithmetic("lshr", 'i', wide, shift);
        if (code == 'h') return cast("bitcast", 's', from_i32(part, 's'), 'h');
        return from_i32(part, code);
    }
    void store_array(const Root& r, char code, const std::string& offset, const std::string& v) {
        const unsigned want = scalar_size(code), have = scalar_size(r.cell);
        const auto index = shift_right(offset, unsigned(std::countr_zero(have)));
        const auto put = [&](const std::string& cell, const std::string& x) {
            const auto pointer = cell_pointer(r, cell);
            line(std::string("store ") + ll(r.cell) + " " + x + ", " + pointer + ", align " + str(have));
        };
        if (code == 'l') unsupported("64-bit memory access");
        if (want == have) { put(index, bitcast(code, {v}, r.cell, 1)[0]); return; }
        if (want > have) {
            const auto parts = bitcast(code, {v}, r.cell, want / have);
            for (unsigned i = 0; i < parts.size(); ++i) put(add(index, str(i)), parts[i]);
            return;
        }
        if (r.space == 3 || have != 4) unsupported("small store into shared threadgroup memory");
        const auto old = bitcast(r.cell, {load_cell(r, index)}, 'i', 1)[0];
        const auto shift = multiply(mask(offset, 3), 8);
        auto part = code == 'h' ? to_i32('s', cast("bitcast", 'h', v, 's'), false) : to_i32(code, v, false);
        const auto hole = arithmetic("xor", 'i', arithmetic("shl", 'i', want == 1 ? "255" : "65535", shift), "-1");
        part = arithmetic("or", 'i', arithmetic("and", 'i', old, hole), arithmetic("shl", 'i', part, shift));
        put(index, bitcast('i', {part}, r.cell, 1)[0]);
    }
    const std::string& buffer_handle(int root) {
        auto& r = roots_[root];
        if (r.handle.empty()) {
            auto& list = r.kind == Root::Sampler ? samplers_ : r.writable ? uavs_ : srvs_;
            r.handle = "%h" + std::to_string(root);
            const int cls = r.kind == Root::Sampler ? 3 : r.writable ? 1 : 0;
            if (!options_.wave_size) {
                legacy_handles_ += "  " + r.handle + " = call %dx.types.Handle @dx.op.createHandle(i32 57, i8 " + str(cls) + ", i32 " +
                             str(int64_t(list.size())) + ", i32 " + str(r.slot) + ", i1 false)\n";
                declarations_["createHandle"] = "declare %dx.types.Handle @dx.op.createHandle(i32, i8, i32, i32, i1) #1\n";
            }
            list.push_back(root);
            if (r.kind == Root::Buffer) uses_raw_ = true;
            if (r.writable) uses_uav_ = true;
        }
        return r.handle;
    }
    std::string handle(int root) { return "%dx.types.Handle " + buffer_handle(root); }
    std::string result_type(char code) {
        const std::string type = std::string("%dx.types.ResRet.") + overload(code);
        auto& definition = types_[type];
        if (definition.empty()) {
            const std::string e = ll(code);
            definition = type + " = type { " + e + ", " + e + ", " + e + ", " + e + ", i32 }\n";
        }
        return type;
    }
    std::vector<std::string> load(const Value& p, uint32_t type) {
        std::vector<Leaf> list;
        leaves(type, 0, list);
        const auto kind = memory(p).kind;
        std::vector<std::string> out;
        if (kind == Root::Array) {
            const Root r = memory(p);
            for (const auto& leaf : list) out.push_back(load_array(r, leaf.code, at(p, leaf.offset)));
            return out;
        }
        if (kind != Root::Buffer) unsupported("load from a texture or sampler");
        for (size_t i = 0; i < list.size();) {
            const char c = list[i].code;
            if (c == 'c') {
                const auto offset = at(p, list[i++].offset);
                const auto word = raw_load('i', p.root, mask(offset, ~3u), 1)[0];
                const auto shift = multiply(mask(offset, 3), 8);
                out.push_back(mask(literal(shift) ? shift_right(word, unsigned(std::stoll(shift))) : arithmetic("lshr", 'i', word, shift), 255));
                continue;
            }
            if (c == 'b') unsupported("boolean in a buffer");
            if (c == 'l') { out.push_back(raw_load('i', p.root, at(p, list[i++].offset), 1)[0]); unsupported("64-bit buffer load"); }
            size_t n = 1;
            while (n < 4 && i + n < list.size() && list[i + n].code == c && list[i + n].offset == list[i].offset + n * scalar_size(c)) ++n;
            auto part = raw_load(c, p.root, at(p, list[i].offset), unsigned(n));
            out.insert(out.end(), part.begin(), part.end());
            i += n;
        }
        return out;
    }
    std::vector<std::string> raw_load(char c, int root, const std::string& offset, unsigned count) {
        const auto type = result_type(c);
        const auto r = op((std::string("rawBufferLoad.") + overload(c)).c_str(), type, 139, Reads, handle(root) + ", i32 " + offset +
                          ", i32 undef, i8 " + str((1 << count) - 1) + ", i32 " + str(scalar_size(c)));
        std::vector<std::string> out;
        for (unsigned i = 0; i < count; ++i) out.push_back(emit("extractvalue " + type + " " + r + ", " + str(i)));
        return out;
    }
    void store(const Value& p, uint32_t type, const std::vector<std::string>& v) {
        std::vector<Leaf> list;
        leaves(type, 0, list);
        if (memory(p).kind == Root::Array) {
            const Root r = memory(p);
            for (size_t i = 0; i < list.size(); ++i) store_array(r, list[i].code, at(p, list[i].offset), v[i]);
            return;
        }
        if (memory(p).kind != Root::Buffer || !memory(p).writable) unsupported("store into read-only memory");
        for (size_t i = 0; i < list.size();) {
            const char c = list[i].code;
            if (c == 'c') {
                // Neighbouring bytes may be written by other threads.
                const auto offset = at(p, list[i].offset);
                const auto word = mask(offset, ~3u), shift = multiply(mask(offset, 3), 8);
                const auto hole = arithmetic("xor", 'i', arithmetic("shl", 'i', "255", shift), "-1");
                atomic_buffer(1, p.root, word, hole);
                atomic_buffer(2, p.root, word, arithmetic("shl", 'i', v[i], shift));
                ++i;
                continue;
            }
            if (c == 'b' || c == 'l') unsupported("buffer store type");
            size_t n = 1;
            while (n < 4 && i + n < list.size() && list[i + n].code == c && list[i + n].offset == list[i].offset + n * scalar_size(c)) ++n;
            std::string arguments = handle(p.root) + ", i32 " + at(p, list[i].offset) + ", i32 undef";
            for (size_t k = 0; k < 4; ++k) arguments += ", " + typed(c, k < n ? v[i + k] : "undef");
            op((std::string("rawBufferStore.") + overload(c)).c_str(), "void", 140, Writes,
               arguments + ", i8 " + str((1 << n) - 1) + ", i32 " + str(scalar_size(c)));
            i += n;
        }
    }
    std::string atomic_buffer(int operation, int root, const std::string& offset, const std::string& v) {
        if (!roots_[root].writable) unsupported("atomic on a read-only buffer");
        return op("atomicBinOp.i32", "i32", 78, Writes, handle(root) + ", i32 " + str(operation) + ", i32 " + offset +
                  ", i32 undef, i32 undef, i32 " + v);
    }
    std::string atomic(const Value& p, const std::string& operation, std::string v) {
        // D3D12_ATOMIC_OP order of dx.op.atomicBinOp, and the LLVM atomicrmw names.
        static const std::pair<const char*, const char*> names[] = {{"add", "add"}, {"and", "and"}, {"or", "or"}, {"xor", "xor"},
            {"min.s", "min"}, {"max.s", "max"}, {"min.u", "umin"}, {"max.u", "umax"}, {"xchg", "xchg"}};
        std::string key = operation;
        if (key.starts_with("sub")) { v = literal(v) ? str(-int32_t(std::stoll(v))) : arithmetic("sub", 'i', "0", v); key = "add"; }
        if (key.starts_with("add")) key = "add";
        for (int i = 0; i < 9; ++i) {
            if (key != names[i].first) continue;
            if (memory(p).kind == Root::Buffer) return atomic_buffer(i, p.root, at(p), v);
            const Root r = memory(p);
            if (r.kind != Root::Array || scalar_size(r.cell) != 4 || r.cell == 'f') unsupported("atomic memory object");
            return emit(std::string("atomicrmw ") + names[i].second + " " +
                        cell_pointer(r, shift_right(at(p), 2)) + ", i32 " + v + " seq_cst");
        }
        unsupported("atomic operation " + operation);
    }

    // --- textures ---
    static TextureShape shape_of(const std::string& type) {
        // DXIL resource kinds: 1D 1, 2D 2, 2DMS 3, 3D 4, Cube 5, 1DArray 6, 2DArray 7, 2DMSArray 8, CubeArray 9, TypedBuffer 10.
        static const std::map<std::string, TextureShape> shapes = {
            {"texture1d", {1, 1, 1}}, {"texture1d_array", {6, 1, 1, true}}, {"texture2d", {2, 2, 2}}, {"depth2d", {2, 2, 2}},
            {"texture2d_array", {7, 2, 2, true}}, {"depth2d_array", {7, 2, 2, true}}, {"texture3d", {4, 3, 3}},
            {"texturecube", {5, 3, 0}}, {"depthcube", {5, 3, 0}}, {"texturecube_array", {9, 3, 0, true}}, {"depthcube_array", {9, 3, 0, true}},
            {"texture2d_ms", {3, 2, 2, false, true}}, {"depth2d_ms", {3, 2, 2, false, true}},
            {"texture2d_ms_array", {8, 2, 2, true, true}}, {"texture_buffer", {10, 1, 0}}};
        const auto it = shapes.find(type.substr(0, type.find('<')));
        if (it == shapes.end()) unsupported("texture type " + type);
        return it->second;
    }
    std::string coordinates(const TextureShape& s, const std::vector<std::string>& c, const std::string& array) {
        std::vector<std::string> list(c.begin(), c.begin() + s.coordinates);
        if (s.array) list.push_back(convert('i', false, array, 'f', false));
        std::string text;
        for (size_t i = 0; i < 4; ++i) text += ", float " + (i < list.size() ? list[i] : "undef");
        return text;
    }
    std::string sample_offsets(const TextureShape& s, const std::vector<std::string>& offset, unsigned count = 3) {
        std::string text;
        for (unsigned i = 0; i < count; ++i) {
            if (i < s.offsets && i < offset.size() && !literal(offset[i])) unsupported("dynamic sample offset");
            text += ", i32 " + (i < s.offsets ? (i < offset.size() ? offset[i] : "0") : "undef");
        }
        return text;
    }
    bool srgb_capable(const Root& texture) const {
        return out_.stage == 'c' && texture.kind == Root::Texture && texture.component == 'f' &&
               texture.writable && texture.shape.kind != 10 && texture.slot < 128;
    }
    std::string srgb_bound(const Root& texture) {
        const auto word = constant_word(4 + texture.slot / 32, 8);
        return compare("ne", 'i', mask(word, 1u << (texture.slot % 32)), "0");
    }
    // IEC 61966-2-1. D3D12 typed UAVs expose encoded bytes as UNORM.
    // Apply the transfer to RGB at the load/store, leaving alpha linear.
    std::string srgb_channel(const std::string& x, const std::string& bound, bool encode) {
        const auto n = [](double v) { return number('f', v); };
        const auto base = encode ? x : arithmetic("fdiv", 'f', arithmetic("fadd", 'f', x, n(0.055)), n(1.055));
        auto power = unary(21, 'f', arithmetic("fmul", 'f', unary(23, 'f', base), n(encode ? 1.0 / 2.4 : 2.4)));
        if (encode) power = arithmetic("fsub", 'f', arithmetic("fmul", 'f', power, n(1.055)), n(0.055));
        const auto low = arithmetic(encode ? "fmul" : "fdiv", 'f', x, n(12.92));
        const auto linear = compare("ole", 'f', x, n(encode ? 0.0031308 : 0.04045));
        return select('f', bound, select('f', linear, low, power), x);
    }
    Value texture_result(const std::string& type, const std::string& r, char component, uint32_t wanted, const std::string& srgb = {}) {
        // The last element of a newer { vector, i8 } result is the sparse residency.
        uint32_t t = wanted;
        const bool residency = m_.types.at(t).kind == Type::Struct;
        if (residency) t = m_.types[t].members.at(0);
        const char to = code(t);
        Value v;
        for (uint64_t i = 0; i < lanes(t); ++i) {
            auto x = emit("extractvalue " + type + " " + r + ", " + str(int64_t(i)));
            if (i < 3 && !srgb.empty()) x = srgb_channel(x, srgb, false);
            v.c.push_back(convert(component, true, x, to, true));
        }
        if (residency) v.c.push_back("1");
        return v;
    }
    Value texture_call(const std::string& full, const std::string& name, const Instruction& i, const std::vector<Value>& a,
                       const std::vector<uint32_t>& types) {
        const auto& texture_root = memory(a.at(0));
        if (texture_root.kind != Root::Texture) unsupported(full + " without a texture argument");
        const int root = a[0].root;
        const TextureShape s = texture_root.shape;
        const char component = texture_root.component == 'f' ? 'f' : 'i';
        const bool writable = texture_root.writable;
        size_t next = 1;
        const auto scalar = [&](size_t index) { return a.at(index).c.at(0); };
        const auto with = [&](const char* function) { return std::string(function) + "." + overload(component); };
        const bool depth = name.find("_depth_") != std::string::npos;
        if (name.starts_with("read_") || name.starts_with("write_")) {
            if (depth) unsupported(full);
            const bool writes = name[0] == 'w';
            if (writes && !writable) unsupported("write into a read-only texture");
            std::vector<std::string> c;
            const char coordinate = code(types.at(next));
            for (const auto& x : a.at(next).c) c.push_back(to_i32(coordinate, x, false));
            ++next;
            if (c.size() != s.coordinates) unsupported(full + " coordinates");
            if (s.array) c.push_back(to_i32(code(types.at(next)), scalar(next), false)), ++next;
            std::string position;
            for (size_t k = 0; k < 3; ++k) position += ", i32 " + (k < c.size() ? c[k] : "undef");
            const auto srgb = srgb_capable(texture_root) ? srgb_bound(texture_root) : std::string{};
            if (writes) {
                const char from = code(types.at(next));
                auto v = a.at(next++).c;
                if (next < a.size() && s.kind != 10 && scalar(next) != "0") unsupported("texture write to a mipmap level");
                std::string values;
                for (size_t k = 0; k < 4; ++k) {
                    auto x = k < v.size() ? convert(from, true, v[k], component, true) : bits_literal(component, 0);
                    if (k < 3 && !srgb.empty()) x = srgb_channel(x, srgb, true);
                    values += ", " + typed(component, x);
                }
                op(with("textureStore").c_str(), "void", 67, Writes, handle(root) + position + values + ", i8 15");
                return {};
            }
            std::string level = s.kind == 10 ? "undef" : "0";
            if (s.kind != 10 && next < a.size()) level = to_i32(code(types.at(next)), scalar(next), false);
            if (writable) { level = "undef"; loads_uav_ = true; }
            const auto type = result_type(component);
            const auto r = s.kind == 10
                ? op(with("bufferLoad").c_str(), type, 68, Reads, handle(root) + ", i32 " + c[0] + ", i32 undef")
                : op(with("textureLoad").c_str(), type, 66, Reads, handle(root) + ", i32 " + level + position + ", i32 undef, i32 undef, i32 undef");
            return texture_result(type, r, component, i.type, srgb);
        }
        if (name.starts_with("get_")) {
            const bool levels = name.starts_with("get_num_mip"), has_level = a.size() > 1 && !s.samples;
            types_["%dx.types.Dimensions"] = "%dx.types.Dimensions = type { i32, i32, i32, i32 }\n";
            const auto r = op("getDimensions", "%dx.types.Dimensions", 72, Reads, handle(root) + ", i32 " +
                              (writable || s.samples || s.kind == 10 ? "undef" : has_level ? to_i32(code(types.at(1)), scalar(1), false) : "0"));
            int field = name.starts_with("get_width") ? 0 : name.starts_with("get_height") ? 1 : name.starts_with("get_depth") ? 2 :
                        name.starts_with("get_array_size") ? int(s.coordinates == 3 ? 2 : s.coordinates) :
                        levels || name.starts_with("get_num_samples") ? 3 : -1;
            if (field < 0) unsupported(full);
            return {{emit("extractvalue %dx.types.Dimensions " + r + ", " + str(field))}};
        }
        if (writable) unsupported("sampling of a writable texture");
        if (memory(a.at(next)).kind != Root::Sampler) unsupported(full + " without a sampler argument");
        const int sampler = a[next++].root;
        const bool grad = name.find("_grad") != std::string::npos, gather = name.starts_with("gather_");
        const bool compares = name.starts_with("sample_compare_");
        if (!gather && !name.starts_with("sample_")) unsupported(full);
        if (depth) {
            // Depth textures have an i32 1 here (seen with sample_compare_depth_2d).
            if (gather || grad || m_.types.at(types.at(next)).kind != Type::Int || scalar(next) != "1") unsupported(full);
            ++next;
        }
        std::vector<std::string> position;
        for (const auto& x : a.at(next).c) position.push_back(convert(code(types[next]), true, x, 'f', true));
        ++next;
        if (position.size() != s.coordinates) unsupported(full + " coordinates");
        std::string array;
        if (s.array) array = to_i32(code(types.at(next)), scalar(next), false), ++next;
        const auto where = coordinates(s, position, array);
        std::string reference;
        if (compares) reference = convert(code(types.at(next)), true, scalar(next), 'f', true), ++next;
        std::vector<std::string> dx, dy;
        if (grad) {
            dx = a.at(next).c;
            dy = a.at(next + 1).c;
            next += 2;
            // Newer AIR sample_texture_2d_grad signatures place an optional
            // float between the two derivatives and the offset-present bit.
            // Zero is the verified default. Keep other values explicit until
            // their meaning is confirmed against a non-default Metal input.
            if (next < a.size() && m_.types.at(types[next]).kind == Type::Float) {
                if (scalar(next) != float_literal(0)) unsupported(full + " nonzero gradient option");
                ++next;
            }
        }
        std::vector<std::string> offset;
        if (s.offsets) {
            if (m_.types.at(types.at(next)).kind != Type::Int || m_.types[types[next]].bits != 1) unsupported(full + " arguments");
            ++next; // whether an offset was written in the source
            offset = a.at(next++).c;
        }
        const auto type = result_type(component);
        const auto head = handle(root) + ", " + handle(sampler) + where;
        if (gather) {
            const auto channel = next < a.size() ? scalar(next) : std::string("0");
            return texture_result(type, op(with("textureGather").c_str(), type, 73, Reads, head + sample_offsets(s, offset, 2) +
                                           ", i32 " + channel), component, i.type);
        }
        if (component != 'f') {
            if (!options_.advanced_texture_ops) unsupported("integer texture sampling requires D3D12 AdvancedTextureOps and shader model 6.7");
            if (compares || depth) unsupported("integer texture comparison");
            roots_[sampler].integer_sampler = true;
            out_.shader_minor = 7;
        }
        if (grad) {
            std::string slopes;
            for (const auto* d : {&dx, &dy}) for (size_t k = 0; k < 3; ++k) slopes += ", float " + (k < d->size() ? (*d)[k] : "undef");
            return texture_result(type, op(with("sampleGrad").c_str(), type, 63, Reads, head + sample_offsets(s, offset) + slopes + ", float undef"), component, i.type);
        }
        if (next + 1 >= a.size()) unsupported(full + " arguments");
        const auto is_level = scalar(next);
        const auto amount = convert(code(types[next + 1]), true, scalar(next + 1), 'f', true);
        next += 2;
        if (!literal(is_level)) unsupported("dynamic level selection");
        // A minimum LOD clamp follows in newer language versions.
        std::string clamp = "undef";
        if (next < a.size() && m_.types.at(types[next]).kind == Type::Float && scalar(next) != float_literal(0)) clamp = scalar(next);
        const auto offsets = sample_offsets(s, offset);
        if (compares) {
            roots_[sampler].comparison = true;
            const bool base = amount == float_literal(0);
            if (!base) unsupported(full + " with a level or bias");
            if (is_level == "true" || out_.stage != 'p')
                return texture_result(type, op("sampleCmpLevelZero.f32", type, 65, Reads, head + offsets + ", float " + reference), 'f', i.type);
            return texture_result(type, op("sampleCmp.f32", type, 64, Reads, head + offsets + ", float " + reference + ", float " + clamp), 'f', i.type);
        }
        // Only fragment functions have derivatives. Elsewhere Metal selects the base level.
        if (is_level == "true" || out_.stage != 'p')
            return texture_result(type, op(with("sampleLevel").c_str(), type, 62, Reads, head + offsets + ", float " + amount), component, i.type);
        if (amount == float_literal(0))
            return texture_result(type, op(with("sample").c_str(), type, 60, Reads, head + offsets + ", float " + clamp), component, i.type);
        return texture_result(type, op(with("sampleBias").c_str(), type, 61, Reads, head + offsets + ", float " + amount + ", float " + clamp), component, i.type);
    }

    // --- intrinsics ---
    std::string fma(char code, const std::string& a, const std::string& b, const std::string& c) {
        return op((std::string("tertiary.") + overload(code)).c_str(), ll(code), 46, Pure, typed(code, a) + ", " + typed(code, b) + ", " + typed(code, c));
    }
    std::string fast(const char* operation, char code, const std::string& x, const std::string& y) {
        return emit(std::string(operation) + " fast " + ll(code) + " " + x + ", " + y);
    }
    std::string select(char code, const std::string& condition, const std::string& x, const std::string& y) {
        return emit("select i1 " + condition + ", " + typed(code, x) + ", " + typed(code, y));
    }
    std::string compare(const char* predicate, char code, const std::string& x, const std::string& y) {
        return emit(std::string(is_float(code) ? "fcmp " : "icmp ") + predicate + " " + ll(code) + " " + x + ", " + y);
    }
    std::string clamp(char c, const std::string& x, const std::string& low, const std::string& high) {
        if (low == number(c, 0) && high == number(c, 1)) return unary(7, c, x);
        return binary_op(36, c, binary_op(35, c, x, low), high);
    }
    // One lane of a component-wise floating point function. Empty when unknown.
    std::string math(const std::string& f, char c, const std::vector<std::string>& a) {
        static const std::map<std::string, int> direct = {{"fabs", 6}, {"abs", 6}, {"saturate", 7}, {"cos", 12}, {"sin", 13}, {"tan", 14},
            {"acos", 15}, {"asin", 16}, {"atan", 17}, {"cosh", 18}, {"sinh", 19}, {"tanh", 20}, {"exp2", 21}, {"fract", 22}, {"log2", 23},
            {"sqrt", 24}, {"rsqrt", 25}, {"rint", 26}, {"floor", 27}, {"ceil", 28}, {"trunc", 29}};
        const auto n = [&](double v) { return number(c, v); };
        if (a.size() == 1) {
            const auto& x = a[0];
            if (auto it = direct.find(f); it != direct.end()) return unary(it->second, c, x);
            if (f == "exp") return unary(21, c, fast("fmul", c, x, n(1.4426950408889634)));
            if (f == "exp10") return unary(21, c, fast("fmul", c, x, n(3.3219280948873623)));
            if (f == "log") return fast("fmul", c, unary(23, c, x), n(0.6931471805599453));
            if (f == "log10") return fast("fmul", c, unary(23, c, x), n(0.30102999566398120));
            if (f == "sign") {
                const auto above = compare("ogt", c, x, n(0)), below = compare("olt", c, x, n(0));
                return select(c, above, n(1), select(c, below, n(-1), n(0)));
            }
            if (f == "round") { // halfway cases away from zero
                const auto r = unary(29, c, arithmetic("fadd", c, unary(6, c, x), n(0.5)));
                return select(c, compare("olt", c, x, n(0)), arithmetic("fsub", c, n(-0.0), r), r);
            }
        } else if (a.size() == 2) {
            const auto &x = a[0], &y = a[1];
            if (f == "fmax" || f == "max") return binary_op(35, c, x, y);
            if (f == "fmin" || f == "min") return binary_op(36, c, x, y);
            if (f == "pow" || f == "powr") return unary(21, c, fast("fmul", c, y, unary(23, c, x)));
            if (f == "fmod") return emit(std::string("frem fast ") + ll(c) + " " + x + ", " + y);
            if (f == "step") return select(c, compare("olt", c, y, x), n(0), n(1));
            if (f == "copysign") {
                const auto magnitude = unary(6, c, x);
                return select(c, compare("olt", c, y, n(0)), arithmetic("fsub", c, n(-0.0), magnitude), magnitude);
            }
            if (f == "atan2") { // (y, x), quadrant correction as in HLSL
                const auto &py = a[0], &px = a[1];
                const auto base = unary(17, c, fast("fdiv", c, py, px));
                const auto left = compare("olt", c, px, n(0)), zero_x = compare("oeq", c, px, n(0));
                const auto up = compare("oge", c, py, n(0)), down = compare("olt", c, py, n(0));
                auto r = select(c, emit("and i1 " + left + ", " + up), fast("fadd", c, base, n(3.14159265358979)), base);
                r = select(c, emit("and i1 " + left + ", " + down), fast("fadd", c, base, n(-3.14159265358979)), r);
                r = select(c, emit("and i1 " + zero_x + ", " + down), n(-1.5707963267949), r);
                return select(c, emit("and i1 " + zero_x + ", " + up), n(1.5707963267949), r);
            }
        } else if (a.size() == 3) {
            if (f == "clamp") return clamp(c, a[0], a[1], a[2]);
            if (f == "mix") return fast("fadd", c, a[0], fast("fmul", c, fast("fsub", c, a[1], a[0]), a[2]));
            if (f == "fma" || f == "mad") return fma(c, a[0], a[1], a[2]);
            if (f == "smoothstep") {
                const auto t = unary(7, c, fast("fdiv", c, fast("fsub", c, a[2], a[0]), fast("fsub", c, a[1], a[0])));
                return fast("fmul", c, fast("fmul", c, t, t), fast("fsub", c, n(3), fast("fmul", c, n(2), t)));
            }
        }
        return {};
    }
    std::string integer_math(const std::string& f, bool is_signed, char c, const std::vector<std::string>& a) {
        // i8 and the 16-bit forms are computed in 32 bits.
        std::vector<std::string> x;
        for (const auto& v : a) x.push_back(to_i32(c, v, is_signed));
        std::string r;
        if (f == "min") r = binary_op(is_signed ? 38 : 40, 'i', x[0], x[1]);
        else if (f == "max") r = binary_op(is_signed ? 37 : 39, 'i', x[0], x[1]);
        else if (f == "clamp") r = binary_op(is_signed ? 38 : 40, 'i', binary_op(is_signed ? 37 : 39, 'i', x[0], x[1]), x[2]);
        else if (f == "abs") r = is_signed ? binary_op(37, 'i', x[0], arithmetic("sub", 'i', "0", x[0])) : x[0];
        else if (f == "popcount") r = op("unaryBits.i32", "i32", 31, Pure, "i32 " + to_i32(c, a[0], false));
        else if (f == "reverse_bits") {
            r = unary(30, 'i', to_i32(c, a[0], false));
            if (scalar_size(c) < 4) r = shift_right(r, 32 - 8 * scalar_size(c));
        } else if (f == "clz" && c == 'i') {
            const auto index = op("unaryBits.i32", "i32", 33, Pure, "i32 " + x[0]);
            r = select('i', compare("eq", 'i', x[0], "0"), "32", index);
        } else if (f == "ctz" && c == 'i') {
            const auto index = op("unaryBits.i32", "i32", 32, Pure, "i32 " + x[0]);
            r = select('i', compare("eq", 'i', x[0], "0"), "32", index);
        } else return {};
        return from_i32(r, c);
    }
    // Forms that the optimizer of a newer compiler puts in place of plain instructions.
    Value llvm_intrinsic(const std::string& full, const Instruction& i, const std::vector<Value>& a) {
        static const std::map<std::string, std::pair<const char*, bool>> integers = {{"smax", {"max", true}}, {"smin", {"min", true}},
            {"umax", {"max", false}}, {"umin", {"min", false}}, {"abs", {"abs", true}}, {"ctpop", {"popcount", false}},
            {"ctlz", {"clz", false}}, {"cttz", {"ctz", false}}, {"bitreverse", {"reverse_bits", false}}};
        static const std::map<std::string, const char*> floats = {{"fabs", "fabs"}, {"floor", "floor"}, {"ceil", "ceil"}, {"trunc", "trunc"},
            {"rint", "rint"}, {"round", "round"}, {"sqrt", "sqrt"}, {"minnum", "fmin"}, {"maxnum", "fmax"}, {"copysign", "copysign"},
            {"fma", "fma"}, {"fmuladd", "fma"}};
        const auto name = full.substr(5, full.find('.', 5) - 5);
        if (i.type == kNone || (!integers.contains(name) && !floats.contains(name) && name != "fshl" && name != "fshr")) unsupported(full);
        const char c = code(i.type);
        // abs, ctlz and cttz have a second operand: what the minimum or zero gives
        const size_t operands = name == "abs" || name == "ctlz" || name == "cttz" ? 1 : a.size();
        Value v;
        for (size_t k = 0; k < lanes(i.type); ++k) {
            std::vector<std::string> lane;
            for (size_t n = 0; n < operands; ++n) lane.push_back(a[n].c.at(k));
            std::string r;
            if (const auto it = integers.find(name); it != integers.end() && c != 'l') r = integer_math(it->second.first, it->second.second, c, lane);
            else if (floats.contains(name)) r = math(floats.at(name), c, lane);
            else if (name[0] == 'f' && c == 'i') { // two words shifted as one, one of them kept
                const bool left = name == "fshl";
                const auto amount = arithmetic("and", c, lane[2], "31"), rest = arithmetic("and", c, arithmetic("sub", c, "32", amount), "31");
                const auto both = arithmetic("or", c, arithmetic("shl", c, lane[0], left ? amount : rest), arithmetic("lshr", c, lane[1], left ? rest : amount));
                r = select(c, compare("eq", c, amount, "0"), lane[left ? 0 : 1], both);
            }
            if (r.empty()) unsupported(full);
            v.c.push_back(std::move(r));
        }
        return v;
    }
    Value intrinsic(const std::string& full, const Instruction& i, const std::vector<Value>& a, const std::vector<uint32_t>& types) {
        if (full.starts_with("llvm.")) {
            if (full.starts_with("llvm.lifetime") || full.starts_with("llvm.dbg") || full.starts_with("llvm.assume")) return {};
            return llvm_intrinsic(full, i, a);
        }
        if (!full.starts_with("air.")) unsupported("function " + full);
        std::string f = full.substr(4);
        if (f.starts_with("fast_")) f = f.substr(5);
        else if (f.starts_with("precise_")) f = f.substr(8);
        std::vector<std::string> parts;
        for (size_t at = 0; at <= f.size();) {
            auto end = f.find('.', at);
            if (end == std::string::npos) end = f.size();
            parts.push_back(f.substr(at, end - at));
            at = end + 1;
        }
        const auto& name = parts[0];
        if (name == "convert") { // convert.<to kind>.<to>.<from kind>.<from>
            if (parts.size() < 5) unsupported(full);
            const char from = code(types.at(0)), to = code(i.type);
            Value v;
            for (const auto& x : a[0].c) v.c.push_back(convert(from, parts[3] == "s", x, to, parts[1] == "s"));
            return v;
        }
        if (name == "dot") {
            const char c = code(i.type);
            const auto n = a[0].c.size();
            if (n < 2 || n > 4 || !is_float(c)) unsupported(full);
            std::string arguments;
            for (const auto* v : {&a[0], &a[1]}) for (const auto& x : v->c) arguments += (arguments.empty() ? "" : ", ") + typed(c, x);
            return {{op(("dot" + str(int64_t(n)) + "." + overload(c)).c_str(), ll(c), int(52 + n), Pure, arguments)}};
        }
        if (name == "any" || name == "all") {
            std::string r = a[0].c[0];
            for (size_t k = 1; k < a[0].c.size(); ++k) r = emit(std::string(name == "any" ? "or" : "and") + " i1 " + r + ", " + a[0].c[k]);
            return {{r}};
        }
        if (name == "discard_fragment") { op("discard", "void", 82, Writes, "i1 true"); return {}; }
        if (name == "dfdx" || name == "dfdy" || name == "fwidth") {
            if (out_.stage != 'p') unsupported(full + " outside a fragment function");
            const char c = code(i.type);
            Value v;
            for (const auto& x : a[0].c) {
                if (name == "fwidth") v.c.push_back(fast("fadd", c, unary(6, c, unary(83, c, x)), unary(6, c, unary(84, c, x))));
                else v.c.push_back(unary(name == "dfdx" ? 83 : 84, c, x));
            }
            return v;
        }
        if (name == "wg" && parts.size() > 1 && parts[1] == "barrier") {
            // Metal mem_flags: device 1, threadgroup 2, texture 4. DXIL: sync 1, UAV 2, threadgroup memory 8.
            if (!literal(a[0].c[0])) unsupported("dynamic barrier flags");
            const auto flags = std::stoll(a[0].c[0]);
            const int mode = 1 | (flags & 5 ? 2 : 0) | (flags & 2 || !flags ? 8 : 0);
            op("barrier", "void", 80, Duplicate, "i32 " + str(mode));
            return {};
        }
        if (name == "atomic") { // atomic.<global|local>.<operation>[.<sign>].<type>
            if (parts.size() < 4 || parts.back() != "i32") unsupported(full);
            std::string operation = parts[2];
            if (operation == "load") return {load(a[0], i.type)};
            if (operation == "store") {
                const uint32_t word = m_.integer_type(32);
                store(a[0], word, a[1].c);
                return {};
            }
            if (operation == "cmpxchg") unsupported(full);
            if (operation == "min" || operation == "max") operation += "." + parts[3];
            return {{atomic(a[0], operation, a[1].c[0])}};
        }
        if (name.find("_texture_") != std::string::npos || name.find("_depth_") != std::string::npos || name.starts_with("get_"))
            return texture_call(full, name, i, a, types);
        if (name == "isnan" || name == "isinf" || name == "isfinite") {
            const char c = code(types.at(0));
            Value v;
            for (const auto& x : a[0].c)
                v.c.push_back(op((std::string("isSpecialFloat.") + overload(c)).c_str(), "i1", name == "isnan" ? 8 : name == "isinf" ? 9 : 10, Pure, typed(c, x)));
            return v;
        }
        if (i.type != kNone && !types.empty() && m_.types.at(i.type).kind != Type::Struct && !is_pointer(i.type)) {
            const char c = code(i.type);
            bool same = true;
            for (size_t k = 0; k < a.size(); ++k) same = same && !is_pointer(types[k]) && code(types[k]) == c && a[k].c.size() == lanes(i.type);
            if (same) {
                Value v;
                for (uint64_t k = 0; k < lanes(i.type); ++k) {
                    std::vector<std::string> lane;
                    for (const auto& x : a) lane.push_back(x.c[size_t(k)]);
                    auto r = is_float(c) ? math(name, c, lane)
                                         : integer_math(name, parts.size() > 1 && parts[1] == "s", c, lane);
                    if (r.empty()) unsupported(full);
                    v.c.push_back(std::move(r));
                }
                return v;
            }
        }
        unsupported(full);
    }

    // --- instructions ---
    std::string binary(uint32_t opcode, char c, bool fast_math, const std::string& x, const std::string& y) {
        static const char* integers[] = {"add", "sub", "mul", "udiv", "sdiv", "urem", "srem", "shl", "lshr", "ashr", "and", "or", "xor"};
        if (opcode > 12) unsupported("binary operator " + str(opcode));
        if (is_float(c)) {
            const char* name = opcode == 0 ? "fadd" : opcode == 1 ? "fsub" : opcode == 2 ? "fmul" : opcode == 4 ? "fdiv" : opcode == 6 ? "frem" : nullptr;
            if (!name) unsupported("binary operator " + str(opcode));
            return fast_math ? fast(name, c, x, y) : arithmetic(name, c, x, y);
        }
        // The low half of a 64-bit result needs only the low halves of these
        // operands. That covers address arithmetic, the use Metal code has for it.
        if (c == 'l' && !(opcode <= 2 || opcode == 7 || opcode >= 10)) unsupported(std::string("64-bit ") + integers[opcode]);
        if (c == 'l' && opcode == 7 && (!literal(y) || std::stoll(y) > 31)) unsupported("64-bit shift");
        if (c == 'c') {
            const bool is_signed = opcode == 4 || opcode == 6 || opcode == 9;
            const auto r = arithmetic(integers[opcode], 'i', to_i32('c', x, is_signed), opcode == 9 ? y : to_i32('c', y, is_signed));
            return opcode <= 2 || opcode == 7 || is_signed ? mask(r, 255) : r;
        }
        return arithmetic(integers[opcode], c, x, y);
    }
    std::string comparison(uint32_t predicate, char c, bool fast_math, const std::string& x, const std::string& y) {
        static const char* floats[] = {"false", "oeq", "ogt", "oge", "olt", "ole", "one", "ord", "uno", "ueq", "ugt", "uge", "ult", "ule", "une", "true"};
        static const char* integers[] = {"eq", "ne", "ugt", "uge", "ult", "ule", "sgt", "sge", "slt", "sle"};
        if (predicate < 16) {
            if (predicate == 0 || predicate == 15) return floats[predicate];
            return emit(std::string("fcmp ") + (fast_math ? "fast " : "") + floats[predicate] + " " + ll(c) + " " + x + ", " + y);
        }
        if (predicate < 32 || predicate > 41) unsupported("comparison predicate");
        if (c == 'l') unsupported("64-bit comparison");
        const bool is_signed = predicate >= 38;
        if (c == 'c') return compare(integers[predicate - 32], 'i', to_i32('c', x, is_signed), to_i32('c', y, is_signed));
        return compare(integers[predicate - 32], c, x, y);
    }
    size_t leaf_index(uint32_t type, const std::vector<uint32_t>& path, uint32_t& found) {
        size_t at = 0;
        for (auto index : path) {
            const auto& t = m_.types.at(type);
            if (t.kind == Type::Struct) {
                for (uint32_t k = 0; k < index; ++k) at += leaf_count(t.members.at(k));
                type = t.members.at(index);
            } else { at += index * leaf_count(t.element); type = t.element; }
        }
        found = type;
        return at;
    }
    static std::vector<std::string> slice(const std::vector<std::string>& v, size_t at, size_t count) {
        return {v.begin() + ptrdiff_t(at), v.begin() + ptrdiff_t(at + count)};
    }
    Value instruction(const Frame& frame, const Instruction& i) {
        const auto get = [&](size_t k) { return value(&frame, i.args.at(k)); };
        const auto type_of = [&](size_t k) { return value_type(&frame, i.args.at(k)); };
        Value v;
        switch (i.op) {
        case Op::Binary: {
            const auto x = get(0), y = get(1);
            const char c = code(i.type);
            for (size_t k = 0; k < x.c.size(); ++k) v.c.push_back(binary(i.code, c, i.fast, x.c[k], y.c[k]));
            return v;
        }
        case Op::Negate: {
            const char c = code(i.type);
            for (const auto& x : get(0).c) v.c.push_back(arithmetic("fsub", c, number(c, -0.0), x));
            return v;
        }
        case Op::Freeze: return get(0);
        case Op::Cast: {
            auto x = get(0);
            const auto from_type = type_of(0);
            if (is_pointer(i.type) || is_pointer(from_type)) {
                if (is_pointer(i.type) && is_pointer(from_type)) return x;
                unsupported("pointer and integer conversion");
            }
            const char from = code(from_type), to = code(i.type);
            if (i.code == 11) return {bitcast(from, x.c, to, size_t(lanes(i.type)))};
            // trunc zext sext fptoui fptosi uitofp sitofp fptrunc fpext
            if (i.code > 8) unsupported("cast " + str(i.code));
            const bool from_signed = i.code == 2 || i.code == 6, to_signed = i.code == 4;
            for (const auto& s : x.c) v.c.push_back(convert(from, from_signed, s, to, to_signed));
            return v;
        }
        case Op::Gep: {
            std::vector<Value> indices;
            std::vector<uint32_t> types;
            for (size_t k = 1; k < i.args.size(); ++k) { indices.push_back(get(k)); types.push_back(type_of(k)); }
            return address(get(0), i.code, indices, types);
        }
        case Op::Select: {
            const auto x = get(0), y = get(1), condition = get(2);
            if (is_pointer(i.type)) {
                if (x.root != y.root || x.root < 0) unsupported("selection between different memory objects");
                v.root = x.root;
                v.dynamic = emit("select i1 " + condition.c[0] + ", i32 " + at(x) + ", i32 " + at(y));
                return v;
            }
            std::vector<Leaf> list;
            leaves(i.type, 0, list);
            for (size_t k = 0; k < x.c.size(); ++k)
                v.c.push_back(x.c[k] == y.c[k] ? x.c[k] : select(list[k].code, condition.c[condition.c.size() > 1 ? k : 0], x.c[k], y.c[k]));
            return v;
        }
        case Op::Extract: {
            const auto x = get(0), index = get(1);
            if (literal(index.c[0])) {
                const auto k = size_t(std::stoull(index.c[0]));
                return {{k < x.c.size() ? x.c[k] : bits_literal(code(i.type), 0)}};
            }
            const auto wanted = to_i32(code(type_of(1)), index.c[0], false);
            auto r = x.c.back();
            for (size_t k = x.c.size() - 1; k-- > 0;) r = select(code(i.type), compare("eq", 'i', wanted, str(int64_t(k))), x.c[k], r);
            return {{r}};
        }
        case Op::Insert: {
            auto x = get(0);
            const auto item = get(1), index = get(2);
            if (literal(index.c[0])) {
                const auto k = size_t(std::stoull(index.c[0]));
                if (k < x.c.size()) x.c[k] = item.c[0];
                return x;
            }
            const auto wanted = to_i32(code(type_of(2)), index.c[0], false);
            for (size_t k = 0; k < x.c.size(); ++k) x.c[k] = select(code(i.type), compare("eq", 'i', wanted, str(int64_t(k))), item.c[0], x.c[k]);
            return x;
        }
        case Op::Shuffle: {
            auto x = get(0);
            const auto y = get(1), order = get(2);
            x.c.insert(x.c.end(), y.c.begin(), y.c.end());
            for (const auto& s : order.c) {
                const auto k = uint32_t(std::stoll(s));
                v.c.push_back(k < x.c.size() ? x.c[k] : bits_literal(code(i.type), 0));
            }
            return v;
        }
        case Op::Compare: {
            if (is_pointer(type_of(0))) unsupported("pointer comparison");
            const auto x = get(0), y = get(1);
            const char c = code(type_of(0));
            for (size_t k = 0; k < x.c.size(); ++k) v.c.push_back(comparison(i.code, c, i.fast, x.c[k], y.c[k]));
            return v;
        }
        case Op::Alloca: {
            const auto count = get(0);
            if (!literal(count.c[0])) unsupported("dynamic stack allocation");
            v.root = new_array(i.code, 0, uint64_t(std::stoull(count.c[0])));
            const auto& r = roots_[v.root];
            prologue_ += "  " + r.name + " = alloca " + array_type(r) + ", align " + str(scalar_size(r.cell)) + "\n";
            return v;
        }
        case Op::Load: return {load(get(0), i.type)};
        case Op::Store: store(get(0), i.code, get(1).c); return {};
        case Op::ExtractValue: {
            uint32_t found;
            const auto k = leaf_index(type_of(0), i.extra, found);
            const auto x = get(0);
            if (is_pointer(found)) {
                const auto p = x.pointers.find(k);
                if (p != x.pointers.end()) return {{},p->second.root,p->second.dynamic,p->second.offset};
                // Texture/sampler entry arguments are represented directly by
                // one resource root, although AIR wraps them in a record.
                if (k == 0 && x.root >= 0) return x;
                unsupported("missing aggregate pointer");
            }
            Value out{slice(x.c, k, leaf_count(found))};
            for (const auto& [j,p] : x.pointers) if (j >= k && j < k+leaf_count(found)) out.pointers[j-k] = p;
            return out;
        }
        case Op::InsertValue: {
            auto x = get(0);
            const auto item = get(1);
            uint32_t found;
            const auto k = leaf_index(type_of(0), i.extra, found);
            const auto count = leaf_count(found);
            std::erase_if(x.pointers,[&](const auto& p) { return p.first >= k && p.first < k+count; });
            if (is_pointer(found)) x.pointers[k] = {item.root,item.dynamic,item.offset};
            else {
                std::copy(item.c.begin(), item.c.end(), x.c.begin() + ptrdiff_t(k));
                for (const auto& [j,p] : item.pointers) x.pointers[k+j] = p;
            }
            return x;
        }
        case Op::Call: {
            const auto& callee = m_.functions.at(size_t(m_.values.at(i.code).bits));
            std::vector<Value> arguments;
            std::vector<uint32_t> types;
            for (auto id : i.args) {
                if (id == kNone) { arguments.push_back({}); types.push_back(kNone); continue; }
                arguments.push_back(value(&frame, id));
                types.push_back(value_type(&frame, id));
            }
            if (!callee.declaration) return inline_call(callee, std::move(arguments));
            return intrinsic(callee.name, i, arguments, types);
        }
        case Op::AtomicRmw: {
            static const char* names[] = {"xchg", "add", "sub", "and", "", "or", "xor", "max.s", "min.s", "max.u", "min.u"};
            if (i.code >= std::size(names) || !*names[i.code]) unsupported("atomic operation " + str(i.code));
            return {{atomic(get(0), names[i.code], get(1).c[0])}};
        }
        case Op::Fence: unsupported("fence");
        default: unsupported("instruction");
        }
    }

    // --- control flow ---
    static std::vector<uint32_t> successors(const Block& b) {
        if (b.code.empty()) unsupported("empty block");
        const auto& last = b.code.back();
        return last.op == Op::Branch || last.op == Op::Switch ? last.extra : std::vector<uint32_t>{};
    }
    static std::vector<uint32_t> order(const Function& f) { // reverse post order: definitions first
        std::vector<uint32_t> post;
        std::vector<char> seen(f.blocks.size());
        std::vector<std::pair<uint32_t, size_t>> stack{{0, 0}};
        seen.at(0) = 1;
        while (!stack.empty()) {
            auto& [block, next] = stack.back();
            const auto list = successors(f.blocks[block]);
            if (next == list.size()) { post.push_back(block); stack.pop_back(); continue; }
            const auto target = list[list.size() - ++next];
            if (target >= f.blocks.size()) unsupported("branch target");
            if (!seen[target]) { seen[target] = 1; stack.push_back({target, 0}); }
        }
        std::reverse(post.begin(), post.end());
        return post;
    }
    Value inline_call(const Function& f, std::vector<Value> arguments) {
        if (++depth_ > 64) unsupported("recursion");
        Frame frame;
        frame.function = &f;
        frame.id = next_++;
        size_t count = f.first_constant - f.first_argument + f.constants.size();
        for (const auto& b : f.blocks) for (const auto& i : b.code) if (i.result != kNone) {
            count = std::max<size_t>(count, i.result - f.first_argument + 1);
            result_types_[{&f, i.result}] = i.type;
        }
        frame.values.resize(count);
        frame.known.resize(count);
        for (size_t k = 0; k < arguments.size(); ++k) { frame.values[k] = std::move(arguments[k]); frame.known[k] = 1; }
        frame.exits.resize(f.blocks.size());
        const auto blocks = order(f);
        std::vector<char> reachable(f.blocks.size());
        for (auto b : blocks) reachable[b] = 1;
        const auto label = [&](uint32_t b) { return "b" + std::to_string(frame.id) + "_" + std::to_string(b); };
        const std::string finish = "r" + std::to_string(frame.id);
        std::vector<PendingPhi> phis;
        std::vector<std::pair<std::string, Value>> returns;
        size_t return_count = 0;
        for (auto b : blocks) return_count += f.blocks[b].code.back().op == Op::Return;
        for (size_t position = 0; position < blocks.size(); ++position) {
            const auto b = blocks[position];
            if (b) start(label(b));
            for (const auto& i : f.blocks[b].code) {
                const auto set = [&](Value v) {
                    if (i.result == kNone) return;
                    frame.values[i.result - f.first_argument] = std::move(v);
                    frame.known[i.result - f.first_argument] = 1;
                };
                if (i.op == Op::Phi) { set(phi(frame, i, phis)); continue; }
                if (i.op == Op::Return) {
                    returns.push_back({label_, i.args.empty() ? Value{} : value(&frame, i.args[0])});
                    if (return_count > 1 || position + 1 != blocks.size()) line("br label %" + finish);
                    continue;
                }
                if (i.op == Op::Unreachable) { line("unreachable"); continue; }
                if (i.op == Op::Branch) {
                    if (i.args.empty()) line("br label %" + label(i.extra[0]));
                    else line("br i1 " + value(&frame, i.args[0]).c[0] + ", label %" + label(i.extra[0]) + ", label %" + label(i.extra[1]));
                    frame.exits[b] = label_;
                    continue;
                }
                if (i.op == Op::Switch) {
                    const char c = code(i.code);
                    if (c == 'l') unsupported("64-bit switch");
                    std::string text = "switch " + typed(c, value(&frame, i.args[0]).c[0]) + ", label %" + label(i.extra[0]) + " [";
                    for (size_t k = 1; k < i.extra.size(); ++k)
                        text += " " + typed(c, value(&frame, i.args[k]).c[0]) + ", label %" + label(i.extra[k]);
                    line(text + " ]");
                    frame.exits[b] = label_;
                    continue;
                }
                set(instruction(frame, i));
            }
        }
        for (const auto& p : phis) {
            std::string text;
            for (size_t k = 0; k < p.instruction->args.size(); ++k) {
                const auto from = p.instruction->extra[k];
                if (!reachable.at(from)) continue;
                const auto v = value(&frame, p.instruction->args[k]);
                std::string operand;
                if (is_pointer(p.instruction->type)) {
                    const auto& own = frame.values[p.instruction->result - f.first_argument];
                    if (v.root != own.root) unsupported("pointer to different memory objects");
                    // Adding the constant part here would need code in the predecessor.
                    if (v.offset && !v.dynamic.empty()) unsupported("pointer phi with a computed offset");
                    operand = v.dynamic.empty() ? str(v.offset) : v.dynamic;
                } else operand = v.c.at(p.component);
                text += (text.empty() ? "[ " : ", [ ") + operand + ", %" + frame.exits.at(from) + " ]";
            }
            code_[p.chunk] += text + "\n";
        }
        --depth_;
        if (returns.empty()) unsupported("function that does not return");
        if (return_count == 1) {
            if (f.blocks[blocks.back()].code.back().op != Op::Return) start(finish);
            return std::move(returns[0].second);
        }
        start(finish);
        Value v = returns[0].second;
        if (!v.pointers.empty()) unsupported("aggregate pointer with multiple returns");
        if (v.root >= 0) unsupported("function returning a pointer");
        const auto result = m_.types[f.type].element;
        std::vector<Leaf> list;
        if (!v.c.empty()) leaves(result, 0, list);
        for (size_t k = 0; k < v.c.size(); ++k) {
            bool same = true;
            std::string text = std::string("phi ") + ll(list[k].code) + " ";
            for (size_t n = 0; n < returns.size(); ++n) {
                same = same && returns[n].second.c[k] == returns[0].second.c[k];
                text += (n ? ", [ " : "[ ") + returns[n].second.c[k] + ", %" + returns[n].first + " ]";
            }
            if (!same || !literal(v.c[k])) v.c[k] = emit(text);
        }
        return v;
    }
    Value phi(Frame& frame, const Instruction& i, std::vector<PendingPhi>& phis) {
        Value v;
        const auto place = [&](const char* type, size_t component) {
            const auto result = name();
            phis.push_back({code_.size(), &i, component, type});
            code_.push_back("  " + result + " = phi " + type + " ");
            return result;
        };
        if (is_pointer(i.type)) {
            for (auto id : i.args) {
                const auto index = id - frame.function->first_argument;
                if (as_constant(&frame, id) || (index < frame.known.size() && frame.known[index])) v.root = value(&frame, id).root;
                if (v.root >= 0) break;
            }
            if (v.root < 0) unsupported("pointer phi");
            v.dynamic = place("i32", 0); // the whole byte offset, see the operands
            return v;
        }
        std::vector<Leaf> list;
        leaves(i.type, 0, list);
        for (size_t k = 0; k < list.size(); ++k) v.c.push_back(place(ll(list[k].code), k));
        return v;
    }

    // --- entry point and metadata ---
    std::string node(const std::string& text) {
        for (size_t i = 0; i < metadata_.size(); ++i) if (metadata_[i] == text) return "!" + std::to_string(i);
        metadata_.push_back(text);
        return "!" + std::to_string(metadata_.size() - 1);
    }
    struct Element { std::string name; unsigned index = 0; char type = 'f'; unsigned semantic = 0, interpolation = 0, components = 4; int row = 0; bool used = true; };
    std::vector<Element> inputs_, outputs_;
    std::string signature(const std::vector<Element>& list) {
        if (list.empty()) return "null";
        std::string ids;
        for (size_t i = 0; i < list.size(); ++i) {
            const auto& e = list[i];
            const int type = e.type == 'f' ? 9 : e.type == 'i' ? 4 : e.type == 'b' ? 1 : 5;
            const auto usage = e.used ? node("!{i32 3, i32 " + str((1 << e.components) - 1) + "}") : std::string("null");
            ids += (i ? ", " : "") + node("!{i32 " + str(int64_t(i)) + ", !\"" + e.name + "\", i8 " + str(type) + ", i8 " + str(e.semantic) +
                ", " + node("!{i32 " + str(e.index) + "}") + ", i8 " + str(e.interpolation) + ", i32 1, i8 " + str(e.components) +
                ", i32 " + str(e.row) + ", i8 " + str(e.row < 0 ? -1 : 0) + ", " + usage + "}");
        }
        return node("!{" + ids + "}");
    }
    std::string load_input(size_t element, unsigned column, bool geometry = false) {
        const char c = inputs_[element].type == 'f' ? 'f' : 'i';
        return op((std::string("loadInput.") + overload(c)).c_str(), ll(c), 4, Pure, "i32 " + str(int64_t(element)) + ", i32 0, i8 " + str(column) + (geometry ? ", i32 0" : ", i32 undef"));
    }
    void store_output(size_t element, unsigned column, const std::string& v) {
        const char c = outputs_[element].type == 'f' ? 'f' : 'i';
        op((std::string("storeOutput.") + overload(c)).c_str(), "void", 5, Writes,
           "i32 " + str(int64_t(element)) + ", i32 0, i8 " + str(column) + ", " + typed(c, v));
    }
    std::string attribute(const Metadata& n, std::string_view key) const { // value that follows a key
        for (size_t i = 0; i + 1 < n.items.size(); ++i) if (m_.text(n, i) == key) return std::string(m_.text(n, i + 1));
        return {};
    }
    bool has(const Metadata& n, std::string_view key) const {
        for (size_t i = 0; i < n.items.size(); ++i) if (m_.text(n, i) == key) return true;
        return false;
    }
    uint64_t number_after(const Metadata& n, std::string_view key) const {
        for (size_t i = 0; i + 1 < n.items.size(); ++i) if (m_.text(n, i) == key) return m_.integer(n, i + 1);
        throw std::runtime_error("AIR metadata without " + std::string(key));
    }
    char numeric_kind(uint32_t type, const Metadata& n) {
        if (is_float(code(type))) return 'f';
        const auto name = attribute(n, "air.arg_type_name");
        return name.starts_with("u") || name.starts_with("bool") ? 'u' : 'i';
    }
    std::string constant_word(unsigned index, unsigned words) {
        constants_size_ = std::max(constants_size_, words * 4);
        if (constants_handle_.empty()) {
            constants_handle_ = "%constants";
            if (!options_.wave_size) {
                legacy_handles_ += "  %constants = call %dx.types.Handle @dx.op.createHandle(i32 57, i8 2, i32 0, i32 0, i1 false)\n";
                declarations_["createHandle"] = "declare %dx.types.Handle @dx.op.createHandle(i32, i8, i32, i32, i1) #1\n";
            }
            prologue_ += "  %constant_row = call %dx.types.CBufRet.i32 @dx.op.cbufferLoadLegacy.i32(i32 59, %dx.types.Handle %constants, i32 0)\n";
            declarations_["cbufferLoadLegacy.i32"] = "declare %dx.types.CBufRet.i32 @dx.op.cbufferLoadLegacy.i32(i32, %dx.types.Handle, i32) #1\n";
            types_["%dx.types.CBufRet.i32"] = "%dx.types.CBufRet.i32 = type { i32, i32, i32, i32 }\n";
        }
        if (index < 4) return emit("extractvalue %dx.types.CBufRet.i32 %constant_row, " + str(index));
        auto row = emit("call %dx.types.CBufRet.i32 @dx.op.cbufferLoadLegacy.i32(i32 59, %dx.types.Handle %constants, i32 " + str(index / 4) + ")");
        return emit("extractvalue %dx.types.CBufRet.i32 " + row + ", " + str(index % 4));
    }
    Value integers(uint32_t type, const std::vector<std::string>& v) { // i32 values as the argument's type
        Value out;
        for (uint64_t k = 0; k < lanes(type); ++k) out.c.push_back(from_i32(k < v.size() ? v[size_t(k)] : "0", code(type)));
        return out;
    }
    Value argument(const Metadata& n, uint32_t type);
    std::string point_geometry(const std::vector<Element>& vertex_outputs, size_t size_slot);
    std::string finish_module(const std::string& resources, const std::string& entry, const std::string& stage, unsigned minor);
    std::vector<std::string> position_; // fragment SV_Position
    const std::vector<std::string>& fragment_position() {
        if (position_.empty()) for (unsigned k = 0; k < 4; ++k) position_.push_back(load_input(0, k));
        return position_;
    }
public:
    std::vector<std::pair<const Metadata*, uint32_t>> output_list(const Metadata& entry, uint32_t result);
    std::vector<Varying> varyings(const Metadata& entry, uint32_t result);
    std::vector<Varying> inputs(const Metadata& entry, const Function& f);
};

std::pair<const Metadata*, char> entry_of(const Module& m) {
    for (auto [name, stage] : {std::pair{"air.vertex", 'v'}, {"air.fragment", 'p'}, {"air.kernel", 'c'}})
        if (auto* list = m.find_named(name)) {
            if (list->size() != 1) unsupported("library module with several entry points");
            return {&m.node(list->at(0)), stage};
        }
    unsupported("function type (only vertex, fragment and kernel)");
}
const Function& entry_function(const Module& m, const Metadata& entry) {
    const auto& v = m.values.at(m.value(entry, 0));
    if (v.kind != Constant::Function) throw std::runtime_error("AIR entry point metadata");
    return m.functions.at(size_t(v.bits));
}

std::vector<std::pair<const Metadata*, uint32_t>> Translator::output_list(const Metadata& entry, uint32_t result) {
    std::vector<std::pair<const Metadata*, uint32_t>> list;
    const auto& outputs = m_.node(entry.items.at(1));
    const auto& t = m_.types.at(result);
    if (outputs.items.empty()) return list;
    if (t.kind != Type::Struct) {
        if (outputs.items.size() != 1) throw std::runtime_error("AIR output metadata");
        list.push_back({&m_.node(outputs.items[0]), result});
        return list;
    }
    if (outputs.items.size() != t.members.size()) unsupported("nested output structure");
    for (size_t i = 0; i < t.members.size(); ++i) list.push_back({&m_.node(outputs.items[i]), t.members[i]});
    return list;
}
std::vector<Varying> Translator::varyings(const Metadata& entry, uint32_t result) {
    std::vector<Varying> list;
    for (const auto& [n, type] : output_list(entry, result)) {
        if (m_.text(*n, 0) != "air.vertex_output") continue;
        if (m_.types[type].kind == Type::Array || m_.types[type].kind == Type::Struct) unsupported("array or structure varying");
        list.push_back({std::string(m_.text(*n, 1)), numeric_kind(type, *n), unsigned(lanes(type))});
    }
    return list;
}

std::vector<Varying> Translator::inputs(const Metadata& entry, const Function& f) {
    std::vector<Varying> list;
    for (auto id : m_.node(entry.items.at(2)).items) {
        const auto& n = m_.node(id);
        const auto type = m_.types.at(f.type).members.at(size_t(m_.integer(n, 0)));
        if (m_.text(n, 1) == "air.fragment_input") list.push_back({std::string(m_.text(n, 2)), numeric_kind(type, n), unsigned(lanes(type))});
    }
    return list;
}

Value Translator::argument(const Metadata& n, uint32_t type) {
    const auto kind = std::string(m_.text(n, 1));
    const auto root = [&](Root r) {
        for (size_t k = 0; k < roots_.size(); ++k) {
            const auto& old = roots_[k];
            if (old.kind != r.kind || old.slot != r.slot || old.name != r.name) continue;
            if (old.writable != r.writable || old.shape.kind != r.shape.kind || old.component != r.component)
                throw LinkError("incompatible declarations for the same resource binding");
            Value v; v.root = int(k); return v;
        }
        roots_.push_back(std::move(r)); Value v; v.root = int(roots_.size() - 1); return v;
    };
    const auto location = [&] {
        for (size_t i = 0; i + 2 < n.items.size(); ++i) if (m_.text(n, i) == "air.location_index") {
            if (m_.integer(n, i + 2) != 1) unsupported("array of resources");
            return unsigned(m_.integer(n, i + 1));
        }
        throw std::runtime_error("AIR resource without a location");
    };
    const bool writable = has(n, "air.read_write") || has(n, "air.write");
    if (kind == "air.buffer") {
        if (m_.types.at(type).bits == 3) unsupported("threadgroup memory argument");
        return root({Root::Buffer, location(), writable});
    }
    if (kind == "air.texture") {
        const auto name = attribute(n, "air.arg_type_name");
        Root r{Root::Texture, location(), writable};
        r.shape = shape_of(name);
        const auto element = name.substr(name.find('<') + 1);
        r.component = element.starts_with("int") || element.starts_with("short") ? 'i' :
                      element.starts_with("uint") || element.starts_with("ushort") ? 'u' : 'f';
        return root(std::move(r));
    }
    if (kind == "air.sampler") return root({Root::Sampler, location()});
    if (kind == "air.vertex_input") {
        Element e{"ATTR", location(), numeric_kind(type, n), 0, 0, unsigned(lanes(type)), int(inputs_.size())};
        inputs_.push_back(e);
        Value v;
        const char c = code(type);
        for (unsigned k = 0; k < e.components; ++k) {
            const auto x = load_input(inputs_.size() - 1, k);
            v.c.push_back(e.type == 'f' ? convert('f', true, x, c, true) : from_i32(x, c));
        }
        return v;
    }
    if (kind == "air.vertex_id" || kind == "air.instance_id" || kind == "air.base_vertex" || kind == "air.base_instance") {
        // Metal counts from the base vertex and base instance, D3D12 from zero.
        const bool vertex = kind.find("vertex") != std::string::npos;
        out_.base_ids = true;
        const auto base = constant_word(vertex ? 0 : 1, 2);
        if (kind.find("base") != std::string::npos) return integers(type, {base});
        inputs_.push_back({vertex ? "SV_VertexID" : "SV_InstanceID", 0, 'u', vertex ? 1u : 2u, 0, 1, int(inputs_.size())});
        return integers(type, {add(load_input(inputs_.size() - 1, 0), base)});
    }
    if (kind == "air.position") {
        auto p = fragment_position();
        // Metal: (x, y, z, 1/w). D3D12: (x, y, z, w).
        p[3] = fast("fdiv", 'f', number('f', 1), p[3]);
        Value v;
        for (uint64_t k = 0; k < lanes(type); ++k) v.c.push_back(convert('f', true, p[size_t(k)], code(type), true));
        return v;
    }
    if (kind == "air.point_coord") {
        if (out_.stage != 'p' || lanes(type) != 2) unsupported("point coordinate type");
        const size_t index = 1 + options_.vertex_outputs->size();
        return {{convert('f',true,load_input(index,0),code(type),true), convert('f',true,load_input(index,1),code(type),true)}};
    }
    if (kind == "air.fragment_input") {
        const auto name = std::string(m_.text(n, 2));
        const auto& list = *options_.vertex_outputs;
        size_t index = 0;
        while (index < list.size() && list[index].name != name) ++index;
        if (index == list.size()) throw LinkError("fragment input " + name + " is not written by the vertex function");
        auto& e = inputs_.at(1 + index);
        if ((e.type == 'f') != (numeric_kind(type, n) == 'f')) throw LinkError("fragment input " + name + " has another type than the vertex output");
        const bool flat = has(n, "air.flat"), linear = !has(n, "air.no_perspective");
        if (e.type == 'f') e.interpolation = flat ? 1 : has(n, "air.sample") ? (linear ? 6 : 7) : has(n, "air.centroid") ? (linear ? 3 : 5) : (linear ? 2 : 4);
        e.used = true;
        Value v;
        const char c = code(type);
        for (unsigned k = 0; k < lanes(type); ++k) {
            if (k >= e.components) { v.c.push_back(bits_literal(c, 0)); continue; }
            const auto x = load_input(1 + index, k);
            v.c.push_back(e.type == 'f' ? convert('f', true, x, c, true) : from_i32(x, c));
        }
        return v;
    }
    if (kind == "air.render_target") {
        // Framebuffer fetch: the colour written so far, read from a copy of the attachment.
        const auto slot = unsigned(m_.integer(n, 2));
        Root r{Root::Texture, slot};
        r.shape = shape_of("texture2d<float>");
        const char c = code(type);
        r.component = numeric_kind(type, n);
        r.name = "attachment";
        roots_.push_back(r);
        const int id = int(roots_.size() - 1);
        const auto& p = fragment_position();
        const auto x = cast("fptosi", 'f', p[0], 'i'), y = cast("fptosi", 'f', p[1], 'i');
        const char component = r.component == 'f' ? 'f' : 'i';
        const auto result = result_type(component);
        const auto sample = op((std::string("textureLoad.") + overload(component)).c_str(), result, 66, Reads, handle(id) +
                               ", i32 0, i32 " + x + ", i32 " + y + ", i32 undef, i32 undef, i32 undef, i32 undef");
        Value v;
        for (uint64_t k = 0; k < lanes(type); ++k)
            v.c.push_back(convert(component, true, emit("extractvalue " + result + " " + sample + ", " + str(int64_t(k))), c, true));
        return v;
    }
    if (kind == "air.front_facing") {
        inputs_.push_back({"SV_IsFrontFace", 0, 'u', 13, 1, 1, int(inputs_.size())});
        return integers(type, {select('i', compare("ne", 'i', load_input(inputs_.size() - 1, 0), "0"), "1", "0")});
    }
    if (kind == "air.sample_id") {
        inputs_.push_back({"SV_SampleIndex", 0, 'u', 12, 1, 1, -1});
        return integers(type, {op("sampleIndex.i32", "i32", 90, Pure, "")});
    }
    if (out_.stage == 'c') {
        const auto vector = [&](const char* function, int opcode) {
            std::vector<std::string> v;
            for (uint64_t k = 0; k < lanes(type); ++k) v.push_back(op(function, "i32", opcode, Pure, "i32 " + str(int64_t(k))));
            return integers(type, v);
        };
        const auto& g = options_.threadgroup;
        if (kind == "air.thread_position_in_grid") return vector("threadId.i32", 93);
        if (kind == "air.threadgroup_position_in_grid") return vector("groupId.i32", 94);
        if (kind == "air.thread_position_in_threadgroup") return vector("threadIdInGroup.i32", 95);
        if (kind == "air.thread_index_in_threadgroup") return integers(type, {op("flattenedThreadIdInGroup.i32", "i32", 96, Pure, "")});
        if (kind == "air.threads_per_threadgroup" || (kind == "air.dispatch_threads_per_threadgroup"))
            return integers(type, {str(g[0]), str(g[1]), str(g[2])});
        if (kind == "air.threads_per_grid") return integers(type, {constant_word(0, 3), constant_word(1, 3), constant_word(2, 3)});
        if (kind == "air.threadgroups_per_grid") {
            std::vector<std::string> v;
            for (unsigned k = 0; k < 3; ++k)
                v.push_back(arithmetic("udiv", 'i', add(constant_word(k, 3), str(int64_t(g[k]) - 1)), str(g[k])));
            return integers(type, v);
        }
    }
    unsupported("argument " + kind);
}

Translation Translator::run() {
    const auto [entry, stage] = entry_of(m_);
    out_.stage = stage;
    out_.shader_minor = options_.wave_size ? 6 : 2;
    const auto& f = entry_function(m_, *entry);
    if (f.declaration) throw std::runtime_error("AIR entry point without a body");
    uint64_t flags = 0;
    for (size_t i = 3; i < entry->items.size(); ++i) {
        const auto text = m_.text(*entry, i);
        if (text == "air.early_fragment_tests") flags |= 8;
        else if (text.empty() && m_.metadata.at(entry->items[i]).kind == Metadata::Node) {
            const auto& n = m_.node(entry->items[i]);
            const auto key = m_.text(n, 0);
            if (key == "air.max_work_group_size") out_.max_total_threads = unsigned(m_.integer(n, 1));
            else unsupported("function attribute " + std::string(key));
        } else if (!text.empty()) unsupported("function attribute " + std::string(text));
    }
    if (m_.find_named("air.function_constants")) unsupported("function constants");
    if (stage == 'p') {
        if (!options_.vertex_outputs) throw std::invalid_argument("fragment translation without vertex outputs");
        inputs_.push_back({"SV_Position", 0, 'f', 3, 4, 4, 0, true});
        int row = 1;
        for (const auto& v : *options_.vertex_outputs) {
            inputs_.push_back({"USR", unsigned(row - 1), v.type, 0, v.type == 'f' ? 2u : 1u, v.components, row, false});
            ++row;
        }
        for (auto id : m_.node(entry->items.at(2)).items) if (m_.text(m_.node(id), 1) == "air.point_coord") {
            inputs_.push_back({"POINTCOORD", 0, 'f', 0, 4, 2, row, true});
            out_.point_coordinates = true;
            break;
        }
    }
    if (stage == 'c' && options_.partial_groups) {
        // Threads outside the grid of a dispatchThreads call do not run.
        std::string outside;
        for (unsigned k = 0; k < 3; ++k) {
            const auto beyond = compare("uge", 'i', op("threadId.i32", "i32", 93, Pure, "i32 " + str(k)), constant_word(k, 3));
            outside = outside.empty() ? beyond : emit("or i1 " + outside + ", " + beyond);
        }
        line("br i1 " + outside + ", label %done, label %inside");
        start("inside");
    }
    // Arguments, by parameter index.
    const auto parameters = m_.types.at(f.type).members;
    std::vector<Value> arguments(parameters.size());
    for (auto id : m_.node(entry->items.at(2)).items) {
        const auto& n = m_.node(id);
        const auto index = size_t(m_.integer(n, 0));
        arguments.at(index) = argument(n, parameters.at(index));
    }
    const auto result_id = m_.types.at(f.type).element;
    const auto outputs = output_list(*entry, result_id);
    size_t point_size_slot = 0;
    if (stage == 'v') {
        out_.outputs = varyings(*entry, result_id);
        outputs_.push_back({"SV_Position", 0, 'f', 3, 4, 4, 0});
        for (size_t i = 0; i < out_.outputs.size(); ++i) {
            const auto& v = out_.outputs[i];
            outputs_.push_back({"USR", unsigned(i), v.type, 0, v.type == 'f' ? 2u : 1u, v.components, int(i + 1)});
        }
        for (const auto& [n, type] : outputs) if (m_.text(*n, 0) == "air.point_size") {
            if (lanes(type) != 1) unsupported("point size type");
            point_size_slot = outputs_.size();
            outputs_.push_back({"POINTSIZE", 0, 'f', 0, 2, 1, int(point_size_slot)});
            break;
        }
    }
    const auto result = inline_call(f, std::move(arguments));
    size_t leaf = 0, varying = 0;
    bool position = false;
    for (const auto& [n, type] : outputs) {
        const auto kind = m_.text(*n, 0);
        const auto count = leaf_count(type);
        const auto v = slice(result.c, leaf, count);
        leaf += count;
        const auto put = [&](size_t element) {
            const char c = code(type);
            for (unsigned k = 0; k < outputs_[element].components; ++k)
                store_output(element, k, outputs_[element].type == 'f' ? convert(c, true, v.at(k), 'f', true)
                                                                       : to_i32(c, v.at(k), outputs_[element].type == 'i'));
        };
        const auto declare = [&](Element e) {
            outputs_.push_back(std::move(e));
            put(outputs_.size() - 1);
        };
        if (stage == 'v') {
            if (kind == "air.position") { position = true; put(0); }
            else if (kind == "air.vertex_output") put(1 + varying++);
            else if (kind == "air.point_size") put(point_size_slot);
            else if (kind == "air.clip_distance") {
                if (count > 8) unsupported("clip distance count");
                for (size_t at = 0; at < count; at += 4) {
                    const auto n4 = unsigned(std::min<size_t>(4, count - at));
                    outputs_.push_back({"SV_ClipDistance", unsigned(at / 4), 'f', 6, 2, n4, int(outputs_.size())});
                    for (unsigned k = 0; k < n4; ++k) store_output(outputs_.size() - 1, k, v[at + k]);
                }
            } else if (kind == "air.render_target_array_index" || kind == "air.viewport_array_index") {
                const bool target = kind == "air.render_target_array_index";
                flags |= 0x200;
                declare({target ? "SV_RenderTargetArrayIndex" : "SV_ViewportArrayIndex", 0, 'u', target ? 4u : 5u, 1, 1, int(outputs_.size())});
            } else unsupported("vertex output " + std::string(kind));
        } else if (stage == 'p') {
            if (kind == "air.render_target") {
                const auto slot = unsigned(m_.integer(*n, 1));
                if (slot > 7 || has(*n, "air.index")) unsupported("fragment output index");
                declare({"SV_Target", slot, numeric_kind(type, *n), 16, 0, unsigned(lanes(type)), int(slot)});
            } else if (kind == "air.depth") {
                const auto qualifier = attribute(*n, "air.depth_qualifier");
                const bool less = qualifier == "air.less", greater = qualifier == "air.greater";
                declare({less ? "SV_DepthLessEqual" : greater ? "SV_DepthGreaterEqual" : "SV_Depth", 0, 'f', less ? 18u : greater ? 19u : 17u, 0, 1, -1});
            } else if (kind == "air.sample_mask") declare({"SV_Coverage", 0, 'u', 14, 0, 1, -1});
            else if (kind == "air.stencil") { flags |= 0x800; declare({"SV_StencilRef", 0, 'u', 20, 0, 1, -1}); }
            else unsupported("fragment output " + std::string(kind));
        } else unsupported("kernel output");
    }
    if (stage == 'v' && !position) for (unsigned k = 0; k < 4; ++k) store_output(0, k, number('f', 0));
    if (stage == 'c' && options_.partial_groups) { line("br label %done"); start("done"); }
    line("ret void");
    if (stage == 'p') inputs_[0].used = !position_.empty();

    // Resources, in the order of their first use.
    const auto texture_type = [&](const Root& r) {
        static const char* names[] = {"", "Texture1D", "Texture2D", "Texture2DMS", "Texture3D", "TextureCube", "Texture1DArray",
                                      "Texture2DArray", "Texture2DMSArray", "TextureCubeArray", "Buffer"};
        const std::string element = r.component == 'f' ? "float" : r.component == 'i' ? "int" : "unsigned int";
        const std::string full = std::string("%\"class.") + (r.writable ? "RW" : "") + names[r.shape.kind] + "<vector<" + element + ", 4>" +
                                 (r.shape.samples ? ", 0>\"" : " >\"");
        types_[full] = full + " = type { <4 x " + (r.component == 'f' ? "float" : "i32") + "> }\n";
        return full;
    };
    const auto resource_rows = [&](const std::vector<int>& list, bool writable) {
        if (list.empty()) return std::string("null");
        std::string ids;
        for (size_t i = 0; i < list.size(); ++i) {
            const auto& r = roots_[list[i]];
            const bool attachment = r.name == "attachment", buffer = r.kind == Root::Buffer;
            std::string type, tags = "null";
            if (buffer) {
                type = writable ? "%struct.RWByteAddressBuffer" : "%struct.ByteAddressBuffer";
                types_[type] = type + " = type { i32 }\n";
            } else {
                type = texture_type(r);
                tags = node("!{i32 0, i32 " + str(r.component == 'f' ? 9 : r.component == 'i' ? 4 : 5) + "}");
            }
            ids += (i ? ", " : "") + node("!{i32 " + str(int64_t(i)) + ", " + type + "* undef, !\"\", i32 " + str(attachment ? 4 : buffer ? 1 : 0) +
                ", i32 " + str(r.slot) + ", i32 1, i32 " + str(buffer ? 11 : int(r.shape.kind)) +
                (writable ? ", i1 false, i1 false, i1 false, " : ", i32 0, ") + tags + "}");
            out_.resources.push_back({attachment ? Resource::Attachment : buffer ? Resource::Buffer : Resource::Texture, r.slot, writable, false,
                buffer ? 0u : r.shape.dimension(), srgb_capable(r)});
        }
        return node("!{" + ids + "}");
    };
    const auto srvs = resource_rows(srvs_, false), uavs = resource_rows(uavs_, true);
    std::string cbvs = "null", samplers = "null";
    if (constants_size_) {
        types_["%constants"] = "%constants = type { [" + str(constants_size_ / 4) + " x i32] }\n";
        cbvs = node("!{" + node("!{i32 0, %constants* undef, !\"\", i32 3, i32 0, i32 1, i32 " + str(constants_size_) + ", null}") + "}");
    }
    if (!samplers_.empty()) {
        std::string ids;
        for (size_t i = 0; i < samplers_.size(); ++i) {
            const auto& r = roots_[samplers_[i]];
            const std::string type = r.comparison ? "%struct.SamplerComparisonState" : "%struct.SamplerState";
            types_[type] = type + " = type { i32 }\n";
            ids += (i ? ", " : "") + node("!{i32 " + str(int64_t(i)) + ", " + type + "* undef, !\"\", i32 0, i32 " + str(r.slot) + ", i32 1, i32 " +
                str(r.comparison) + ", null}");
            out_.resources.push_back({Resource::Sampler, r.slot, false, r.comparison, 0, false, r.integer_sampler});
        }
        samplers = node("!{" + ids + "}");
    }
    if (uses_raw_) flags |= 0x10;
    if (uses_half_) flags |= 0x800020;
    if (loads_uav_) flags |= 0x2000;
    if (uses_uav_ && stage == 'v') flags |= 0x10000;
    const bool any = !srvs_.empty() || !uavs_.empty() || constants_size_ || !samplers_.empty();
    const auto resources = any ? node("!{" + srvs + ", " + uavs + ", " + cbvs + ", " + samplers + "}") : std::string("null");
    const auto in = signature(inputs_), out = signature(outputs_);
    const auto signatures = stage == 'c' ? std::string("null") : node("!{" + in + ", " + out + ", null}");
    std::string properties = flags ? "i32 0, i64 " + std::to_string(flags) : "";
    if (stage == 'c') properties += (flags ? ", " : "") + std::string("i32 4, ") +
        node("!{i32 " + str(options_.threadgroup[0]) + ", i32 " + str(options_.threadgroup[1]) + ", i32 " + str(options_.threadgroup[2]) + "}");
    if (out_.shader_minor >= 6) {
        // DXIL 1.6 entry property 11 constrains the wave of this exact PSO.
        // That shader model creates handles from bindings and annotates them
        // with DxilResourceProperties (including comparison samplers).
        if (options_.wave_size) properties += ", i32 11, " + node("!{i32 " + str(options_.wave_size) + "}");
        declarations_.erase("createHandle");
        std::string handles;
        const auto bind = [&](const std::string& name, unsigned slot, unsigned space, unsigned cls,
                              unsigned properties0, unsigned properties1) {
            handles += "  " + name + "_binding = call %dx.types.Handle @dx.op.createHandleFromBinding(i32 217, "
                       "%dx.types.ResBind { i32 " + str(slot) + ", i32 " + str(slot) + ", i32 " + str(space) +
                       ", i8 " + str(cls) + " }, i32 " + str(slot) + ", i1 false)\n";
            handles += "  " + name + " = call %dx.types.Handle @dx.op.annotateHandle(i32 216, %dx.types.Handle " +
                       name + "_binding, %dx.types.ResourceProperties { i32 " + str(properties0) + ", i32 " + str(properties1) + " })\n";
        };
        for (const auto& r : roots_) {
            if (r.handle.empty()) continue;
            if (r.kind == Root::Sampler) {
                bind(r.handle, r.slot, 0, 3, 14 | (r.comparison ? 0x8000 : 0), 0);
            } else {
                const bool buffer = r.kind == Root::Buffer;
                const unsigned kind = buffer ? 11u : r.shape.kind;
                const unsigned component = r.component == 'f' ? 9u : r.component == 'i' ? 4u : 5u;
                bind(r.handle, r.slot, buffer ? 1 : 0, r.writable ? 1 : 0, kind | (r.writable ? 0x1000 : 0),
                     buffer ? 0 : component | (4u << 8));
            }
        }
        if (constants_size_) bind("%constants", 0, 3, 2, 13, constants_size_);
        if (!handles.empty()) {
            types_["%dx.types.ResBind"] = "%dx.types.ResBind = type { i32, i32, i32, i8 }\n";
            types_["%dx.types.ResourceProperties"] = "%dx.types.ResourceProperties = type { i32, i32 }\n";
            declarations_["createHandleFromBinding"] = "declare %dx.types.Handle @dx.op.createHandleFromBinding(i32, %dx.types.ResBind, i32, i1) #0\n";
            declarations_["annotateHandle"] = "declare %dx.types.Handle @dx.op.annotateHandle(i32, %dx.types.Handle, %dx.types.ResourceProperties) #0\n";
            prologue_.insert(0, handles);
        }
    } else prologue_.insert(0, legacy_handles_);
    const auto entry_id = node("!{void ()* @main, !\"main\", " + signatures + ", " + resources + ", " +
                               (properties.empty() ? "null" : node("!{" + properties + "}")) + "}");
    out_.text = finish_module(any ? resources : "", entry_id, stage == 'v' ? "vs" : stage == 'p' ? "ps" : "cs", out_.shader_minor);
    if (point_size_slot) out_.point_geometry = Translator(m_, {}).point_geometry(outputs_, point_size_slot);
    return std::move(out_);
}

std::string Translator::finish_module(const std::string& resources, const std::string& entry_id, const std::string& stage, unsigned shader_minor) {
    const auto minor = str(shader_minor);
    const auto version = node(std::string("!{i32 1, i32 ") + minor + "}"), validator = node("!{i32 1, i32 8}");
    const auto model = node(std::string("!{!\"") + stage + "\", i32 6, i32 " + minor + "}");

    std::string text;
    text = "target datalayout = \"e-m:e-p:32:32-i1:32-i8:8-i16:16-i32:32-i64:64-f16:16-f32:32-f64:64-n8:16:32:64\"\n"
           "target triple = \"dxil-ms-dx\"\n%dx.types.Handle = type { i8* }\n";
    for (const auto& [key, definition] : types_) text += definition;
    text += globals_ + "define void @main() {\nentry:\n" + prologue_;
    for (const auto& chunk : code_) text += chunk;
    text += "}\n";
    for (const auto& [key, declaration] : declarations_) text += declaration;
    text += "attributes #0 = { nounwind readnone }\nattributes #1 = { nounwind readonly }\nattributes #2 = { nounwind }\n"
            "attributes #3 = { noduplicate nounwind }\n";
    text += "!dx.version = !{" + version + "}\n!dx.valver = !{" + validator + "}\n!dx.shaderModel = !{" + model + "}\n";
    if (!resources.empty()) text += "!dx.resources = !{" + resources + "}\n";
    text += "!dx.entryPoints = !{" + entry_id + "}\n";
    for (size_t i = 0; i < metadata_.size(); ++i) text += "!" + std::to_string(i) + " = " + metadata_[i] + "\n";
    return text;
}

// A D3D12 geometry invocation receives one post-transform vertex. Retain its
// register layout and forward its varyings, replacing point size with UV.
std::string Translator::point_geometry(const std::vector<Element>& vertex_outputs, size_t size_slot) {
    inputs_ = outputs_ = vertex_outputs;
    for (auto& element : inputs_) element.used = true;
    outputs_[size_slot] = {"POINTCOORD", 0, 'f', 0, 4, 2, int(size_slot), true};
    std::vector<std::vector<std::string>> values(inputs_.size());
    for (size_t i = 0; i < inputs_.size(); ++i)
        for (unsigned k = 0; k < inputs_[i].components; ++k) values[i].push_back(load_input(i,k,true));
    const auto& pos = values[0];
    const auto& size = values[size_slot][0];
    const auto size_w = fast("fmul",'f',size,pos[3]);
    const auto dx = fast("fmul",'f',size_w,cast("bitcast",'i',constant_word(0,2),'f'));
    const auto dy = fast("fmul",'f',size_w,cast("bitcast",'i',constant_word(1,2),'f'));
    prologue_.insert(0,legacy_handles_);
    // Clip the original point center before expanding. Depth clipping and
    // user clip distances remain common to all four corners.
    auto visible = compare("ogt",'f',size,float_literal(0));
    const auto neg_w = fast("fsub",'f',float_literal(0),pos[3]);
    for (unsigned k = 0; k != 2; ++k) {
        visible = arithmetic("and",'b',visible,compare("oge",'f',pos[k],neg_w));
        visible = arithmetic("and",'b',visible,compare("ole",'f',pos[k],pos[3]));
    }
    line("br i1 " + visible + ", label %corners, label %done");
    start("corners");
    for (unsigned corner = 0; corner < 4; ++corner) {
        for (size_t i = 0; i < outputs_.size(); ++i) for (unsigned k = 0; k < outputs_[i].components; ++k) {
            std::string value;
            if (i == size_slot) value = float_literal((corner >> k) & 1);
            else if (i == 0 && k == 0) value = fast((corner & 1) ? "fadd" : "fsub", 'f', pos[0], dx);
            else if (i == 0 && k == 1) value = fast((corner & 2) ? "fsub" : "fadd", 'f', pos[1], dy);
            else value = values[i][k];
            store_output(i,k,value);
        }
        op("emitStream","void",97,Writes,"i8 0");
    }
    line("br label %done");
    start("done");
    line("ret void");
    types_["%constants"] = "%constants = type { [2 x i32] }\n";
    const auto cbv = node("!{i32 0, %constants* undef, !\"\", i32 3, i32 0, i32 1, i32 8, null}");
    const auto resources = node("!{null, null, " + node("!{" + cbv + "}") + ", null}");
    const auto signatures = node("!{" + signature(inputs_) + ", " + signature(outputs_) + ", null}");
    // DXIL geometry state: point input, four output vertices, one stream,
    // triangle strip output, one instance.
    const auto properties = node("!{i32 1, " + node("!{i32 1, i32 4, i32 1, i32 5, i32 1}") + "}");
    const auto entry = node("!{void ()* @main, !\"main\", " + signatures + ", " + resources + ", " + properties + "}");
    return finish_module(resources, entry, "gs", 2);
}
} // namespace

Translation translate(Module& module, const TranslateOptions& options) { return Translator(module, options).run(); }
char stage_of(const Module& module) { return entry_of(module).second; }
std::vector<Varying> vertex_outputs(Module& module) {
    const auto [entry, stage] = entry_of(module);
    if (stage != 'v') throw std::invalid_argument("vertex function expected");
    const auto& f = entry_function(module, *entry);
    return Translator(module, {}).varyings(*entry, module.types.at(f.type).element);
}
std::vector<Varying> fragment_inputs(Module& module) {
    const auto [entry, stage] = entry_of(module);
    if (stage != 'p') throw std::invalid_argument("fragment function expected");
    return Translator(module, {}).inputs(*entry, entry_function(module, *entry));
}
} // namespace ipa::air
