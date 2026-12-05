// Reader for the LLVM bitcode container and the subset of its IR used by AIR.
// Format: llvm/docs/BitCodeFormat.rst and llvm/include/llvm/Bitcode/LLVMBitCodes.h.
#include "air_module.h"
#include <bit>
#include <map>
#include <memory>
#include <stdexcept>

namespace ipa::air {
namespace {
[[noreturn]] void fail(const std::string& what) { throw std::runtime_error("AIR bitcode: " + what); }

struct Bits {
    const uint8_t* data;
    size_t end, at = 0; // in bits
    uint64_t read(unsigned width) {
        if (width > 64 || width > end - at) fail("truncated");
        uint64_t value = 0;
        for (unsigned done = 0; done < width;) {
            const unsigned shift = at & 7, take = std::min(8 - shift, width - done);
            value |= uint64_t((data[at >> 3] >> shift) & ((1u << take) - 1)) << done;
            done += take;
            at += take;
        }
        return value;
    }
    uint64_t vbr(unsigned width) {
        const uint64_t more = uint64_t(1) << (width - 1);
        uint64_t value = 0;
        for (unsigned shift = 0; shift < 64; shift += width - 1) {
            const auto part = read(width);
            value |= (part & (more - 1)) << shift;
            if (!(part & more)) return value;
        }
        fail("VBR value too wide");
    }
    void align32() {
        at = (at + 31) & ~size_t(31);
        if (at > end) fail("truncated");
    }
};

struct AbbrevOp { enum Kind : uint8_t { Literal, Fixed, Vbr, Array, Char6, Blob } kind; uint64_t value; };
using Abbrev = std::vector<AbbrevOp>;

struct Record {
    unsigned code = 0;
    std::vector<uint64_t> ops;
    std::span<const uint8_t> blob;
    uint64_t at(size_t i) const {
        if (i >= ops.size()) fail("record " + std::to_string(code) + " is too short");
        return ops[i];
    }
};

class Stream {
public:
    enum Entry { End, SubBlock, RecordEntry };
    explicit Stream(std::span<const uint8_t> bytes) : bits_{bytes.data(), bytes.size() * 8} {
        if (bits_.read(32) != 0xdec04342) fail("bad magic");
        scopes_.push_back({0, 2, {}});
    }
    unsigned block = 0; // after SubBlock
    Record record;      // after RecordEntry

    Entry next() {
        for (;;) {
            auto& scope = scopes_.back();
            if (scopes_.size() == 1 && bits_.end - bits_.at < 32) return End;
            const auto id = bits_.read(scope.width);
            if (id == 0) {
                if (scopes_.size() == 1) {
                    // Zero padding after the last top level block.
                    bits_.at = bits_.end;
                    return End;
                }
                bits_.align32();
                scopes_.pop_back();
                return End;
            }
            if (id == 1) {
                block = unsigned(bits_.vbr(8));
                const auto width = unsigned(bits_.vbr(4));
                bits_.align32();
                const auto words = bits_.read(32);
                body_end_ = bits_.at + size_t(words) * 32;
                if (body_end_ > bits_.end || !width) fail("block length");
                pending_width_ = width;
                return SubBlock;
            }
            if (id == 2) {
                auto abbrev = definition();
                if (scopes_.size() > 1 && scope.id == 0) {
                    if (info_target_ == kNone) fail("abbreviation without a block");
                    info_[info_target_].push_back(std::move(abbrev));
                } else scope.abbrevs.push_back(std::move(abbrev));
                continue;
            }
            record.ops.clear();
            record.blob = {};
            if (id == 3) {
                record.code = unsigned(bits_.vbr(6));
                const auto count = bits_.vbr(6);
                if (count > bits_.end) fail("record length");
                record.ops.reserve(size_t(count));
                for (uint64_t i = 0; i < count; ++i) record.ops.push_back(bits_.vbr(6));
                return RecordEntry;
            }
            if (id - 4 >= scope.abbrevs.size()) fail("unknown abbreviation");
            abbreviated(*scope.abbrevs[size_t(id) - 4]);
            return RecordEntry;
        }
    }
    void enter() {
        Scope scope{block, pending_width_, {}};
        if (auto it = info_.find(block); it != info_.end()) scope.abbrevs = it->second;
        scopes_.push_back(std::move(scope));
    }
    void skip() { bits_.at = body_end_; }
    void read_block_info() {
        // Abbreviations defined here belong to the block named by SETBID.
        enter();
        info_target_ = kNone;
        for (Entry entry; (entry = next()) != End;) {
            if (entry == SubBlock) skip();
            else if (record.code == 1) info_target_ = unsigned(record.at(0));
        }
    }private:
    struct Scope { unsigned id, width; std::vector<std::shared_ptr<Abbrev>> abbrevs; };
    Bits bits_;
    std::vector<Scope> scopes_;
    std::map<unsigned, std::vector<std::shared_ptr<Abbrev>>> info_;
    size_t body_end_ = 0;
    unsigned pending_width_ = 0, info_target_ = kNone;

