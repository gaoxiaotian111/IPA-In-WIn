#include "library.h"
#include "bundle.h"
#include <QCollator>
#include <QDir>
#include <QFileInfo>
#include <QJsonDocument>
#include <QProcess>
#include <QSaveFile>
#include <QUuid>
#include <algorithm>
#include <stdexcept>
#ifdef Q_OS_WIN
#include <windows.h>
#endif

namespace {
QString stamp() { return QUuid::createUuid().toString(QUuid::WithoutBraces); }
void fail(const QString &text) { throw std::runtime_error(text.toStdString()); }
QString prefer(const std::map<std::string, std::string> &info, std::initializer_list<const char *> keys) {
    for (auto key : keys) {
        auto it = info.find(key);
        if (it != info.end() && !it->second.empty())
            return QString::fromStdString(it->second);
    }
    return {};
}
} // namespace

QString Library::appRoot() const { return workspace + "/app"; }
QString Library::settingsPath() const {
    const QString shared = appRoot() + "/settings.json";
    return QFileInfo::exists(shared) ? shared : appRoot() + "/IPAStudio/settings.json";
}
QString Library::statePath() const {
    return preferencesOverride.isEmpty() ? appRoot() + "/studio.json" : preferencesOverride;
}

QJsonObject readObject(const QString &path) {
    QFile in(path);
    if (!in.exists())
        return {};
    if (!in.open(QIODevice::ReadOnly))
        fail(in.errorString());
    QJsonParseError error;
    const auto doc = QJsonDocument::fromJson(in.readAll(), &error);
    if (error.error || !doc.isObject())
        fail("无法读取设置：" + path);
    return doc.object();
}
void saveObject(const QString &path, const QJsonObject &object) {
    QSaveFile file(path);
    const auto bytes = QJsonDocument(object).toJson();
    if (!file.open(QIODevice::WriteOnly) || file.write(bytes) != bytes.size() || !file.commit())
        fail("无法保存：" + file.errorString());
}
QString formatSize(qint64 bytes) {
    if (bytes >= 1000000000)
        return QString::number(bytes / 1e9, 'f', 2) + " GB";
    if (bytes >= 1000000)
        return QString::number(bytes / 1e6, 'f', 1) + " MB";
    return QString::number(std::max<qint64>(1, bytes / 1000)) + " KB";
}

Entry inspectPackage(const QString &path, bool artwork) {
    const QFileInfo file(path);
    Entry app;
    app.path = file.absoluteFilePath();
    app.title = file.completeBaseName();
    app.bytes = file.size();
    try {
        const QDir bundle(path);
        QFile plist(bundle.filePath("Info.plist"));
        if (!plist.open(QIODevice::ReadOnly))
            fail("无法读取 Info.plist：" + plist.errorString());
        constexpr qint64 limit = 4 * 1024 * 1024;
        const auto data = plist.read(limit + 1);
        if (data.size() != plist.size() || data.size() > limit)
            fail("无法完整读取 Info.plist 或文件过大");
        auto info = ipa::read_info_plist(std::vector<uint8_t>(data.begin(), data.end()));
        app.id = prefer(info, {"CFBundleIdentifier"});
        app.debugPlugins = prefer(info, {"IPAStudioDebugPlugins"}) == "1";
        const auto exe = prefer(info, {"CFBundleExecutable"});
        if (app.id.isEmpty() || app.id.contains(QChar::Null) || exe.isEmpty() || exe.contains('/') ||
            exe.contains('\\') || exe.contains(':') || exe.contains(QChar::Null) ||
            !QFileInfo(bundle.filePath(exe)).isFile())
            fail("IPA 缺少有效的应用标识或主程序");
        const auto title = prefer(info, {"CFBundleDisplayName", "CFBundleName", "CFBundleExecutable"});
        if (!title.isEmpty())
            app.title = title;
        app.version = prefer(info, {"CFBundleShortVersionString", "CFBundleVersion"});
        if (!artwork)
            return app;
        struct Candidate {
            int priority;
            qint64 size;
            QString path;
        };
        std::vector<Candidate> icons;
        for (const auto &file : bundle.entryInfoList(QDir::Files | QDir::NoSymLinks)) {
            const auto lower = file.fileName().toLower();
            const bool icon = lower.startsWith("appicon") || lower.startsWith("icon");
            if (!(icon && lower.endsWith(".png")) && lower != "itunesartwork" && lower != "itunesartwork@2x")
                continue;
            if (file.size() > 0 && file.size() <= 6 * 1024 * 1024)
                icons.push_back({lower.startsWith("appicon") ? 2 : 1, file.size(), file.absoluteFilePath()});
        }
        std::sort(icons.begin(), icons.end(), [](const auto &a, const auto &b) {
            return std::tie(a.priority, a.size) > std::tie(b.priority, b.size);
        });
        for (const auto &icon : icons) {
            QFile input(icon.path);
            if (!input.open(QIODevice::ReadOnly))
                continue;
            auto image = readIconImage(input.read(icon.size));
            if (image.isNull())
                continue;
            app.art = image.scaled(720, 720, Qt::KeepAspectRatio, Qt::SmoothTransformation);
            break;
        }
    } catch (const std::exception &e) {
        app.error = QString::fromUtf8(e.what());
    }
    return app;
}

