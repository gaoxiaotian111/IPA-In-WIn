#ifdef _WIN32
#define WIN32_LEAN_AND_MEAN
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>
#endif
#include <algorithm>
#include <atomic>
#include <mutex>
#include <thread>
#include "bundle.h"
#include "launchd_domain.h"

#include <algorithm>
#include <cstdio>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <unordered_set>

#include "miniz.h"

namespace ipa {

namespace {

#ifdef _WIN32
struct View { // a whole file; `create` is the size of a new one
    HANDLE file = INVALID_HANDLE_VALUE, mapping = nullptr;
    uint8_t* data = nullptr;
    uint64_t size = 0;
    bool open(const std::filesystem::path& path, uint64_t create) {
        file = CreateFileW(path.c_str(), create ? GENERIC_READ | GENERIC_WRITE : GENERIC_READ, FILE_SHARE_READ, nullptr,
                           create ? CREATE_ALWAYS : OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL, nullptr);
        if (file == INVALID_HANDLE_VALUE) return false;
        LARGE_INTEGER bytes{};
        bytes.QuadPart = LONGLONG(create);
        if (!create && !GetFileSizeEx(file, &bytes)) return false;
        size = uint64_t(bytes.QuadPart);
        mapping = size ? CreateFileMappingW(file, nullptr, create ? PAGE_READWRITE : PAGE_READONLY, DWORD(size >> 32), DWORD(size), nullptr) : nullptr;
        data = mapping ? static_cast<uint8_t*>(MapViewOfFile(mapping, create ? FILE_MAP_WRITE : FILE_MAP_READ, 0, 0, 0)) : nullptr;
        return data != nullptr;
    }
    void close() {
        if (data) UnmapViewOfFile(data);
        if (mapping) CloseHandle(mapping);
        if (file != INVALID_HANDLE_VALUE) CloseHandle(file);
        data = nullptr; mapping = nullptr; file = INVALID_HANDLE_VALUE;
    }
    ~View() { close(); }
};
#endif

class ZipBundle : public Bundle {
public:
    ~ZipBundle() override {
        mz_zip_reader_end(&zip_);
        if (file_) std::fclose(file_);
    }

    bool init(const std::string& path, std::string& error) {
        std::memset(&zip_, 0, sizeof zip_);
#ifdef _WIN32
        // Paths are UTF-8; narrow fopen on Windows would use the ANSI code page.
        file_ = _wfopen(std::filesystem::u8path(path).wstring().c_str(), L"rb");
#else
        file_ = std::fopen(path.c_str(), "rb");
#endif
        if (!file_ || !mz_zip_reader_init_cfile(&zip_, file_, 0, 0)) {
            error = "cannot open zip: " + path;
            return false;
        }
        const mz_uint n = mz_zip_reader_get_num_files(&zip_);
        for (mz_uint i = 0; i < n; ++i) {
            char name[4096];
            mz_zip_reader_get_filename(&zip_, i, name, sizeof name);
            std::string s = name;
            // Payload/<X>.app/...
            if (s.rfind("Payload/", 0) != 0) continue;
            const size_t app_end = s.find(".app/", 8);
            if (app_end == std::string::npos) continue;
            const std::string app = s.substr(8, app_end + 4 - 8);
            if (s.find('/', 8) < app_end) continue;  // nested deeper than Payload/X.app
            if (app_name.empty()) app_name = app;
            if (app != app_name) continue;
            std::string rel = s.substr(app_end + 5);
            if (rel.empty()) continue;
            // ZIP writers may omit directory entries, or include an empty
            // nested directory without entries for its parents.
            for (size_t slash = rel.rfind('/'); slash != std::string::npos;) {
                if (!directory_names_.insert(rel.substr(0, slash)).second || slash == 0) break;
                slash = rel.rfind('/', slash - 1);
            }
            if (rel.back() == '/') { directories_.push_back(rel); continue; }
            index_[rel] = i;
        }
        if (app_name.empty()) {
            error = "no Payload/*.app in IPA";
            return false;
        }
        return true;
    }

