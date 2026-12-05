#include "widgets.h"
#include "window.h"
#include <QApplication>
#include <QCommandLineParser>
#include <QDir>
#include <QFile>
#include <QFontDatabase>
#include <QStyleFactory>
#include <QTemporaryDir>
#include <QTimer>
#include <QtEndian>
#include <algorithm>
#include <cstdio>
#include <memory>

namespace {
// Qt keeps one copy of the file for each of its faces: 36 times 74 MB for the
// collection of PingFang. Returns the faces of one family with a weight of
// `lightest` to `heaviest`, each as a font of its own.
QList<QByteArray> facesOf(const QString &path, const QString &family, int lightest, int heaviest) {
    QFile file(path);
    QList<QByteArray> out;
    if (!file.open(QIODevice::ReadOnly) || file.size() > 256 * 1024 * 1024)
        return out;
    const uchar *data = file.map(0, file.size());
    if (!data)
        return out;
    const quint64 size = quint64(file.size());
    const auto u16 = [&](quint64 at) { return at + 2 <= size ? qFromBigEndian<quint16>(data + at) : quint16(0); };
    const auto u32 = [&](quint64 at) { return at + 4 <= size ? qFromBigEndian<quint32>(data + at) : quint32(0); };
    if (u32(0) != 0x74746366) // 'ttcf'
        return out;
    for (quint32 face = 0, faces = std::min<quint32>(u32(8), 256); face < faces; ++face) {
        const quint64 header = u32(12 + 4 * face);
        const quint32 tables = u16(header + 4);
        quint64 total = 12 + 16 * quint64(tables), names = 0;
        int weight = 0;
        bool valid = tables != 0;
        for (quint32 i = 0; i < tables; ++i) {
            const quint64 entry = header + 12 + 16 * quint64(i), offset = u32(entry + 8), length = u32(entry + 12);
            valid = valid && entry + 16 <= size && offset + length <= size;
            total += (length + 3) & ~quint64(3);
            if (u32(entry) == 0x6e616d65) // 'name'
                names = offset;
            if (u32(entry) == 0x4f532f32) // 'OS/2'
                weight = u16(offset + 4);
        }
        if (!valid || !names || weight < lightest || weight > heaviest)
            continue;
        bool wanted = false;
        for (quint32 i = 0, count = u16(names + 2); i < count && !wanted; ++i) {
            const quint64 record = names + 6 + 12 * quint64(i);
            const quint64 length = u16(record + 8), text = names + u16(names + 4) + u16(record + 10);
            if (u16(record + 6) != 1 || u16(record) == 1 || text + length > size) // family name in UTF-16
                continue;
            QString name;
            for (quint64 c = 0; c + 2 <= length; c += 2)
                name += QChar(u16(text + c));
            wanted = name == family;
        }
        if (!wanted)
            continue;
        QByteArray font(qsizetype(total), '\0');
        std::copy_n(data + header, 12 + 16 * quint64(tables), reinterpret_cast<uchar *>(font.data()));
        quint64 at = 12 + 16 * quint64(tables);
        for (quint32 i = 0; i < tables; ++i) {
            const quint64 entry = header + 12 + 16 * quint64(i), length = u32(entry + 12);
            std::copy_n(data + u32(entry + 8), length, reinterpret_cast<uchar *>(font.data()) + at);
            qToBigEndian<quint32>(quint32(at), font.data() + 12 + 16 * qsizetype(i) + 8);
            at += (length + 3) & ~quint64(3);
        }
        out.append(font);
    }
    return out;
}
} // namespace

int main(int argc, char **argv) {
    QApplication app(argc, argv);
    app.setApplicationName("IPA Studio");
    app.setStyle(QStyleFactory::create("Fusion"));
    QCommandLineParser parser;
    parser.addHelpOption();
    parser.addOption({"workspace", "指定工作区根目录", "path"});
    parser.addOption({"self-test", "离屏检查交互，使用临时的界面偏好"});
    parser.addOption({"screenshot", "保存离屏界面截图", "png"});
    parser.addOption({"test-plugin-directory", "自检用的调试插件样本目录", "path"});
    parser.process(app);
    const bool test = parser.isSet("self-test");
    try {
        QDir root(parser.isSet("workspace") ? parser.value("workspace") : QCoreApplication::applicationDirPath());
        while (!QFileInfo::exists(root.filePath("src/display_profiles.json")) ||
               !QFileInfo(root.filePath("app/apps")).isDir())
            if (!root.cdUp())
                throw std::runtime_error("找不到含 app/apps 和 src/display_profiles.json 的工作区");
        Library library{root.absolutePath()};
        QFont ui("Microsoft YaHei UI");
        for (const auto &face : facesOf(library.appRoot() + "/fonts/PingFang.ttc", "PingFang SC", 400, 600))
            for (const auto &f : QFontDatabase::applicationFontFamilies(QFontDatabase::addApplicationFontFromData(face)))
                if (f.contains("PingFang SC", Qt::CaseInsensitive) || f.contains("苹方-简"))
                    ui.setFamily(f);
        ui.setPixelSize(14);
        app.setFont(ui);
        std::unique_ptr<QTemporaryDir> scratch;
        if (test) {
            scratch = std::make_unique<QTemporaryDir>();
            if (!scratch->isValid())
                throw std::runtime_error("无法创建自检临时目录");
            library.preferencesOverride = scratch->filePath("studio.json");
        }
        Studio window(library);
        window.show();
        if (test) {
            if (parser.isSet("test-plugin-directory"))
                window.checkDebugPlugins(parser.value("test-plugin-directory"));
            window.load(true);
            app.processEvents();
            return window.checkInterface(parser.value("screenshot")) ? 0 : 2;
        }
        QTimer::singleShot(0, &window, [&window] { window.load(); });
        return app.exec();
    } catch (const std::exception &e) {
        if (test)
            std::fprintf(stderr, "%s\n", e.what());
        else
            {
            applyTheme({});
            app.setStyleSheet(themeSheet());
            Dialog::notify(nullptr, "IPA Studio 打不开", QString::fromUtf8(e.what()));
        }
        return 1;
    }
}
