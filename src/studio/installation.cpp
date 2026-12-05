#include "library.h"
#include "miniz.h"
#include <QDir>
#include <QFile>
#include <QHash>
#include <QRegularExpression>
#include <QSet>
#include <QTemporaryDir>
#include <algorithm>
#include <filesystem>
#include <stdexcept>

namespace {
void invalid(const QString &why) { throw std::runtime_error(why.toStdString()); }

bool validComponent(const QString &s) {
    static const QRegularExpression illegal(R"([<>:"/\\|?*\x00-\x1f])");
    static const QRegularExpression device(R"(^(CON|PRN|AUX|NUL|CONIN\$|CONOUT\$|(?:COM|LPT)[1-9¹²³])(?:\.|$))",
                                           QRegularExpression::CaseInsensitiveOption);
    return !s.isEmpty() && !s.endsWith('.') && !s.endsWith(' ') && !s.contains(illegal) && !s.contains(device);
}

QString decode(const QByteArray &raw) {
    const QString name = QString::fromUtf8(raw);
    if (name.toUtf8() != raw || name.contains(QChar::Null))
        invalid("IPA 路径编码无效");
    return name;
}

struct Archive {
    QFile file;
    mz_zip_archive zip{};
    explicit Archive(const QString &path) : file(path) {
        if (!file.open(QIODevice::ReadOnly))
            invalid(file.errorString());
        zip.m_pIO_opaque = &file;
        zip.m_pRead = [](void *opaque, mz_uint64 offset, void *out, size_t size) -> size_t {
            auto &input = *static_cast<QFile *>(opaque);
            if (input.pos() != qint64(offset) && !input.seek(qint64(offset)))
                return 0;
            return size_t(std::max<qint64>(0, input.read(static_cast<char *>(out), qint64(size))));
        };
        if (!mz_zip_reader_init(&zip, file.size(), 0))
            invalid("无法读取 IPA 压缩包");
    }
    ~Archive() { mz_zip_reader_end(&zip); }
    Archive(const Archive &) = delete;
};

Entry readInstallation(const QString &slot) {
    const auto metadata = readObject(slot + "/install.json");
    const auto app = metadata.value("app").toString();
    if (!validComponent(app) || !app.endsWith(".app"))
        invalid("无效的安装记录：" + slot);
    Entry entry = inspectPackage(slot + "/" + app);
    entry.bytes = metadata.value("bytes").toInteger();
    entry.source = metadata.value("source").toString();
    if (entry.id.isEmpty())
        entry.id = metadata.value("bundleId").toString();
    if (!metadata.contains("bundleId") && !entry.id.isEmpty()) {
        auto migrated = metadata;
        migrated["bundleId"] = entry.id;
        saveObject(slot + "/install.json", migrated);
    }
    return entry;
}

