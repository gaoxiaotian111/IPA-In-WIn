#include "hero.h"
#include "widgets.h"
#include "window.h"
#include <QApplication>
#include <QClipboard>
#include <QDateTime>
#include <QDesktopServices>
#include <QDir>
#include <QEventLoopLocker>
#include <QFile>
#include <QFileInfo>
#include <QJsonArray>
#include <QJsonDocument>
#include <QPlainTextEdit>
#include <QProcess>
#include <QSaveFile>
#include <QUrl>
#include <algorithm>
#include <memory>

namespace {
class GameProcess final : public QProcess {
  public:
    using QProcess::QProcess;
    std::shared_ptr<void> appLease;

  private:
    // Closing the library window must let the game finish and deliver its result.
    QEventLoopLocker keepApplicationAlive;
};

struct Failure {
    QString heading, reason, detail;
};

Failure describeExit(const QString &base, int code, QProcess::ExitStatus status) {
    const QString number = (code < 0 || status == QProcess::CrashExit)
                               ? "0x" + QString::number(quint32(code), 16).toUpper()
                               : QString::number(code);
    Failure failure{"应用异常退出", {}, "运行器退出码 " + number};
    QFile report(base + ".json");
    QJsonObject root;
    if (report.open(QIODevice::ReadOnly))
        root = QJsonDocument::fromJson(report.readAll()).object();
    const auto result = root.value("result").toObject();
    failure.reason = result.value("error").toString();
    if (!failure.reason.isEmpty())
        failure.heading = "没有启动";
    for (const QString &side : {QString("client"), QString("server"), QString("result")}) {
        const auto task = root.value(side).toObject();
        const auto fault = task.value("fault").toString();
        if (fault.isEmpty())
            continue;
        if (failure.reason.isEmpty())
            failure.reason = fault;
        const QString label = side == "server" ? "系统场景进程" : "应用进程";
        failure.detail += "\n\n" + label + "  " + fault;
        const auto pc = task.value("pc").toString();
        if (!pc.isEmpty())
            failure.detail += "\nPC  " + pc;
        const auto trace = task.value("backtrace").toString();
        if (!trace.isEmpty())
            failure.detail += "\n" + trace.left(8000);
    }
    if (failure.reason.isEmpty()) {
        // Early initialization can fail before the runner writes its JSON report.
        QFile log(base + ".log");
        if (log.open(QIODevice::ReadOnly)) {
            log.seek(std::max<qint64>(0, log.size() - 65536));
            const auto lines = QString::fromUtf8(log.readAll()).split('\n');
            for (auto i = lines.crbegin(); i != lines.crend(); ++i) {
                const auto line = i->trimmed();
                if (line.startsWith("[exec] stopped:") || line.startsWith("client exec:") ||
                    line.startsWith("exec:") || line.startsWith("ipa-runner:") ||
                    line.startsWith("shared cache:") || line.startsWith("cannot read shim")) {
                    failure.reason = line;
                    break;
                }
            }
        }
    }
    QFile memory(base + ".log");
    if (memory.open(QIODevice::ReadOnly)) {
        memory.seek(std::max<qint64>(0, memory.size() - 262144));
        for (const auto &line : QString::fromUtf8(memory.readAll()).split('\n'))
            if (line.startsWith("[memory] Windows has ")) { // native/src/guest_memory.cpp
                failure.heading = "电脑内存不足";
                failure.detail = "\n\n" + line.trimmed() + "\n" + failure.reason + failure.detail;
                failure.reason = "Windows 已经没有可用内存分给应用。请关闭占用内存多的程序，或者重启电脑后再试。";
                break;
            }
    }
    if (failure.reason.isEmpty())
        failure.reason = status == QProcess::CrashExit ? "Windows 报告运行器进程崩溃。" : "运行器以非零状态退出。";
    return failure;
}

// Not modal: the library stays usable, and the message outlives its window.
void showFailure(QWidget *library, const QString &name, const Failure &failure, const QString &base = {}) {
    auto *box = new Dialog(library->isVisible() && !library->isMinimized() ? library : nullptr,
                           name + "：" + failure.heading, 540);
    box->setAttribute(Qt::WA_DeleteOnClose);
    box->setAttribute(Qt::WA_QuitOnClose);
    box->say(failure.reason.left(1800), false);
    if (!failure.detail.isEmpty()) {
        auto *detail = new QPlainTextEdit(failure.detail.trimmed());
        detail->setReadOnly(true);
        detail->setFont(type(12));
        detail->setAccessibleName("详细信息");
        detail->setFixedHeight(failure.detail.trimmed().contains('\n') ? 170 : 44);
        box->body->addWidget(detail);
    }
    auto *copy = box->addButton("复制错误信息", Button::Ghost, -1);
    QObject::connect(copy, &QAbstractButton::clicked, box, [name, failure, copy] {
        QApplication::clipboard()->setText(name + "：" + failure.heading + "\n" + failure.reason + "\n" +
                                           failure.detail);
        copy->setText("已复制");
    });
    if (!base.isEmpty() && QFileInfo::exists(base + ".log")) {
        auto *open = box->addButton("打开日志", Button::Plate, -1);
        QObject::connect(open, &QAbstractButton::clicked, box, [base] {
            const auto log = base + ".log";
            if (!QDesktopServices::openUrl(QUrl::fromLocalFile(log)))
                QDesktopServices::openUrl(QUrl::fromLocalFile(QFileInfo(log).absolutePath()));
        });
    }
    box->setDefault(box->addButton("关闭", Button::Primary, QDialog::Accepted));
    box->show();
}
// The window of the application carries its icon and the light of its artwork.
void dressWindow(QProcess &process, const Library &lib, const Entry &entry, const Artwork &art) {
    QStringList look{"--window-color", art.barColor().name().mid(1)};
    const QString folder = lib.workspace + "/.build/icons", file = folder + "/" + entry.id + ".ico";
    QSaveFile out(file);
    if (!entry.id.isEmpty() && QDir().mkpath(folder) && out.open(QIODevice::WriteOnly) &&
        out.write(art.windowsIcon()) > 0 && out.commit())
        look << "--window-icon" << file;
    auto args = process.arguments();
    const auto end = args.indexOf("--");
    for (int i = 0; i < look.size(); ++i)
        args.insert(end + i, look[i]);
    process.setArguments(args);
}
} // namespace

