#include "library.h"
#include <QCryptographicHash>
#include <QDir>
#include <QFileInfo>
#include <QJsonArray>
#include <QSet>
#include <stdexcept>
#include <vector>
#include <windows.h>
#include <winsqlite/winsqlite3.h>

namespace {
void fail(const QString &why) { throw std::runtime_error(why.toStdString()); }
QString digest(const QString &name) {
    return QString::fromLatin1(QCryptographicHash::hash(name.toUtf8(), QCryptographicHash::Sha256).toHex());
}
void eraseTree(const QString &path) {
    const auto wide = QDir::toNativeSeparators(path).toStdWString();
    DWORD attr = GetFileAttributesW(wide.c_str());
    if (attr == INVALID_FILE_ATTRIBUTES) {
        auto code = GetLastError();
        if (code == ERROR_FILE_NOT_FOUND || code == ERROR_PATH_NOT_FOUND)
            return;
        fail("无法访问：" + path);
    }
    const bool directory = attr & FILE_ATTRIBUTE_DIRECTORY;
    if (directory && !(attr & FILE_ATTRIBUTE_REPARSE_POINT)) {
        const QDir folder(path);
        for (const auto &child :
             folder.entryInfoList(QDir::AllEntries | QDir::Hidden | QDir::System | QDir::NoDotAndDotDot))
            eraseTree(child.absoluteFilePath());
    }
    if (!(directory ? RemoveDirectoryW(wide.c_str()) : DeleteFileW(wide.c_str())))
        fail("无法删除文件，请关闭占用它的程序，再重试卸载：" + path);
}

struct Database {
    sqlite3 *db = nullptr;
    explicit Database(const QString &path) {
        requirePlainPath(path);
        if (sqlite3_open_v2(path.toUtf8().constData(), &db, SQLITE_OPEN_READWRITE, nullptr) != SQLITE_OK) {
            sqlite3_close(db);
            fail("无法打开钥匙串数据库：" + path);
        }
        sqlite3_busy_timeout(db, 1500);
    }
    ~Database() { sqlite3_close(db); }
    void exec(const char *sql) {
        if (sqlite3_exec(db, sql, nullptr, nullptr, nullptr) != SQLITE_OK)
            fail("钥匙串清理失败：" + QString::fromUtf8(sqlite3_errmsg(db)));
    }
};

void clearKeychain(const QString &path, const QString &id) {
    if (!QFileInfo::exists(path))
        return;
    Database store(path);
    store.exec("PRAGMA secure_delete=ON; BEGIN IMMEDIATE;"
               "CREATE TABLE IF NOT EXISTS item_owners(item_id INTEGER PRIMARY KEY,bundle TEXT NOT NULL);"
               "CREATE TRIGGER IF NOT EXISTS drop_item_owner AFTER DELETE ON items BEGIN "
               "DELETE FROM item_owners WHERE item_id=OLD.id; END;");
    sqlite3_stmt *raw = nullptr;
    // Older databases tracked access groups only. Match a private bundle group or its
    // ten-character signing prefix. Other creators and unattributed shared groups survive.
    const char *sql = "DELETE FROM items WHERE id IN (SELECT item_id FROM item_owners WHERE bundle=?1) "
                      "OR (NOT EXISTS(SELECT 1 FROM item_owners WHERE item_id=items.id) AND "
                      "(agrp=?1 OR (substr(agrp,11)='.'||?1 AND substr(agrp,1,10) NOT GLOB '*[^A-Z0-9]*')))";
    if (sqlite3_prepare_v2(store.db, sql, -1, &raw, nullptr) != SQLITE_OK)
        fail("无法读取钥匙串项目：" + QString::fromUtf8(sqlite3_errmsg(store.db)));
    std::unique_ptr<sqlite3_stmt, decltype(&sqlite3_finalize)> stmt(raw, sqlite3_finalize);
    const auto bytes = id.toUtf8();
    if (sqlite3_bind_text(raw, 1, bytes.constData(), bytes.size(), SQLITE_TRANSIENT) != SQLITE_OK ||
        sqlite3_step(raw) != SQLITE_DONE)
        fail("无法清理应用钥匙串：" + QString::fromUtf8(sqlite3_errmsg(store.db)));
    store.exec("COMMIT");
}
} // namespace

void requirePlainPath(const QString &path) {
    const DWORD attr = GetFileAttributesW(reinterpret_cast<LPCWSTR>(path.utf16()));
    if (attr != INVALID_FILE_ATTRIBUTES && (attr & FILE_ATTRIBUTE_REPARSE_POINT))
        fail("目录或数据库是链接，请先核对实际位置：" + path);
}

QString Library::removalRecord(const QString &slot) const {
    return appRoot() + "/installed/.removed/" + digest(QDir::cleanPath(slot).toCaseFolded()) + ".json";
}

std::shared_ptr<void> Library::appLease(const QString &id, bool exclusive) const {
    const QString locks = appRoot() + "/installed/.locks";
    if (!QDir().mkpath(locks))
        fail("无法创建应用锁目录");
    const auto file = (locks + "/" + digest(id)).toStdWString();
    HANDLE handle = CreateFileW(file.c_str(), GENERIC_READ, exclusive ? 0 : FILE_SHARE_READ, nullptr, OPEN_ALWAYS,
                                FILE_ATTRIBUTE_NORMAL, nullptr);
    if (handle == INVALID_HANDLE_VALUE)
        fail("应用正在运行、卸载或锁文件无法访问。请关闭该游戏后重试。");
    return std::shared_ptr<void>(handle, [](void *p) { CloseHandle(p); });
}

