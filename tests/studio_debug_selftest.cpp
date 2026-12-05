#include "window.h"
#include <QCryptographicHash>
#include <QtWidgets>
#include <stdexcept>

void Studio::checkDebugPlugins(const QString &fixtures) {
    QTemporaryDir tmp;
    if (!tmp.isValid())
        throw std::runtime_error("cannot create plugin test workspace");
    Library isolated{tmp.path()};
    const auto errors = isolated.importFiles({fixtures + "/probe.ipa"});
    if (!errors.isEmpty())
        throw std::runtime_error(errors.join("\n").toStdString());
    Studio studio(isolated);
    studio.show();
    studio.load(true);
    if (!studio.current() || studio.current()->debugPlugins)
        throw std::runtime_error("injection must work without application opt-in");
    const auto entry = *studio.current();
    const auto executable = entry.path + "/StudioDebugHost";
    auto digest = [&] {
        QFile file(executable);
        if (!file.open(QIODevice::ReadOnly)) throw std::runtime_error("cannot read installed executable");
        return QCryptographicHash::hash(file.readAll(), QCryptographicHash::Sha256);
    };
    const auto before = digest();
    auto runGuest = [&](bool paired = false, QStringList extra = {}, int expected = 0) {
        QProcess run;
        run.setProgram(lib.workspace + "/.build/native/Release/ipa-runner.exe");
        QStringList args{paired ? lib.workspace + "/.build/native-guest/SceneHost.app" : entry.path, "--dyld-cache",
                          lib.workspace + "/.build/dyld-cache/iPhone16,2-21D61/dyld_shared_cache_arm64e",
                          "--dyld-start", "--device-state", tmp.filePath("device"), "--exec-timeout-ms", "20000"};
        if (paired)
            args << "--client-app" << entry.path << "--launchd-service" << "com.apple.frontboard.systemappservices"
                 << "--shim" << lib.workspace + "/.build/native-guest/IPAShim.dylib";
        for (const auto &name : isolated.debugLibraries(entry))
            args << "--insert-dylib" << "PlugIns/IPAStudioDebug/" + name;
        args.append(extra);
        run.setArguments(args);
        run.start();
        if (!run.waitForFinished(35000) || run.exitStatus() != QProcess::NormalExit || run.exitCode() != expected)
            throw std::runtime_error("debug plugin guest failed: " +
                                     run.readAllStandardError().right(900).toStdString());
        return run.readAllStandardOutput() + run.readAllStandardError();
    };
    isolated.addDebugLibrary(entry, fixtures + "/Timing.dylib");
    isolated.addDebugLibrary(entry, fixtures + "/Layout.dylib");
    {
        auto running = isolated.appLease(entry.id, false);
        bool blocked = false;
        try { isolated.removeDebugLibrary(entry, "Layout.dylib"); }
        catch (const std::exception &) { blocked = true; }
        if (!blocked) throw std::runtime_error("running application allowed plugin removal");
    }
    bool rejected = false;
    const auto invalid = tmp.filePath("invalid.dylib");
    if (!QFile::copy(fixtures + "/probe.ipa", invalid))
        throw std::runtime_error("copy test file");
    try {
        isolated.addDebugLibrary(entry, invalid);
    } catch (const std::exception &) {
        rejected = true;
    }
    const auto output = runGuest();
    if (!rejected || !output.contains("Timing.dylib = 17") || !output.contains("Layout.dylib = 29"))
        throw std::runtime_error("debug plugin calls did not return expected values: " +
                                 output.right(400).toStdString());
    if (output.indexOf("STUDIO_INSERT 17") > output.indexOf("STUDIO_MAIN") ||
        output.indexOf("STUDIO_INSERT 29") > output.indexOf("STUDIO_MAIN") ||
        output.count("STUDIO_INSERT") != 2)
        throw std::runtime_error("constructors must run exactly once before main");
    const auto paired = runGuest(true);
    if (paired.count("STUDIO_INSERT") != 2 || !paired.contains("Timing.dylib = 17") ||
        !paired.contains("Layout.dylib = 29"))
        throw std::runtime_error("client-only injection with system shim failed: " + paired.right(1500).toStdString());
    for (const auto &line : paired.split('\n'))
        if (line.contains("STUDIO_INSERT") && !line.contains("StudioDebugHost"))
            throw std::runtime_error("user library was loaded into SceneHost");
    const auto missing = runGuest(false, {"--insert-dylib", "PlugIns/IPAStudioDebug/missing.dylib"}, 3);
    const auto traversal = runGuest(false, {"--insert-dylib", "../Timing.dylib"}, 3);
    if (!missing.contains("cannot read inserted library") || !traversal.contains("invalid bundle-relative"))
        throw std::runtime_error("invalid injection paths must fail explicitly");
    const auto launch = isolated.nativeArguments(entry, {}, tmp.filePath("launch.json"));
    if (launch.count("--insert-dylib") != 2 || !launch.contains("PlugIns/IPAStudioDebug/Timing.dylib"))
        throw std::runtime_error("Studio launch does not carry configured libraries");
    bool dialogOK = false;
    QTimer::singleShot(0, &studio, [&] {
        auto *dialog = qobject_cast<QDialog *>(QApplication::activeModalWidget());
        if (!dialog)
            return;
        auto *list = dialog->findChild<QListWidget *>();
        if (list && list->count() == 2) {
            if (!dialog->grab().save(lib.workspace + "/.build/reports/injection-settings.png"))
                throw std::runtime_error("cannot save settings screenshot");
            const auto timing = list->findItems("Timing.dylib", Qt::MatchExactly);
            if (timing.size() == 1) {
                list->setCurrentItem(timing.first());
                for (auto *button : dialog->findChildren<QAbstractButton *>()) {
                    if (button->text() == "移除所选") {
                        button->click();
                        break;
                    }
                }
                dialogOK = dialog->windowTitle().contains("注入设置") && list->count() == 1 &&
                           list->item(0)->text() == "Layout.dylib";
            }
        }
        dialog->accept();
    });
    studio.debugSettings(entry);
    if (!dialogOK)
        throw std::runtime_error("debug settings dialog did not remove selected library");
    const auto after = runGuest();
    if (!after.contains("Layout.dylib = 29") || after.contains("Timing.dylib") ||
        !QFileInfo::exists(fixtures + "/Timing.dylib"))
        throw std::runtime_error("removing a debug plugin did not persist");
    isolated.removeDebugLibrary(entry, "Layout.dylib");
    const auto clean = runGuest();
    if (clean.contains("STUDIO_INSERT") || !clean.contains("STUDIO_MAIN"))
        throw std::runtime_error("removed libraries were still injected");
    if (digest() != before) throw std::runtime_error("injection changed the installed executable");
}