Entry install(const QFileInfo &source, const QString &parent, bool reuse) {
    const auto key = source.completeBaseName();
    if (!validComponent(key))
        invalid("无法使用此 IPA 文件名创建安装目录");
    const QString slot = parent + "/" + key;
    if (QFileInfo::exists(slot)) {
        if (reuse)
            return readInstallation(slot);
        invalid("已有同名安装，已保留现有内容");
    }
    if (!QDir().mkpath(parent))
        invalid("无法创建安装目录");
    // Stage next to the destination, so publishing the directory is a single rename.
    const auto staging = QFileInfo(parent).absolutePath() + "/.staging";
    if (!QDir().mkpath(staging))
        invalid("无法创建解压工作目录");
    QTemporaryDir stage(staging + "/unpack-XXXXXX");
    if (!stage.isValid())
        invalid("无法创建临时解压目录");
    Archive archive(source.absoluteFilePath());
    QString app;
    QHash<QString, QString> spellings;
    QSet<QString> files;
    QHash<QString, QString> links;
    qint64 bytes = 0;
    for (mz_uint i = 0; i < mz_zip_reader_get_num_files(&archive.zip); ++i) {
        const auto length = mz_zip_reader_get_filename(&archive.zip, i, nullptr, 0);
        if (!length)
            invalid("无法读取 IPA 条目名");
        QByteArray raw(length, Qt::Uninitialized);
        mz_zip_reader_get_filename(&archive.zip, i, raw.data(), length);
        raw.chop(1);
        if (!raw.startsWith("Payload/"))
            continue;
        const bool dir = raw.endsWith('/');
        if (dir)
            raw.chop(1);
        const auto path = decode(raw);
        const auto parts = path.split('/');
        if (parts.size() < 2 || !parts[1].endsWith(".app"))
            continue;
        if (app.isEmpty())
            app = parts[1];
        if (app != parts[1])
            invalid("Payload 中有多个顶层 .app");
        QString relative;
        for (int j = 1; j < parts.size(); ++j) {
            if (!validComponent(parts[j]))
                invalid("无法安装此路径：" + path);
            if (!relative.isEmpty())
                relative += '/';
            relative += parts[j];
            const auto folded = relative.toCaseFolded();
            auto prior = spellings.constFind(folded);
            if (prior != spellings.cend() && *prior != relative)
                invalid("Windows 文件名大小写冲突：" + relative);
            if (prior == spellings.cend())
                spellings.insert(folded, relative);
        }
        const QString dest = stage.filePath(relative);
        if (!QDir().mkpath(dir ? dest : QFileInfo(dest).absolutePath()))
            invalid("无法创建目录：" + relative);
        mz_zip_archive_file_stat stat{};
        if (!mz_zip_reader_file_stat(&archive.zip, i, &stat))
            invalid("无法读取条目信息：" + relative);
        const unsigned type = (stat.m_external_attr >> 16) & 0170000;
        if (dir) {
            if (type && type != 0040000)
                invalid("不支持的目录类型：" + relative);
            continue;
        }
        if (files.contains(relative) || links.contains(relative))
            invalid("重复的 IPA 条目：" + relative);
        if (type == 0120000) {
            if (!stat.m_uncomp_size || stat.m_uncomp_size > 4096)
                invalid("无效的包内链接：" + relative);
            QByteArray target(qsizetype(stat.m_uncomp_size), Qt::Uninitialized);
            if (!mz_zip_reader_extract_to_mem(&archive.zip, i, target.data(), target.size(), 0))
                invalid("无法读取包内链接：" + relative);
            const QString to = decode(target);
            if (to.startsWith('/') || to.contains('\\') || to.contains(':'))
                invalid("无效的链接目标：" + relative);
            links.insert(relative, QDir::cleanPath(relative.section('/', 0, -2) + "/" + to));
            continue;
        }
        if (type && type != 0100000)
            invalid("不支持的包内文件类型：" + relative);
        QFile out(dest);
        if (!out.open(QIODevice::WriteOnly | QIODevice::NewOnly))
            invalid("无法创建：" + relative);
        const auto write = [](void *opaque, mz_uint64, const void *buffer, size_t size) -> size_t {
            return size_t(std::max<qint64>(
                0, static_cast<QFile *>(opaque)->write(static_cast<const char *>(buffer), qint64(size))));
        };
        if (!mz_zip_reader_extract_to_callback(&archive.zip, i, write, &out, 0) || !out.flush() ||
            out.size() != qint64(stat.m_uncomp_size))
            invalid("文件解压或校验失败：" + relative);
        bytes += out.size();
        files.insert(relative);
    }
    if (app.isEmpty())
        invalid("IPA 缺少 Payload/*.app");
    // File links are aliases to verified members of this staging directory.
    for (auto i = links.cbegin(); i != links.cend(); ++i) {
        QString target = i.value();
        QSet<QString> seen;
        while (links.contains(target) && !seen.contains(target)) {
            seen.insert(target);
            target = links.value(target);
        }
        if (!files.contains(target))
            invalid("链接没有指向包内普通文件：" + i.key());
        std::error_code ec;
        std::filesystem::create_hard_link(stage.filePath(target).toStdWString(),
                                          stage.filePath(i.key()).toStdWString(), ec);
        if (ec)
            invalid("无法创建包内文件链接：" + i.key());
    }
    const auto entry = inspectPackage(stage.filePath(app), false);
    if (!entry.error.isEmpty())
        invalid(entry.error);
    saveObject(stage.filePath("install.json"),
               {{"app", app}, {"bytes", bytes}, {"source", source.absoluteFilePath()}, {"bundleId", entry.id}});
    if (!QDir().rename(stage.path(), slot)) {
        if (reuse && QFileInfo::exists(slot))
            return readInstallation(slot);
        invalid("安装目录已存在或无法写入：" + slot);
    }
    stage.setAutoRemove(false);
    return readInstallation(slot);
}