    std::shared_ptr<Abbrev> definition() {
        auto abbrev = std::make_shared<Abbrev>();
        const auto count = bits_.vbr(5);
        for (uint64_t i = 0; i < count; ++i) {
            if (bits_.read(1)) { abbrev->push_back({AbbrevOp::Literal, bits_.vbr(8)}); continue; }
            const auto encoding = bits_.read(3);
            if (encoding < 1 || encoding > 5) fail("abbreviation encoding");
            AbbrevOp op{AbbrevOp::Kind(encoding), 0};
            if (op.kind == AbbrevOp::Fixed || op.kind == AbbrevOp::Vbr) {
                op.value = bits_.vbr(5);
                if (op.value > 64) fail("abbreviation width");
                if (!op.value) op = {AbbrevOp::Literal, 0};
            }
            abbrev->push_back(op);
        }
        if (abbrev->empty()) fail("empty abbreviation");
        return abbrev;
    }
    uint64_t scalar(const AbbrevOp& op) {
        switch (op.kind) {
        case AbbrevOp::Literal: return op.value;
        case AbbrevOp::Fixed: return bits_.read(unsigned(op.value));
        case AbbrevOp::Vbr: return bits_.vbr(unsigned(op.value));
        case AbbrevOp::Char6: return uint8_t("abcdefghijklmnopqrstuvwxyzABCDEFGHIJKLMNOPQRSTUVWXYZ0123456789._"[bits_.read(6)]);
        default: fail("abbreviation operand");
        }
    }
    void abbreviated(const Abbrev& abbrev) {
        record.code = unsigned(scalar(abbrev[0]));
        for (size_t i = 1; i < abbrev.size(); ++i) {
            if (abbrev[i].kind == AbbrevOp::Array) {
                if (i + 2 != abbrev.size()) fail("array abbreviation");
                const auto count = bits_.vbr(6);
                if (count > bits_.end) fail("array length");
                record.ops.reserve(record.ops.size() + size_t(count));
                for (uint64_t k = 0; k < count; ++k) record.ops.push_back(scalar(abbrev[i + 1]));
                return;
            }
            if (abbrev[i].kind == AbbrevOp::Blob) {
                const auto count = bits_.vbr(6);
                bits_.align32();
                if (count > (bits_.end - bits_.at) / 8) fail("blob length");
                record.blob = {bits_.data + bits_.at / 8, size_t(count)};
                bits_.at += size_t(count) * 8;
                bits_.align32();
                return;
            }
            record.ops.push_back(scalar(abbrev[i]));
        }
    }
};

int64_t signed_vbr(uint64_t v) {
    if (!(v & 1)) return int64_t(v >> 1);
    return v == 1 ? INT64_MIN : -int64_t(v >> 1);
}
std::string characters(const std::vector<uint64_t>& ops, size_t first) {
    std::string s;
    for (size_t i = first; i < ops.size(); ++i) s.push_back(char(ops[i]));
    return s;
}

class Reader {
public:
    explicit Reader(std::span<const uint8_t> bytes) : in_(bytes) {}
    Module run() {
        for (;;) {
            const auto entry = in_.next();
            if (entry == Stream::End) break;
            if (entry == Stream::RecordEntry) fail("record outside a block");
            if (in_.block == 8) module();
            else if (in_.block == 23) strings();
            else if (in_.block == 0) in_.read_block_info();
            else in_.skip();
        }
        if (m.functions.empty()) fail("no module");
        for (auto& [size, target] : names_) {
            if (size.first > strtab_.size() || size.second > strtab_.size() - size.first) fail("string table range");
            *name_of(target) = strtab_.substr(size_t(size.first), size_t(size.second));
        }
        return std::move(m);
    }
private:
    Stream in_;
    Module m;
    uint64_t version_ = 0;
    std::string strtab_;
    std::vector<std::pair<std::pair<uint64_t, uint64_t>, uint32_t>> names_; // value id
    size_t next_body_ = 0;
    std::string struct_name_;
    std::map<uint32_t, uint32_t> pointers_;
    std::vector<uint32_t> value_types_; // of the function being read, by value id

