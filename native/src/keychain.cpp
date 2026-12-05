#include "keychain.h"
#include "cpu.h"
#include "guest_process.h"
#include <windows.h>
#include <bcrypt.h>
#include <dpapi.h>
#include <winsqlite/winsqlite3.h>
#include <array>
#include <cstdio>
#include <cstring>
#include <memory>
#include <stdexcept>

namespace ipa {
using Key = std::array<uint8_t, 32>;
struct KeychainDatabase {
    sqlite3* db = nullptr;
    Key key{};
    explicit KeychainDatabase(const std::filesystem::path& state) {
        if (state.empty()) throw std::runtime_error("no device state directory");
        std::filesystem::create_directories(state);
        const auto file = (state / "keychain.sqlite3").u8string();
        try {
            check(sqlite3_open_v2(reinterpret_cast<const char*>(file.c_str()), &db, SQLITE_OPEN_READWRITE | SQLITE_OPEN_CREATE, nullptr));
            check(sqlite3_busy_timeout(db, 10000));
            run("PRAGMA synchronous=FULL; PRAGMA secure_delete=ON; BEGIN IMMEDIATE;"
                "CREATE TABLE IF NOT EXISTS master(protected BLOB NOT NULL);"
                "CREATE TABLE IF NOT EXISTS items(id INTEGER PRIMARY KEY AUTOINCREMENT, class TEXT NOT NULL, agrp TEXT NOT NULL,"
                "primary_key BLOB NOT NULL, sealed BLOB NOT NULL, UNIQUE(class, primary_key));"
                "CREATE TABLE IF NOT EXISTS item_owners(item_id INTEGER PRIMARY KEY, bundle TEXT NOT NULL);"
                "CREATE TRIGGER IF NOT EXISTS drop_item_owner AFTER DELETE ON items BEGIN "
                "DELETE FROM item_owners WHERE item_id=OLD.id; END");
            open_key();
            run("COMMIT");
        } catch (...) { SecureZeroMemory(key.data(), key.size()); sqlite3_close(db); throw; }
    }
    ~KeychainDatabase() { SecureZeroMemory(key.data(), key.size()); sqlite3_close(db); }
    void check(int status) { if (status != SQLITE_OK) throw std::runtime_error(db ? sqlite3_errmsg(db) : "cannot open the keychain"); }
    void run(const char* sql) { check(sqlite3_exec(db, sql, nullptr, nullptr, nullptr)); }
    void open_key();
};
namespace {
struct Query {
    KeychainDatabase& owner;
    sqlite3_stmt* row = nullptr;
    Query(KeychainDatabase& d, const char* sql) : owner(d) { d.check(sqlite3_prepare_v2(d.db, sql, -1, &row, nullptr)); }
    ~Query() { sqlite3_finalize(row); }
    void text(int i, std::string_view s) { owner.check(sqlite3_bind_text(row, i, s.data(), int(s.size()), SQLITE_TRANSIENT)); }
    void blob(int i, std::span<const uint8_t> b) { owner.check(sqlite3_bind_blob64(row, i, b.data(), b.size(), SQLITE_TRANSIENT)); }
    void integer(int i, int64_t v) { owner.check(sqlite3_bind_int64(row, i, v)); }
    int step() {
        const int status = sqlite3_step(row);
        if (status != SQLITE_ROW && status != SQLITE_DONE && status != SQLITE_CONSTRAINT) owner.check(status);
        return status;
    }
    std::span<const uint8_t> bytes(int i) {
        const auto* p = static_cast<const uint8_t*>(sqlite3_column_blob(row, i));
        return {p, size_t(sqlite3_column_bytes(row, i))};
    }
};
void random(std::span<uint8_t> out) {
    if (BCryptGenRandom(nullptr, out.data(), ULONG(out.size()), BCRYPT_USE_SYSTEM_PREFERRED_RNG) < 0) throw std::runtime_error("random bytes");
}
} // namespace
void KeychainDatabase::open_key() {
    Query query(*this, "SELECT protected FROM master");
    DATA_BLOB out{};
    if (query.step() == SQLITE_ROW) {
        const auto stored = query.bytes(0);
        DATA_BLOB in{DWORD(stored.size()), const_cast<BYTE*>(stored.data())};
        if (!CryptUnprotectData(&in, nullptr, nullptr, nullptr, nullptr, CRYPTPROTECT_UI_FORBIDDEN, &out))
            throw std::runtime_error("the stored key belongs to another Windows user or computer (error " + std::to_string(GetLastError()) + ")");
        const bool ok = out.cbData == key.size();
        if (ok) std::memcpy(key.data(), out.pbData, key.size());
        SecureZeroMemory(out.pbData, out.cbData);
        LocalFree(out.pbData);
        if (!ok) throw std::runtime_error("stored key size");
        return;
    }
    random(key);
    DATA_BLOB in{DWORD(key.size()), key.data()};
    if (!CryptProtectData(&in, L"IPA runtime keychain", nullptr, nullptr, nullptr, CRYPTPROTECT_UI_FORBIDDEN, &out))
        throw std::runtime_error("CryptProtectData error " + std::to_string(GetLastError()));
    Query insert(*this, "INSERT INTO master VALUES(?)");
    insert.blob(1, {out.pbData, out.cbData});
    LocalFree(out.pbData);
    if (insert.step() != SQLITE_DONE) throw std::runtime_error("cannot store the key");
}

namespace {
// Nonce (12 bytes), tag (16 bytes), AES-256-GCM text. The row's other columns are authenticated.
std::vector<uint8_t> cipher(const Key& key, bool seal, std::span<const uint8_t> in, const std::vector<uint8_t>& row) {
    constexpr size_t kNonce = 12, kTag = 16, kHead = kNonce + kTag;
    if (!seal && in.size() < kHead) throw std::runtime_error("truncated item");
    std::vector<uint8_t> out(seal ? in.size() + kHead : in.size() - kHead);
    std::array<uint8_t, kHead> head;
    if (seal) random(std::span(head).first(kNonce));
    else std::memcpy(head.data(), in.data(), kHead);
    BCRYPT_AUTHENTICATED_CIPHER_MODE_INFO mode;
    BCRYPT_INIT_AUTH_MODE_INFO(mode);
    mode.pbNonce = head.data();
    mode.cbNonce = kNonce;
    mode.pbTag = head.data() + kNonce;
    mode.cbTag = kTag;
    mode.pbAuthData = const_cast<PUCHAR>(row.data());
    mode.cbAuthData = ULONG(row.size());
    BCRYPT_KEY_HANDLE handle = nullptr;
    NTSTATUS status = BCryptGenerateSymmetricKey(BCRYPT_AES_GCM_ALG_HANDLE, &handle, nullptr, 0, const_cast<PUCHAR>(key.data()), ULONG(key.size()), 0);
    ULONG wrote = 0;
    if (status >= 0) status = seal
        ? BCryptEncrypt(handle, const_cast<PUCHAR>(in.data()), ULONG(in.size()), &mode, nullptr, 0, out.data() + kHead, ULONG(in.size()), &wrote, 0)
        : BCryptDecrypt(handle, const_cast<PUCHAR>(in.data() + kHead), ULONG(out.size()), &mode, nullptr, 0, out.data(), ULONG(out.size()), &wrote, 0);
    if (handle) BCryptDestroyKey(handle);
    if (status < 0) throw std::runtime_error(seal ? "cannot encrypt an item" : "damaged item");
    if (seal) std::memcpy(out.data(), head.data(), kHead);
    return out;
}
std::vector<uint8_t> authenticated(std::string_view item_class, std::string_view group, std::span<const uint8_t> primary_key) {
    std::vector<uint8_t> row(item_class.begin(), item_class.end());
    row.insert(row.end(), primary_key.begin(), primary_key.end());
    row.insert(row.end(), group.begin(), group.end());
    return row;
}
template<class Operation>
auto with_keychain(Process& process, Operation operation) {
    std::lock_guard lock(process.keychain_mutex);
    auto& db = process.keychain_database;
    if (!db) db = std::make_shared<KeychainDatabase>(process.opts.device_state);
    try { return operation(*db); }
    catch (...) {
        db.reset(); // all statements have unwound; closing rolls back any open transaction
        throw;
    }
}

std::vector<uint8_t> load_keychain(KeychainDatabase& database, std::string_view item_class, const std::vector<std::string>& groups) {
    std::string sql = "SELECT id,agrp,primary_key,sealed FROM items WHERE class=? AND agrp IN (";
    for (size_t i = 0; i < groups.size(); ++i) sql += i ? ",?" : "?";
    Query query(database, (sql + ") ORDER BY id").c_str());
    query.text(1, item_class);
    for (size_t i = 0; i < groups.size(); ++i) query.text(int(i) + 2, groups[i]);
    std::vector<uint8_t> records;
    while (query.step() == SQLITE_ROW) {
        const auto group = query.bytes(1);
        const auto item = cipher(database.key, false, query.bytes(3),
                                 authenticated(item_class, {reinterpret_cast<const char*>(group.data()), group.size()}, query.bytes(2)));
        const IPAKeychainRecord record{sqlite3_column_int64(query.row, 0), item.size()};
        const auto* p = reinterpret_cast<const uint8_t*>(&record);
        records.insert(records.end(), p, p + sizeof record);
        records.insert(records.end(), item.begin(), item.end());
    }
    return records;
}

int64_t commit_keychain(KeychainDatabase& database, std::span<const uint8_t> changes, const std::string& bundle) {
    int64_t result = 1;
    database.run("BEGIN IMMEDIATE");
    while (!changes.empty()) {
        IPAKeychainChange change;
        if (changes.size() < sizeof change) throw std::invalid_argument("keychain change");
        std::memcpy(&change, changes.data(), sizeof change);
        changes = changes.subspan(sizeof change);
        if (change.group_size > changes.size() || change.size > changes.size() - change.group_size || change.id < 0 || (!change.id && !change.size))
            throw std::invalid_argument("keychain change");
        const std::string_view item_class(change.item_class, 4), group(reinterpret_cast<const char*>(changes.data()), change.group_size);
        const auto item = changes.subspan(change.group_size, size_t(change.size));
        changes = changes.subspan(change.group_size + size_t(change.size));
        Query query(database, !item.size() ? "DELETE FROM items WHERE id=?1" : change.id
            ? "UPDATE items SET class=?2, agrp=?3, primary_key=?4, sealed=?5 WHERE id=?1"
            : "INSERT INTO items(id,class,agrp,primary_key,sealed) VALUES(?1,?2,?3,?4,?5)");
        if (change.id) query.integer(1, change.id);
        if (item.size()) {
            query.text(2, item_class);
            query.text(3, group);
            query.blob(4, change.primary_key);
            query.blob(5, cipher(database.key, true, item, authenticated(item_class, group, change.primary_key)));
        }
        if (query.step() == SQLITE_CONSTRAINT) {
            database.run("ROLLBACK");
            return 0;
        }
        if (!change.id) {
            result = sqlite3_last_insert_rowid(database.db);
            Query owner(database, "INSERT INTO item_owners(item_id,bundle) VALUES(?,?)");
            owner.integer(1, result);
            owner.text(2, bundle);
            owner.step();
        }
    }
    database.run("COMMIT");
    return result;
}
} // namespace

void keychain_call(Cpu& c, uint64_t op) {
    auto& mem = c.proc.mem;
    const auto& state = c.proc.opts.device_state;
    if (!c.proc.shim_attached) throw std::runtime_error("shim not attached");
    const auto failed = [&](const std::exception& e) { // the guest reports errSecIO
        std::fprintf(stderr, "[keychain] %s: %s\n", (state / "keychain.sqlite3").string().c_str(), e.what());
        c.set_x(0, uint64_t(-1));
    };
    if (op == IPAKeychainLoad) {
        const auto request = mem.load<IPAKeychainRequest>(c.x(0));
        if (!request || request->groups_size > 1 << 20) throw std::invalid_argument("request");
        std::string text(size_t(request->groups_size), 0);
        if (!mem.read(request->groups, text.data(), text.size())) throw std::invalid_argument("access groups");
        std::vector<std::string> groups;
        for (size_t at = 0; at < text.size(); at += groups.back().size() + 1) groups.emplace_back(text.c_str() + at);
        std::vector<uint8_t> records;
        try {
            records = with_keychain(c.proc, [&](KeychainDatabase& db) {
                return load_keychain(db, {request->item_class, 4}, groups);
            });
        }
        catch (const std::exception& e) { return failed(e); }
        if (records.size() <= request->capacity && !mem.write(request->records, records.data(), records.size()))
            throw std::invalid_argument("record buffer");
        c.set_x(0, records.size());
    } else {
        if (c.x(1) > 256 << 20) throw std::invalid_argument("size of the changes");
        std::vector<uint8_t> changes(size_t(c.x(1)));
        if (!mem.read(c.x(0), changes.data(), changes.size())) throw std::invalid_argument("changes");
        try { c.set_x(0, uint64_t(with_keychain(c.proc, [&](KeychainDatabase& db) { return commit_keychain(db, changes, c.proc.bundle_identifier); }))); }
        catch (const std::invalid_argument&) { throw; }
        catch (const std::exception& e) { failed(e); }
    }
}
} // namespace ipa