    // One file per archive: magic, archive size and time, entry count, entries
    // (offset, size, path length, path), then the files at 16 KiB boundaries.
    bool unpack(const std::string& archive, const std::filesystem::path& directory) {
#ifdef _WIN32
        const auto source = std::filesystem::u8path(archive);
        std::error_code ec;
        const uint64_t archive_size = std::filesystem::file_size(source, ec);
        const uint64_t archive_time = ec ? 0 : uint64_t(std::filesystem::last_write_time(source, ec).time_since_epoch().count());
        if (ec) return false;
        char name[64];
        std::snprintf(name, sizeof name, "%016llx-%016llx.bundle", (unsigned long long)archive_size, (unsigned long long)archive_time);
        const auto file = directory / name;
        if (attach(file, archive_size, archive_time)) return true;
        std::filesystem::create_directories(directory, ec);

        std::vector<uint8_t> header(kMagic, kMagic + 8);
        const auto number = [&](uint64_t v) { header.insert(header.end(), reinterpret_cast<uint8_t*>(&v), reinterpret_cast<uint8_t*>(&v) + 8); };
        struct Item { mz_uint index; uint64_t offset, size; };
        std::vector<Item> items;
        uint64_t header_size = 32;
        for (const auto& [path, _] : index_) header_size += 24 + path.size();
        uint64_t offset = (header_size + 0x3fff) & ~uint64_t(0x3fff);
        number(archive_size);
        number(archive_time);
        number(index_.size());
        for (const auto& [path, index] : index_) {
            mz_zip_archive_file_stat stat;
            if (!mz_zip_reader_file_stat(&zip_, index, &stat)) return false;
            items.push_back({index, offset, stat.m_uncomp_size});
            number(offset);
            number(stat.m_uncomp_size);
            number(path.size());
            header.insert(header.end(), path.begin(), path.end());
            offset = (offset + stat.m_uncomp_size + 0x3fff) & ~uint64_t(0x3fff);
        }
        auto partial = file;
        partial += L"." + std::to_wstring(GetCurrentProcessId()) + L".tmp";
        {
            View in, out;
            if (!in.open(source, 0) || !out.open(partial, offset)) return false;
            std::memcpy(out.data, header.data(), header.size());
            std::sort(items.begin(), items.end(), [](const Item& a, const Item& b) { return a.size > b.size; });
            std::atomic<size_t> next{0};
            std::atomic<bool> ok{true};
            const auto run = [&] {
                mz_zip_archive zip{};
                if (!mz_zip_reader_init_mem(&zip, in.data, size_t(in.size), 0)) { ok = false; return; }
                for (size_t i; ok && (i = next.fetch_add(1)) < items.size();)
                    if (items[i].size && !mz_zip_reader_extract_to_mem(&zip, items[i].index, out.data + items[i].offset, size_t(items[i].size), 0)) ok = false;
                mz_zip_reader_end(&zip);
            };
            std::vector<std::thread> threads;
            for (unsigned i = 1; i < std::clamp(std::thread::hardware_concurrency(), 1u, 16u); ++i) threads.emplace_back(run);
            run();
            for (auto& t : threads) t.join();
            if (!ok) { out.close(); std::filesystem::remove(partial, ec); return false; }
        }
        std::filesystem::rename(partial, file, ec);
        if (ec) { std::filesystem::remove(partial, ec); return false; }
        return attach(file, archive_size, archive_time);
#else
        (void)archive; (void)directory;
        return false;
#endif
    }
    std::optional<std::span<const uint8_t>> view(const std::string& path) override {
        const auto it = unpacked_.find(path);
        if (it == unpacked_.end()) return {};
        return it->second;
    }
    std::optional<uint64_t> size(const std::string& path) override {
        const auto it = index_.find(path);
        mz_zip_archive_file_stat stat;
        if (it == index_.end() || !mz_zip_reader_file_stat(&zip_, it->second, &stat)) return {};
        return stat.m_uncomp_size;
    }

