#include "macho.h"
#include "widgets.h"
#include "window.h"
#include <QtConcurrent>
#include <QtWidgets>
#include <stdexcept>

namespace {
void fail(const QString &text) { throw std::runtime_error(text.toStdString()); }

QString pluginFolder(const Library &lib, const Entry &entry) {
    const auto slot = lib.checkedSlot(entry);
    if (!QFileInfo(entry.path).isDir() ||
        readObject(slot + "/install.json").value("app").toString() != QFileInfo(entry.path).fileName() ||
        QFileInfo::exists(lib.removalRecord(slot)))
        fail("此安装目录不可用，请刷新应用库。");
    const QString parent = entry.path + "/PlugIns";
    const QString folder = parent + "/IPAStudioDebug";
    requirePlainPath(parent);
    requirePlainPath(folder);
    return folder;
}

bool isLibraryName(const QString &name) {
    return !name.isEmpty() && QFileInfo(name).fileName() == name && !name.contains(':') && !name.contains('\\') &&
           name.endsWith(".dylib", Qt::CaseInsensitive);
}
} // namespace

QStringList Library::debugLibraries(const Entry &entry) const {
    return QDir(pluginFolder(*this, entry)).entryList({"*.dylib"}, QDir::Files | QDir::NoSymLinks, QDir::Name);
}

void Library::addDebugLibrary(const Entry &entry, const QString &source) const {
    auto lease = appLease(entry.id, true);
    const QString folder = pluginFolder(*this, entry);
    const auto current = inspectPackage(entry.path, false);
    if (!current.error.isEmpty() || current.id != entry.id)
        fail("此安装目录的应用标识已改变，请刷新应用库。");
    const QString name = QFileInfo(source).fileName();
    if (!isLibraryName(name))
        fail("请选择 .dylib 文件。");
    const QString dest = folder + "/" + name;
    if (QFileInfo::exists(dest))
        fail("同名动态库已存在，请先移除已有版本。");
    QFile file(source);
    if (!file.open(QIODevice::ReadOnly))
        fail(file.errorString());
    const qint64 length = file.size();
    if (length <= 0)
        fail("动态库文件为空。");
    std::vector<uint8_t> bytes(static_cast<size_t>(length));
    if (file.read(reinterpret_cast<char *>(bytes.data()), length) != length)
        fail("无法完整读取动态库。");
    const auto parsed = ipa::macho::parse(bytes, true);
    if (!parsed.image || parsed.image->filetype != ipa::macho::MH_DYLIB || parsed.image->platform != 2 || parsed.image->encrypted)
        fail("请选择未加密的 iPhone 设备版 ARM64 Mach-O 动态库。");
    if (!QDir().mkpath(folder))
        fail("无法创建调试插件目录。");
    QTemporaryFile out(folder + "/.adding-XXXXXX");
    if (!out.open() || out.write(reinterpret_cast<const char *>(bytes.data()), length) != length || !out.flush())
        fail("无法写入动态库：" + out.errorString());
    out.close();
    if (!out.rename(dest))
        fail("无法保存动态库：" + out.errorString());
    out.setAutoRemove(false);
}

void Library::removeDebugLibrary(const Entry &entry, const QString &name) const {
    auto lease = appLease(entry.id, true);
    if (!isLibraryName(name))
        fail("动态库文件名无效。");
    const QString path = pluginFolder(*this, entry) + "/" + name;
    requirePlainPath(path);
    QFile file(path);
    if (!file.remove())
        fail("无法移除动态库：" + file.errorString());
}

void Studio::debugSettings(const Entry &entry) {
    Dialog dialog(this, "注入设置", 520);
    dialog.setWindowTitle("注入设置，" + entry.title);
    const auto current = inspectPackage(entry.path, false);
    const bool supported = current.error.isEmpty() && current.id == entry.id;
    dialog.say(supported ? "下面的动态库会在 " + entry.title + " 下次启动时加载。新增或移除前，先关闭这个应用。"
                         : "这个安装目录用不了。关闭此窗口，再刷新应用库。");
    auto *list = new QListWidget;
    list->setObjectName("libraries");
    list->setAccessibleName("已配置的动态库");
    list->setFixedHeight(172);
    dialog.body->addWidget(list);
    auto *empty = new QLabel("还没有添加动态库");
    empty->setObjectName("soft");
    empty->setAlignment(Qt::AlignCenter);
    empty->setWordWrap(true);
    empty->setFixedHeight(172);
    dialog.body->addWidget(empty);
    auto *remove = dialog.addButton("移除所选", Button::Ghost, -1);
    auto *add = dialog.addButton("添加动态库…", Button::Plate, -1);
    dialog.setDefault(dialog.addButton("完成", Button::Primary, QDialog::Accepted));
    add->setEnabled(supported);
    auto reload = [&] {
        try {
            list->clear();
            list->addItems(lib.debugLibraries(entry));
            if (list->count())
                list->setCurrentRow(0);
            list->setVisible(list->count() > 0);
            empty->setVisible(list->count() == 0);
            remove->setEnabled(list->currentItem() != nullptr);
        } catch (const std::exception &e) {
            empty->setText(QString::fromUtf8(e.what()));
            list->hide();
            empty->show();
            add->setEnabled(false);
            remove->setEnabled(false);
        }
    };
    connect(add, &QAbstractButton::clicked, &dialog, [&] {
        auto paths = QFileDialog::getOpenFileNames(&dialog, "添加调试动态库", {}, "iOS 动态库 (*.dylib)");
        if (paths.isEmpty())
            return;
        add->setEnabled(false);
        remove->setEnabled(false);
        add->setText("正在添加…");
        auto *watcher = new QFutureWatcher<QStringList>(&dialog);
        connect(watcher, &QFutureWatcher<QStringList>::finished, &dialog, [&, watcher] {
            const auto errors = watcher->result();
            watcher->deleteLater();
            add->setText("添加动态库…");
            add->setEnabled(supported);
            reload();
            if (!errors.isEmpty())
                Dialog::notify(&dialog, "有动态库没加上", errors.join("\n"));
        });
        watcher->setFuture(QtConcurrent::run([library = lib, entry, paths] {
            QStringList errors;
            for (const auto &path : paths) {
                try {
                    library.addDebugLibrary(entry, path);
                } catch (const std::exception &e) {
                    errors.append(QFileInfo(path).fileName() + "：" + QString::fromUtf8(e.what()));
                }
            }
            return errors;
        }));
    });
    connect(remove, &QAbstractButton::clicked, &dialog, [&] {
        if (!list->currentItem())
            return;
        try {
            lib.removeDebugLibrary(entry, list->currentItem()->text());
            reload();
        } catch (const std::exception &e) {
            Dialog::notify(&dialog, "没有移除", QString::fromUtf8(e.what()));
        }
    });
    reload();
    dialog.exec();
}
