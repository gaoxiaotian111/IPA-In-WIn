#include "vendor_identifier.h"
#include <windows.h>
#include <bcrypt.h>
#include <winsqlite/winsqlite3.h>
#include <cstring>
#include <memory>
#include <stdexcept>

namespace ipa {
std::array<uint8_t, 16> vendor_identifier(const std::filesystem::path& state, const std::string& bundle) {
    if (state.empty() || bundle.empty() || bundle.front() == '.' || bundle.back() == '.' ||
        bundle.find("..") != std::string::npos || bundle.find_first_not_of(
            "0123456789ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz.-") != std::string::npos)
        throw std::runtime_error("missing or invalid application bundle identifier or device state");
    // Apple UIDevice.identifierForVendor, non-App-Store installation (iOS 7+).
    const auto vendor = bundle.substr(0, bundle.rfind('.'));
    std::filesystem::create_directories(state);
    const auto file = (state / "vendor-identifiers.sqlite3").u8string();
    sqlite3* raw = nullptr;
    int status = sqlite3_open_v2(reinterpret_cast<const char*>(file.c_str()), &raw,
                                 SQLITE_OPEN_READWRITE | SQLITE_OPEN_CREATE, nullptr);
    std::unique_ptr<sqlite3, decltype(&sqlite3_close)> db(raw, sqlite3_close);
    auto check = [&](int code) {
        if (code != SQLITE_OK) throw std::runtime_error(raw ? sqlite3_errmsg(raw) : "cannot open device state");
    };
    check(status);
    check(sqlite3_busy_timeout(raw, 10000));
    check(sqlite3_exec(raw, "BEGIN IMMEDIATE", nullptr, nullptr, nullptr));
    check(sqlite3_exec(raw, "CREATE TABLE IF NOT EXISTS vendor_ids "
        "(vendor TEXT PRIMARY KEY, identifier BLOB NOT NULL CHECK(length(identifier)=16))",
        nullptr, nullptr, nullptr));
    auto prepare = [&](const char* sql) {
        sqlite3_stmt* statement = nullptr;
        check(sqlite3_prepare_v2(raw, sql, -1, &statement, nullptr));
        std::unique_ptr<sqlite3_stmt, decltype(&sqlite3_finalize)> result(statement, sqlite3_finalize);
        check(sqlite3_bind_text(statement, 1, vendor.c_str(), -1, SQLITE_TRANSIENT));
        return result;
    };
    std::array<uint8_t, 16> uuid{};
    auto query = prepare("SELECT identifier FROM vendor_ids WHERE vendor=?");
    status = sqlite3_step(query.get());
    if (status == SQLITE_ROW) {
        if (sqlite3_column_type(query.get(), 0) != SQLITE_BLOB || sqlite3_column_bytes(query.get(), 0) != uuid.size())
            throw std::runtime_error("invalid persisted vendor identifier");
        std::memcpy(uuid.data(), sqlite3_column_blob(query.get(), 0), uuid.size());
    } else if (status == SQLITE_DONE) {
        if (BCryptGenRandom(nullptr, uuid.data(), ULONG(uuid.size()), BCRYPT_USE_SYSTEM_PREFERRED_RNG) != 0)
            throw std::runtime_error("cannot generate virtual-device vendor UUID");
        uuid[6] = (uuid[6] & 0x0f) | 0x40;
        uuid[8] = (uuid[8] & 0x3f) | 0x80;
        auto insert = prepare("INSERT INTO vendor_ids(vendor,identifier) VALUES(?,?)");
        check(sqlite3_bind_blob(insert.get(), 2, uuid.data(), int(uuid.size()), SQLITE_TRANSIENT));
        if (sqlite3_step(insert.get()) != SQLITE_DONE) throw std::runtime_error(sqlite3_errmsg(raw));
    } else throw std::runtime_error(sqlite3_errmsg(raw));
    query.reset();
    check(sqlite3_exec(raw, "COMMIT", nullptr, nullptr, nullptr));
    return uuid;
}
}
