#include "metal_library.h"
#include "air_to_dxil.h"
#include "air_stitch.h"
#define BOOST_ALL_NO_LIB
#include <boost/json.hpp>
#include "d3d12_metal.h"
#include "dxil_assembler.h"
#include "guest_memory.h"
#include "metallib.h"
#include "kernel_files.h"
#include <bcrypt.h>
#include <algorithm>
#include <cstdio>
#include <cstring>
#include <fstream>
#include <optional>
#include <map>
#include <unordered_map>

namespace ipa {
namespace fs = std::filesystem;
struct MetalLibrary {
    uint64_t address = 0, size = 0; // the file in guest memory
    MetalLibraryReader reader;
    std::vector<MetalLibraryFunction> functions;
    std::unordered_map<std::string, uint32_t> names;
    std::vector<air::Module> stitched;
    std::vector<uint8_t> stitch_identity;
};

namespace {
// Little-endian fields, used for cache files and cache keys.
struct Writer {
    std::vector<uint8_t> bytes;
    void add(const void* data, size_t size) {
        if (!size) return;
        const auto* p = static_cast<const uint8_t*>(data);
        bytes.insert(bytes.end(), p, p + size);
    }
    void word(uint32_t v) { add(&v, 4); }
    void text(std::string_view v) { word(uint32_t(v.size())); add(v.data(), v.size()); }
    void varyings(const std::vector<air::Varying>& list) {
        word(uint32_t(list.size()));
        for (const auto& v : list) { word(uint8_t(v.type)); word(v.components); text(v.name); }
    }
};
struct Reader {
    std::span<const uint8_t> bytes;
    std::span<const uint8_t> take(size_t size) {
        if (size > bytes.size()) throw std::runtime_error("truncated");
        const auto part = bytes.first(size);
        bytes = bytes.subspan(size);
        return part;
    }
    uint32_t word() { uint32_t v; std::memcpy(&v, take(4).data(), 4); return v; }
    std::string text() { const auto part = take(word()); return {part.begin(), part.end()}; }
};

std::array<uint8_t, 32> sha256(std::initializer_list<std::span<const uint8_t>> parts) {
    std::array<uint8_t, 32> digest{};
    BCRYPT_HASH_HANDLE hash = nullptr;
    bool ok = BCryptCreateHash(BCRYPT_SHA256_ALG_HANDLE, &hash, nullptr, 0, nullptr, 0, 0) >= 0;
    for (auto part : parts) {
        uint64_t size = part.size(); // length prefixes keep adjacent fields separate
        ok = ok && BCryptHashData(hash, reinterpret_cast<PUCHAR>(&size), sizeof size, 0) >= 0 &&
             (!size || BCryptHashData(hash, const_cast<PUCHAR>(part.data()), ULONG(size), 0) >= 0);
    }
    ok = ok && BCryptFinishHash(hash, digest.data(), ULONG(digest.size()), 0) >= 0;
    if (hash) BCryptDestroyHash(hash);
    if (!ok) throw std::runtime_error("SHA-256 of a Metal function");
    return digest;
}
std::string hex(std::span<const uint8_t> bytes) {
    std::string text;
    for (auto b : bytes) { text += "0123456789abcdef"[b >> 4]; text += "0123456789abcdef"[b & 15]; }
    return text;
}

// The translator sources (a digest set by the build) and the DXC that validates and signs the result.
const std::vector<uint8_t>& translator_identity() {
    static const std::vector<uint8_t> identity = [] {
        Writer w;
        w.text(IPA_AIR_TRANSLATOR);
        const auto path = dxil_compiler();
        w.text(path.u8string().empty() ? "" : reinterpret_cast<const char*>(path.u8string().c_str()));
        const uint64_t stamp[] = {fs::file_size(path), uint64_t(fs::last_write_time(path).time_since_epoch().count())};
        w.add(stamp, sizeof stamp);
        return w.bytes;
    }();
    return identity;
}

struct Compiled {
    std::vector<MetalShaderBinding> bindings;
    std::vector<air::Varying> outputs;
    bool base_ids = false;
    unsigned max_total_threads = 0;
    unsigned shader_minor = 2;
    std::vector<uint8_t> point_geometry;
    bool point_coordinates = false;
    std::vector<uint8_t> dxil;
};
constexpr char kMagic[] = "IPAAIR05";
std::optional<Compiled> load(const fs::path& path) {
    std::ifstream in(path, std::ios::binary);
    if (!in) return {};
    const std::vector<uint8_t> file{std::istreambuf_iterator<char>(in), {}};
    try {
        Reader r{file};
        if (std::memcmp(r.take(8).data(), kMagic, 8)) return {};
        Compiled c;
        c.base_ids = r.word() != 0;
        c.max_total_threads = r.word();
        c.shader_minor = r.word();
        if (c.shader_minor != 2 && c.shader_minor != 6 && c.shader_minor != 7) return {};
        c.point_coordinates = r.word() != 0;
        const auto geometry = r.take(r.word());
        c.point_geometry.assign(geometry.begin(), geometry.end());
        for (auto n = r.word(); n; --n) {
            MetalShaderBinding b{MetalShaderBinding::Kind(r.word()), 0};
            b.slot = r.word();
            b.writable = r.word() != 0;
            b.comparison = r.word() != 0;
            b.dimension = r.word();
            b.srgb_uav = r.word() != 0;
            b.integer_sampler = r.word() != 0;
            c.bindings.push_back(std::move(b));
        }
        for (auto n = r.word(); n; --n) {
            air::Varying v;
            v.type = char(r.word());
            v.components = r.word();
            v.name = r.text();
            c.outputs.push_back(std::move(v));
        }
        const auto dxil = r.take(r.word());
        c.dxil.assign(dxil.begin(), dxil.end());
        return c;
    } catch (const std::exception&) { return {}; } // a damaged entry is rebuilt
}
void store(const fs::path& path, const Compiled& c) { // best effort
    Writer w;
    w.add(kMagic, 8);
    w.word(c.base_ids);
    w.word(c.max_total_threads);
    w.word(c.shader_minor);
    w.word(c.point_coordinates);
    w.word(uint32_t(c.point_geometry.size()));
    w.add(c.point_geometry.data(), c.point_geometry.size());
    w.word(uint32_t(c.bindings.size()));
    for (const auto& b : c.bindings) { w.word(b.kind); w.word(b.slot); w.word(b.writable); w.word(b.comparison); w.word(b.dimension); w.word(b.srgb_uav); w.word(b.integer_sampler); }
    w.varyings(c.outputs);
    w.word(uint32_t(c.dxil.size()));
    w.add(c.dxil.data(), c.dxil.size());
    std::error_code ec;
    fs::create_directories(path.parent_path(), ec);
    auto partial = path;
    partial += L"." + std::to_wstring(GetCurrentProcessId()) + L"-" + std::to_wstring(GetCurrentThreadId()) + L".tmp";
    std::ofstream out(partial, std::ios::binary);
    out.write(reinterpret_cast<const char*>(w.bytes.data()), std::streamsize(w.bytes.size()));
    const bool written = bool(out.flush());
    out.close();
    if (!written || !MoveFileExW(partial.c_str(), path.c_str(), MOVEFILE_REPLACE_EXISTING)) fs::remove(partial, ec);
}

Compiled compile(air::Module module, const air::TranslateOptions& options) {
    auto translation = air::translate(module, options);
    Compiled c;
    for (const auto& resource : translation.resources) {
        constexpr MetalShaderBinding::Kind kinds[] = {MetalShaderBinding::Buffer, MetalShaderBinding::Texture,
                                                      MetalShaderBinding::Sampler, MetalShaderBinding::Attachment};
        MetalShaderBinding b{kinds[resource.kind], resource.slot};
        b.writable = resource.writable;
        b.comparison = resource.comparison;
        b.dimension = resource.dimension;
        b.srgb_uav = resource.srgb_uav;
        b.integer_sampler = resource.integer_sampler;
        c.bindings.push_back(std::move(b));
    }
    c.outputs = std::move(translation.outputs);
    c.base_ids = translation.base_ids;
    c.max_total_threads = translation.max_total_threads;
    c.shader_minor = translation.shader_minor;
    c.point_coordinates = translation.point_coordinates;
    if (!translation.point_geometry.empty()) c.point_geometry = assemble_dxil(translation.point_geometry);
    c.dxil = assemble_dxil(translation.text);
    return c;
}
} // namespace

static uint64_t register_library(MetalGraphics& gpu, std::shared_ptr<MetalLibrary> library,
                                 const MetalLibraryReader& source) {
    try { library->functions = read_metal_library(library->size, source); }
    catch (const std::runtime_error& e) {
        std::fprintf(stderr, "[Metal] %s\n", e.what());
        return 0; // MTLLibraryErrorInvalidFile
    }
    for (uint32_t i = 0; i < library->functions.size(); ++i) library->names.try_emplace(library->functions[i].name, i);
    return gpu.new_library(std::move(library));
}

uint64_t open_metal_library(MetalGraphics& gpu, GuestMemory& mem, uint64_t address, uint64_t size) {
    if (!size || !mem.check(address, size, kProtRead)) throw std::invalid_argument("Metal library bytes");
    auto library = std::make_shared<MetalLibrary>();
    library->address = address;
    library->size = size;
    return register_library(gpu, library, [&](uint64_t offset, std::span<uint8_t> out) {
        return mem.read(address + offset, out.data(), out.size());
    });
}

uint64_t open_metal_library_file(MetalGraphics& gpu, KernelFiles& files, int fd) {
    auto library = std::make_shared<MetalLibrary>();
    library->reader = files.file_reader(fd, library->size);
    if (!library->reader) return 0;
    return register_library(gpu, library, library->reader);
}

uint64_t stitch_metal_library(MetalGraphics& gpu, GuestMemory& mem, uint64_t address, uint64_t size) {
    namespace json = boost::json;
    if (!size || size > 16 * 1024 * 1024 || !mem.check(address, size, kProtRead))
        throw std::invalid_argument("Metal stitching graph bytes");
    const std::string encoded(reinterpret_cast<const char*>(mem.ptr(address)), size_t(size));
    const auto descriptor = json::parse(encoded).as_array();
    auto library = std::make_shared<MetalLibrary>();
    Writer identity;
    identity.text(encoded);
    for (const auto& graphValue : descriptor) {
        const auto& graph = graphValue.as_object();
        const std::string name(graph.at("name").as_string());
        if (name.empty() || library->names.contains(name)) throw std::invalid_argument("Metal stitching duplicate or empty name");
        std::vector<air::Module> modules;
        std::vector<air::StitchNode> nodes;
        std::map<std::pair<uint64_t, uint64_t>, uint32_t> imported;
        for (const auto& value : graph.at("nodes").as_array()) {
            const auto& n = value.as_object();
            const auto number = [](const json::value& v) { return json::value_to<uint64_t>(v); };
            const auto sourceId = number(n.at("library")), index = number(n.at("function"));
            const auto key = std::make_pair(sourceId, index);
            if (!imported.contains(key)) {
                const auto source = gpu.library(sourceId);
                const auto& f = source->functions.at(size_t(index));
                MetalLibraryReader reader = source->reader;
                if (!reader) reader = [&](uint64_t offset, std::span<uint8_t> out) {
                    return mem.read(source->address + offset, out.data(), out.size());
                };
                std::vector<uint8_t> bytes(size_t(metal_function_size(f, reader)));
                if (!reader(f.offset, bytes)) throw std::invalid_argument("Metal stitching unreadable function");
                identity.word(uint32_t(bytes.size())); identity.add(bytes.data(), bytes.size());
                imported[key] = uint32_t(modules.size());
                modules.push_back(air::parse_module(bytes));
            }
            air::StitchNode node;
            node.module = imported.at(key);
            node.function = std::string(n.at("name").as_string());
            node.early_return = n.at("early").as_bool();
            for (const auto& dep : n.at("dependencies").as_array()) node.dependencies.push_back(uint32_t(number(dep)));
            for (const auto& argument : n.at("arguments").as_array()) {
                const auto& a = argument.as_object();
                air::StitchInput input;
                const auto kind = number(a.at("kind"));
                if (kind > air::StitchInput::Sampler) throw std::invalid_argument("Metal stitching input kind");
                input.kind = air::StitchInput::Kind(kind);
                input.index = uint32_t(number(a.at("index")));
                input.offset = number(a.at("offset")); input.dereference = a.at("dereference").as_bool();
                node.arguments.push_back(input);
            }
            nodes.push_back(std::move(node));
        }
        library->stitched.push_back(air::stitch_kernel(name, modules, nodes));
        library->names[name] = uint32_t(library->functions.size());
        MetalLibraryFunction function; function.name = name; function.type = 3;
        library->functions.push_back(std::move(function));
    }
    if (library->functions.empty()) throw std::invalid_argument("Metal stitching empty library");
    library->stitch_identity = std::move(identity.bytes);
    return gpu.new_library(std::move(library));
}

uint64_t find_metal_function(MetalGraphics& gpu, GuestMemory& mem, uint64_t library, uint64_t name) {
    const auto text = mem.cstring(name);
    if (!text) throw std::invalid_argument("Metal function name");
    const auto object = gpu.library(library);
    const auto it = object->names.find(*text);
    return it == object->names.end() ? 0 : uint64_t(object->functions[it->second].type) << 32 | (it->second + 1);
}

uint64_t metal_function_name(MetalGraphics& gpu, GuestMemory& mem, uint64_t library, uint64_t index, uint64_t buffer) {
    const auto object = gpu.library(library);
    if (index >= object->functions.size()) return 0;
    const auto& name = object->functions[size_t(index)].name;
    if (buffer && !mem.write(buffer, name.data(), name.size())) throw std::invalid_argument("Metal function name buffer");
    return name.size();
}

uint64_t translate_metal_function(MetalGraphics& gpu, GuestMemory& mem, uint64_t address, std::unique_lock<std::mutex>& metal_lock) {
    auto request = mem.load<IPAMetalTranslation>(address);
    if (!request) throw std::invalid_argument("Metal translation request");
    const auto library = gpu.library(request->library);
    const auto& function = library->functions.at(size_t(request->index));
    air::TranslateOptions options;
    options.advanced_texture_ops = gpu.advanced_texture_ops();
    const auto vertex = request->vertex ? gpu.vertex_interface(request->vertex) : MetalVertexInterface{};
    static const std::vector<air::Varying> none;
    if (function.type == 2) {
        if (request->vertex && !vertex.outputs) throw std::invalid_argument("Metal pipeline with one function from source and one precompiled");
        options.vertex_outputs = vertex.outputs ? vertex.outputs.get() : &none;
    }
    if (function.type == 3) {
        options.threadgroup = {request->threadgroup[0], request->threadgroup[1], request->threadgroup[2]};
        options.partial_groups = request->partial != 0;
        options.wave_size = gpu.required_wave_size();
    }
    std::vector<uint8_t> from_file;
    std::span<const uint8_t> bitcode;
    if (!library->stitched.empty()) {
        bitcode = library->stitch_identity;
    } else if (library->reader) {
        from_file.resize(size_t(metal_function_size(function, library->reader)));
        if (!library->reader(function.offset, from_file)) throw std::runtime_error("Metal library function read failed");
        bitcode = from_file;
    } else {
        const auto size = metal_function_size(function, [&](uint64_t offset, std::span<uint8_t> out) {
            return mem.read(library->address + offset, out.data(), out.size());
        });
        if (!mem.check(library->address + function.offset, size, kProtRead)) throw std::invalid_argument("Metal library is no longer mapped");
        bitcode = {mem.ptr(library->address + function.offset), size_t(size)};
    }

    // Nothing below touches MetalGraphics state until the function is added.
    metal_lock.unlock();
    std::optional<Compiled> compiled;
    std::string digest, link_error;
    try {
        Writer key;
        key.word(uint32_t(request->index));
        for (auto n : options.threadgroup) key.word(n);
        key.word(options.partial_groups);
        key.word(options.wave_size);
        key.word(options.advanced_texture_ops);
        if (options.vertex_outputs) key.varyings(*options.vertex_outputs);
        digest = hex(sha256({bitcode, key.bytes, translator_identity()}));
        const auto path = shader_cache_directory() / L"air" / digest.substr(0, 2) / (digest + ".bin");
        compiled = load(path);
        if (!compiled) {
            compiled = compile(library->stitched.empty() ? air::parse_module(bitcode) : library->stitched.at(size_t(request->index)), options);
            store(path, *compiled);
        }
    } catch (const air::LinkError& e) {
        link_error = e.what();
    } catch (const std::exception& e) {
        metal_lock.lock();
        throw std::runtime_error("precompiled function " + function.name + ": " + e.what());
    }
    metal_lock.lock();
    if (!compiled) {
        if (request->error_capacity) {
            link_error.resize(std::min<size_t>(link_error.size(), request->error_capacity - 1));
            if (!mem.write(request->error, link_error.c_str(), link_error.size() + 1)) throw std::invalid_argument("Metal link error buffer");
        }
        return 0;
    }
    request->max_total_threads = compiled->max_total_threads;
    MetalVertexInterface linkage;
    linkage.point_geometry = std::move(compiled->point_geometry);
    linkage.point_coordinates = compiled->point_coordinates;
    if (function.type == 1) {
        Writer w;
        w.varyings(compiled->outputs);
        const auto identity = sha256({w.bytes});
        std::memcpy(&request->linkage, identity.data(), sizeof request->linkage);
        linkage.base_ids = compiled->base_ids;
        linkage.outputs = std::make_shared<const std::vector<air::Varying>>(std::move(compiled->outputs));
    }
    if (!mem.store(address, *request)) throw std::invalid_argument("Metal translation result");
    constexpr const char* stages[] = {"", "vs_6_", "ps_6_", "cs_6_"};
    return gpu.new_function(function.name, stages[function.type] + std::to_string(compiled->shader_minor), {}, std::move(digest), std::move(compiled->dxil),
                            std::move(compiled->bindings), std::move(linkage));
}
} // namespace ipa
