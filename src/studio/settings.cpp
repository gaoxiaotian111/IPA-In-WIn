// The settings page. Every change is saved at once and applies to the next launch.
#include "widgets.h"
#include "window.h"
#include <QtWidgets>

namespace {
class DeviceCard final : public QAbstractButton {
  public:
    DeviceCard(const Screen &s, double k, std::shared_ptr<Artwork> a) : screen(s), scale(k), art(std::move(a)) {
        setCheckable(true);
        setAutoExclusive(true);
        setCursor(Qt::PointingHandCursor);
        setAttribute(Qt::WA_Hover);
        setFixedHeight(228);
        setMinimumWidth(124);
        setSizePolicy(QSizePolicy::Expanding, QSizePolicy::Fixed);
        setProperty("profile", s.key);
        setAccessibleName(s.name);
    }

  protected:
    void paintEvent(QPaintEvent *) override {
        const auto &t = theme();
        QPainter p(this);
        p.setRenderHint(QPainter::Antialiasing);
        const QRectF r(rect());
        p.setPen(Qt::NoPen);
        p.setBrush(isChecked() ? t.plateHover : underMouse() ? t.plate : QColor(Qt::transparent));
        p.drawRoundedRect(r, 18, 18);
        if (hasFocus()) {
            p.setPen(QPen(faded(t.ink, .4), 1.4));
            p.setBrush(Qt::NoBrush);
            p.drawRoundedRect(r.adjusted(1, 1, -1, -1), 18, 18);
        }
        // All devices share one scale, so they compare like on a table.
        const double w = screen.width * scale, h = screen.height * scale;
        drawDevice(p, {r.center().x() - w / 2, 160 - h, w, h}, screen, isChecked() ? art.get() : nullptr);
        p.setFont(type(13, 600));
        p.setPen(isChecked() ? t.ink : t.soft);
        p.drawText(QRectF(4, 176, r.width() - 8, 20), Qt::AlignCenter,
                   QFontMetricsF(p.font()).elidedText(screen.name, Qt::ElideRight, r.width() - 8));
        p.setFont(type(12));
        p.setPen(t.soft);
        p.drawText(QRectF(4, 196, r.width() - 8, 18), Qt::AlignCenter,
                   screen.key == "custom" ? "自己定尺寸" : QString("%1 × %2").arg(screen.width).arg(screen.height));
    }

  private:
    Screen screen;
    double scale;
    std::shared_ptr<Artwork> art;
};

class Rule final : public QWidget {
  public:
    Rule() { setFixedHeight(1); }

  protected:
    void paintEvent(QPaintEvent *) override { QPainter(this).fillRect(rect(), theme().line); }
};
} // namespace

void Studio::settings() {
    QWidget *page;
    try {
        page = settingsPage();
    } catch (const std::exception &e) {
        Dialog::notify(this, "设置读取失败", QString::fromUtf8(e.what()));
        return;
    }
    while (pages->count() > 1) {
        auto *old = pages->widget(1);
        pages->removeWidget(old);
        old->deleteLater();
    }
    pages->addWidget(page);
    pages->setCurrentIndex(1);
    for (auto *b : navigation)
        b->setChecked(false);
}