void Library::rememberDevice(const QString &id, const QString &device) const {
    const auto folder = appRoot() + "/installed/.devices/" + digest(id);
    if (!QDir().mkpath(folder))
        fail("无法记录应用使用的设备目录");
    const auto file = folder + "/" + digest(device.toCaseFolded()) + ".json";
    if (!QFileInfo::exists(file))
        saveObject(file, {{"device", device}});
}

QString Library::checkedSlot(const Entry &entry) const {
    const QFileInfo app(entry.path);
    const QString slot = app.absolutePath();
    const QString group = QFileInfo(slot).absolutePath();
    const QString installed = appRoot() + "/installed";
    if (group != installed + "/apps" && group != installed + "/games")
        fail("此条目没有受管理的安装目录");
    requirePlainPath(installed);
    requirePlainPath(group);
    requirePlainPath(slot);
    requirePlainPath(entry.path);
    return slot;
}

void Library::uninstall(const Entry &entry, const QJsonObject &state) const {
    const QFileInfo app(entry.path);
    const QString slot = checkedSlot(entry);
    const QString installed = appRoot() + "/installed";
    const auto record = removalRecord(slot);
    requirePlainPath(QFileInfo(record).absolutePath());
    const auto pending = readObject(record);
    const auto metadata = pending.isEmpty() ? readObject(slot + "/install.json") : QJsonObject{};
    const auto id = metadata.value("bundleId").toString(pending.value("id").toString(entry.id));
    if (id.isEmpty() || (!entry.id.isEmpty() && entry.id != id) ||
        metadata.value("app").toString(pending.value("app").toString()) != app.fileName())
        fail("无法确认此安装记录对应的应用标识，未执行卸载。");
    auto lease = appLease(id, true);
    const QString history = installed + "/.devices/" + digest(id);
    requirePlainPath(installed + "/.devices");
    requirePlainPath(history);
    QStringList devices{devicePath(state)};
    for (const auto &file : QDir(history).entryInfoList({"*.json"}, QDir::Files)) {
        requirePlainPath(file.absoluteFilePath());
        devices.append(readObject(file.absoluteFilePath()).value("device").toString());
    }
    const QString defaults = appRoot() + "/sandboxes/native-devices";
    requirePlainPath(defaults);
    for (const auto &device : QDir(defaults).entryInfoList(QDir::Dirs | QDir::NoDotAndDotDot | QDir::NoSymLinks))
        devices.append(device.absoluteFilePath());
    for (const auto &v : pending.value("devices").toArray())
        devices.append(v.toString());
    QSet<QString> distinct;
    QStringList resolved;
    for (const auto &device : devices) {
        if (!QDir::isAbsolutePath(device))
            fail("设备存档路径无效");
        const auto path = QDir::cleanPath(QDir::fromNativeSeparators(device));
        if (!distinct.contains(path.toCaseFolded())) {
            distinct.insert(path.toCaseFolded());
            resolved.append(path);
        }
    }
    devices = resolved;
    // Legacy players do not hold the Studio lease. Their SQLite file handles
    // deny this exclusive read; retain our handle until data removal finishes.
    std::vector<std::shared_ptr<void>> held;
    for (const auto &device : devices) {
        if (!QDir::isAbsolutePath(device))
            fail("设备存档路径无效");
        requirePlainPath(device);
        const QString volumes = device + "/volumes";
        const QString volume = volumes + "/" + digest(id);
        requirePlainPath(volumes);
        requirePlainPath(volume);
        const QString db = volume + "/volume.sqlite3";
        if (QFileInfo::exists(db)) {
            requirePlainPath(db);
            HANDLE h = CreateFileW(db.toStdWString().c_str(), GENERIC_READ, FILE_SHARE_DELETE, nullptr,
                                   OPEN_EXISTING, 0, nullptr);
            if (h == INVALID_HANDLE_VALUE)
                fail("应用存档仍在使用，请关闭该应用后重试。");
            held.emplace_back(h, [](void *p) { CloseHandle(p); });
        }
    }
    if (!QDir().mkpath(QFileInfo(record).absolutePath()))
        fail("无法保存卸载记录");
    saveObject(record, {{"id", id},
                        {"title", entry.title},
                        {"app", app.fileName()},
                        {"devices", QJsonArray::fromStringList(devices)}});
    for (const auto &device : devices) {
        clearKeychain(device + "/keychain.sqlite3", id);
        const QDir volume(device + "/volumes/" + digest(id));
        for (const auto &file :
             volume.entryInfoList(QDir::AllEntries | QDir::Hidden | QDir::System | QDir::NoDotAndDotDot)) {
            if (file.fileName() != "volume-before-external-files.sqlite3")
                eraseTree(file.absoluteFilePath());
        }
    }
    held.clear();
    for (const auto &device : devices) {
        const QDir volume(device + "/volumes/" + digest(id));
        if (volume.exists() && !QFileInfo::exists(volume.filePath("volume-before-external-files.sqlite3")))
            eraseTree(volume.absolutePath());
    }
    eraseTree(history);
    // Keep the receipt available for a retry if a resource is still held by an editor.
    eraseTree(app.absoluteFilePath());
    eraseTree(slot);
}
