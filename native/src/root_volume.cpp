#include "root_volume.h"

#include <algorithm>
#include <bit>
#include <cstring>
#include <fstream>
#include <map>
#include <sstream>

#ifdef _WIN32
#define WIN32_LEAN_AND_MEAN
#define NOMINMAX
#include <windows.h>
#else
#include <fcntl.h>
#include <sys/mman.h>
#include <sys/stat.h>
#include <unistd.h>
#endif

namespace ipa {

namespace {

// POSIX ustar numeric field (octal, NUL/space terminated); GNU base-256 when the high bit is set.
uint64_t number(const uint8_t* p, size_t n) {
    if (p[0] & 0x80) {
        uint64_t v = p[0] & 0x7F;
        for (size_t i = 1; i < n; ++i) v = (v << 8) | p[i];
        return v;
    }
    uint64_t v = 0;
    for (size_t i = 0; i < n && p[i]; ++i) {
        if (p[i] == ' ') continue;
        if (p[i] < '0' || p[i] > '7') break;
        v = v * 8 + (p[i] - '0');
    }
    return v;
}

std::string field(const uint8_t* p, size_t n) {
    size_t len = 0;
    while (len < n && p[len]) ++len;
    return std::string(reinterpret_cast<const char*>(p), len);
}

std::string normalize(const std::string& raw) {
    std::istringstream in(raw);
    std::vector<std::string> parts;
    for (std::string part; std::getline(in, part, '/');) {
        if (part.empty() || part == ".") continue;
        if (part == "..") {
            if (!parts.empty()) parts.pop_back();
        } else {
            parts.push_back(std::move(part));
        }
    }
    std::string out;
    for (auto& part : parts) out += "/" + part;
    return out.empty() ? "/" : out;
}

// pax extended header records: "<len> key=value\n"
void parse_pax(const uint8_t* p, uint64_t n, std::map<std::string, std::string>& out) {
    uint64_t at = 0;
    while (at < n) {
        uint64_t len = 0, i = at;
        while (i < n && p[i] >= '0' && p[i] <= '9') len = len * 10 + (p[i++] - '0');
        if (!len || at + len > n || i >= n || p[i] != ' ') return;
        const std::string record(reinterpret_cast<const char*>(p + i + 1), size_t(at + len - i - 2));
        const auto eq = record.find('=');
        if (eq != std::string::npos) out[record.substr(0, eq)] = record.substr(eq + 1);
        at += len;
    }
}

}  // namespace

// The directory as one block of memory: header, records sorted by path, a hash
// table of record numbers, the members of each directory in archive order, text.
struct RootVolume::Header {
    char magic[8];
    uint64_t archive_size, archive_time;
    uint64_t records, slots, children, text;
};
namespace {
constexpr char kIndexMagic[8] = {'I','P','A','R','O','O','T','1'};
struct Record {
    uint64_t offset, size, inode;
    int64_t mtime;
    uint32_t mode, uid, gid, type;
    uint32_t path_offset, path_size, link_offset, link_size;
    uint32_t first_child, children;
};
uint64_t hash(std::string_view s) {
    uint64_t h = 0xcbf29ce484222325ull;
    for (unsigned char c : s) h = (h ^ c) * 0x100000001b3ull;
    return h ^ (h >> 32);
}
} // namespace

struct RootVolume::Scan {
    struct Item {
        Type type = Type::File;
        uint64_t offset = 0, size = 0;
        uint32_t mode = 0, uid = 0, gid = 0;
        int64_t mtime = 0;
        uint64_t inode = 0;
        std::string link;
    };
    std::map<std::string, Item> entries;
    std::map<std::string, std::vector<std::string>> children;
    uint64_t next_inode = 0x10000000;  // distinct from the in-memory vnode numbers

