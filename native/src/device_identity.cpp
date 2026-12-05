#include "device_identity.h"
#include <windows.h>
#include <bcrypt.h>
#include <winsqlite/winsqlite3.h>
#include <array>
#include <memory>
#include <stdexcept>
namespace ipa {
std::string device_udid(const std::filesystem::path& state, bool renew) {
    if (state.empty()) throw std::runtime_error("missing virtual device state");
    std::filesystem::create_directories(state);
    const auto file = (state / "device-identity.sqlite3").u8string();
    sqlite3* raw = nullptr;
    const int opened = sqlite3_open_v2(reinterpret_cast<const char*>(file.c_str()), &raw,
        SQLITE_OPEN_READWRITE | SQLITE_OPEN_CREATE, nullptr);
    std::unique_ptr<sqlite3, decltype(&sqlite3_close)> db(raw, sqlite3_close);
    auto check = [&](int code) { if (code != SQLITE_OK) throw std::runtime_error(raw ? sqlite3_errmsg(raw) : "device identity database unavailable"); };
    check(opened); check(sqlite3_busy_timeout(raw, 10000));
    check(sqlite3_exec(raw, "BEGIN IMMEDIATE", nullptr, nullptr, nullptr));
    check(sqlite3_exec(raw, "CREATE TABLE IF NOT EXISTS identity(model TEXT PRIMARY KEY, udid TEXT NOT NULL)", nullptr, nullptr, nullptr));
    auto prepare = [&](const char* sql) {
        sqlite3_stmt* statement = nullptr; check(sqlite3_prepare_v2(raw, sql, -1, &statement, nullptr));
        std::unique_ptr<sqlite3_stmt, decltype(&sqlite3_finalize)> result(statement, sqlite3_finalize);
        check(sqlite3_bind_text(statement, 1, device_model, -1, SQLITE_STATIC)); return result;
    };
    auto query = prepare("SELECT udid FROM identity WHERE model=?");
    const int status = sqlite3_step(query.get());
    std::string id;
    if (status == SQLITE_ROW && !renew) {
        if (sqlite3_column_type(query.get(), 0) != SQLITE_TEXT) throw std::runtime_error("invalid stored device UDID");
        id = reinterpret_cast<const char*>(sqlite3_column_text(query.get(), 0));
        if (id.size() != 25 || !id.starts_with(device_udid_prefix) ||
            id.find_first_not_of("0123456789ABCDEF", 9) != std::string::npos)
            throw std::runtime_error("invalid stored device UDID; explicit renewal required");
    } else if (status == SQLITE_ROW || status == SQLITE_DONE) {
        // Modern Apple device identifier: eight hex CPID digits, '-', and
        // sixteen hex ECID digits. libirecovery data/devices.txt maps D84AP
        // (iPhone16,2 / A17 Pro) to CPID 0x8130. This ECID is virtual/random.
        std::array<uint8_t, 8> random{};
        if (BCryptGenRandom(nullptr, random.data(), ULONG(random.size()), BCRYPT_USE_SYSTEM_PREFERRED_RNG))
            throw std::runtime_error("device identity random generator failed");
        id = device_udid_prefix;
        for (auto byte : random) { id += "0123456789ABCDEF"[byte >> 4]; id += "0123456789ABCDEF"[byte & 15]; }
        query.reset();
        auto save = prepare("INSERT INTO identity(model,udid) VALUES(?,?) ON CONFLICT(model) DO UPDATE SET udid=excluded.udid");
        check(sqlite3_bind_text(save.get(), 2, id.c_str(), -1, SQLITE_TRANSIENT));
        if (sqlite3_step(save.get()) != SQLITE_DONE) throw std::runtime_error(sqlite3_errmsg(raw));
    } else throw std::runtime_error(sqlite3_errmsg(raw));
    query.reset(); check(sqlite3_exec(raw, "COMMIT", nullptr, nullptr, nullptr));
    return id;
}
}