    std::optional<std::vector<uint8_t>> read(const std::string& path) override {
        if (const auto bytes = view(path)) return std::vector<uint8_t>(bytes->begin(), bytes->end());
        auto it = index_.find(path);
        if (it == index_.end()) return std::nullopt;
        size_t size = 0;
        void* p = mz_zip_reader_extract_to_heap(&zip_, it->second, &size, 0);
        if (!p) return std::nullopt;
        std::vector<uint8_t> out(static_cast<uint8_t*>(p), static_cast<uint8_t*>(p) + size);
        mz_free(p);
        return out;
    }
    bool exists(const std::string& path) override { return index_.count(path) != 0; }
    bool has_directory(const std::string& path) override { return directory_names_.contains(path); }
    std::vector<std::string> list(bool include_directories) override {
        std::vector<std::string> out;
        if (include_directories) out = directories_;
        for (auto& [k, _] : index_) out.push_back(k);
        return out;
    }

private:
#ifdef _WIN32
    bool attach(const std::filesystem::path& file, uint64_t archive_size, uint64_t archive_time) {
        auto blob = std::make_unique<View>();
        if (!blob->open(file, 0) || blob->size < 32 || std::memcmp(blob->data, kMagic, 8)) return false;
        uint64_t at = 8;
        const auto number = [&] {
            uint64_t v = 0;
            if (at + 8 <= blob->size) std::memcpy(&v, blob->data + at, 8);
            at += 8;
            return v;
        };
        if (number() != archive_size || number() != archive_time || number() != index_.size()) return false;
        std::map<std::string, std::span<const uint8_t>> files;
        for (size_t i = 0; i < index_.size(); ++i) {
            const uint64_t offset = number(), size = number(), length = number();
            if (at > blob->size || length > blob->size - at || offset > blob->size || size > blob->size - offset) return false;
            files.emplace(std::string(reinterpret_cast<const char*>(blob->data + at), size_t(length)),
                          std::span<const uint8_t>(blob->data + offset, size_t(size)));
            at += length;
        }
        blob_ = std::move(blob);
        unpacked_ = std::move(files);
        return true;
    }
    std::unique_ptr<View> blob_;
#endif
    static constexpr char kMagic[9] = "IPABNDL1";
    std::map<std::string, std::span<const uint8_t>> unpacked_;
    mz_zip_archive zip_{};
    std::FILE* file_ = nullptr;
    std::map<std::string, mz_uint> index_;
    std::vector<std::string> directories_;
    std::unordered_set<std::string> directory_names_;
};

class DirBundle : public Bundle {
public:
    explicit DirBundle(std::filesystem::path root) : root_(std::move(root)) {
        const auto u8 = root_.filename().u8string();  // .string() would use the ANSI code page
        app_name.assign(reinterpret_cast<const char*>(u8.data()), u8.size());
        // Snapshot names and sizes once per launch. Guest paths resolve through
        // this index, retaining iOS case and never escaping the bundle root.
        for (auto it = std::filesystem::recursive_directory_iterator(root_);
             it != std::filesystem::recursive_directory_iterator(); ++it) {
            const auto& entry = *it;
#ifdef _WIN32
            if (GetFileAttributesW(entry.path().c_str()) & FILE_ATTRIBUTE_REPARSE_POINT) {
                it.disable_recursion_pending();
                continue;
            }
#endif
            const auto status = entry.symlink_status();
            const auto u8name = entry.path().lexically_relative(root_).generic_u8string();
            std::string name(u8name.begin(), u8name.end());
            if (std::filesystem::is_directory(status)) directories_.insert(std::move(name));
            else if (std::filesystem::is_regular_file(status))
                files_.emplace(std::move(name), entry.file_size());
        }
    }
    std::optional<std::vector<uint8_t>> read(const std::string& path) override {
        const auto count = size(path);
        if (!count || *count > SIZE_MAX) return {};
        std::ifstream in(root_ / std::filesystem::u8path(path), std::ios::binary);
        if (!in) return {};
        std::vector<uint8_t> bytes(static_cast<size_t>(*count));
        if (!bytes.empty() && !in.read(reinterpret_cast<char*>(bytes.data()), bytes.size())) return {};
        return bytes;
    }
#ifdef _WIN32
    std::optional<std::span<const uint8_t>> view(const std::string& path) override {
        if (!exists(path)) return {};
        std::lock_guard lock(view_mutex_);
        auto found = views_.find(path);
        if (found == views_.end()) {
            auto mapping = std::make_unique<View>();
            if (!mapping->open(root_ / std::filesystem::u8path(path), 0)) return {};
            found = views_.emplace(path, std::move(mapping)).first;
        }
        return std::span<const uint8_t>(found->second->data, size_t(found->second->size));
    }
#endif
    bool exists(const std::string& path) override { return files_.contains(path); }
    bool has_directory(const std::string& path) override { return directories_.contains(path); }
    std::optional<uint64_t> size(const std::string& path) override {
        const auto it = files_.find(path);
        if (it == files_.end()) return {};
        return it->second;
    }
    std::vector<std::string> list(bool include_directories) override {
        std::vector<std::string> names;
        names.reserve(files_.size() + (include_directories ? directories_.size() : 0));
        if (include_directories)
            for (const auto& dir : directories_) names.push_back(dir + "/");
        for (const auto& [name, size] : files_) names.push_back(name);
        return names;
    }

private:
    std::filesystem::path root_;
    std::map<std::string, uint64_t> files_;
    std::unordered_set<std::string> directories_;
#ifdef _WIN32
    std::mutex view_mutex_;
    std::map<std::string, std::unique_ptr<View>> views_;
#endif
};

// --- plist -----------------------------------------------------------------

std::string xml_unescape(std::string s) {
    const std::pair<const char*, const char*> table[] = {{"&lt;", "<"}, {"&gt;", ">"}, {"&quot;", "\""}, {"&apos;", "'"}, {"&amp;", "&"}};
    for (auto [from, to] : table) {
        size_t p = 0;
        while ((p = s.find(from, p)) != std::string::npos) {
            s.replace(p, std::strlen(from), to);
            p += std::strlen(to);
        }
    }
    return s;
}

void parse_xml_plist(const std::string& x, std::map<std::string, std::string>& out, PlistStringArrays* arrays) {
    // Only top-level <key>K</key><string>V</string> pairs are needed here.
    size_t p = 0;
    int depth = 0;
    while ((p = x.find('<', p)) != std::string::npos) {
        if (x.compare(p, 6, "<dict>") == 0) { ++depth; p += 6; continue; }
        if (x.compare(p, 7, "</dict>") == 0) { --depth; p += 7; continue; }
        if (depth == 1 && x.compare(p, 5, "<key>") == 0) {
            const size_t ke = x.find("</key>", p);
            if (ke == std::string::npos) break;
            const std::string key = xml_unescape(x.substr(p + 5, ke - p - 5));
            size_t v = x.find('<', ke + 6);
            if (arrays && v != x.npos && x.compare(v, 7, "<array>") == 0) {
                std::vector<std::string> values;
                auto at = x.find_first_not_of(" \t\r\n", v + 7);
                while (at != x.npos && x.compare(at, 8, "<string>") == 0) {
                    auto end = x.find("</string>", at + 8);
                    if (end == x.npos) break;
                    values.push_back(xml_unescape(x.substr(at + 8, end - at - 8)));
                    at = x.find_first_not_of(" \t\r\n", end + 9);
                }
                if (at != x.npos && x.compare(at, 8, "</array>") == 0) (*arrays)[key] = std::move(values);
            }
            if (v != std::string::npos && x.compare(v, 8, "<string>") == 0) {
                const size_t ve = x.find("</string>", v);
                if (ve == std::string::npos) break;
                out[key] = xml_unescape(x.substr(v + 8, ve - v - 8));
                p = ve + 9;
                continue;
            }
            p = ke + 6;
            continue;
        }
        ++p;
    }
}

struct BPlist {
    std::span<const uint8_t> d;
    unsigned off_size = 0, ref_size = 0;
    uint64_t num_objects = 0, offset_table = 0;

