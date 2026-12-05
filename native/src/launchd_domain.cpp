#include "launchd_domain.h"
#include "guest_process.h"
#include <algorithm>
#include <cstring>
#include <set>

namespace ipa {
namespace {
// 21D61 libxpc version 5. Dictionary payload lengths include the count.
// A child reader is limited to its declared payload, including alignment.
struct Reader {
    std::span<const uint8_t> bytes;
    template<typename T> bool number(T& value) {
        if (bytes.size() < sizeof value) return false;
        std::memcpy(&value, bytes.data(), sizeof value);
        bytes = bytes.subspan(sizeof value);
        return true;
    }
    bool string(std::string& out, bool length_prefixed) {
        uint32_t length = 0;
        if (length_prefixed && !number(length)) return false;
        auto end = std::find(bytes.begin(), bytes.end(), uint8_t{0});
        if (end == bytes.end()) return false;
        const size_t size = size_t(end - bytes.begin()) + 1;
        const size_t padded = (size + 3) & ~size_t(3);
        if (padded > bytes.size() || (length_prefixed && length != size)) return false;
        out.assign(reinterpret_cast<const char*>(bytes.data()), size - 1);
        bytes = bytes.subspan(padded);
        return true;
    }
    template<class Field> bool dictionary(Field field) {
        uint32_t size, count;
        if (!number(size) || size > bytes.size()) return false;
        Reader child{bytes.first(size)};
        bytes = bytes.subspan(size);
        if (!child.number(count)) return false;
        for (uint32_t i = 0; i < count; ++i) {
            std::string key;
            uint32_t type;
            if (!child.string(key, false) || !child.number(type) || !field(key, type, child)) return false;
        }
        return child.bytes.empty();
    }
    bool inline_object(uint32_t type, unsigned depth, std::string& error) {
        if (depth > 64) { error = "XPC bootstrap nesting depth"; return false; }
        size_t size = 0;
        switch (type) {
        case 0x1000: return true; // libxpc _xpc_null_serialize
        case 0x2000: size = 4; break;
        // Signed/unsigned integers and doubles use one word. Date objects
        // do too (_xpc_date_serialize 21D61 0x1f1f38c54..38c88).
        case 0x3000: case 0x4000: case 0x5000: case 0x7000: size = 8; break;
        case 0xa000: size = 16; break;
        case 0x9000: { std::string value; return string(value, true); }
        case 0x8000: {
            // 21D61 _xpc_data_serialize 0x1f1f38080: >16 KiB uses an
            // external descriptor. Such an object needs Mach right handling.
            uint32_t length;
            if (!number(length)) return false;
            if (length > 16384) { error = "XPC bootstrap out-of-line data"; return false; }
            size = (size_t(length)+3) & ~size_t(3);
            break;
        }
        case 0xf000:
            return dictionary([&](const std::string& key, uint32_t tag, Reader& child) {
                if (child.inline_object(tag,depth+1,error)) return true;
                error += " at " + key;
                return false;
            });
        case 0xe000: {
            // 21D61 _xpc_array_serialize 0x1f1f2dd9c uses the same
            // size/count envelope as a dictionary, without element names.
            uint32_t length, count;
            if (!number(length) || length > bytes.size()) return false;
            Reader child{bytes.first(length)};
            bytes = bytes.subspan(length);
            if (!child.number(count)) return false;
            for (uint32_t i = 0; i < count; ++i) {
                uint32_t tag;
                if (!child.number(tag) || !child.inline_object(tag,depth+1,error)) return false;
            }
            return child.bytes.empty();
        }
        default: error = "XPC bootstrap object type " + std::to_string(type); return false;
        }
        if (size > bytes.size()) return false;
        bytes = bytes.subspan(size);
        return true;
    }
};
}

std::optional<LaunchdBootstrapRequest> LaunchdBootstrapRequest::decode(std::span<const uint8_t> bytes, std::string& error) {
    Reader wire{bytes};
    LaunchdBootstrapRequest result;
    std::set<std::string> keys;
    if (!wire.dictionary([&](const std::string& key, uint32_t tag, Reader& item) {
        if (!keys.insert(key).second) return false;
        if (key == "type") return tag == 0x4000 && item.number(result.type);
        if (key == "handle") return tag == 0x4000 && item.number(result.handle);
        if (key == "name") return tag == 0x9000 && item.string(result.name,true);
        if (key == "self" && tag == 0x2000) {
            uint32_t value;
            if (!item.number(value) || value > 1) return false;
            result.self = value;
            return true;
        }
        if (key == "bootstrap") {
            // xpc_dictionary_get_value accepts any object, not just a
            // dictionary. Preserve the type as well as its exact payload.
            auto before = item.bytes;
            if (!item.inline_object(tag,0,error)) return false;
            const auto size = before.size() - item.bytes.size();
            result.bootstrap.resize(4+size);
            std::memcpy(result.bootstrap.data(),&tag,4);
            std::memcpy(result.bootstrap.data()+4,before.data(),size);
            return true;
        }
        error = "XPC bootstrap request field " + key;
        return false;
    }) || !wire.bytes.empty() || (!result.self && (!keys.contains("type") || !keys.contains("handle")))) {
        if (error.empty()) error = "invalid XPC bootstrap dictionary";
        return {};
    }
    return result;
}

std::optional<LaunchdProcessDomain> LaunchdProcessDomain::decode(std::span<const uint8_t> dictionary, bool initialization) {
    Reader wire{dictionary};
    LaunchdProcessDomain result;
    std::set<std::string> fields;
    // 21D61 launchd 0x100032874..0x100032944 retains the paths dictionary,
    // copies origin and imports the string environment into the process domain.
    auto field = [&](const std::string& key, uint32_t type, Reader& reader) {
        if (!fields.insert(key).second) return false;
        if (key == "type") return type == 0x4000 && reader.number(result.type);
        if (key == "handle") return type == 0x4000 && reader.number(result.handle);
        if (key == "origin") return type == 0x9000 && reader.string(result.origin, true);
        if (key == "paths" && type == 0xf000) {
            result.has_paths = true;
            return reader.dictionary([&](const auto& path, uint32_t tag, Reader& item) {
                uint64_t flags;
                return tag == 0x4000 && item.number(flags) && result.paths.emplace(path, flags).second;
            });
        }
        if (key == "environment" && type == 0xf000)
            return reader.dictionary([&](const auto& name, uint32_t tag, Reader& item) {
                std::string value;
                return tag == 0x9000 && item.string(value, true) && result.environment.emplace(name, std::move(value)).second;
            });
        return false;
    };
    if (!wire.dictionary(field) || !wire.bytes.empty() || !fields.contains("handle") || !fields.contains("type") ||
        (initialization && (!result.has_paths || !fields.contains("environment")))) return {};
    return result;
}
std::optional<LaunchdSignalRequest> LaunchdSignalRequest::decode(std::span<const uint8_t> bytes, std::string& error) {
    Reader wire{bytes};
    LaunchdSignalRequest result;
    std::set<std::string> fields;
    auto field = [&](const std::string& key, uint32_t type, Reader& reader) {
        if (!fields.insert(key).second) return false;
        if (key == "type" && type == 0x4000) return reader.number(result.type);
        if (key == "handle" && type == 0x4000) return reader.number(result.handle);
        if (key == "name" && type == 0x9000) {
            result.has_name = true;
            return reader.string(result.name, true);
        }
        if (key == "signal" && type == 0x3000) return reader.number(result.signal);
        // XPC getters return zero/null for absent or differently typed fields.
        // Preserve that behaviour while validating the complete wire object.
        return reader.inline_object(type, 0, error);
    };
    if (!wire.dictionary(field) || !wire.bytes.empty()) {
        if (error.empty()) error = "invalid service signal dictionary";
        return {};
    }
    return result;
}
std::string discover_launchd_services(Process& process, const LaunchdSearchPaths& paths, std::optional<LaunchdLibraryTree>& tree,
                                     std::map<std::string, LaunchdServiceBundle>& local,
                                     std::map<std::string, LaunchdServiceBundle>& system, std::map<std::string, int64_t>& errors) {
    if (!tree) {
        const auto& root = process.rootfs;
        auto file = root ? root->find("/System/Library/xpc/launchd.plist") : std::nullopt;
        if (!file || file->type != RootVolume::Type::File) return "unavailable launchd library tree";
        tree = read_launchd_library_tree({root->data(*file), size_t(file->size)});
        if (!tree) return "invalid launchd library tree";
    }
    std::map<std::string, LaunchdServiceBundle> discovered;
    for (const auto& [path, flags] : paths) {
        if (flags != 2) return "bundle search flags " + std::to_string(flags) + " for " + path;
        auto it = tree->find(path);
        if (it == tree->end()) {
            // Sealed-volume lookup, 21D61 launchd 0x100019464:
            // xpc_bundle_populate receives the entry for this image.
            // The resolver reports 148 when the cache has no entry.
            if (path.starts_with("/System/Library/")) {
                errors.emplace(path, 148);
                continue;
            }
            const auto& app = process.files.bundle_root;
            if (!app.empty() && path.starts_with(app + "/") && process.bundle) {
                const auto member = path.substr(app.size() + 1);
                const auto slash = member.rfind('/');
                const auto services = slash == std::string::npos ? "XPCServices" : member.substr(0, slash + 1) + "XPCServices";
                if (process.bundle->exists(member) && !process.bundle->has_directory(services)) continue;
            }
            return "bundle discovery outside the sealed library tree for " + path;
        }
        for (const auto& service : it->second) {
            auto [other, added] = discovered.emplace(service.identifier, service);
            if (!added && other->second.executable != service.executable)
                return "conflicting bundled service " + service.identifier;
            const auto& services = service.system ? system : local;
            auto existing = services.find(service.identifier);
            if (existing != services.end() && existing->second.executable != service.executable)
                return "bundled service replacement " + service.identifier;
        }
    }
    if (process.opts.trace_kernel)
        std::fprintf(stderr, "[bootstrap] discovered %zu services in %zu paths, %zu errors\n",
                     discovered.size(), paths.size(), errors.size());
    // 21D61 launchd 0x10000dd38..dd94 selects the System target domain
    // by ServiceType. Every registering process refers to the same system job.
    for (auto& [name, service] : discovered)
        (service.system ? system : local).try_emplace(name, std::move(service));
    return {};
}

}