    std::string* name_of(uint32_t value) {
        auto& v = m.values.at(value);
        return v.kind == Constant::Global ? &m.globals.at(size_t(v.bits)).name : &m.functions.at(size_t(v.bits)).name;
    }
    void strings() {
        in_.enter();
        for (Stream::Entry entry; (entry = in_.next()) != Stream::End;) {
            if (entry == Stream::SubBlock) { in_.skip(); continue; }
            if (in_.record.code == 1) strtab_.append(reinterpret_cast<const char*>(in_.record.blob.data()), in_.record.blob.size());
        }
    }
    void module() {
        in_.enter();
        for (Stream::Entry entry; (entry = in_.next()) != Stream::End;) {
            if (entry == Stream::SubBlock) {
                switch (in_.block) {
                case 0: in_.read_block_info(); break;
                case 11: constants(m.values); break;
                case 12: body(); break;
                case 14: symbols(); break;
                case 15: metadata(); break;
                case 17: types(); break;
                case 23: strings(); break;
                default: in_.skip();
                }
                continue;
            }
            const auto& r = in_.record;
            const size_t base = version_ >= 2 ? 2 : 0;
            if (r.code == 1) {
                version_ = r.at(0);
                if (version_ < 1 || version_ > 2) fail("module version " + std::to_string(version_));
            } else if (r.code == 7) {
                Global g;
                const auto flags = r.at(base + 1);
                g.type = type(r.at(base));
                g.constant = flags & 1;
                if (flags & 2) g.address_space = uint32_t(flags >> 2);
                else {
                    if (m.types[g.type].kind != Type::Pointer) fail("global variable type");
                    g.address_space = m.types[g.type].bits;
                    g.type = m.types[g.type].element;
                }
                if (r.at(base + 2)) g.initializer = uint32_t(r.at(base + 2) - 1);
                Constant v;
                v.kind = Constant::Global;
                v.type = m.pointer_type(g.address_space, g.type);
                v.bits = m.globals.size();
                add_name(r);
                m.values.push_back(v);
                m.globals.push_back(std::move(g));
            } else if (r.code == 8) {
                Function f;
                f.type = type(r.at(base));
                if (m.types[f.type].kind == Type::Pointer) f.type = m.types[f.type].element;
                if (f.type == kNone || m.types.at(f.type).kind != Type::Function) fail("function type");
                f.declaration = r.at(base + 2) != 0;
                Constant v;
                v.kind = Constant::Function;
                v.type = m.pointer_type(0);
                v.bits = m.functions.size();
                add_name(r);
                m.values.push_back(v);
                m.functions.push_back(std::move(f));
            } else if (r.code == 9 || r.code == 14 || r.code == 15) fail("alias or ifunc");
        }
    }
    void add_name(const Record& r) {
        if (version_ >= 2) names_.push_back({{r.at(0), r.at(1)}, uint32_t(m.values.size())});
    }
    uint32_t type(uint64_t id) const {
        if (id >= m.types.size()) fail("type id");
        return uint32_t(id);
    }
    void types() {
        in_.enter();
        for (Stream::Entry entry; (entry = in_.next()) != Stream::End;) {
            if (entry == Stream::SubBlock) { in_.skip(); continue; }
            const auto& r = in_.record;
            Type t;
            switch (r.code) {
            case 1: continue;
            case 2: t.kind = Type::Void; break;
            case 3: t.kind = Type::Float; break;
            case 4: t.kind = Type::Double; break;
            case 5: t.kind = Type::Label; break;
            case 6: t.kind = Type::Opaque; t.name = std::move(struct_name_); struct_name_.clear(); break;
            case 7: t.kind = Type::Int; t.bits = uint32_t(r.at(0)); break;
            case 8: t.kind = Type::Pointer; t.element = uint32_t(r.at(0)); t.bits = r.ops.size() > 1 ? uint32_t(r.ops[1]) : 0; break;
            case 10: t.kind = Type::Half; break;
            case 11: t.kind = Type::Array; t.count = r.at(0); t.element = uint32_t(r.at(1)); break;
            case 12: t.kind = Type::Vector; t.count = r.at(0); t.element = uint32_t(r.at(1)); break;
            case 18: case 20:
                t.kind = Type::Struct; t.packed = r.at(0) != 0;
                for (size_t i = 1; i < r.ops.size(); ++i) t.members.push_back(uint32_t(r.ops[i]));
                if (r.code == 20) { t.name = std::move(struct_name_); struct_name_.clear(); }
                break;
            case 19: struct_name_ = characters(r.ops, 0); continue;
            case 21:
                t.kind = Type::Function; t.element = uint32_t(r.at(1));
                for (size_t i = 2; i < r.ops.size(); ++i) t.members.push_back(uint32_t(r.ops[i]));
                break;
            case 25: t.kind = Type::Pointer; t.bits = uint32_t(r.at(0)); break;
            default: t.kind = Type::Other;
            }
            m.types.push_back(std::move(t));
        }
        for (const auto& t : m.types) {
            if (t.element != kNone && t.element >= m.types.size()) fail("type element");
            for (auto id : t.members) if (id >= m.types.size()) fail("type member");
        }
    }
    void symbols() {
        in_.enter();
        for (Stream::Entry entry; (entry = in_.next()) != Stream::End;) {
            if (entry == Stream::SubBlock) { in_.skip(); continue; }
            const auto& r = in_.record;
            const size_t first = r.code == 1 ? 1 : r.code == 3 ? 2 : 0;
            if (!first || version_ >= 2) continue;
            const auto id = r.at(0);
            if (id < m.values.size() && (m.values[id].kind == Constant::Global || m.values[id].kind == Constant::Function))
                *name_of(uint32_t(id)) = characters(r.ops, first);
        }
    }
    void constants(std::vector<Constant>& out) {
        in_.enter();
        uint32_t current = kNone;
        for (Stream::Entry entry; (entry = in_.next()) != Stream::End;) {
            if (entry == Stream::SubBlock) { in_.skip(); continue; }
            const auto& r = in_.record;
            if (r.code == 1) { current = type(r.at(0)); continue; }
            if (current == kNone) fail("constant without a type");
            Constant c;
            c.type = current;
            switch (r.code) {
            case 2: c.kind = Constant::Null; break;
            case 3: case 26: c.kind = Constant::Undef; break;
            case 4: c.kind = Constant::Integer; c.bits = uint64_t(signed_vbr(r.at(0))); break;
            case 6: c.kind = Constant::Real; c.bits = r.at(0); break;
            case 7: c.kind = Constant::Aggregate; c.items = r.ops; break;
            case 8: case 9: case 22:
                c.kind = Constant::Data; c.items = r.ops;
                if (r.code == 9) c.items.push_back(0);
                break;
            case 11: c.kind = Constant::Cast; c.opcode = unsigned(r.at(0)); c.items = {r.at(2)}; break;
            case 12: case 20: case 24: {
                c.kind = Constant::Gep;
                size_t at = 0;
                if (r.ops.size() % 2) c.pointee = type(r.ops[at++]);
                if (r.code == 24) { c.pointee = type(r.at(0)); at = 2; }
                for (; at + 1 < r.ops.size(); at += 2) c.items.push_back(r.ops[at + 1]);
                if (c.pointee == kNone) {
                    const auto& pointer = m.types.at(type(r.at(0)));
                    c.pointee = pointer.element;
                }
                if (c.pointee == kNone || c.items.empty()) fail("constant address");
                break;
            }
            default: c.kind = Constant::Other; c.opcode = r.code; // reported by the translator if it is used
            }
            out.push_back(std::move(c));
        }
    }
    void metadata() {
        constexpr uint32_t kInline = 0x80000000;
        std::vector<Metadata> inline_values; // numbered after the block's own entries
        in_.enter();
        std::string name;
        for (Stream::Entry entry; (entry = in_.next()) != Stream::End;) {
            if (entry == Stream::SubBlock) { in_.skip(); continue; }
            const auto& r = in_.record;
            Metadata d;
            switch (r.code) {
            case 1: d.kind = Metadata::String; d.text = characters(r.ops, 0); break;
            case 2: d.kind = Metadata::Value; d.type = type(r.at(0)); d.value = uint32_t(r.at(1)); break;
            case 3: case 5:
                d.kind = Metadata::Node;
                for (auto id : r.ops) d.items.push_back(id ? uint32_t(id - 1) : kNone);
                break;
            case 4: name = characters(r.ops, 0); continue;
            case 6: case 11: case 36: case 38: case 39: continue;
            case 8: // OLD_NODE, the form Apple's compiler writes: (type, id) pairs
                d.kind = Metadata::Node;
                for (size_t i = 0; i + 1 < r.ops.size(); i += 2) {
                    const auto t = type(r.ops[i]);
                    if (m.types[t].kind == Type::Other) d.items.push_back(uint32_t(r.ops[i + 1]));
                    else if (m.types[t].kind == Type::Void) d.items.push_back(kNone);
                    else {
                        Metadata v;
                        v.kind = Metadata::Value; v.type = t; v.value = uint32_t(r.ops[i + 1]);
                        d.items.push_back(kInline | uint32_t(inline_values.size()));
                        inline_values.push_back(std::move(v));
                    }
                }
                break;
            case 9: fail("function local metadata of an old LLVM version");
            case 10: {
                std::vector<uint32_t> items;
                for (auto id : r.ops) items.push_back(uint32_t(id));
                m.named.push_back({std::move(name), std::move(items)});
                name.clear();
                continue;
            }
            case 35: {
                const auto count = r.at(0), offset = r.at(1);
                if (offset > r.blob.size()) fail("metadata strings");
                Bits lengths{r.blob.data(), size_t(offset) * 8};
                size_t at = size_t(offset);
                for (uint64_t i = 0; i < count; ++i) {
                    const auto size = lengths.vbr(6);
                    if (size > r.blob.size() - at) fail("metadata strings");
                    Metadata s;
                    s.kind = Metadata::String;
                    s.text.assign(reinterpret_cast<const char*>(r.blob.data()) + at, size_t(size));
                    at += size_t(size);
                    m.metadata.push_back(std::move(s));
                }
                continue;
            }
            default: break; // debug information
            }
            m.metadata.push_back(std::move(d));
        }
        const auto first = uint32_t(m.metadata.size());
        for (auto& d : m.metadata) for (auto& item : d.items) if (item != kNone && (item & kInline)) item = first + (item & ~kInline);
        for (auto& v : inline_values) m.metadata.push_back(std::move(v));
    }

