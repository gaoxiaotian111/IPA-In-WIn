// Exercises the actual menu, confirmation, async cleanup and reinstallation in a disposable library.
#include "shelf.h"
#include "window.h"
#include <QtWidgets>
#include <stdexcept>
#include <winsqlite/winsqlite3.h>

namespace {
void require(bool value, const char *message) {
    if (!value)
        throw std::runtime_error(message);
}
void writeFixture(const QString &name) {
    require(QDir().mkpath(QFileInfo(name).absolutePath()), "cannot create fixture directory");
    QFile f(name);
    require(f.open(QIODevice::WriteOnly) && f.write("fixture") == 7, "cannot create fixture file");
}
} // namespace

void Studio::checkUninstall(const QString &source) {
    QTemporaryDir tmp;
    require(tmp.isValid(), "cannot create uninstall test directory");
    Library lib{tmp.path()};
    const auto archive = lib.appRoot() + "/apps/Fixture.ipa";
    require(QDir().mkpath(QFileInfo(archive).absolutePath()) && QFile::copy(source, archive),
            "cannot copy test IPA");
    const auto device = tmp.filePath("device");
    saveObject(lib.statePath(), {{"deviceState", device}});
    Studio studio(lib);
    studio.show();
    studio.load(true);
    QApplication::processEvents();
    require(studio.entries.size() == 1 && studio.current(), "fixture not installed");
    const Entry entry = *studio.current();
    const auto hash = QCryptographicHash::hash(entry.id.toUtf8(), QCryptographicHash::Sha256).toHex();
    const auto volume = device + "/volumes/" + hash;
    const auto previous = tmp.filePath("previous");
    lib.rememberDevice(entry.id, previous);
    writeFixture(previous + "/volumes/" + hash + "/files/save");
    writeFixture(volume + "/files/save");
    writeFixture(volume + "/volume.sqlite3");
    writeFixture(volume + "/volume-before-external-files.sqlite3");
    writeFixture(device + "/volumes/unrelated/files/save");

    sqlite3 *raw = nullptr;
    require(sqlite3_open((device + "/keychain.sqlite3").toUtf8().constData(), &raw) == SQLITE_OK,
            "open fixture keychain");
    std::unique_ptr<sqlite3, decltype(&sqlite3_close)> db(raw, sqlite3_close);
    require(sqlite3_exec(raw,
                         "CREATE TABLE items(id INTEGER PRIMARY KEY,agrp TEXT);"
                         "CREATE TABLE item_owners(item_id INTEGER PRIMARY KEY,bundle TEXT);"
                         "CREATE TABLE master(protected BLOB);INSERT INTO master VALUES(x'12');"
                         "INSERT INTO items VALUES(3,'shared'),(4,'shared'),(5,'unknown');"
                         "INSERT INTO item_owners VALUES(4,'unrelated');",
                         nullptr, nullptr, nullptr) == SQLITE_OK,
            "seed fixture keychain");
    char *seed = sqlite3_mprintf("INSERT INTO items VALUES(1,%Q),(2,'A123456789.'||%Q),(6,%Q);"
                                 "INSERT INTO item_owners VALUES(3,%Q),(6,'unrelated');",
                                 entry.id.toUtf8().constData(), entry.id.toUtf8().constData(),
                                 entry.id.toUtf8().constData(), entry.id.toUtf8().constData());
    const int seeded = sqlite3_exec(raw, seed, nullptr, nullptr, nullptr);
    sqlite3_free(seed);
    require(seeded == SQLITE_OK, "seed bundle-specific items");
    auto items = [&] {
        sqlite3_stmt *q = nullptr;
        require(sqlite3_prepare_v2(raw, "SELECT id FROM items ORDER BY id", -1, &q, nullptr) == SQLITE_OK,
                "read test rows");
        QList<int> ids;
        while (sqlite3_step(q) == SQLITE_ROW)
            ids.append(sqlite3_column_int(q, 0));
        sqlite3_finalize(q);
        return ids;
    };
    auto clickUninstall = [&](bool accept) {
        bool redLast = false, promptOK = false;
        QTimer::singleShot(0, &studio, [&] {
            auto *menu = qobject_cast<QMenu *>(QApplication::activePopupWidget());
            if (!menu)
                return;
            auto *last = menu->actions().last();
            if (last->text() != "卸载应用") {
                menu->close();
                return;
            }
            auto picture = menu->grab(menu->actionGeometry(last)).toImage();
            for (int y = 0; y < picture.height() && !redLast; ++y)
                for (int x = 0; x < picture.width(); ++x) {
                    QColor color = picture.pixelColor(x, y);
                    if (color.red() > 140 && color.red() > color.green() + 65 && color.red() > color.blue() + 60) {
                        redLast = true;
                        break;
                    }
                }
            QTimer::singleShot(0, &studio, [&] {
                auto *box = dynamic_cast<Dialog *>(QApplication::activeModalWidget());
                if (!box)
                    return;
                promptOK = box->text().contains(entry.title) && box->text().contains("钥匙串") &&
                           box->defaultButton() && box->defaultButton()->text() == "取消";
                for (auto *button : box->buttons()) {
                    if (button->text() == (accept ? "卸载" : "取消")) {
                        button->click();
                        return;
                    }
                }
                box->reject();
            });
            menu->setActiveAction(last);
            QKeyEvent key(QEvent::KeyPress, Qt::Key_Return, Qt::NoModifier);
            QApplication::sendEvent(menu, &key);
        });
        studio.contextMenu(studio.grid->visualItemRect(studio.grid->currentItem()).center());
        require(redLast && promptOK, "red uninstall action or confirmation failed");
    };
    clickUninstall(false);
    require(QFileInfo::exists(entry.path) && QFileInfo::exists(volume + "/files/save") && items().size() == 6,
            "cancel changed the installation");
    auto running = lib.appLease(entry.id, false);
    bool rejected = false;
    try {
        lib.uninstall(entry, readObject(lib.statePath()));
    } catch (const std::exception &) {
        rejected = true;
    }
    require(rejected && !QFileInfo::exists(lib.removalRecord(QFileInfo(entry.path).absolutePath())) &&
                items().size() == 6,
            "uninstall did not protect a running game");
    running.reset();
    clickUninstall(true);
    // Capture unexpected errors without hanging the offscreen test on a dialog.
    QString error;
    QTimer dismiss;
    QObject::connect(&dismiss, &QTimer::timeout, &studio, [&] {
        if (auto *box = dynamic_cast<Dialog *>(QApplication::activeModalWidget())) {
            error = box->text();
            box->reject();
        }
    });
    dismiss.start(50);
    QElapsedTimer elapsed;
    elapsed.start();
    while (studio.loading && elapsed.elapsed() < 12000) {
        QApplication::processEvents(QEventLoop::AllEvents, 20);
        QThread::msleep(5);
    }
    if (!error.isEmpty())
        throw std::runtime_error(error.toStdString());
    require(!studio.loading && studio.entries.isEmpty() && lib.scan().isEmpty(), "removed IPA reinstalled itself");
    require(!QFileInfo::exists(entry.path) && !QFileInfo::exists(volume + "/files") &&
                !QFileInfo::exists(volume + "/volume.sqlite3") &&
                !QFileInfo::exists(previous + "/volumes/" + hash) &&
                QFileInfo::exists(volume + "/volume-before-external-files.sqlite3") &&
                QFileInfo::exists(device + "/volumes/unrelated/files/save") && QFileInfo::exists(archive),
            "volume cleanup failed");
    require(items() == QList<int>({4, 5, 6}), "keychain cleanup did not respect ownership");
    require(lib.importFiles({archive}).isEmpty() && lib.scan().size() == 1, "explicit reinstall failed");
}