QWidget *Studio::settingsPage() {
    const auto cfg = readObject(lib.settingsPath());
    const auto catalog = readObject(lib.workspace + "/src/display_profiles.json").value("profiles").toObject();
    const auto save = [this](const QString &key, const QJsonValue &value) {
        try {
            // Without a chosen device the storage follows the display profile: keep it when that changes.
            if (state.value("deviceState").toString().isEmpty()) {
                state["deviceState"] = lib.devicePath(state);
                persist();
            }
            auto now = readObject(lib.settingsPath());
            now[key] = value;
            saveObject(lib.settingsPath(), now);
            updateDevice();
            toast->say("已保存，下次启动应用时生效", 2200);
        } catch (const std::exception &e) {
            Dialog::notify(this, "设置未保存", QString::fromUtf8(e.what()));
        }
    };

    auto *area = new QScrollArea;
    area->setWidgetResizable(true);
    area->setFrameShape(QFrame::NoFrame);
    area->setHorizontalScrollBarPolicy(Qt::ScrollBarAlwaysOff);
    auto *page = new QWidget;
    auto *center = new QHBoxLayout(page);
    center->setContentsMargins(40, 8, 30, 48);
    auto *column = new QWidget;
    column->setMaximumWidth(860);
    center->addStretch(1);
    center->addWidget(column, 100);
    center->addStretch(1);
    auto *layout = new QVBoxLayout(column);
    layout->setContentsMargins(0, 0, 0, 0);
    layout->setSpacing(0);

    const auto label = [](const QString &text, int px, int weight, const char *name) {
        auto *l = new QLabel(text);
        l->setTextFormat(Qt::PlainText);
        l->setFont(type(px, weight));
        l->setObjectName(name);
        l->setWordWrap(true);
        return l;
    };
    layout->addWidget(label("设置", 34, 600, "plain"));
    const auto heading = [&](const QString &text) {
        layout->addSpacing(34);
        layout->addWidget(label(text, 18, 600, "plain"));
        layout->addSpacing(10);
    };
    const auto row = [&](const QString &name, const QString &detail, QWidget *control, bool first = false) {
        auto *holder = new QWidget;
        auto *outer = new QVBoxLayout(holder);
        outer->setContentsMargins(0, 0, 0, 0);
        outer->setSpacing(0);
        if (!first)
            outer->addWidget(new Rule);
        auto *line = new QHBoxLayout;
        line->setContentsMargins(0, 14, 0, 14);
        line->setSpacing(24);
        auto *words = new QVBoxLayout;
        words->setSpacing(3);
        words->addWidget(label(name, 15, 600, "plain"));
        if (!detail.isEmpty())
            words->addWidget(label(detail, 13, 400, "soft"));
        line->addLayout(words, 1);
        line->addWidget(control, 0, Qt::AlignVCenter);
        outer->addLayout(line);
        layout->addWidget(holder);
        return holder;
    };

    heading("模拟哪台设备");
    auto *shelf = new QHBoxLayout;
    shelf->setSpacing(6);
    auto *group = new QButtonGroup(page);
    const QString chosen = cfg.value("profile").toString("iphone13");
    QList<Screen> screens;
    for (auto it = catalog.begin(); it != catalog.end(); ++it) {
        const auto a = it.value().toArray();
        if (a.size() < 3)
            continue;
        Screen s{it.key(), a.at(0).toString().section(" · ", 0, 0), a.at(1).toInt(), a.at(2).toInt(), false};
        if (s.key == "custom") {
            s.width = cfg.value("width").toInt(s.width);
            s.height = cfg.value("height").toInt(s.height);
        }
        screens << s;
    }
    std::stable_sort(screens.begin(), screens.end(), [](const Screen &a, const Screen &b) {
        return std::pair(a.key == "custom", a.width * a.height) < std::pair(b.key == "custom", b.width * b.height);
    });
    int tallest = 1;
    for (const auto &s : screens)
        tallest = std::max(tallest, std::max(s.width, s.height));
    const auto *app = current();
    for (const auto &s : screens) {
        auto *card = new DeviceCard(s, 140. / tallest, app ? artwork(*app) : nullptr);
        card->setChecked(s.key == chosen);
        group->addButton(card);
        shelf->addWidget(card);
        connect(card, &QAbstractButton::clicked, this, [save, key = s.key, page] {
            save("profile", key);
            page->findChild<QWidget *>("customSize")->setVisible(key == "custom");
        });
    }
    layout->addLayout(shelf);
    layout->addSpacing(8);
    auto *size = new QWidget;
    auto *pair = new QHBoxLayout(size);
    pair->setContentsMargins(0, 0, 0, 0);
    pair->setSpacing(10);
    for (const bool wide : {true, false}) {
        auto *s = new Stepper(wide ? "宽度" : "高度", 240, 2048, 10, "", cfg.value(wide ? "width" : "height").toInt(wide ? 390 : 844));
        s->changed = [save, wide](int v) { save(wide ? "width" : "height", v); };
        if (!wide)
            pair->addWidget(label("×", 15, 500, "soft"));
        pair->addWidget(s);
    }
    auto *customRow = row("自定义尺寸", "宽和高，单位是 iOS 的点", size, true);
    customRow->setObjectName("customSize");
    customRow->setVisible(chosen == "custom");
    auto *axis = new Segments({{"portrait", "竖屏"}, {"landscape", "横屏"}},
                              cfg.value("orientation").toString() == "landscape" ? "landscape" : "portrait");
    axis->changed = [save](const QString &v) { save("orientation", v); };
    row("屏幕方向", "应用支持的话，启动时就用这个方向", axis);

    heading("画面");
    auto *hz = new Stepper("屏幕刷新率", 24, 240, 10, " Hz", cfg.value("refresh_hz").toInt(60));
    hz->changed = [save](int v) { save("refresh_hz", v); };
    row("屏幕刷新率", "", hz, true);
    auto *unlock = new Toggle("跑满刷新率", cfg.value("unlock_frame_rate").toBool(false));
    connect(unlock, &QAbstractButton::toggled, this, [save](bool on) { save("unlock_frame_rate", on); });
    row("跑满刷新率", "按上面的刷新率驱动画面，不管应用自己申请多少帧。应用内部的限帧不受影响", unlock);
    auto *zoom = new Stepper("窗口大小", 25, 200, 5, " %", qRound(cfg.value("window_scale").toDouble(1.0) * 100));
    zoom->changed = [save](int v) { save("window_scale", v / 100.); };
    row("窗口大小", "应用窗口打开时的大小，之后可以随意拉伸", zoom);

    heading("应用");
    auto *net = new Toggle("允许应用联网", state.value("network").toBool(true));
    connect(net, &QAbstractButton::toggled, this, [this](bool on) {
        state["network"] = on;
        persist();
        toast->say("已保存，下次启动应用时生效", 2200);
    });
    row("允许应用联网", "", net, true);
    auto *storage = new QWidget;
    auto *pickers = new QHBoxLayout(storage);
    pickers->setContentsMargins(0, 0, 0, 0);
    auto *reveal = new Button("打开", Button::Plate);
    auto *pick = new Button("更换…", Button::Plate);
    pickers->addWidget(reveal);
    pickers->addWidget(pick);
    const QString device = QDir::toNativeSeparators(lib.devicePath(state));
    row("存档位置", device, storage);
    connect(reveal, &QAbstractButton::clicked, this, [this, device] {
        if (!QDesktopServices::openUrl(QUrl::fromLocalFile(device)) || !QFileInfo::exists(device))
            toast->say("这个文件夹还没有创建，启动一次应用后就有了");
    });
    connect(pick, &QAbstractButton::clicked, this, [this] {
        const auto path = QFileDialog::getExistingDirectory(this, "选择虚拟设备存档", lib.devicePath(state));
        if (path.isEmpty())
            return;
        state["deviceState"] = path;
        persist();
        settings();
        toast->say("已更换存档位置");
    });

    heading("工作台");
    QString look = state.value("appearance").toString();
    if (look != "light" && look != "dark")
        look = "system";
    auto *appearance = new Segments({{"system", "跟随系统"}, {"light", "浅色"}, {"dark", "深色"}}, look);
    appearance->changed = [this](const QString &v) {
        state["appearance"] = v;
        persist();
        QTimer::singleShot(motion(200), this, [this] { retheme(); });
    };
    row("外观", "", appearance, true);
    layout->addStretch();
    area->setWidget(page);
    return area;
}