    uint32_t type_of(uint32_t id) const {
        if (id >= value_types_.size()) fail("value used before its definition");
        return value_types_[id];
    }
    // Operands are stored relative to the next value id. A forward reference
    // is followed by its type.
    uint32_t operand(const Record& r, size_t& at, uint32_t* operand_type = nullptr) {
        const auto id = uint32_t(value_types_.size()) - uint32_t(r.at(at++));
        uint32_t t;
        if (id >= value_types_.size()) t = type(r.at(at++));
        else t = value_types_[id];
        if (operand_type) *operand_type = t;
        return id;
    }
    uint32_t plain(const Record& r, size_t& at) { return uint32_t(value_types_.size()) - uint32_t(r.at(at++)); }

    void body() {
        while (next_body_ < m.functions.size() && m.functions[next_body_].declaration) ++next_body_;
        if (next_body_ == m.functions.size()) fail("function body without a declaration");
        auto& f = m.functions[next_body_++];
        in_.enter();
        value_types_.clear();
        for (const auto& v : m.values) value_types_.push_back(v.type);
        f.first_argument = uint32_t(value_types_.size());
        const auto parameters = m.types[f.type].members;
        for (auto t : parameters) value_types_.push_back(t);
        f.first_constant = uint32_t(value_types_.size());
        size_t block = 0;
        bool code = false;
        for (Stream::Entry entry; (entry = in_.next()) != Stream::End;) {
            if (entry == Stream::SubBlock) {
                if (in_.block != 11) { in_.skip(); continue; }
                if (code) fail("constants after code");
                const auto first = f.constants.size();
                constants(f.constants);
                for (size_t i = first; i < f.constants.size(); ++i) value_types_.push_back(f.constants[i].type);
                continue;
            }
            const auto& r = in_.record;
            if (r.code == 1) { f.blocks.resize(size_t(r.at(0))); continue; }
            if (r.code == 33 || r.code == 35) continue; // debug locations
            code = true;
            if (block >= f.blocks.size()) fail("instruction outside a block");
            Instruction i{};
            if (instruction(r, i)) {
                if (i.type != kNone && m.types[i.type].kind != Type::Void) {
                    i.result = uint32_t(value_types_.size());
                    value_types_.push_back(i.type);
                } else i.type = kNone;
                const bool last = i.op == Op::Return || i.op == Op::Branch || i.op == Op::Switch || i.op == Op::Unreachable;
                f.blocks[block].code.push_back(std::move(i));
                if (last) ++block;
            }
        }
        if (block != f.blocks.size()) fail("missing block");
    }
    uint64_t constant_integer(uint32_t id) const {
        const auto& f = m.functions[next_body_ - 1];
        const Constant* c = id < m.values.size() ? &m.values[id] :
            id >= f.first_constant && id - f.first_constant < f.constants.size() ? &f.constants[id - f.first_constant] : nullptr;
        if (!c || (c->kind != Constant::Integer && c->kind != Constant::Null)) fail("dynamic structure index");
        return c->kind == Constant::Null ? 0 : c->bits;
    }
    static bool is_fast(uint64_t flags) { return (flags & 1) || (flags & 0xfe) == 0xfe; }