    uint64_t be(uint64_t at, unsigned n) const {
        uint64_t v = 0;
        for (unsigned i = 0; i < n && at + i < d.size(); ++i) v = (v << 8) | d[at + i];
        return v;
    }
    uint64_t obj_offset(uint64_t ref) const { return ref < num_objects ? be(offset_table + ref * off_size, off_size) : d.size(); }
    std::optional<uint64_t> root() {
        if (d.size() < 40 || std::memcmp(d.data(), "bplist00", 8)) return {};
        const uint64_t t = d.size() - 32;
        off_size = d[t + 6];
        ref_size = d[t + 7];
        num_objects = be(t + 8, 8);
        const uint64_t top = be(t + 16, 8);
        offset_table = be(t + 24, 8);
        if (!off_size || off_size > 8 || !ref_size || ref_size > 8 || offset_table > t ||
            num_objects > (t - offset_table) / off_size || top >= num_objects) return {};
        return top;
    }
    // Returns marker, payload start and count.
    bool header(uint64_t off, uint8_t& type, uint64_t& start, uint64_t& count) const {
        if (off >= offset_table || off < 8) return false;
        const uint8_t m = d[off];
        type = m >> 4;
        count = m & 0xf;
        start = off + 1;
        if (count == 0xf && (type == 0x5 || type == 0x6 || type == 0xA || type == 0xD)) {
            if (start >= offset_table) return false;
            const uint8_t im = d[start];
            if ((im >> 4) != 1 || (im & 0xf) > 3) return false;
            const unsigned n = 1u << (im & 0xf);
            if (offset_table - start - 1 < n) return false;
            count = be(start + 1, n);
            start += 1 + n;
        }
        const unsigned stride = type == 6 ? 2 : type == 0xa ? ref_size : type == 0xd ? 2 * ref_size : 1;
        return count <= (offset_table - start) / stride;
    }
    std::optional<std::string> string(uint64_t ref) const {
        uint8_t t;
        uint64_t s, n;
        if (!header(obj_offset(ref), t, s, n)) return std::nullopt;
        if (t == 0x5) return std::string(reinterpret_cast<const char*>(d.data() + s), n);
        if (t == 0x6) {  // UTF-16BE -> UTF-8
            std::string out;
            for (uint64_t i = 0; i < n; ++i) {
                uint32_t c = uint32_t(be(s + i * 2, 2));
                if (c >= 0xD800 && c < 0xDC00 && i + 1 < n) {
                    const uint32_t lo = uint32_t(be(s + (i + 1) * 2, 2));
                    c = 0x10000 + ((c - 0xD800) << 10) + (lo - 0xDC00);
                    ++i;
                }
                if (c < 0x80) out += char(c);
                else if (c < 0x800) { out += char(0xC0 | (c >> 6)); out += char(0x80 | (c & 0x3f)); }
                else if (c < 0x10000) { out += char(0xE0 | (c >> 12)); out += char(0x80 | ((c >> 6) & 0x3f)); out += char(0x80 | (c & 0x3f)); }
                else { out += char(0xF0 | (c >> 18)); out += char(0x80 | ((c >> 12) & 0x3f)); out += char(0x80 | ((c >> 6) & 0x3f)); out += char(0x80 | (c & 0x3f)); }
            }
            return out;
        }
        return std::nullopt;
    }
    template<class F> bool dictionary(uint64_t ref, F field) const {
        uint8_t t;
        uint64_t start, count;
        if (!header(obj_offset(ref), t, start, count) || t != 0xd) return false;
        for (uint64_t i = 0; i < count; ++i) {
            auto key = string(be(start + i * ref_size, ref_size));
            const auto value = be(start + (count + i) * ref_size, ref_size);
            if (!key || value >= num_objects || !field(*key, value)) return false;
        }
        return true;
    }
    std::optional<uint64_t> member(uint64_t ref, std::string_view key) const {
        std::optional<uint64_t> result;
        if (!dictionary(ref, [&](const std::string& name, uint64_t value) {
            if (name == key) {
                if (result) return false;
                result = value;
            }
            return true;
        })) return {};
        return result;
    }
};

void parse_binary_plist(const std::vector<uint8_t>& d, std::map<std::string, std::string>& out, PlistStringArrays* arrays) {
    BPlist b{d};
    const auto top = b.root();
    if (!top) return;
    uint8_t type;
    uint64_t s, n;
    if (!b.header(b.obj_offset(*top), type, s, n) || type != 0xD) return;
    for (uint64_t i = 0; i < n; ++i) {
        const uint64_t kref = b.be(s + i * b.ref_size, b.ref_size);
        const uint64_t vref = b.be(s + (n + i) * b.ref_size, b.ref_size);
        auto k = b.string(kref);
        auto v = b.string(vref);
        if (k && v) out[*k] = *v;
        if (arrays && k && !v) {
            uint8_t kind;
            uint64_t start, count;
            if (!b.header(b.obj_offset(vref), kind, start, count) || kind != 0xa) continue;
            std::vector<std::string> values;
            for (uint64_t j = 0; j < count; ++j) {
                auto item = b.string(b.be(start + j * b.ref_size, b.ref_size));
                if (!item) break;
                values.push_back(std::move(*item));
            }
            if (values.size() == count) (*arrays)[*k] = std::move(values);
        }
    }
}

}  // namespace

std::optional<LaunchdLibraryTree> read_launchd_library_tree(std::span<const uint8_t> plist) {
    BPlist b{plist};
    const auto root = b.root();
    if (!root) return {};
    const auto tree = b.member(*root, "SystemLibraryTreeState");
    LaunchdLibraryTree result;
    // 21D61 launchd 0x100019b94 calls xpc_bundle_populate on the sealed
    // tree entry for a framework executable. Keep the per-path grouping.
    if (!tree || !b.dictionary(*tree, [&](const std::string& path, uint64_t record) {
        auto [it, inserted] = result.try_emplace(path);
        uint8_t type;
        uint64_t start, count;
        auto children = b.member(record, "_serviceBundles");
        if (!inserted || !children || !b.header(b.obj_offset(*children), type, start, count) || type != 0xa)
            return false;
        for (uint64_t i = 0; i < count; ++i) {
            const auto child = b.be(start + i * b.ref_size, b.ref_size);
            const auto exe = b.member(child, "_executablePath"), info = b.member(child, "_infoPlist");
            if (!exe || !info) return false;
            const auto name = b.member(*info, "CFBundleIdentifier"), xpc = b.member(*info, "XPCService");
            if (!name || !xpc) return false;
            auto identifier = b.string(*name), executable = b.string(*exe);
            const auto scope = b.member(*xpc, "ServiceType");
            auto service_type = scope ? b.string(*scope) : std::optional<std::string>("Application");
            if (!identifier || identifier->empty() || !executable || executable->empty() || !service_type) return false;
            LaunchdServiceBundle service{std::move(*identifier), std::move(*executable)};
            service.system = *service_type == "System";
            service.supported = *service_type == "Application" || service.system;
            if (!b.dictionary(*xpc, [&](const std::string& key, uint64_t ref) {
                if (service.system && key == "_RoleAccount") {
                    auto role = b.string(ref);
                    if (!role || role->empty()) {
                        // 21D61 also carries conditional role dictionaries.
                        // Preserve discovery until their predicates can be evaluated.
                        service.supported = false;
                        return true;
                    }
                    service.role_account = *role;
                    return service.configuration.emplace(key, std::move(*role)).second;
                }
                if (key == "ServiceType" || key == "RunLoopType" || key == "_ProcessType") {
                    auto text = b.string(ref);
                    if (!text) return false;
                    // libxpc chooses the run loop from the returned dictionary.
                    // The child here is an ordinary application task.
                    if (key == "_ProcessType" && *text != "App") service.supported = false;
                    return service.configuration.emplace(key,std::move(*text)).second;
                }
                if (key == "_HighBitsASLR" || key == "_MultipleInstances") {
                    const auto at = b.obj_offset(ref);
                    if (at >= b.offset_table || (b.d[at] != 8 && b.d[at] != 9)) return false;
                    const bool value = b.d[at] == 9;
                    if (key == "_MultipleInstances") service.multiple_instances = value;
                    // xnu-10002.81.5 mach_loader.c applies IMGPF_HIGH_BITS_ASLR
                    // to anywhere allocations only under __x86_64__. Our guest is arm64.
                    return service.configuration.emplace(key,value).second;
                }
                // Properties such as _AllowedClients must be
                // enforced before this job can start. Keep its discovery record.
                service.supported = false;
                return true;
            })) return false;
            it->second.push_back(std::move(service));
        }
        return true;
    })) return {};
    return result;
}

std::unique_ptr<Bundle> Bundle::open(const std::string& path, std::string& error, const std::filesystem::path& cache) {
    std::filesystem::path p = std::filesystem::u8path(path);
    try {
        if (std::filesystem::is_directory(p)) return std::make_unique<DirBundle>(p);
    } catch (const std::filesystem::filesystem_error& e) {
        error = e.what();
        return nullptr;
    }
    auto z = std::make_unique<ZipBundle>();
    if (!z->init(path, error)) return nullptr;
    if (!cache.empty()) z->unpack(path, cache); // otherwise files are extracted as they are opened
    return z;
}

std::map<std::string, std::string> read_info_plist(const std::vector<uint8_t>& data, PlistStringArrays* arrays) {
    std::map<std::string, std::string> out;
    if (data.size() >= 8 && std::memcmp(data.data(), "bplist00", 8) == 0)
        parse_binary_plist(data, out, arrays);
    else
        parse_xml_plist(std::string(data.begin(), data.end()), out, arrays);
    return out;
}

}  // namespace ipa