void Studio::launch() {
    const auto *entry = current();
    if (!entry || running.contains(entry->key()))
        return;
    const QString name = entry->title, id = entry->key();
    auto owned = std::make_unique<GameProcess>(this);
    auto *process = owned.get();
    const auto ended = [this, process, id] {
        running.remove(id);
        process->deleteLater();
        refresh();
    };
    try {
        if (!entry->id.isEmpty())
            process->appLease = lib.appLease(entry->id, false);
        const QString base = lib.prepareLaunch(*process, *entry, state);
        dressWindow(*process, lib, *entry, *artwork(*entry));
        connect(process, &QProcess::started, this, [this, name, id] {
            auto recent = state.value("recent").toArray();
            for (int i = recent.size() - 1; i >= 0; --i)
                if (recent[i] == id)
                    recent.removeAt(i);
            recent.prepend(id);
            state["recent"] = recent;
            auto opened = state.value("openedAt").toObject();
            opened[id] = QDateTime::currentDateTime().toString(Qt::ISODate);
            state["openedAt"] = opened;
            persist();
            refresh();
            toast->say("正在打开 " + name);
        });
        connect(process, &QProcess::errorOccurred, this,
                [this, process, name, base, ended](QProcess::ProcessError error) {
                    // Crashed also emits finished; that path owns the single exit notification.
                    if (error != QProcess::FailedToStart)
                        return;
                    showFailure(this, name, {"没有启动", process->errorString(), {}}, base);
                    ended();
                });
        connect(process, &QProcess::finished, this,
                [this, name, base, ended](int code, QProcess::ExitStatus status) {
                    if (code != 0 || status == QProcess::CrashExit)
                        showFailure(this, name, describeExit(base, code, status), base);
                    ended();
                });
        owned.release(); // QObject parent owns the monitor until the exit signals arrive.
        running.insert(id);
        hero->launched();
        process->start();
    } catch (const std::exception &e) {
        showFailure(this, name, {"没有启动", QString::fromUtf8(e.what()), {}});
    }
}