QVector<Entry> Library::scan() const {
    auto entries = installedEntries();
    QCollator compare;
    compare.setNumericMode(true);
    std::stable_sort(entries.begin(), entries.end(), [&](const Entry &a, const Entry &b) {
        if (a.art.isNull() != b.art.isNull())
            return !a.art.isNull();
        if (!a.art.isNull() && a.bytes != b.bytes)
            return a.bytes > b.bytes;
        return compare.compare(a.title, b.title) < 0;
    });
    return entries;
}

QString Library::devicePath(const QJsonObject &state) const {
    const QString chosen = state.value("deviceState").toString();
    if (!chosen.isEmpty())
        return QFileInfo(chosen).absoluteFilePath();
    return appRoot() + "/sandboxes/native-devices/" +
           readObject(settingsPath()).value("profile").toString("iphone13");
}

QStringList Library::nativeArguments(const Entry &entry, const QJsonObject &state, const QString &report) const {
    const QString build = workspace + "/.build";
    const QString device = devicePath(state);
    QStringList args{build + "/native-guest/SceneHost.app",
                     "--client-app",
                     entry.path,
                     "--dyld-cache",
                     build + "/dyld-cache/iPhone16,2-21D61/dyld_shared_cache_arm64e",
                     "--dyld-start",
                     "--launchd-service",
                     "com.apple.frontboard.systemappservices",
                     "--shim",
                     build + "/native-guest/IPAShim.dylib",
                     "--window",
                     "--frame-summary",
                     "--device-state",
                     device,
                     "--report",
                     report,
                     "--fast-faults",
                     "--host-cache",
                     build + "/host-cache"};
    if (QFileInfo::exists(settingsPath()))
        args << "--display-settings" << settingsPath();
    if (state.value("network").toBool(true))
        args << "--network";
    for (const auto &name : debugLibraries(entry))
        args << "--insert-dylib" << "PlugIns/IPAStudioDebug/" + name;
    args << "--" << entry.id;
    return args;
}

QString Library::prepareLaunch(QProcess &process, const Entry &entry, const QJsonObject &state) const {
    if (!entry.error.isEmpty())
        fail(entry.error);
    const QString build = workspace + "/.build";
    if (!QFileInfo(entry.path).isDir())
        fail("找不到安装目录：" + entry.path);
    if (QFileInfo::exists(removalRecord(QFileInfo(entry.path).absolutePath())))
        fail("上次卸载尚未完成，请再次选择卸载应用。");
    const QString exe = build + "/native/Release/ipa-runner.exe";
    QStringList required{exe};
    required << build + "/native-guest/SceneHost.app/SceneHost" << build + "/native-guest/IPAShim.dylib"
             << build + "/dyld-cache/iPhone16,2-21D61/dyld_shared_cache_arm64e";
    for (const auto &p : required)
        if (!QFileInfo(p).isFile())
            fail("缺少运行组件：" + p);
    const QString dir = appRoot() + "/logs";
    if (!QDir().mkpath(dir))
        fail("无法创建日志目录");
    const auto log = dir + "/studio-" + stamp();
    process.setProgram(exe);
    process.setWorkingDirectory(workspace);
    const auto installed = inspectPackage(entry.path, false);
    if (!installed.error.isEmpty())
        fail(installed.error);
    rememberDevice(installed.id, devicePath(state));
    process.setArguments(nativeArguments(installed, state, log + ".json"));
    process.setStandardInputFile(QProcess::nullDevice());
    process.setStandardOutputFile(log + ".out");
    process.setStandardErrorFile(log + ".log");
#ifdef Q_OS_WIN
    process.setCreateProcessArgumentsModifier(
        [](QProcess::CreateProcessArguments *a) { a->flags |= CREATE_NO_WINDOW; });
#endif
    return log;
}