    bool instruction(const Record& r, Instruction& i) {
        size_t at = 0;
        uint32_t t = kNone;
        switch (r.code) {
        case 2: // BINOP: lhs, rhs, opcode, flags
            i.op = Op::Binary;
            i.args.push_back(operand(r, at, &t));
            i.args.push_back(plain(r, at));
            i.code = uint32_t(r.at(at++));
            i.type = t;
            if (at < r.ops.size() && floating(t)) i.fast = is_fast(r.ops[at]);
            return true;
        case 3: // CAST: value, type, opcode
            i.op = Op::Cast;
            i.args.push_back(operand(r, at, &t));
            i.type = type(r.at(at++));
            i.code = uint32_t(r.at(at++));
            return true;
        case 4: case 30: case 43: { // GEP_OLD, INBOUNDS_GEP_OLD: operands. GEP: inbounds, type, operands
            i.op = Op::Gep;
            i.code = kNone;
            if (r.code == 43) { i.code = type(r.at(1)); at = 2; }
            uint32_t space = 0, target = kNone;
            while (at < r.ops.size()) {
                i.args.push_back(operand(r, at, &t));
                if (i.args.size() == 1) {
                    if (m.types[t].kind != Type::Pointer) fail("address computation on vectors");
                    space = m.types[t].bits;
                    if (i.code == kNone) i.code = m.types[t].element;
                    target = i.code;
                } else if (i.args.size() > 2) {
                    const auto& a = m.types.at(target);
                    if (a.kind == Type::Struct) target = a.members.at(size_t(constant_integer(i.args.back())));
                    else target = a.element;
                }
                if (target == kNone) fail("address computation without a type");
            }
            if (i.args.size() < 2) fail("address computation");
            i.type = m.pointer_type(space, target);
            return true;
        }
        case 29: // VSELECT: true, false, condition, flags
            i.op = Op::Select;
            i.args.push_back(operand(r, at, &t));
            i.args.push_back(plain(r, at));
            i.args.push_back(operand(r, at));
            i.type = t;
            return true;
        case 6: // EXTRACTELT
            i.op = Op::Extract;
            i.args.push_back(operand(r, at, &t));
            i.args.push_back(operand(r, at));
            i.type = m.types[t].element;
            return true;
        case 7: // INSERTELT
            i.op = Op::Insert;
            i.args.push_back(operand(r, at, &t));
            i.args.push_back(plain(r, at));
            i.args.push_back(operand(r, at));
            i.type = t;
            return true;
        case 8: { // SHUFFLEVEC
            i.op = Op::Shuffle;
            i.args.push_back(operand(r, at, &t));
            i.args.push_back(plain(r, at));
            uint32_t mask = kNone;
            i.args.push_back(operand(r, at, &mask));
            i.type = m.vector_of(m.types[t].element, m.types[mask].count);
            return true;
        }
        case 9: case 28: // CMP, CMP2: lhs, rhs, predicate, flags
            i.op = Op::Compare;
            i.args.push_back(operand(r, at, &t));
            i.args.push_back(plain(r, at));
            i.code = uint32_t(r.at(at++));
            if (at < r.ops.size() && floating(t)) i.fast = is_fast(r.ops[at]);
            i.type = m.integer_type(1);
            if (m.types[t].kind == Type::Vector) i.type = m.vector_of(i.type, m.types[t].count);
            return true;
        case 10: // RET
            i.op = Op::Return;
            if (!r.ops.empty()) i.args.push_back(operand(r, at));
            return true;
        case 11: // BR
            i.op = Op::Branch;
            i.extra.push_back(uint32_t(r.at(at++)));
            if (r.ops.size() == 3) {
                i.extra.push_back(uint32_t(r.at(at++)));
                i.args.push_back(plain(r, at));
            }
            return true;
        case 12: { // SWITCH: type, condition, default, (value, block)
            i.op = Op::Switch;
            if (r.at(0) >> 16 == 0x4b5) fail("old switch form");
            i.type = kNone;
            i.code = type(r.at(at++));
            i.args.push_back(plain(r, at));
            i.extra.push_back(uint32_t(r.at(at++)));
            for (; at + 1 < r.ops.size(); at += 2) {
                i.args.push_back(uint32_t(r.ops[at]));
                i.extra.push_back(uint32_t(r.ops[at + 1]));
            }
            return true;
        }
        case 15: i.op = Op::Unreachable; return true;
        case 16: { // PHI: type, (signed relative value, block), flags
            i.op = Op::Phi;
            i.type = type(r.at(at++));
            for (; at + 1 < r.ops.size(); at += 2) {
                i.args.push_back(uint32_t(int64_t(value_types_.size()) - signed_vbr(r.ops[at])));
                i.extra.push_back(uint32_t(r.ops[at + 1]));
            }
            return true;
        }
        case 19: { // ALLOCA: type, operand type, count, alignment record
            i.op = Op::Alloca;
            const auto flags = r.at(3);
            i.code = type(r.at(0));
            if (!(flags & 64)) {
                if (m.types[i.code].kind != Type::Pointer) fail("alloca type");
                i.code = m.types[i.code].element;
            }
            i.args.push_back(uint32_t(r.at(2)));
            i.type = m.pointer_type(0, i.code);
            return true;
        }
        case 20: case 41: // LOAD, LOADATOMIC: pointer, type, alignment, volatile
            i.op = Op::Load;
            i.args.push_back(operand(r, at, &t));
            if (r.ops.size() - at == (r.code == 20 ? 3u : 5u)) i.type = type(r.at(at++));
            else i.type = m.types[t].element;
            if (i.type == kNone) fail("load type");
            i.extra.push_back(uint32_t(r.at(at))); // log2(alignment) + 1
            return true;
        case 24: case 44: case 45: // STORE_OLD, STORE, STOREATOMIC: pointer, value, alignment, volatile
            i.op = Op::Store;
            i.args.push_back(operand(r, at));
            if (r.code == 24) { i.args.push_back(plain(r, at)); t = type_of(i.args.back()); }
            else i.args.push_back(operand(r, at, &t));
            i.code = t;
            i.extra.push_back(uint32_t(r.at(at)));
            return true;
        case 26: // EXTRACTVAL
            i.op = Op::ExtractValue;
            i.args.push_back(operand(r, at, &t));
            for (; at < r.ops.size(); ++at) { i.extra.push_back(uint32_t(r.ops[at])); t = member(t, r.ops[at]); }
            i.type = t;
            return true;
        case 27: // INSERTVAL
            i.op = Op::InsertValue;
            i.args.push_back(operand(r, at, &t));
            i.args.push_back(operand(r, at));
            for (; at < r.ops.size(); ++at) i.extra.push_back(uint32_t(r.ops[at]));
            i.type = t;
            return true;
        case 34: { // CALL: attributes, convention, [fast-math], [type], callee, arguments
            i.op = Op::Call;
            const auto convention = r.at(1);
            at = 2;
            if (convention >> 17 & 1) i.fast = is_fast(r.at(at++));
            uint32_t callee_type = kNone;
            if (convention >> 15 & 1) callee_type = type(r.at(at++));
            i.code = operand(r, at);
            if (i.code >= m.values.size() || m.values[i.code].kind != Constant::Function) fail("indirect call");
            if (callee_type == kNone) callee_type = m.functions[size_t(m.values[i.code].bits)].type;
            const auto parameters = m.types[callee_type].members;
            for (size_t p = 0; p < parameters.size(); ++p) {
                if (m.types[parameters[p]].kind == Type::Other) { ++at; i.args.push_back(kNone); } // metadata
                else i.args.push_back(plain(r, at));
            }
            i.type = m.types[callee_type].element;
            return true;
        }
        case 56: // UNOP
            i.op = Op::Negate;
            i.args.push_back(operand(r, at, &t));
            if (r.at(at++) != 0) fail("unary operator");
            if (at < r.ops.size()) i.fast = is_fast(r.ops[at]);
            i.type = t;
            return true;
        case 58:
            i.op = Op::Freeze;
            i.args.push_back(operand(r, at, &t));
            i.type = t;
            return true;
        case 36: i.op = Op::Fence; return true;
        case 38: case 59: // ATOMICRMW: pointer, value, operation, volatile, ordering, scope
            i.op = Op::AtomicRmw;
            i.args.push_back(operand(r, at));
            if (r.code == 59) i.args.push_back(operand(r, at, &t));
            else { i.args.push_back(plain(r, at)); t = type_of(i.args.back()); }
            i.code = uint32_t(r.at(at));
            i.type = t;
            return true;
        default: fail("instruction record " + std::to_string(r.code));
        }
    }
    bool floating(uint32_t t) const {
        const auto* kind = &m.types[t];
        if (kind->kind == Type::Vector) kind = &m.types[kind->element];
        return kind->kind == Type::Half || kind->kind == Type::Float || kind->kind == Type::Double;
    }
    uint32_t member(uint32_t t, uint64_t index) const {
        const auto& aggregate = m.types.at(t);
        if (aggregate.kind == Type::Struct) return aggregate.members.at(size_t(index));
        if (aggregate.kind == Type::Array) return aggregate.element;
        fail("aggregate index");
    }
};
} // namespace

const std::vector<uint32_t>* Module::find_named(std::string_view name) const {
    for (const auto& [key, items] : named) if (key == name) return &items;
    return nullptr;
}
const Metadata& Module::node(uint32_t id) const {
    if (id >= metadata.size() || metadata[id].kind != Metadata::Node) fail("metadata node expected");
    return metadata[id];
}
std::string_view Module::text(const Metadata& n, size_t operand) const {
    if (operand >= n.items.size() || n.items[operand] >= metadata.size()) return {};
    const auto& item = metadata[n.items[operand]];
    return item.kind == Metadata::String ? std::string_view(item.text) : std::string_view();
}
uint32_t Module::value(const Metadata& n, size_t operand) const {
    if (operand >= n.items.size() || n.items[operand] >= metadata.size()) fail("metadata value expected");
    const auto& item = metadata[n.items[operand]];
    if (item.kind != Metadata::Value) fail("metadata value expected");
    return item.value;
}
uint64_t Module::integer(const Metadata& n, size_t operand) const {
    const auto& v = values.at(value(n, operand));
    if (v.kind == Constant::Null) return 0;
    if (v.kind != Constant::Integer) fail("metadata integer expected");
    return v.bits;
}
uint64_t Module::align(uint32_t id) const {
    const auto& t = types.at(id);
    switch (t.kind) {
    case Type::Half: return 2;
    case Type::Float: return 4;
    case Type::Double: case Type::Pointer: return 8;
    case Type::Int: return std::bit_ceil(uint64_t(t.bits + 7) / 8);
    case Type::Array: return align(t.element);
    case Type::Vector: return std::bit_ceil(t.count * size(t.element));
    case Type::Struct: {
        uint64_t a = 1;
        if (!t.packed) for (auto member : t.members) a = std::max(a, align(member));
        return a;
    }
    default: fail("type without a memory layout");
    }
}
uint64_t Module::size(uint32_t id) const {
    const auto& t = types.at(id);
    switch (t.kind) {
    case Type::Array: return t.count * size(t.element);
    case Type::Struct: {
        const auto a = align(id), end = field(id, t.members.size());
        return (end + a - 1) / a * a;
    }
    default: return align(id); // scalars and vectors fill their alignment
    }
}
uint64_t Module::field(uint32_t id, size_t index) const {
    const auto& t = types.at(id);
    uint64_t at = 0;
    for (size_t i = 0;; ++i) {
        if (i < t.members.size() && !t.packed) {
            const auto a = align(t.members[i]);
            at = (at + a - 1) / a * a;
        }
        if (i == index) return at;
        at += size(t.members.at(i));
    }
}
uint32_t Module::vector_of(uint32_t element, uint64_t count) {
    for (uint32_t i = 0; i < types.size(); ++i)
        if (types[i].kind == Type::Vector && types[i].element == element && types[i].count == count) return i;
    Type t;
    t.kind = Type::Vector; t.element = element; t.count = count;
    types.push_back(std::move(t));
    return uint32_t(types.size() - 1);
}
uint32_t Module::integer_type(uint32_t bits) {
    for (uint32_t i = 0; i < types.size(); ++i) if (types[i].kind == Type::Int && types[i].bits == bits) return i;
    Type t;
    t.kind = Type::Int; t.bits = bits;
    types.push_back(std::move(t));
    return uint32_t(types.size() - 1);
}
uint32_t Module::pointer_type(uint32_t space, uint32_t element) {
    for (uint32_t i = 0; i < types.size(); ++i)
        if (types[i].kind == Type::Pointer && types[i].element == element && types[i].bits == space) return i;
    Type t;
    t.kind = Type::Pointer; t.bits = space; t.element = element;
    types.push_back(std::move(t));
    return uint32_t(types.size() - 1);
}

Module parse_module(std::span<const uint8_t> bytes) {
    // Optional wrapper: magic, version, offset, size, CPU type.
    if (bytes.size() >= 20) {
        const auto word = [&](size_t at) {
            return uint32_t(bytes[at]) | uint32_t(bytes[at + 1]) << 8 | uint32_t(bytes[at + 2]) << 16 | uint32_t(bytes[at + 3]) << 24;
        };
        if (word(0) == 0x0b17c0de) {
            const size_t offset = word(8), length = word(12);
            if (offset > bytes.size() || length > bytes.size() - offset) fail("wrapper range");
            bytes = bytes.subspan(offset, length);
        }
    }
    return Reader(bytes).run();
}
} // namespace ipa::air
