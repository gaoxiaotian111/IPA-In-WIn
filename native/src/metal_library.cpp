#include "metal_library.h"
#include "d3d12_metal.h"
#include "guest_memory.h"
#include "display_profiles.h"
#define BOOST_ALL_NO_LIB
#include <boost/json.hpp>
#include <bcrypt.h>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <mutex>
#include <optional>
#include <span>
#include <stdexcept>
#include <wrl/wrappers/corewrappers.h>

namespace ipa {
namespace fs = std::filesystem;
namespace json = boost::json;
namespace {
struct WorkingFiles {
    fs::path dir;
    WorkingFiles() {
        unsigned char nonce[16];
        if (BCryptGenRandom(nullptr, nonce, sizeof nonce, BCRYPT_USE_SYSTEM_PREFERRED_RNG) < 0)
            throw std::runtime_error("MSL compiler temporary directory entropy");
        std::string name = "ipa-metal-";
        const char* digits = "0123456789abcdef";
        for (auto b : nonce) { name += digits[b >> 4]; name += digits[b & 15]; }
        dir = fs::temp_directory_path() / name;
        if (!fs::create_directory(dir)) throw std::runtime_error("cannot create MSL compiler directory");
    }
    ~WorkingFiles() { std::error_code ec; fs::remove_all(dir, ec); }
};
std::vector<char> read_guest(GuestMemory& mem, uint64_t address, uint64_t size) {
    if (!size || !mem.check(address,size,kProtRead)) throw std::invalid_argument("Metal library source or options pointer");
    std::vector<char> bytes(size);
    if (!mem.read(address,bytes.data(),bytes.size())) throw std::invalid_argument("Metal library unreadable source/options");
    return bytes;
}
void save_input(const fs::path& path, const std::vector<char>& bytes) {
    std::ofstream out(path, std::ios::binary);
    if (!out.write(bytes.data(),bytes.size()) || !out.flush()) throw std::runtime_error("cannot save MSL compiler input");
}
std::vector<uint8_t> read_output(const fs::path& path) {
    auto size = fs::file_size(path);
    std::vector<uint8_t> bytes(size);
    std::ifstream in(path, std::ios::binary);
    if (!in.read(reinterpret_cast<char*>(bytes.data()), bytes.size())) throw std::runtime_error("unreadable Metal compiler output");
    return bytes;
}
std::vector<MetalShaderBinding> shader_bindings(const json::object& meta) {
    std::vector<MetalShaderBinding> bindings;
    for (const auto& row : meta.at("resources").as_array()) {
        const auto& fields = row.as_array();
        auto kind = fields.at(0).as_string();
        auto slot = unsigned(fields.at(1).as_int64());
        MetalShaderBinding b{kind == "buffer" ? MetalShaderBinding::Buffer :
                             kind == "texture" ? MetalShaderBinding::Texture : MetalShaderBinding::Sampler, slot};
        b.writable = fields.at(2).as_string() == "u";
        if (b.kind == MetalShaderBinding::Buffer) {
            if (auto* strides = meta.if_contains("buffer_strides"))
                if (auto* value = strides->as_object().if_contains(std::to_string(slot))) b.stride = unsigned(value->as_int64());
        } else if (b.kind == MetalShaderBinding::Sampler) {
            if (auto* values = meta.if_contains("comparison_samplers"))
                for (const auto& value : values->as_array()) if (value.as_int64() == slot) b.comparison = true;
        }
        bindings.push_back(std::move(b));
    }
    for (const auto& row : meta.at("static_samplers").as_array()) {
        const auto& values = row.as_array();
        bindings.push_back({MetalShaderBinding::ConstantSampler, unsigned(values.at(1).as_int64()), 0,
                            false, false, std::string(values.at(2).as_string())});
    }
    return bindings;
}
struct Translator {
    fs::path python, script, cache;
    std::string identity; // digest of the translator sources
};
std::string sha256(std::initializer_list<std::span<const char>> parts) {
    BCRYPT_HASH_HANDLE hash = nullptr;
    unsigned char digest[32];
    bool ok = BCryptCreateHash(BCRYPT_SHA256_ALG_HANDLE, &hash, nullptr, 0, nullptr, 0, 0) >= 0;
    for (auto part : parts) {
        // Length prefixes keep adjacent fields separate.
        uint64_t size = part.size();
        ok = ok && BCryptHashData(hash, reinterpret_cast<PUCHAR>(&size), sizeof size, 0) >= 0;
        ok = ok && (!size || BCryptHashData(hash, reinterpret_cast<PUCHAR>(const_cast<char*>(part.data())), ULONG(size), 0) >= 0);
    }
    ok = ok && BCryptFinishHash(hash, digest, sizeof digest, 0) >= 0;
    if (hash) BCryptDestroyHash(hash);
    if (!ok) throw std::runtime_error("SHA-256 of a Metal library request");
    std::string text;
    for (auto b : digest) { text += "0123456789abcdef"[b >> 4]; text += "0123456789abcdef"[b & 15]; }
    return text;
}
const Translator& translator() {
    static const Translator instance = [] {
        std::wstring exe(32768, 0);
        auto len = GetModuleFileNameW(nullptr, exe.data(), DWORD(exe.size()));
        if (!len || len == exe.size()) throw std::runtime_error("cannot locate native runner for MSL compiler");
        exe.resize(len);
        fs::path location = fs::path(exe).parent_path();
        Translator t{location / L"python/python.exe", location / L"scripts/compile_metal_library.py", location / L"host-cache"};
        if (location.lexically_normal() == fs::u8path(dev_build_dir).lexically_normal()) {
            auto root = fs::u8path(dev_library_dir).parent_path();
            t.python = root / L".venv/Scripts/python.exe";
            t.script = root / L"scripts/compile_metal_library.py";
            t.cache = root / L".build/host-cache";
        }
        if (!fs::is_regular_file(t.script) || !fs::is_regular_file(t.python))
            throw std::runtime_error("MSL translator or Python runtime is missing");
        std::vector<char> sources;
        for (auto name : {L"compile_metal_library.py", L"compile_native_msl.py", L"msl_to_hlsl.py"}) {
            auto bytes = read_output(t.script.parent_path() / name);
            sources.insert(sources.end(), bytes.begin(), bytes.end());
        }
        t.identity = sha256({sources});
        t.cache /= L"shaders/libraries";
        return t;
    }();
    return instance;
}

// One file per compiled library: magic, JSON length, JSON, then each program's
// DXIL in order. The key covers the MSL text, the compile options, the target
// shader model and the translator. The entry names the DXC files that built it.
constexpr char kCacheMagic[8] = {'I','P','A','M','T','L','0','1'};
json::array compiler_stamp(const json::array& files) {
    json::array stamp;
    for (const auto& file : files) {
        const fs::path path = fs::u8path(std::string(file.as_string()));
        std::error_code ec;
        const auto size = fs::file_size(path, ec);
        const auto time = ec ? fs::file_time_type{} : fs::last_write_time(path, ec);
        if (ec) return {};
        stamp.push_back(json::array{file, size, time.time_since_epoch().count()});
    }
    return stamp;
}
struct CompiledLibrary {
    json::object result;
    std::vector<std::vector<uint8_t>> programs; // one per entry of result["functions"]
};
std::optional<CompiledLibrary> load_cached(const fs::path& path) {
    std::ifstream in(path, std::ios::binary);
    if (!in) return {};
    std::vector<char> bytes{std::istreambuf_iterator<char>(in), {}};
    uint64_t length = 0;
    if (bytes.size() < 16 || std::memcmp(bytes.data(), kCacheMagic, 8)) return {};
    std::memcpy(&length, bytes.data() + 8, 8);
    if (length > bytes.size() - 16) return {};
    CompiledLibrary library;
    try {
        library.result = json::parse(std::string_view(bytes.data() + 16, length)).as_object();
        const auto& stamp = library.result.at("compiler_stamp").as_array();
        json::array files;
        for (const auto& row : stamp) files.push_back(row.as_array().at(0));
        if (json::serialize(compiler_stamp(files)) != json::serialize(stamp)) return {};
        size_t at = 16 + size_t(length);
        for (const auto& size : library.result.at("sizes").as_array()) {
            const auto n = size.to_number<uint64_t>();
            if (n > bytes.size() - at) return {};
            library.programs.emplace_back(bytes.begin() + at, bytes.begin() + at + n);
            at += n;
        }
        if (library.programs.size() != library.result.at("functions").as_array().size()) return {};
    } catch (const std::exception&) { return {}; } // a damaged entry is rebuilt
    library.result.erase("compiler_stamp");
    library.result.erase("sizes");
    return library;
}
void store_cached(const fs::path& path, const CompiledLibrary& library, const json::array& files) {
    // Best effort: a missing or read-only cache only costs the next compilation.
    auto header = library.result;
    auto stamp = compiler_stamp(files);
    if (stamp.empty()) return;
    header["compiler_stamp"] = std::move(stamp);
    json::array sizes;
    for (const auto& program : library.programs) sizes.push_back(program.size());
    header["sizes"] = std::move(sizes);
    const std::string text = json::serialize(header);
    const uint64_t length = text.size();
    std::error_code ec;
    fs::create_directories(path.parent_path(), ec);
    auto partial = path;
    partial += L"." + std::to_wstring(GetCurrentProcessId()) + L"-" + std::to_wstring(GetCurrentThreadId()) + L".tmp";
    {
        std::ofstream out(partial, std::ios::binary);
        out.write(kCacheMagic, 8);
        out.write(reinterpret_cast<const char*>(&length), 8);
        out.write(text.data(), std::streamsize(text.size()));
        for (const auto& program : library.programs)
            out.write(reinterpret_cast<const char*>(program.data()), std::streamsize(program.size()));
        if (!out.flush()) { out.close(); fs::remove(partial, ec); return; }
    }
    if (!MoveFileExW(partial.c_str(), path.c_str(), MOVEFILE_REPLACE_EXISTING)) fs::remove(partial, ec);
}

void invoke(const fs::path& dir, uint32_t shader_model, uint32_t wave_size) {
    const auto& [python, script, cache, identity] = translator();
    std::wstring cmd = L"\"" + python.wstring() + L"\" -E -s \"" + script.wstring() + L"\" \"" + dir.wstring() +
                       L"\" " + std::to_wstring(shader_model) + L" " + std::to_wstring(wave_size);
    STARTUPINFOW startup{sizeof(startup)};
    PROCESS_INFORMATION child{};
    if (!CreateProcessW(python.c_str(), cmd.data(), nullptr, nullptr, FALSE, CREATE_NO_WINDOW,
                        nullptr, dir.c_str(), &startup, &child)) throw std::runtime_error("cannot start MSL translator");
    Microsoft::WRL::Wrappers::FileHandle process(child.hProcess), thread(child.hThread);
    if (WaitForSingleObject(process.Get(), 60000) != WAIT_OBJECT_0) {
        TerminateProcess(process.Get(), 124);
        WaitForSingleObject(process.Get(), 5000);
        throw std::runtime_error("MSL translator timed out");
    }
    DWORD status = 0;
    if (!GetExitCodeProcess(process.Get(), &status) || status) throw std::runtime_error("MSL translator failed: " + std::to_string(status));
}
}

std::filesystem::path shader_cache_directory() { return translator().cache.parent_path(); }

static CompiledLibrary compile_source(const std::vector<char>& source, const std::vector<char>& options,
                                      uint32_t shader_model, uint32_t wave_size) {
    const auto& t = translator();
    const auto model = std::to_string(shader_model) + "/" + std::to_string(wave_size);
    const auto path = t.cache / (sha256({source, options, model, t.identity}) + ".bin");
    if (auto cached = load_cached(path)) return std::move(*cached);
    WorkingFiles tmp;
    save_input(tmp.dir/"source.metal", source);
    save_input(tmp.dir/"options.json", options);
    invoke(tmp.dir, shader_model, wave_size);
    auto response = read_output(tmp.dir/"result.json");
    CompiledLibrary library;
    library.result = json::parse(std::string_view(reinterpret_cast<const char*>(response.data()),response.size())).as_object();
    if (auto* unsupported = library.result.if_contains("unsupported"))
        throw std::runtime_error("newLibraryWithSource unsupported: " + std::string(unsupported->as_string()));
    if (auto* entries = library.result.if_contains("functions")) {
        for (size_t i = 0; i < entries->as_array().size(); ++i)
            library.programs.push_back(read_output(tmp.dir/(std::to_string(i)+".dxil")));
        auto files = library.result.at("compiler").as_array();
        library.result.erase("compiler");
        store_cached(path, library, files);
    }
    return library;
}

uint64_t compile_metal_library(MetalGraphics& gpu, GuestMemory& mem, uint64_t address, std::unique_lock<std::mutex>& metal_lock) {
    auto r = mem.load<IPAMetalLibraryRequest>(address);
    if (!r || !r->result_capacity || !mem.check(r->result, r->result_capacity, kProtWrite))
        throw std::invalid_argument("MTLDevice library request/result buffer");
    const auto source = read_guest(mem, r->source, r->source_length), options = read_guest(mem, r->options, r->options_length);
    const auto model = gpu.shader_model();
    const auto wave_size = gpu.required_wave_size();
    // Translation and DXC touch no MetalGraphics state. Other guest threads
    // keep submitting and presenting while a library is compiled.
    metal_lock.unlock();
    auto library = compile_source(source, options, model, wave_size);
    metal_lock.lock();
    auto& object = library.result;
    std::vector<uint64_t> owned;
    try {
        if (auto* entries = object.if_contains("functions")) {
            auto& functions = entries->as_array();
            owned.reserve(functions.size());
            for (size_t i = 0; i < functions.size(); ++i) {
                const auto& meta = functions[i].as_object();
                auto name = std::string(meta.at(meta.contains("metal_name") ? "metal_name" : "entry").as_string());
                auto profile = std::string(meta.at("profile").as_string());
                unsigned type = profile.starts_with("vs_") ? 1 : profile.starts_with("ps_") ? 2 : profile.starts_with("cs_") ? 3 : 0;
                if (!type) throw std::runtime_error("unknown DXIL profile");
                if (auto* p = meta.if_contains("template"); p && p->as_bool()) {
                    functions[i] = json::object{{"name",name},{"type",type},{"id",0}};
                    continue;
                }
                auto id = gpu.new_function(name, profile, json::serialize(meta),
                    std::string(meta.at("dxil_sha256").as_string()), std::move(library.programs[i]), shader_bindings(meta));
                owned.push_back(id);
                json::object function{{"name",name},{"type",type},{"id",id}};
                if (auto* layout = meta.if_contains("interface")) function["interface"] = *layout;
                functions[i] = std::move(function);
            }
        }
        std::string out = json::serialize(object);
        if (out.size() > r->result_capacity || !mem.write(r->result,out.data(),out.size()))
            throw std::runtime_error("MTLLibrary result exceeds guest buffer");
        return out.size();
    } catch (...) {
        for (auto id : owned) gpu.release(id);
        throw;
    }
}
} // namespace ipa
