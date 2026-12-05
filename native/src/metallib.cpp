#include "metallib.h"
#include <algorithm>
#include <cstring>
#include <stdexcept>

namespace ipa {
// Little-endian header: "MTLB", versions, then from byte 16 the file size and
// (offset, size) pairs of the function list, public metadata, private metadata
// and bitcode. Each function entry is a length and tagged fields up to "ENDT".
std::vector<MetalLibraryFunction> read_metal_library(std::span<const uint8_t> file) {
    const auto source = [file](uint64_t offset, std::span<uint8_t> out) {
        if (offset > file.size() || out.size() > file.size() - offset) return false;
        std::memcpy(out.data(), file.data() + offset, out.size());
        return true;
    };
    auto functions = read_metal_library(file.size(), source);
    for (auto& f : functions) f.size = metal_function_size(f, source);
    return functions;
}

uint64_t metal_function_size(const MetalLibraryFunction& f, const MetalLibraryReader& source) {
    if (f.size) return f.size;
    // Bitcode wrapper: magic, version, offset and size of the module, CPU type.
    uint32_t wrapper[4];
    if (f.limit - f.offset < sizeof wrapper || !source(f.offset, {reinterpret_cast<uint8_t*>(wrapper), sizeof wrapper}) ||
        wrapper[0] != 0x0b17c0de) throw std::runtime_error("Metal library bitcode wrapper");
    const uint64_t size = uint64_t(wrapper[2]) + wrapper[3];
    if (size > f.limit - f.offset) throw std::runtime_error("Metal library bitcode range");
    return size;
}

std::vector<MetalLibraryFunction> read_metal_library(uint64_t length, const MetalLibraryReader& source) {
    const auto fail = [](const char* what) { throw std::runtime_error(std::string("Metal library ") + what); };
    // Tagged field lengths fit in 16 bits. Sequential directory reads share
    // a single block, independently of the size or location of the bitcode.
    std::vector<uint8_t> block(65536);
    uint64_t start = 0;
    size_t used = 0;
    const auto bytes = [&](uint64_t at, size_t n) {
        if (at > length || n > length - at || n > block.size()) fail("is truncated");
        if (at < start || at - start > used || n > used - (at - start)) {
            start = at;
            used = size_t(std::min<uint64_t>(block.size(), length - at));
            if (!source(at, {block.data(), used})) fail("read failed");
        }
        return block.data() + (at - start);
    };
    const auto read = [&]<class T>(uint64_t at, T) {
        T v;
        std::memcpy(&v, bytes(at, sizeof v), sizeof v);
        return v;
    };
    if (length < 88 || std::memcmp(bytes(0, 4), "MTLB", 4)) fail("header");
    const auto list = read(24, uint64_t()), list_size = read(32, uint64_t());
    const auto code = read(72, uint64_t()), code_size = read(80, uint64_t());
    if (read(16, uint64_t()) != length || code > length || code_size > length - code ||
        list > length || length - list < 4 || list_size > length - list - 4) fail("is truncated");
    const auto count = read(list, uint32_t());
    if (count > list_size / 8) fail("function count");
    std::vector<MetalLibraryFunction> functions;
    functions.reserve(count);
    uint64_t at = list + 4;
    for (uint32_t i = 0; i < count; ++i) {
        const auto end = at + read(at, uint32_t());
        if (end < at + 4 || end > list + 4 + list_size) fail("function entry");
        MetalLibraryFunction f;
        uint64_t offset = 0;
        bool located = false, typed = false, hashed = false;
        for (uint64_t field = at + 4; field + 4 <= end;) {
            char tag[4];
            const auto raw = read(field, uint32_t());
            std::memcpy(tag, &raw, 4);
            if (!std::memcmp(tag, "ENDT", 4)) break;
            const auto size = read(field + 4, uint16_t());
            const auto data = field + 6;
            if (data + size > end) fail("function entry");
            if (!std::memcmp(tag, "NAME", 4)) {
                f.name.assign(reinterpret_cast<const char*>(bytes(data, size)), size);
                while (!f.name.empty() && !f.name.back()) f.name.pop_back();
            } else if (!std::memcmp(tag, "TYPE", 4) && size) {
                f.type = *bytes(data, 1) + 1u;
                typed = true;
            } else if (!std::memcmp(tag, "HASH", 4) && size == 32) {
                std::memcpy(f.hash, bytes(data, 32), 32);
                hashed = true;
            } else if (!std::memcmp(tag, "OFFT", 4) && size == 24) {
                offset = read(data + 16, uint64_t());
                located = true;
            } else if (!std::memcmp(tag, "MDSZ", 4) && size == 8) f.size = read(data, uint64_t());
            field = data + size;
        }
        if (f.name.empty() || !located || !typed || !hashed || offset >= code_size) fail("function entry");
        f.offset = code + offset;
        f.limit = code + code_size;
        if (f.size > f.limit - f.offset) fail("bitcode range");
        functions.push_back(std::move(f));
        at = end;
    }
    return functions;
}
} // namespace ipa
