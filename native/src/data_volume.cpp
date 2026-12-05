#include "kernel_files.h"
#include "guest_process.h"
#include "file_page.h"
#include <algorithm>
#include <array>
#include <cstring>
#include <climits>
#include <stdexcept>
#include <utility>
#ifdef _WIN32
#include <winsqlite/winsqlite3.h>
#else
#include <sqlite3.h>
#endif

namespace ipa {
namespace {
void sql_check(sqlite3* db, int rc) {
    if (rc != SQLITE_OK) throw std::runtime_error(db ? sqlite3_errmsg(db) : "cannot open application data volume");
}
void sql(sqlite3* db, const char* command) {
    sql_check(db, sqlite3_exec(db, command, nullptr, nullptr, nullptr));
}
struct Statement {
    sqlite3* db;
    sqlite3_stmt* row = nullptr;
    Statement(sqlite3* db, const char* query) : db(db) {
        sql_check(db, sqlite3_prepare_v2(db, query, -1, &row, nullptr));
    }
    ~Statement() { sqlite3_finalize(row); }
    void bind(int i, const std::string& s) { sql_check(db, sqlite3_bind_text(row, i, s.data(), int(s.size()), SQLITE_TRANSIENT)); }
    void integer(int i, int64_t v) { sql_check(db, sqlite3_bind_int64(row, i, v)); }
    void blob(int i, const std::vector<uint8_t>& bytes) {
        if (bytes.size() > INT_MAX) throw std::runtime_error("persisted vnode exceeds SQLite BLOB limit");
        sql_check(db, bytes.empty() ? sqlite3_bind_zeroblob(row, i, 0) :
                  sqlite3_bind_blob(row, i, bytes.data(), int(bytes.size()), SQLITE_TRANSIENT));
    }
    bool next() {
        int rc = sqlite3_step(row);
        if (rc == SQLITE_ROW) return true;
        if (rc != SQLITE_DONE) sql_check(db, rc);
        return false;
    }
    void execute() {
        if (next()) throw std::runtime_error("unexpected row during application volume update");
        sql_check(db, sqlite3_reset(row));
    }
    std::string text(int i) const {
        const auto* s = sqlite3_column_text(row, i);
        if (!s) throw std::runtime_error("missing application volume text");
        return {reinterpret_cast<const char*>(s), size_t(sqlite3_column_bytes(row, i))};
    }
    std::vector<uint8_t> bytes(int i) const {
        auto count = sqlite3_column_bytes(row, i);
        auto* data = static_cast<const uint8_t*>(sqlite3_column_blob(row, i));
        if (!count) return {};
        if (!data) throw std::runtime_error("unreadable application volume BLOB");
        return {data, data + count};
    }
};
std::string hex(std::span<const uint8_t> bytes) {
    std::string encoded;
    for (uint8_t b : bytes) {
        constexpr char digits[] = "0123456789abcdef";
        encoded.push_back(digits[b >> 4]);
        encoded.push_back(digits[b & 15]);
    }
    return encoded;
}
}

struct KernelFiles::VolumeStore {
    sqlite3* db = nullptr;
    std::filesystem::path directory;
    std::set<std::string> dirty;
    bool unsynced = false; // committed, but the log is not on the disk yet
    ~VolumeStore() { if (db) sqlite3_close(db); }
};
KernelFiles::KernelFiles() {
    // Studio supplies no input and captures the two output channels separately.
    for (int stream = 0; stream < 3; ++stream) {
        auto file = std::make_shared<OpenFile>();
        file->pipe = std::make_shared<Pipe>();
        file->pipe_inode = next_inode_++;
        file->pipe->writer_open = stream != 0;
        file->flags = stream ? 1 : 0; // bsd/sys/fcntl.h O_WRONLY or O_RDONLY
        file->output_stream = stream;
        allocate_fd({file});
    }
}
KernelFiles::~KernelFiles() = default;

bool KernelFiles::open_data_volume(Process& process, const std::filesystem::path& root, std::string& home, std::string& error) {
    try {
        const auto& bundle = process.bundle_identifier;
        if (bundle.empty()) throw std::runtime_error("application data volume requires CFBundleIdentifier");
        auto identity = sha256({reinterpret_cast<const uint8_t*>(bundle.data()), bundle.size()});
        auto directory = root / hex(identity);
        std::filesystem::create_directories(directory);
        auto file = (directory / "volume.sqlite3").u8string();
        auto store = std::make_unique<VolumeStore>();
        store->directory = directory / "files";
        std::filesystem::create_directories(store->directory);
        volume_directory_ = store->directory;
        int rc = sqlite3_open_v2(reinterpret_cast<const char*>(file.c_str()), &store->db,
                                 SQLITE_OPEN_READWRITE | SQLITE_OPEN_CREATE, nullptr);
        sqlite3* db = store->db;
        sql_check(db, rc);
        sql_check(db, sqlite3_busy_timeout(db, 1500));
        bool legacy_schema = false;
        { Statement columns(db, "PRAGMA table_info(nodes)");
          bool exists = false, external = false;
          while (columns.next()) { exists = true; external |= columns.text(1) == "payload"; }
          legacy_schema = exists && !external; }
        const auto backup_path = directory / "volume-before-external-files.sqlite3";
        if (legacy_schema && !std::filesystem::exists(backup_path)) {
            // SQLite backup takes a consistent read snapshot before migration.
            // Publish the recovery copy only after the backup has completed.
            auto temporary = backup_path; temporary += ".tmp";
            const auto utf8 = temporary.u8string();
            sqlite3* backup_raw = nullptr;
            int opened = sqlite3_open(reinterpret_cast<const char*>(utf8.c_str()), &backup_raw);
            std::unique_ptr<sqlite3, decltype(&sqlite3_close)> backup_db(backup_raw, sqlite3_close);
            sql_check(backup_raw, opened);
            auto copy = sqlite3_backup_init(backup_raw, "main", db, "main");
            if (!copy) throw std::runtime_error("cannot back up legacy data volume");
            int result = sqlite3_backup_step(copy, -1);
            int finished = sqlite3_backup_finish(copy);
            if (result != SQLITE_DONE) sql_check(backup_raw, result);
            sql_check(backup_raw, finished);
            backup_db.reset();
            std::filesystem::rename(temporary, backup_path);
        }
        // One live guest owns this application's vnode cache. SQLite holds
        // the exclusive lock across commits and releases it on process death.
        // With a write-ahead log, a commit survives the end of the process without
        // a wait for the disk. Only fsync and the orderly exit wait.
        sql(db, "PRAGMA locking_mode=EXCLUSIVE; PRAGMA journal_mode=WAL; PRAGMA synchronous=FULL; PRAGMA foreign_keys=ON; BEGIN EXCLUSIVE");
        sql(db, "CREATE TABLE IF NOT EXISTS container(bundle TEXT PRIMARY KEY,uuid TEXT NOT NULL);"
                "CREATE TABLE IF NOT EXISTS nodes(path TEXT PRIMARY KEY,inode INTEGER UNIQUE NOT NULL,"
                "directory INTEGER NOT NULL,mode INTEGER NOT NULL,uid INTEGER NOT NULL,gid INTEGER NOT NULL,"
                "created INTEGER NOT NULL,changed INTEGER NOT NULL,mtime INTEGER NOT NULL,bytes BLOB NOT NULL);"
                "CREATE TABLE IF NOT EXISTS attrs(path TEXT REFERENCES nodes(path) ON DELETE CASCADE,"
                "name TEXT,value BLOB NOT NULL,PRIMARY KEY(path,name));"
                "CREATE TABLE IF NOT EXISTS birth_times(path TEXT NOT NULL PRIMARY KEY REFERENCES nodes(path) ON DELETE CASCADE,"
                "seconds INTEGER NOT NULL,nanoseconds INTEGER NOT NULL);"
                "CREATE TABLE IF NOT EXISTS file_times(path TEXT NOT NULL PRIMARY KEY REFERENCES nodes(path) ON DELETE CASCADE,"
                "access_sec INTEGER NOT NULL,access_nsec INTEGER NOT NULL,modify_sec INTEGER NOT NULL,modify_nsec INTEGER NOT NULL)");
        bool has_payload = false;
        { Statement columns(db, "PRAGMA table_info(nodes)");
          while (columns.next()) if (columns.text(1) == "payload") has_payload = true; }
        if (!has_payload) sql(db, "ALTER TABLE nodes ADD COLUMN payload TEXT NOT NULL DEFAULT ''");
        std::string id;
        Statement manifest(db, "SELECT bundle,uuid FROM container");
        bool fresh = !manifest.next();
        if (fresh) {
            Statement uuid(db, "SELECT randomblob(16)");
            if (!uuid.next()) throw std::runtime_error("application container UUID unavailable");
            auto bytes = uuid.bytes(0);
            bytes[6] = (bytes[6] & 15) | 64;
            bytes[8] = (bytes[8] & 63) | 128;
            auto s = hex(bytes);
            id = s.substr(0,8) + "-" + s.substr(8,4) + "-" + s.substr(12,4) + "-" + s.substr(16,4) + "-" + s.substr(20);
            Statement insert(db, "INSERT INTO container VALUES(?,?)");
            insert.bind(1, bundle); insert.bind(2, id); insert.execute();
        } else {
            if (manifest.text(0) != bundle) throw std::runtime_error("application data volume identity mismatch");
            id = manifest.text(1);
            if (id.size() != 36 || id.find_first_not_of("0123456789abcdef-") != std::string::npos || manifest.next())
                throw std::runtime_error("invalid application container UUID");
        }
        home = "/var/mobile/Containers/Data/Application/" + id;
        // Do not SELECT the BLOB into SQLite's result buffer. Legacy content
        // is streamed through incremental BLOB I/O and retained until a later
        // successful metadata save. A crash before COMMIT leaves it readable.
        Statement nodes(db, "SELECT path,inode,directory,mode,uid,gid,created,changed,mtime,length(bytes),payload,rowid FROM nodes");
        while (nodes.next()) {
            auto path = nodes.text(0);
            if (path != "/private/var" && !path.starts_with("/private/var/"))
                throw std::runtime_error("invalid data-volume vnode path");
            auto n = std::make_shared<Node>();
            n->path = path; n->data_volume = true; n->device = 2;
            n->inode = sqlite3_column_int64(nodes.row, 1); n->directory = sqlite3_column_int(nodes.row, 2) == 1;
            n->symlink = sqlite3_column_int(nodes.row, 2) == 2;
            n->mode = sqlite3_column_int(nodes.row, 3); n->uid = sqlite3_column_int(nodes.row, 4);
            n->gid = sqlite3_column_int(nodes.row, 5); n->created_ns = sqlite3_column_int64(nodes.row, 6);
            n->changed_ns = sqlite3_column_int64(nodes.row, 7); n->mtime = sqlite3_column_int64(nodes.row, 8);
            n->payload = nodes.text(10);
            if (!n->payload.empty()) {
                if (n->directory || n->symlink || n->payload.size() != 32 ||
                    n->payload.find_first_not_of("0123456789abcdef") != std::string::npos)
                    throw std::runtime_error("invalid data-volume payload name");
                n->storage = std::make_shared<DataFile>(store->directory / n->payload, false);
            } else if (!n->directory) {
                const auto length = sqlite3_column_int(nodes.row, 9);
                sqlite3_blob* raw_blob = nullptr;
                sql_check(db, sqlite3_blob_open(db, "main", "nodes", "bytes", sqlite3_column_int64(nodes.row, 11), 0, &raw_blob));
                std::unique_ptr<sqlite3_blob, decltype(&sqlite3_blob_close)> blob(raw_blob, sqlite3_blob_close);
                if (n->symlink) {
                    n->bytes.resize(length);
                    if (length) sql_check(db, sqlite3_blob_read(raw_blob, n->bytes.data(), length, 0));
                } else {
                    Statement token(db, "SELECT lower(hex(randomblob(16)))");
                    if (!token.next()) throw std::runtime_error("payload identity unavailable");
                    n->payload = token.text(0);
                    n->storage = std::make_shared<DataFile>(store->directory / n->payload, true);
                    std::vector<uint8_t> buffer(1024 * 1024);
                    for (int at = 0; at < length;) {
                        const int count = std::min<int>(length - at, buffer.size());
                        sql_check(db, sqlite3_blob_read(raw_blob, buffer.data(), count, at));
                        n->storage->write(at, buffer.data(), count);
                        at += count;
                    }
                    n->storage->flush();
                    store->dirty.insert(path);
                }
            }
            if (n->symlink) {
                n->link.assign(n->bytes.begin(), n->bytes.end());
                n->bytes.clear();
                has_system_symlinks_ = true;
            }
            inode_numbers_[path] = n->inode;
            next_inode_ = std::max(next_inode_, n->inode + 1);
            namespace_paths_.insert(path);
        nodes_[path] = std::move(n);
        }
        Statement attrs(db, "SELECT path,name,value FROM attrs");
        while (attrs.next()) nodes_.at(attrs.text(0))->xattrs.emplace(attrs.text(1), attrs.bytes(2));
        Statement births(db, "SELECT path,seconds,nanoseconds FROM birth_times");
        while (births.next()) {
            nodes_.at(births.text(0))->birth_time = std::array<int64_t, 2>{
                sqlite3_column_int64(births.row, 1), sqlite3_column_int64(births.row, 2)};
        }
        Statement times(db, "SELECT path,access_sec,access_nsec,modify_sec,modify_nsec FROM file_times");
        while (times.next()) {
            auto& n = *nodes_.at(times.text(0));
            n.access_time = std::array<int64_t, 2>{
                sqlite3_column_int64(times.row, 1), sqlite3_column_int64(times.row, 2)};
            n.modification_time = std::array<int64_t, 2>{
                sqlite3_column_int64(times.row, 3), sqlite3_column_int64(times.row, 4)};
        }
        volume_ = std::move(store);
        // The initial migration commits only the reference, preserving each
        // original BLOB as a recovery copy until that vnode is modified.
        for (const auto& path : volume_->dirty) {
            Statement migrate(db, "UPDATE nodes SET payload=? WHERE path=?");
            migrate.bind(1, nodes_.at(path)->payload); migrate.bind(2, path); migrate.execute();
        }
        volume_->dirty.clear();
        // Volumes written before 2026-12 lack the directories that mkdir made, only their contents were saved.
        std::set<std::string> missing;
        for (const auto& [path, node] : nodes_) {
            if (!node->data_volume) continue;
            for (auto at = path.rfind('/'); at > std::strlen("/private/var/mobile/Containers/Data/Application/"); at = path.rfind('/', at - 1)) {
                auto directory = path.substr(0, at);
                if (at == std::string::npos || nodes_.contains(directory)) break;
                missing.insert(std::move(directory));
            }
        }
        for (const auto& path : missing) {
            add_file(path, {});
            auto& n = *nodes_.at(path);
            n.directory = n.data_volume = true;
            n.mode = 0755; n.device = 2;
            volume_->dirty.insert(path);
        }
        if (fresh) {
            const std::string canonical = "/private" + home;
            for (const std::string& p : std::vector<std::string>{"/private/var/mobile/Containers",
                "/private/var/mobile/Containers/Data", "/private/var/mobile/Containers/Data/Application",
                canonical, canonical + "/Documents", canonical + "/Library", canonical + "/Library/Preferences",
                canonical + "/Library/Caches", canonical + "/tmp"}) {
                add_file(p, {});
                auto& n = *nodes_.at(p);
                n.directory = n.data_volume = true;
                n.mode = 0755; n.device = 2;
                volume_->dirty.insert(p);
            }
            if (!flush_volume()) throw std::runtime_error("initial application directories could not be saved");
        }
        else sql(db, "COMMIT");
        remove_unused(std::filesystem::exists(backup_path));
        return true;
    } catch (const std::exception& e) {
        error = std::string("open application data volume: ") + e.what();
        return false;
    }
}

// Contents that no committed name refers to: files that were deleted, or written
// by a process that ended before the next commit. The lock is held, so nothing
// else creates files here.
void KernelFiles::remove_unused(bool has_backup) {
    std::set<std::string> used;
    for (const auto& [_, node] : nodes_)
        if (!node->payload.empty()) used.insert(node->payload);
    std::error_code error;
    for (const auto& entry : std::filesystem::directory_iterator(volume_->directory, error)) {
        const auto name = entry.path().filename().string();
        if (name.size() == 32 && name.find_first_not_of("0123456789abcdef") == std::string::npos && !used.contains(name))
            std::filesystem::remove(entry.path(), error);
    }
    sqlite3* db = volume_->db;
    if (has_backup) sql(db, "UPDATE nodes SET bytes=zeroblob(0) WHERE payload<>'' AND length(bytes)>0"); // moved to files
    Statement unused(db, "SELECT freelist_count*page_size FROM pragma_freelist_count, pragma_page_size");
    const bool large = unused.next() && sqlite3_column_int64(unused.row, 0) > 64 << 20;
    sqlite3_reset(unused.row);
    if (large) sql(db, "VACUUM; PRAGMA wal_checkpoint(TRUNCATE)");
}

void KernelFiles::dirty_path(const std::string& path) {
    if (volume_) volume_->dirty.insert(path);
}
void KernelFiles::prepare_file(Node& n) {
    if (!volume_ || !n.data_volume || n.directory || n.symlink || n.storage) return;
    Statement token(volume_->db, "SELECT lower(hex(randomblob(16)))");
    if (!token.next()) throw std::runtime_error("payload identity unavailable");
    n.payload = token.text(0);
    n.storage = std::make_shared<DataFile>(volume_->directory / n.payload, true);
    if (!n.bytes.empty()) n.storage->write(0, n.bytes.data(), n.bytes.size());
    std::vector<uint8_t>().swap(n.bytes);
    dirty_path(n.path);
}
bool KernelFiles::flush_volume(Node* only, bool durable) { // Caller owns the fd table or is preparing exec.
    if (!volume_) return true;
    auto& store = *volume_;
    sqlite3* db = store.db;
    try {
    auto flush_file = [&](Node& n) {
        if (!n.storage) return;
        for (const auto& [at, page] : n.shared_pages)
            if (at < n.size()) n.storage->write(at, page->data(), std::min<uint64_t>(16384, n.size() - at));
        if (durable) n.storage->flush();
    };
    // fsync/close flush the requested vnode, including an unlinked open file.
    // Process shutdown flushes all live namespace entries. Metadata remains
    // transactional, but another large file's payload is not recopied/flushed.
    if (only) flush_file(*only);
    else for (const auto& [_, n] : nodes_) flush_file(*n);
    // ARM64 fastmem writes bypass the syscall layer. Its mapped vnodes
    // are candidates for each explicit durability boundary.
    for (const auto& weak : mapped_files_) if (auto n = weak.lock()) {
        if (only && only != n.get()) continue;
        auto it = nodes_.find(n->path);
        if (it != nodes_.end() && it->second == n) store.dirty.insert(n->path);
    }
    if (store.dirty.empty()) {
        if (durable && std::exchange(store.unsynced, false)) sql(db, "PRAGMA wal_checkpoint(FULL)");
        return true;
    }
        if (sqlite3_get_autocommit(db)) sql(db, durable ? "PRAGMA synchronous=FULL; BEGIN IMMEDIATE" : "PRAGMA synchronous=NORMAL; BEGIN IMMEDIATE");
        Statement remove(db, "DELETE FROM nodes WHERE path=?");
        Statement save(db, "INSERT INTO nodes(path,inode,directory,mode,uid,gid,created,changed,mtime,bytes,payload) VALUES(?,?,?,?,?,?,?,?,?,?,?)");
        Statement attr(db, "INSERT INTO attrs VALUES(?,?,?)");
        Statement birth(db, "INSERT INTO birth_times(path,seconds,nanoseconds) VALUES(?,?,?)");
        Statement times(db, "INSERT INTO file_times(path,access_sec,access_nsec,modify_sec,modify_nsec) VALUES(?,?,?,?,?)");
        // Remove every old name before inserting renamed nodes. The inode
        // uniqueness constraint then also covers renames onto existing files.
        for (const auto& path : store.dirty) { remove.bind(1, path); remove.execute(); }
        for (const auto& path : store.dirty) {
            auto it = nodes_.find(path);
            if (it == nodes_.end() || !it->second->data_volume) continue;
            auto& n = *it->second;
            const bool had_storage = bool(n.storage);
            prepare_file(n);
            if (!had_storage && n.storage) flush_file(n);
            else if (!n.storage && !n.shared_pages.empty()) n.read_bytes(0, n.bytes.data(), n.size());
            save.bind(1, path); save.integer(2,n.inode); save.integer(3,n.symlink ? 2 : n.directory); save.integer(4,n.mode);
            save.integer(5,n.uid); save.integer(6,n.gid); save.integer(7,n.created_ns);
            save.integer(8,n.changed_ns); save.integer(9,n.mtime);
            save.blob(10,n.symlink ? std::vector<uint8_t>(n.link.begin(), n.link.end()) : n.bytes);
            save.bind(11,n.payload); save.execute();
            if (n.birth_time) {
                birth.bind(1, path);
                birth.integer(2, (*n.birth_time)[0]);
                birth.integer(3, (*n.birth_time)[1]);
                birth.execute();
            }
            if (n.access_time || n.modification_time) {
                const auto access = n.access_time.value_or(n.stat_time());
                const auto modified = n.modification_time.value_or(n.stat_time());
                times.bind(1, path);
                times.integer(2, access[0]);
                times.integer(3, access[1]);
                times.integer(4, modified[0]);
                times.integer(5, modified[1]);
                times.execute();
            }
            for (const auto& [name,value] : n.xattrs) {
                attr.bind(1,path); attr.bind(2,name); attr.blob(3,value); attr.execute();
            }
        }
        sql(db, "COMMIT");
        store.dirty.clear();
        store.unsynced = !durable;
        return true;
    } catch (const std::exception& e) {
        sqlite3_exec(db, "ROLLBACK", nullptr, nullptr, nullptr);
        std::fprintf(stderr, "[vfs] application data commit failed: %s\n", e.what());
        return false;
    }
}
bool KernelFiles::save_data_volume() {
    std::lock_guard lock(mutex_);
    return flush_volume();
}
}
