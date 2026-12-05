#pragma once
#include <cstdint>
#include <span>
#include <string>
#include <string_view>
#include <vector>

// One function of a precompiled Metal library. Each is a complete LLVM
// bitcode module with "air.*" intrinsics and metadata (AIR).
namespace ipa::air {
constexpr uint32_t kNone = UINT32_MAX;

struct Type {
    enum Kind : uint8_t { Void, Half, Float, Double, Int, Pointer, Array, Vector, Struct, Function, Label, Opaque, Other };
    Kind kind = Other;
    bool packed = false;
    uint32_t bits = 0;        // Int width, Pointer address space
    uint32_t element = kNone; // Array, Vector, Function result
    uint64_t count = 0;       // Array, Vector
    std::vector<uint32_t> members; // Struct fields, Function parameters
    std::string name;
};

struct Constant {
    enum Kind : uint8_t { Null, Undef, Integer, Real, Aggregate, Data, Cast, Gep, Global, Function, Other };
    Kind kind = Other;
    uint32_t type = kNone;
    uint64_t bits = 0;           // Integer, Real; Global and Function: index
    uint32_t pointee = kNone;    // Gep source element type
    std::vector<uint64_t> items; // Aggregate, Cast, Gep: value ids. Data: elements
    unsigned opcode = 0;         // Cast
};

struct Global {
    std::string name;
    uint32_t type = kNone, address_space = 0, initializer = kNone;
    bool constant = false;
};

enum class Op : uint8_t {
    Binary, Cast, Gep, Select, Extract, Insert, Shuffle, Compare, Return, Branch, Switch, Phi, Alloca,
    Load, Store, ExtractValue, InsertValue, Call, Negate, Freeze, AtomicRmw, AtomicCompareExchange, Fence, Unreachable
};
struct Instruction {
    Op op;
    bool fast = false;
    uint32_t type = kNone;   // result type, kNone for void
    uint32_t result = kNone; // value id
    uint32_t code = 0;       // LLVM opcode or predicate; Gep/Alloca/Load: element type; Call: callee
    std::vector<uint32_t> args;
    std::vector<uint32_t> extra; // blocks, aggregate indices
};
struct Block { std::vector<Instruction> code; };
struct Function {
    std::string name;
    uint32_t type = kNone;
    bool declaration = false;
    uint32_t first_argument = 0;      // value id
    uint32_t first_constant = 0;
    std::vector<Constant> constants;  // local, from first_constant
    std::vector<Block> blocks;
};

struct Metadata {
    enum Kind : uint8_t { Empty, String, Value, Node } kind = Empty;
    std::string text;
    uint32_t type = kNone, value = kNone;
    std::vector<uint32_t> items; // node operands, kNone for null
};

struct Module {
    std::vector<Type> types;
    std::vector<Constant> values; // globals, functions and module constants by value id
    std::vector<Global> globals;
    std::vector<Function> functions;
    std::vector<Metadata> metadata;
    std::vector<std::pair<std::string, std::vector<uint32_t>>> named;

    const std::vector<uint32_t>* find_named(std::string_view name) const;
    // Operand access for metadata nodes. Throws when the shape is different.
    const Metadata& node(uint32_t id) const;
    std::string_view text(const Metadata& node, size_t operand) const; // empty when not a string
    uint64_t integer(const Metadata& node, size_t operand) const;
    uint32_t value(const Metadata& node, size_t operand) const;

    // Metal's data layout: vectors are aligned to their size rounded up to a power of two.
    uint64_t size(uint32_t type) const; // array stride
    uint64_t align(uint32_t type) const;
    uint64_t field(uint32_t type, size_t index) const;
    uint32_t vector_of(uint32_t element, uint64_t count);
    uint32_t integer_type(uint32_t bits);
    uint32_t pointer_type(uint32_t address_space, uint32_t element = kNone);
};

// Throws std::runtime_error naming the record that is not supported.
Module parse_module(std::span<const uint8_t> bytes);
} // namespace ipa::air