    Scan() {
        Item root;
        root.type = Type::Directory;
        root.mode = 0755;
        root.inode = next_inode++;
        entries.emplace("/", root);
    }
    void ensure_parents(const std::string& path) {
        std::string cur = path;
        while (cur != "/") {
            const auto slash = cur.rfind('/');
            const std::string parent = slash == 0 ? "/" : cur.substr(0, slash);
            const std::string name = cur.substr(slash + 1);
            auto& kids = children[parent];
            if (std::find(kids.begin(), kids.end(), name) == kids.end()) kids.push_back(name);
            if (entries.count(parent)) break;
            Item dir;
            dir.type = Type::Directory;
            dir.mode = 0755;
            dir.inode = next_inode++;
            entries.emplace(parent, dir);
            cur = parent;
        }
    }
    void add(std::string path, Item e) {
        path = normalize(path);
        auto it = entries.find(path);
        if (it != entries.end()) {
            // Later members replace earlier ones (tar semantics); keep the inode.
            e.inode = it->second.inode;
            it->second = std::move(e);
            return;
        }
        e.inode = next_inode++;
        entries.emplace(path, std::move(e));
        if (path != "/") ensure_parents(path);
    }
    std::vector<uint8_t> serialize(uint64_t archive_size, uint64_t archive_time) const {
        std::vector<Record> records;
        std::map<std::string_view, uint32_t> numbers;
        std::string text;
        for (const auto& [path, e] : entries) {
            numbers.emplace(path, uint32_t(records.size()));
            Record r{e.offset, e.size, e.inode, e.mtime, e.mode, e.uid, e.gid, uint32_t(e.type)};
            r.path_offset = uint32_t(text.size());
            r.path_size = uint32_t(path.size());
            text += path;
            r.link_offset = uint32_t(text.size());
            r.link_size = uint32_t(e.link.size());
            text += e.link;
            records.push_back(r);
        }
        std::vector<uint32_t> members;
        for (const auto& [directory, names] : children) {
            auto& r = records[numbers.at(directory)];
            r.first_child = uint32_t(members.size());
            r.children = uint32_t(names.size());
            for (const auto& name : names) members.push_back(numbers.at((directory == "/" ? "" : directory) + "/" + name));
        }
        std::vector<uint32_t> slots(std::bit_ceil(records.size() * 2));
        for (const auto& [path, number] : numbers) {
            size_t at = hash(path) & (slots.size() - 1);
            while (slots[at]) at = (at + 1) & (slots.size() - 1);
            slots[at] = number + 1;
        }
        Header header{{}, archive_size, archive_time, records.size(), slots.size(), members.size(), text.size()};
        std::memcpy(header.magic, kIndexMagic, sizeof kIndexMagic);
        std::vector<uint8_t> bytes;
        const auto append = [&](const void* data, size_t size) {
            const auto* p = static_cast<const uint8_t*>(data);
            bytes.insert(bytes.end(), p, p + size);
        };
        append(&header, sizeof header);
        append(records.data(), records.size() * sizeof(Record));
        append(slots.data(), slots.size() * 4);
        append(members.data(), members.size() * 4);
        append(text.data(), text.size());
        return bytes;
    }
};

RootVolume::~RootVolume() {
#ifdef _WIN32
    if (index_view_) UnmapViewOfFile(index_view_);
    if (index_handle_) CloseHandle(index_handle_);
    if (base_) UnmapViewOfFile(base_);
    if (map_handle_) CloseHandle(map_handle_);
    if (file_handle_) CloseHandle(file_handle_);
#else
    if (base_) munmap(const_cast<uint8_t*>(base_), size_);
#endif
}

bool RootVolume::attach(const uint8_t* bytes, uint64_t size) {
    Header h;
    if (size < sizeof h) return false;
    std::memcpy(&h, bytes, sizeof h);
    if (std::memcmp(h.magic, kIndexMagic, sizeof kIndexMagic) || h.archive_size != size_ || h.archive_time != stamp_ ||
        !h.records || h.records > UINT32_MAX || !std::has_single_bit(h.slots) || h.slots <= h.records || h.slots > UINT32_MAX ||
        h.children > UINT32_MAX || h.text > UINT32_MAX ||
        size != sizeof h + h.records * sizeof(Record) + h.slots * 4 + h.children * 4 + h.text) return false;
    records_ = bytes + sizeof h;
    slots_ = reinterpret_cast<const uint32_t*>(records_ + h.records * sizeof(Record));
    child_indices_ = slots_ + h.slots;
    text_ = reinterpret_cast<const char*>(child_indices_ + h.children);
    count_ = h.records;
    slot_mask_ = h.slots - 1;
    text_size_ = h.text;
    return true;
}

bool RootVolume::use_index(const std::filesystem::path& file) {
#ifdef _WIN32
    HANDLE h = CreateFileW(file.c_str(), GENERIC_READ, FILE_SHARE_READ | FILE_SHARE_DELETE, nullptr, OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL, nullptr);
    if (h == INVALID_HANDLE_VALUE) return false;
    LARGE_INTEGER size{};
    GetFileSizeEx(h, &size);
    HANDLE m = size.QuadPart ? CreateFileMappingW(h, nullptr, PAGE_READONLY, 0, 0, nullptr) : nullptr;
    CloseHandle(h);
    if (!m) return false;
    const auto* view = static_cast<const uint8_t*>(MapViewOfFile(m, FILE_MAP_READ, 0, 0, 0));
    if (view && attach(view, uint64_t(size.QuadPart))) {
        index_view_ = view;
        index_handle_ = m;
        return true;
    }
    if (view) UnmapViewOfFile(view);
    CloseHandle(m);
    return false;
#else
    std::ifstream in(file, std::ios::binary);
    if (!in) return false;
    index_memory_.assign(std::istreambuf_iterator<char>(in), {});
    return attach(index_memory_.data(), index_memory_.size());
#endif
}

bool RootVolume::open(const std::filesystem::path& tar, std::string& error) {
#ifdef _WIN32
    HANDLE h = CreateFileW(tar.wstring().c_str(), GENERIC_READ, FILE_SHARE_READ, nullptr, OPEN_EXISTING,
                           FILE_ATTRIBUTE_NORMAL, nullptr);
    if (h == INVALID_HANDLE_VALUE) {
        error = "cannot open root volume archive";
        return false;
    }
    LARGE_INTEGER size;
    GetFileSizeEx(h, &size);
    size_ = uint64_t(size.QuadPart);
    HANDLE m = CreateFileMappingW(h, nullptr, PAGE_READONLY, 0, 0, nullptr);
    if (!m) {
        CloseHandle(h);
        error = "cannot map root volume archive";
        return false;
    }
    base_ = static_cast<const uint8_t*>(MapViewOfFile(m, FILE_MAP_READ, 0, 0, 0));
    FILETIME written{};
    GetFileTime(h, nullptr, nullptr, &written);
    stamp_ = (uint64_t(written.dwHighDateTime) << 32) | written.dwLowDateTime;
    file_handle_ = h;
    map_handle_ = m;
#else
    int fd = ::open(tar.c_str(), O_RDONLY);
    if (fd < 0) {
        error = "cannot open root volume archive";
        return false;
    }
    struct stat st;
    fstat(fd, &st);
    size_ = uint64_t(st.st_size);
    stamp_ = uint64_t(st.st_mtime);
    void* d = mmap(nullptr, size_, PROT_READ, MAP_PRIVATE, fd, 0);
    ::close(fd);
    base_ = d == MAP_FAILED ? nullptr : static_cast<const uint8_t*>(d);
#endif
    if (!base_) {
        error = "cannot map root volume archive view";
        return false;
    }

    const auto index = std::filesystem::path(tar).replace_extension(".index");
    if (use_index(index)) return true;
    Scan scan;
    std::string long_name, long_link;
    std::map<std::string, std::string> pax, global_pax;
    uint64_t at = 0;
    while (at + 512 <= size_) {
        const uint8_t* h = base_ + at;
        bool zero = true;
        for (int i = 0; i < 512 && zero; ++i) zero = h[i] == 0;
        if (zero) break;  // end-of-archive marker
        const uint64_t size = number(h + 124, 12);
        const char type = char(h[156]);
        const uint64_t data = at + 512;
        const uint64_t next = data + ((size + 511) & ~uint64_t(511));
        if (next > size_) {
            error = "root volume archive is truncated";
            return false;
        }
        if (type == 'L') {  // GNU long name for the next member
            long_name = field(base_ + data, size_t(size));
        } else if (type == 'K') {
            long_link = field(base_ + data, size_t(size));
        } else if (type == 'x') {
            parse_pax(base_ + data, size, pax);
        } else if (type == 'g') {
            parse_pax(base_ + data, size, global_pax);
        } else {
            std::string name = field(h, 100);
            const std::string prefix = std::memcmp(h + 257, "ustar", 5) == 0 ? field(h + 345, 155) : std::string();
            if (!prefix.empty()) name = prefix + "/" + name;
            if (!long_name.empty()) name = long_name;
            std::string link = field(h + 157, 100);
            if (!long_link.empty()) link = long_link;
            uint64_t file_size = size;
            for (auto* m : {&global_pax, &pax}) {
                if (auto p = m->find("path"); p != m->end()) name = p->second;
                if (auto p = m->find("linkpath"); p != m->end()) link = p->second;
                if (auto p = m->find("size"); p != m->end()) file_size = std::stoull(p->second);
            }
            Scan::Item e;
            e.mode = uint32_t(number(h + 100, 8)) & 07777;
            e.uid = uint32_t(number(h + 108, 8));
            e.gid = uint32_t(number(h + 116, 8));
            e.mtime = int64_t(number(h + 136, 12));
            switch (type) {
            case '0': case '\0': case '7':
                e.type = Type::File;
                e.offset = data;
                e.size = file_size;
                scan.add(name, std::move(e));
                break;
            case '5':
                e.type = Type::Directory;
                scan.add(name, std::move(e));
                break;
            case '2':
                e.type = Type::Symlink;
                e.link = link;
                e.size = link.size();
                scan.add(name, std::move(e));
                break;
            case '1':  // hard link: same data as an earlier member
                if (const auto target = scan.entries.find(normalize(link)); target != scan.entries.end()) {
                    auto copy = target->second;
                    scan.add(name, std::move(copy));
                }
                break;
            default:
                break;  // devices/fifos are not part of the system volume snapshot
            }
            long_name.clear();
            long_link.clear();
            pax.clear();
        }
        at = next;
    }
    index_memory_ = scan.serialize(size_, stamp_);
    {
        auto partial = index;
        partial += ".tmp";
        std::ofstream out(partial, std::ios::binary | std::ios::trunc);
        out.write(reinterpret_cast<const char*>(index_memory_.data()), std::streamsize(index_memory_.size()));
        const bool written = bool(out.flush());
        out.close();
        std::error_code ec;
        if (written) std::filesystem::rename(partial, index, ec);
        else std::filesystem::remove(partial, ec);
    }
    if (!attach(index_memory_.data(), index_memory_.size())) {
        error = "root volume index is inconsistent";
        return false;
    }
    return true;
}

std::optional<RootVolume::Entry> RootVolume::find(const std::string& path) const {
    for (size_t at = hash(path) & slot_mask_;; at = (at + 1) & slot_mask_) {
        const uint32_t number = slots_[at];
        if (!number || number > count_) return std::nullopt;
        Record r;
        std::memcpy(&r, records_ + size_t(number - 1) * sizeof r, sizeof r);
        if (r.path_offset > text_size_ || r.path_size > text_size_ - r.path_offset || r.link_offset > text_size_ ||
            r.link_size > text_size_ - r.link_offset || r.offset > size_) return std::nullopt;
        if (std::string_view(text_ + r.path_offset, r.path_size) != path) continue;
        Entry e;
        e.type = Type(r.type);
        e.offset = r.offset;
        e.size = r.size;
        e.mode = r.mode;
        e.uid = r.uid;
        e.gid = r.gid;
        e.mtime = r.mtime;
        e.inode = r.inode;
        e.link = {text_ + r.link_offset, r.link_size};
        e.path_offset = r.path_offset;
        e.path_size = r.path_size;
        e.first_child = r.first_child;
        e.children = r.children;
        return e;
    }
}

std::vector<std::string_view> RootVolume::children(const std::string& dir) const {
    std::vector<std::string_view> names;
    const auto e = find(dir);
    if (!e) return names;
    names.reserve(e->children);
    for (uint32_t i = 0; i < e->children; ++i) {
        Record r;
        const uint32_t number = child_indices_[e->first_child + i];
        if (number >= count_) break;
        std::memcpy(&r, records_ + size_t(number) * sizeof r, sizeof r);
        const std::string_view path(text_ + r.path_offset, r.path_size);
        names.push_back(path.substr(path.rfind('/') + 1));
    }
    return names;
}

}  // namespace ipa