Entry failed(const QString &path, const std::exception &error) {
    Entry entry;
    entry.path = path;
    entry.title = QFileInfo(path).completeBaseName();
    entry.error = QString::fromUtf8(error.what());
    return entry;
}
} // namespace

QVector<Entry> Library::installedEntries() const {
    QVector<Entry> entries;
    for (const QString &group : {QString("apps"), QString("games")}) {
        const QString parent = appRoot() + "/installed/" + group;
        const QDir archives(group == "apps" ? appRoot() + "/apps" : workspace + "/.build/games");
        QSet<QString> seen;
        for (const auto &slot : QDir(parent).entryInfoList(QDir::Dirs | QDir::NoDotAndDotDot)) {
            seen.insert(slot.fileName().toCaseFolded());
            try {
                const auto pending = readObject(removalRecord(slot.absoluteFilePath()));
                if (pending.isEmpty()) {
                    entries.append(readInstallation(slot.absoluteFilePath()));
                } else {
                    const auto leaf = pending.value("app").toString();
                    if (!validComponent(leaf) || !leaf.endsWith(".app"))
                        invalid("无效的卸载记录");
                    Entry entry;
                    entry.path = slot.absoluteFilePath() + "/" + leaf;
                    entry.title = pending.value("title").toString(slot.fileName());
                    entry.id = pending.value("id").toString();
                    entry.error = "上次卸载尚未完成，请再次选择卸载应用。";
                    entries.append(entry);
                }
            } catch (const std::exception &e) {
                entries.append(failed(slot.absoluteFilePath(), e));
            }
        }
        for (const auto &ipa : archives.entryInfoList({"*.ipa"}, QDir::Files)) {
            if (seen.contains(ipa.completeBaseName().toCaseFolded()) ||
                QFileInfo::exists(removalRecord(parent + "/" + ipa.completeBaseName())))
                continue;
            try {
                entries.append(install(ipa, parent, true));
            } catch (const std::exception &e) {
                entries.append(failed(ipa.absoluteFilePath(), e));
            }
        }
    }
    return entries;
}

QStringList Library::importFiles(const QStringList &paths) const {
    QStringList errors;
    for (const auto &path : paths) {
        const QFileInfo source(path);
        try {
            if (!source.isFile() || source.suffix().compare("ipa", Qt::CaseInsensitive))
                invalid("请选择 IPA 文件");
            const bool games =
                source.canonicalPath() == QFileInfo(workspace + "/.build/games").canonicalFilePath();
            const auto parent = appRoot() + (games ? "/installed/games" : "/installed/apps");
            const auto record = removalRecord(parent + "/" + source.completeBaseName());
            if (!games && !QFileInfo::exists(record) &&
                QFileInfo::exists(appRoot() + "/apps/" + source.fileName()) &&
                source.canonicalPath() != QFileInfo(appRoot() + "/apps").canonicalFilePath())
                invalid("库中已有同名 IPA");
            install(source, parent, false);
            if (QFileInfo::exists(record) && !QFile::remove(record))
                invalid("无法清除旧卸载记录，请重试");
        } catch (const std::exception &e) {
            errors << source.fileName() + "：" + QString::fromUtf8(e.what());
        }
    }
    return errors;
}
