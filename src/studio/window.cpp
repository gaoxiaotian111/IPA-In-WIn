#include "window.h"
#include "hero.h"
#include "shelf.h"
#include "widgets.h"
#include <QtConcurrent>
#include <QtWidgets>
#include <cmath>
#ifdef Q_OS_WIN
#include <dwmapi.h>
#include <windowsx.h>
#pragma comment(lib, "dwmapi.lib")
#endif

namespace {
constexpr int barHeight = 64, margin = 40;

QString openedText(const QString &iso) {
    const auto when = QDateTime::fromString(iso, Qt::ISODate);
    if (!when.isValid())
        return {};
    const qint64 days = when.date().daysTo(QDate::currentDate());
    const QString time = when.time().toString("HH:mm");
    return days == 0   ? "今天 " + time + " 打开过"
           : days == 1 ? "昨天 " + time + " 打开过"
                       : when.date().toString(when.date().year() == QDate::currentDate().year() ? "M月d日" : "yyyy年M月d日") +
                             " 打开过";
}

class WindowButton final : public QAbstractButton {
  public:
    enum Kind { Minimize, Maximize, Close } kind;
    explicit WindowButton(Kind k, QWidget *window) : kind(k) {
        setFixedSize(46, 34);
        setAttribute(Qt::WA_Hover);
        setFocusPolicy(Qt::NoFocus);
        setAccessibleName(k == Minimize ? "最小化" : k == Maximize ? "最大化" : "关闭");
        connect(this, &QAbstractButton::clicked, window, [window, k] {
            if (k == Minimize)
                window->showMinimized();
            else if (k == Close)
                window->close();
            else
                window->isMaximized() ? window->showNormal() : window->showMaximized();
        });
    }

  protected:
    void paintEvent(QPaintEvent *) override {
        const auto &t = theme();
        QPainter p(this);
        if (underMouse())
            p.fillRect(rect(), kind == Close ? QColor(224, 54, 48) : t.plateHover);
        const QColor ink = underMouse() && kind == Close ? QColor(Qt::white) : t.ink;
        p.setPen(QPen(ink, 1));
        const QPoint c = rect().center();
        if (kind == Minimize)
            p.drawLine(c.x() - 5, c.y(), c.x() + 5, c.y());
        else if (kind == Maximize) {
            if (window()->isMaximized()) {
                p.drawRect(c.x() - 5, c.y() - 3, 8, 8);
                p.drawPolyline(QPolygon{{c.x() - 2, c.y() - 4}, {c.x() - 2, c.y() - 6}, {c.x() + 6, c.y() - 6}, {c.x() + 6, c.y() + 2}, {c.x() + 4, c.y() + 2}});
            } else
                p.drawRect(c.x() - 5, c.y() - 5, 10, 10);
        } else {
            p.setRenderHint(QPainter::Antialiasing);
            p.setPen(QPen(ink, 1.2));
            p.drawLine(QPointF(c.x() - 4.5, c.y() - 4.5), QPointF(c.x() + 5.5, c.y() + 5.5));
            p.drawLine(QPointF(c.x() + 5.5, c.y() - 4.5), QPointF(c.x() - 4.5, c.y() + 5.5));
        }
    }
};

class Veil final : public QWidget {
  public:
    using QWidget::QWidget;

  protected:
    void paintEvent(QPaintEvent *) override {
        const auto &t = theme();
        QPainter p(this);
        p.setRenderHint(QPainter::Antialiasing);
        p.fillRect(rect(), faded(t.base, .88));
        QPen pen(t.soft, 2, Qt::CustomDashLine, Qt::RoundCap);
        pen.setDashPattern({4, 5});
        p.setPen(pen);
        p.drawRoundedRect(QRectF(rect()).adjusted(24, 24, -24, -24), 26, 26);
        const QPointF c = QRectF(rect()).center();
        drawGlyph(p, "import", {c.x() - 28, c.y() - 70, 56, 56}, t.ink);
        p.setFont(type(24, 600));
        p.setPen(t.ink);
        p.drawText(QRectF(0, c.y() + 6, width(), 40), Qt::AlignCenter, "松开，安装到应用库");
    }
};
} // namespace

// The light in the room comes from the artwork of the selected application.
class Backdrop final : public QWidget {
  public:
    explicit Backdrop(QWidget *parent) : QWidget(parent) {
        setAttribute(Qt::WA_OpaquePaintEvent);
        fade = new QVariantAnimation(this);
        fade->setStartValue(0.);
        fade->setEndValue(1.);
        fade->setDuration(motion(420));
        fade->setEasingCurve(QEasingCurve::InOutQuad);
        connect(fade, &QVariantAnimation::valueChanged, this, [this] { update(); });
        connect(fade, &QVariantAnimation::finished, this, [this] { before = {}; });
        noise = QImage(128, 128, QImage::Format_ARGB32_Premultiplied);
        QRandomGenerator random(7);
        for (int y = 0; y < 128; ++y)
            for (int x = 0; x < 128; ++x) {
                const int a = random.bounded(4);
                noise.setPixel(x, y, random.bounded(2) ? qRgba(a, a, a, a) : qRgba(0, 0, 0, a));
            }
    }
    void setArtwork(std::shared_ptr<Artwork> next) {
        if (next == art)
            return;
        if (isVisible() && fade->duration() > 0)
            before = now;
        art = std::move(next);
        now = {};
        fade->stop();
        if (!before.isNull())
            fade->start();
        update();
    }
    void retheme() {
        now = before = {};
        fade->stop();
        update();
    }

  protected:
    void paintEvent(QPaintEvent *e) override {
        if (now.size() != (size() + QSize(1, 1)) / 2)
            now = compose();
        QPainter p(this);
        p.setClipRegion(e->region());
        p.setRenderHint(QPainter::SmoothPixmapTransform);
        const bool running = fade->state() == QVariantAnimation::Running && !before.isNull();
        if (running) {
            p.drawPixmap(rect(), before);
            p.setOpacity(fade->currentValue().toDouble());
        }
        p.drawPixmap(rect(), now);
        p.setOpacity(1);
        p.drawTiledPixmap(rect(), grain());
        if (!window()->isMaximized()) {
            p.setPen(theme().line);
            p.drawRect(rect().adjusted(0, 0, -1, -1));
        }
    }

  private:
    std::shared_ptr<Artwork> art;
    QPixmap now, before, grainCache;
    QImage noise;
    QVariantAnimation *fade;
    const QPixmap &grain() {
        if (grainCache.isNull())
            grainCache = QPixmap::fromImage(noise);
        return grainCache;
    }
    QPixmap compose() const {
        const auto &t = theme();
        QPixmap pm((size() + QSize(1, 1)) / 2);
        pm.fill(t.base);
        QPainter p(&pm);
        const QRectF all(pm.rect());
        if (art) {
            p.setRenderHint(QPainter::SmoothPixmapTransform);
            p.drawImage(all, art->ambient());
            QLinearGradient tint(0, 0, all.width() * .25, all.height());
            tint.setColorAt(0, faded(t.base, t.dark ? .52 : .62));
            tint.setColorAt(.45, faded(t.base, t.dark ? .74 : .78));
            tint.setColorAt(1, faded(t.base, t.dark ? .93 : .94));
            p.fillRect(all, tint);
        } else {
            QRadialGradient glow(all.width() * .5, all.height() * .55, all.width() * .6);
            glow.setColorAt(0, faded(QColor(58, 134, 255), t.dark ? .3 : .2));
            glow.setColorAt(1, Qt::transparent);
            p.fillRect(all, glow);
        }
        return pm;
    }
};

class EmptyView final : public QWidget {
  public:
    Button *action;
    explicit EmptyView(QWidget *parent = nullptr) : QWidget(parent) {
        action = new Button("选择 IPA 文件", Button::Primary, "plus", this);
        action->adjustSize();
    }
    void say(const QString &g, const QString &h, const QString &d, bool offer) {
        glyph = g;
        heading = h;
        detail = d;
        action->setVisible(offer);
        update();
    }

  protected:
    void resizeEvent(QResizeEvent *) override {
        action->move((width() - action->width()) / 2, height() / 2 + 72);
    }
    void paintEvent(QPaintEvent *) override {
        const auto &t = theme();
        QPainter p(this);
        p.setRenderHint(QPainter::Antialiasing);
        const double cx = width() / 2., cy = height() / 2.;
        const QRectF plate(cx - 44, cy - 108, 88, 88);
        p.fillPath(squircle(plate), t.plate);
        drawGlyph(p, glyph, plate.adjusted(27, 27, -27, -27), t.soft);
        p.setFont(type(20, 600));
        p.setPen(t.ink);
        p.drawText(QRectF(0, cy - 4, width(), 30), Qt::AlignCenter, heading);
        p.setFont(type(14));
        p.setPen(t.soft);
        p.drawText(QRectF(0, cy + 30, width(), 24), Qt::AlignCenter, detail);
    }

  private:
    QString glyph, heading, detail;
};

Studio::Studio(Library library) : lib(std::move(library)), state(readObject(lib.statePath())) {
    setWindowFlag(Qt::FramelessWindowHint);
    setWindowTitle("IPA Studio");
    QPixmap mark(128, 128);
    mark.fill(Qt::transparent);
    {
        QPainter p(&mark);
        drawBrand(p, {4, 4, 120, 120});
    }
    setWindowIcon(mark);
    resize(1180, 800);
    setMinimumSize(920, 620);
    setAcceptDrops(true);
    applyTheme(state.value("appearance").toString());
    compact = state.value("listView").toBool();

    backdrop = new Backdrop(this);
    setCentralWidget(backdrop);
    auto *shell = new QVBoxLayout(backdrop);
    shell->setContentsMargins(0, 0, 0, 0);
    shell->setSpacing(0);

    bar = new QWidget;
    bar->setFixedHeight(barHeight);
    auto *top = new QHBoxLayout(bar);
    top->setContentsMargins(margin, 0, 0, 0);
    top->setSpacing(6);
    auto *logo = new QLabel;
    logo->setPixmap(mark.scaled(56, 56, Qt::KeepAspectRatio, Qt::SmoothTransformation));
    logo->setScaledContents(true);
    logo->setFixedSize(28, 28);
    top->addWidget(logo);
    top->addSpacing(18);
    for (const auto &nav : {std::pair{"library", "应用库"}, std::pair{"favorites", "收藏"}, std::pair{"recent", "最近打开"}}) {
        auto *b = new Button(nav.second, Button::Tab);
        b->setProperty("section", nav.first);
        connect(b, &QAbstractButton::clicked, this, [this, id = QString(nav.first)] { chooseSection(id); });
        navigation << b;
        top->addWidget(b);
    }
    top->addStretch();
    search = new QLineEdit;
    search->setObjectName("search");
    search->setAccessibleName("搜索应用");
    search->setPlaceholderText("搜索");
    search->setClearButtonEnabled(true);
    search->setFixedSize(208, 38);
    search->addAction(QIcon(), QLineEdit::LeadingPosition);
    top->addWidget(search);
    top->addSpacing(4);
    importButton = new Button("导入", Button::Plate, "plus");
    importButton->setToolTip("导入 IPA 文件（Ctrl+O），也可以直接拖进窗口");
    top->addWidget(importButton);
    settingsButton = new Button({}, Button::Ghost, "settings");
    settingsButton->setToolTip("设置");
    settingsButton->setAccessibleName("设置");
    top->addWidget(settingsButton);
    top->addSpacing(14);
    auto *controls = new QHBoxLayout;
    controls->setSpacing(0);
    for (auto kind : {WindowButton::Minimize, WindowButton::Maximize, WindowButton::Close})
        controls->addWidget(new WindowButton(kind, this), 0, Qt::AlignTop);
    top->addLayout(controls);
    shell->addWidget(bar);

    pages = new QStackedWidget;
    shell->addWidget(pages, 1);
    auto *home = new QWidget;
    auto *layout = new QVBoxLayout(home);
    layout->setContentsMargins(0, 0, 0, 0);
    layout->setSpacing(0);
    hero = new Hero;
    hero->hide();
    hero->chooseDevice = [this] { settings(); };
    layout->addWidget(hero);
    auto *line = new QHBoxLayout;
    line->setContentsMargins(margin, 10, margin, 12);
    count = new QLabel;
    count->setTextFormat(Qt::PlainText);
    line->addWidget(count);
    line->addStretch();
    views = new Segments({{"grid", "网格"}, {"list", "列表"}}, compact ? "list" : "grid", true);
    views->setToolTip("网格或列表");
    views->setAccessibleName("显示方式");
    line->addWidget(views);
    layout->addLayout(line);
    grid = new Shelf(entries, running);
    grid->artwork = [this](const Entry &e) { return artwork(e); };
    grid->setAccessibleName("应用列表");
    grid->viewport()->installEventFilter(this);
    grid->setContextMenuPolicy(Qt::CustomContextMenu);
    auto *shelf = new QHBoxLayout;
    shelf->setContentsMargins(14, 0, 14, 0);
    shelf->addWidget(grid);
    empty = new EmptyView;
    shelf->addWidget(empty);
    layout->addLayout(shelf, 1);
    pages->addWidget(home);

    veil = new Veil(this);
    veil->setAttribute(Qt::WA_TransparentForMouseEvents);
    veil->hide();
    toast = new Toast(this);

    const auto choose = [this] {
        importPaths(QFileDialog::getOpenFileNames(this, "导入 IPA", {}, "iOS 应用 (*.ipa)"));
    };
    connect(importButton, &QAbstractButton::clicked, this, choose);
    connect(empty->action, &QAbstractButton::clicked, this, choose);
    connect(settingsButton, &QAbstractButton::clicked, this,
            [this] { pages->currentIndex() ? chooseSection(section) : settings(); });
    connect(search, &QLineEdit::textChanged, this, [this] {
        if (pages->currentIndex())
            chooseSection("library");
        else
            refresh();
    });
    connect(hero->open, &QAbstractButton::clicked, this, [this] { launch(); });
    connect(hero->favorite, &QAbstractButton::clicked, this, [this] { markFavorite(); });
    connect(hero->more, &QAbstractButton::clicked, this,
            [this] { contextMenu(grid->visualItemRect(grid->currentItem()).center()); });
    views->changed = [this](const QString &id) {
        compact = id == "list";
        state["listView"] = compact;
        persist();
        layoutGrid();
    };
    connect(grid, &QListWidget::currentItemChanged, this, [this](QListWidgetItem *it, QListWidgetItem *) { present(it); });
    connect(grid, &QListWidget::itemActivated, this, [this] { launch(); });
    connect(grid, &QListWidget::customContextMenuRequested, this, [this](const QPoint &pt) { contextMenu(pt); });
    auto *find = new QShortcut(QKeySequence::Find, this);
    connect(find, &QShortcut::activated, search, [this] {
        search->setFocus();
        search->selectAll();
    });
    auto *open = new QShortcut(QKeySequence::Open, this);
    connect(open, &QShortcut::activated, this, choose);
    connect(qGuiApp->styleHints(), &QStyleHints::colorSchemeChanged, this, [this] { retheme(); });
    retheme();
    chooseSection("library");
    updateDevice();
}

void Studio::retheme() {
    applyTheme(state.value("appearance").toString());
    setStyleSheet(themeSheet());
    search->actions().first()->setIcon(glyphIcon("search", theme().soft));
    backdrop->retheme();
    if (const auto *e = current())
        hero->open->setColors(artwork(*e)->accent(), artwork(*e)->onAccent());
    for (auto *w : findChildren<QWidget *>())
        w->update();
    if (pages->currentIndex())
        settings();
}

// --- The frame -----------------------------------------------------------------
// The window draws its own title bar and keeps the shadow, snapping, resizing and
// minimizing of an ordinary window of Windows.
void Studio::showEvent(QShowEvent *e) {
    QMainWindow::showEvent(e);
#ifdef Q_OS_WIN
    if (framed || QGuiApplication::platformName() != "windows")
        return;
    framed = true;
    const HWND window = HWND(winId());
    SetWindowLongPtrW(window, GWL_STYLE,
                      GetWindowLongPtrW(window, GWL_STYLE) | WS_CAPTION | WS_THICKFRAME | WS_MAXIMIZEBOX | WS_MINIMIZEBOX);
    const MARGINS edge{0, 0, 1, 0};
    DwmExtendFrameIntoClientArea(window, &edge);
    SetWindowPos(window, nullptr, 0, 0, 0, 0, SWP_FRAMECHANGED | SWP_NOMOVE | SWP_NOSIZE | SWP_NOZORDER | SWP_NOACTIVATE);
#endif
}
bool Studio::nativeEvent(const QByteArray &kind, void *message, qintptr *result) {
#ifdef Q_OS_WIN
    const auto *msg = static_cast<MSG *>(message);
    if (framed && msg->message == WM_NCCALCSIZE && msg->wParam) {
        auto &area = reinterpret_cast<NCCALCSIZE_PARAMS *>(msg->lParam)->rgrc[0];
        if (IsZoomed(msg->hwnd)) { // Windows places the borders of a maximized window outside the screen
            const UINT dpi = GetDpiForWindow(msg->hwnd);
            const int pad = GetSystemMetricsForDpi(SM_CXPADDEDBORDER, dpi);
            InflateRect(&area, -GetSystemMetricsForDpi(SM_CXSIZEFRAME, dpi) - pad, -GetSystemMetricsForDpi(SM_CYSIZEFRAME, dpi) - pad);
        }
        *result = 0;
        return true;
    }
    if (framed && msg->message == WM_NCHITTEST) {
        POINT at{GET_X_LPARAM(msg->lParam), GET_Y_LPARAM(msg->lParam)};
        RECT area;
        ScreenToClient(msg->hwnd, &at);
        GetClientRect(msg->hwnd, &area);
        if (!IsZoomed(msg->hwnd)) {
            const int edge = MulDiv(6, GetDpiForWindow(msg->hwnd), 96);
            const int column = at.x < edge ? 0 : at.x >= area.right - edge ? 2 : 1;
            const int row = at.y < edge ? 0 : at.y >= area.bottom - edge ? 2 : 1;
            constexpr int zones[3][3] = {{HTTOPLEFT, HTTOP, HTTOPRIGHT}, {HTLEFT, HTCLIENT, HTRIGHT}, {HTBOTTOMLEFT, HTBOTTOM, HTBOTTOMRIGHT}};
            if (zones[row][column] != HTCLIENT) {
                *result = zones[row][column];
                return true;
            }
        }
        const QPoint point = QPoint(at.x, at.y) / devicePixelRatioF();
        auto *hit = childAt(point);
        *result = point.y() < barHeight && (!hit || hit == bar || qobject_cast<QLabel *>(hit)) ? HTCAPTION : HTCLIENT;
        return true;
    }
#endif
    return QMainWindow::nativeEvent(kind, message, result);
}
void Studio::changeEvent(QEvent *e) {
    QMainWindow::changeEvent(e);
    if (e->type() == QEvent::WindowStateChange)
        backdrop->update();
}
void Studio::resizeEvent(QResizeEvent *e) {
    QMainWindow::resizeEvent(e);
    veil->setGeometry(rect());
}
void Studio::keyPressEvent(QKeyEvent *e) {
    if (e->key() == Qt::Key_Escape && pages->currentIndex())
        chooseSection(section);
    else if (e->key() == Qt::Key_Escape && !search->text().isEmpty())
        search->clear();
    else
        QMainWindow::keyPressEvent(e);
}

void Studio::persist() {
    try {
        saveObject(lib.statePath(), state);
    } catch (const std::exception &e) {
        Dialog::notify(this, "设置未保存", QString::fromUtf8(e.what()));
    }
}
void Studio::load(bool sync) {
    if (loading)
        return;
    if (sync) {
        entries = lib.scan();
        art.clear();
        refresh();
        return;
    }
    loading = true;
    importButton->setEnabled(false);
    if (entries.isEmpty())
        empty->say("grid", "正在读取应用库", "第一次安装会解压 IPA，可能要等一会儿", false);
    auto watcher = new QFutureWatcher<QVector<Entry>>(this);
    connect(watcher, &QFutureWatcher<QVector<Entry>>::finished, this, [this, watcher] {
        QString error;
        try {
            entries = watcher->result();
        } catch (const std::exception &e) {
            error = QString::fromUtf8(e.what());
        }
        watcher->deleteLater();
        loading = false;
        art.clear();
        importButton->setEnabled(true);
        refresh();
        if (!error.isEmpty())
            Dialog::notify(this, "应用库读取失败", error);
    });
    watcher->setFuture(QtConcurrent::run([lib = lib] { return lib.scan(); }));
}
const Entry *Studio::current() const {
    auto item = grid->currentItem();
    const int i = item ? item->data(Qt::UserRole).toInt() : -1;
    return i >= 0 && i < entries.size() ? &entries[i] : nullptr;
}
std::shared_ptr<Artwork> Studio::artwork(const Entry &entry) {
    auto &a = art[entry.path];
    if (!a)
        a = std::make_shared<Artwork>(entry);
    return a;
}
void Studio::present(QListWidgetItem *item) {
    const int i = item ? item->data(Qt::UserRole).toInt() : -1;
    if (i < 0 || i >= entries.size())
        return;
    const auto &e = entries[i];
    selected = e.path;
    backdrop->setArtwork(artwork(e));
    hero->setEntry(e, artwork(e), item->data(Qt::UserRole + 1).toBool(), running.contains(e.key()),
                   openedText(state.value("openedAt").toObject().value(e.key()).toString()));
}
void Studio::refresh() {
    const QString last = selected;
    const int scroll = grid->verticalScrollBar()->value();
    {
        const QSignalBlocker quiet(grid);
        grid->clear();
        const auto fav = state.value("favorites").toArray(), recent = state.value("recent").toArray();
        QVector<int> indices;
        for (int i = 0; i < entries.size(); ++i) {
            const auto &e = entries[i];
            if (section == "favorites" && !fav.contains(e.key()))
                continue;
            if (section == "recent" && !recent.contains(e.key()))
                continue;
            if (!(e.title + " " + e.id + " " + QFileInfo(e.path).fileName())
                     .contains(search->text().trimmed(), Qt::CaseInsensitive))
                continue;
            indices << i;
        }
        if (section == "recent") {
            auto order = recent.toVariantList();
            std::stable_sort(indices.begin(), indices.end(), [&](int a, int b) {
                return order.indexOf(entries[a].key()) < order.indexOf(entries[b].key());
            });
        }
        int selection = 0;
        for (int i : indices) {
            const auto &e = entries[i];
            auto *item = new QListWidgetItem(e.title, grid);
            item->setData(Qt::UserRole, i);
            item->setData(Qt::UserRole + 1, fav.contains(e.key()));
            item->setToolTip(e.title + "\n" + (e.error.isEmpty() ? e.id : e.error));
            if (e.path == last)
                selection = grid->count() - 1;
        }
        if (grid->count())
            grid->setCurrentRow(selection);
    }
    const bool any = grid->count() > 0, searching = !search->text().trimmed().isEmpty();
    grid->setVisible(any);
    empty->setVisible(!any);
    hero->setVisible(any);
    count->setVisible(any);
    views->setVisible(any);
    if (any)
        present(grid->currentItem());
    const QString name = searching ? "搜索结果" : section == "library" ? "全部应用" : section == "favorites" ? "收藏" : "最近打开";
    count->setFont(type(18, 600));
    count->setText(name + "  " + QString::number(grid->count()));
    if (searching)
        empty->say("search", "没有找到“" + search->text().trimmed() + "”", "换个名字试试，也可以搜应用标识", false);
    else if (section == "favorites")
        empty->say("star", "还没有收藏", "选中应用后点星形按钮，就会出现在这里", false);
    else if (section == "recent")
        empty->say("play", "还没有打开过应用", "启动过的应用会按时间排在这里", false);
    else if (!loading)
        empty->say("import", "把 IPA 拖进来", "应用会安装到这台电脑，原文件不会改动", true);
    layoutGrid();
    grid->verticalScrollBar()->setValue(scroll);
}
void Studio::layoutGrid() {
    grid->compact = compact;
    // The width of the scroll bar stays free, so that the icons do not move when it appears.
    const int w = std::max(1, grid->width() - Shelf::indent - grid->verticalScrollBar()->sizeHint().width() - 14);
    grid->zoom = w > 1700 ? 1.35 : 1; // larger icons in a large window
    const int columns = compact ? 1 : std::max(3, int(w / (142 * grid->zoom)));
    grid->setGridSize(QSize(w / columns, compact ? 62 : int(162 * grid->zoom)));
    grid->viewport()->update();
}
bool Studio::eventFilter(QObject *obj, QEvent *event) {
    if (obj == grid->viewport() && event->type() == QEvent::Resize)
        layoutGrid();
    return QMainWindow::eventFilter(obj, event);
}
void Studio::chooseSection(const QString &id) {
    section = id;
    for (auto b : navigation)
        b->setChecked(b->property("section").toString() == id);
    pages->setCurrentIndex(0);
    while (pages->count() > 1) {
        auto *page = pages->widget(1);
        pages->removeWidget(page);
        page->deleteLater();
    }
    refresh();
}
void Studio::markFavorite() {
    auto e = current();
    if (!e)
        return;
    auto arr = state.value("favorites").toArray();
    auto id = e->key();
    if (arr.contains(id)) {
        for (int i = arr.size() - 1; i >= 0; --i)
            if (arr[i] == id)
                arr.removeAt(i);
    } else
        arr.append(id);
    state["favorites"] = arr;
    persist();
    refresh();
}
namespace {
class AppMenu final : public QMenu {
  public:
    explicit AppMenu(QWidget *parent) : QMenu(parent) {
        setWindowFlags(Qt::Popup | Qt::FramelessWindowHint | Qt::NoDropShadowWindowHint);
        setAttribute(Qt::WA_TranslucentBackground);
        setMinimumWidth(196);
    }
    QAction *removeAction = nullptr;

  protected:
    void paintEvent(QPaintEvent *e) override {
        QMenu::paintEvent(e);
        if (!removeAction)
            return;
        // Style sheets replace the palette, so the red words are drawn over the plain ones.
        const QRect r = actionGeometry(removeAction);
        const auto &t = theme();
        QPainter p(this);
        p.setRenderHint(QPainter::Antialiasing);
        p.setPen(Qt::NoPen);
        p.setBrush(t.panel);
        p.drawRect(r);
        if (activeAction() == removeAction && removeAction->isEnabled()) {
            p.setBrush(faded(t.danger, .16));
            p.drawRoundedRect(r, 7, 7);
        }
        const QColor ink = removeAction->isEnabled() ? t.danger : t.faint;
        drawGlyph(p, "trash", QRectF(r.x() + 4, r.center().y() - 8, 17, 17), ink);
        p.setPen(ink);
        p.setFont(type(14, 500));
        p.drawText(r.adjusted(32, 0, 0, 0), Qt::AlignVCenter, removeAction->text());
    }
};
} // namespace

void Studio::confirmUninstall(const Entry &entry) {
    if (loading)
        return;
    Dialog prompt(this, "卸载“" + entry.title + "”？", 480);
    prompt.say("会永久删除：安装目录，以及这个应用的存档、缓存和钥匙串数据。同一应用标识的其他版本也用这些数据。");
    prompt.say("会保留：原始 IPA、迁移备份，以及分不清归属的旧共享钥匙串条目。");
    auto *cancel = prompt.addButton("取消", Button::Plate, QDialog::Rejected);
    prompt.addButton("卸载", Button::Danger, QDialog::Accepted);
    prompt.setDefault(cancel);
    if (prompt.exec() != QDialog::Accepted)
        return;
    loading = true;
    importButton->setEnabled(false);
    toast->say("正在卸载 " + entry.title, 60000);
    auto *watcher = new QFutureWatcher<QString>(this);
    connect(watcher, &QFutureWatcher<QString>::finished, this,
            [this, watcher, entry, keepAlive = std::make_shared<QEventLoopLocker>()] {
                const QString error = watcher->result();
                watcher->deleteLater();
                loading = false;
                if (error.isEmpty()) {
                    const bool otherVersion =
                        std::any_of(entries.cbegin(), entries.cend(), [&](const Entry &other) {
                            return other.path != entry.path && other.key() == entry.key();
                        });
                    if (!otherVersion) {
                        for (const auto &field : {"favorites", "recent"}) {
                            auto list = state.value(field).toArray();
                            for (int i = list.size() - 1; i >= 0; --i)
                                if (list[i] == entry.key())
                                    list.removeAt(i);
                            state[field] = list;
                        }
                        auto opened = state.value("openedAt").toObject();
                        opened.remove(entry.key());
                        state["openedAt"] = opened;
                        persist();
                    }
                    toast->say("已卸载 " + entry.title);
                } else {
                    toast->say("没有卸载 " + entry.title);
                    Dialog::notify(this, "无法完成卸载", error);
                }
                load();
            });
    watcher->setFuture(QtConcurrent::run([library = lib, entry, settings = state]() -> QString {
        try {
            library.uninstall(entry, settings);
            return {};
        } catch (const std::exception &e) {
            return QString::fromUtf8(e.what());
        }
    }));
}
void Studio::contextMenu(const QPoint &pt) {
    auto item = grid->itemAt(pt);
    if (!item)
        return;
    grid->setCurrentItem(item);
    const Entry entry = *current();
    const QColor ink = theme().soft;
    const bool saved = item->data(Qt::UserRole + 1).toBool();
    AppMenu menu(this);
    menu.addAction(glyphIcon("play", ink), "启动", this, [this] { launch(); })->setEnabled(!running.contains(entry.key()));
    menu.addAction(glyphIcon(saved ? "star-full" : "star", ink), saved ? "取消收藏" : "收藏", this, [this] { markFavorite(); });
    menu.addSeparator();
    menu.addAction(glyphIcon("folder", ink), "打开安装目录", this, [entry] {
        QDesktopServices::openUrl(
            QUrl::fromLocalFile(QFileInfo(entry.path).isDir() ? entry.path : QFileInfo(entry.path).absolutePath()));
    });
    menu.addAction(glyphIcon("plugin", ink), "注入动态库…", this, [this, entry] { debugSettings(entry); });
    menu.addSeparator();
    menu.removeAction = menu.addAction(glyphIcon("trash", theme().danger), "卸载应用");
    menu.removeAction->setEnabled(!loading);
    if (menu.exec(grid->viewport()->mapToGlobal(pt)) == menu.removeAction)
        confirmUninstall(entry);
}
void Studio::dragEnterEvent(QDragEnterEvent *ev) {
    if (loading)
        return;
    for (auto url : ev->mimeData()->urls())
        if (url.isLocalFile() && url.toLocalFile().endsWith(".ipa", Qt::CaseInsensitive)) {
            ev->acceptProposedAction();
            veil->show();
            veil->raise();
            break;
        }
}
void Studio::dragLeaveEvent(QDragLeaveEvent *) { veil->hide(); }
void Studio::dropEvent(QDropEvent *ev) {
    veil->hide();
    QStringList paths;
    for (auto url : ev->mimeData()->urls())
        if (url.isLocalFile())
            paths << url.toLocalFile();
    if (!paths.isEmpty()) {
        ev->acceptProposedAction();
        importPaths(paths);
    }
}
void Studio::importPaths(QStringList paths) {
    if (loading || paths.isEmpty())
        return;
    loading = true;
    importButton->setEnabled(false);
    toast->say(paths.size() == 1 ? "正在安装 " + QFileInfo(paths.first()).completeBaseName()
                                 : QString("正在安装 %1 个应用").arg(paths.size()),
               3600000);
    auto watcher = new QFutureWatcher<QStringList>(this);
    connect(watcher, &QFutureWatcher<QStringList>::finished, this, [this, watcher, total = paths.size()] {
        QStringList issues;
        try {
            issues = watcher->result();
        } catch (const std::exception &e) {
            issues << QString::fromUtf8(e.what());
        }
        watcher->deleteLater();
        loading = false;
        search->clear();
        chooseSection("library");
        load();
        toast->say(issues.isEmpty() ? "安装完成" : issues.size() < total ? "装好了一部分" : "没有安装");
        if (!issues.isEmpty())
            Dialog::notify(this, issues.size() < total ? "有应用没装上" : "没有装上", issues.join("\n\n"));
    });
    watcher->setFuture(QtConcurrent::run([lib = lib, paths] { return lib.importFiles(paths); }));
}
void Studio::updateDevice() { hero->setScreen(currentScreen(lib)); }

bool Studio::checkInterface(const QString &screenshot) {
    const auto require = [](bool value, const char *what) {
        if (!value)
            throw std::runtime_error(std::string("GUI self-test failed (") + what + ")");
    };
    require(!entries.isEmpty() && current(), "empty library");
    QTemporaryDir scratch;
    require(scratch.isValid(), "temporary directory");
    Library isolated{scratch.path()};
    {
        QDir().mkpath(scratch.filePath("src"));
        require(QFile::copy(lib.workspace + "/src/display_profiles.json", scratch.filePath("src/display_profiles.json")),
                "display catalog fixture");
        QDir().mkpath(QFileInfo(isolated.settingsPath()).absolutePath());
        saveObject(isolated.settingsPath(), {{"profile", "iphone13"}});
        const QString originalDevice = isolated.devicePath({});
        Studio fixture(isolated);
        fixture.settings();
        QAbstractButton *tablet = nullptr;
        for (auto *button : fixture.findChildren<QAbstractButton *>())
            if (button->property("profile").toString() == "ipad")
                tablet = button;
        require(tablet, "iPad in the settings");
        tablet->click();
        require(readObject(isolated.settingsPath()).value("profile").toString() == "ipad" &&
                    isolated.devicePath(readObject(isolated.statePath())) == originalDevice,
                "iPad profile must keep the existing device storage");
        fixture.chooseSection("library");
        if (!screenshot.isEmpty()) {
            fixture.resize(fixture.minimumSize());
            QString path = screenshot;
            require(fixture.grab().save(path.insert(path.lastIndexOf('.'), "-empty")), "screenshot of an empty library");
        }
        require(fixture.empty->isVisibleTo(&fixture) && fixture.empty->action->isVisibleTo(&fixture), "empty library offers import");
    }
    const Entry *sample = nullptr;
    for (const auto &entry : entries) {
        if (entry.error.isEmpty() && QFileInfo(entry.source).isFile() && (!sample || entry.bytes < sample->bytes))
            sample = &entry;
    }
    Entry runnable = *current();
    if (sample) {
        auto errors = isolated.importFiles({sample->source});
        if (!errors.isEmpty())
            throw std::runtime_error(errors.join("\n").toStdString());
        auto imported = isolated.scan();
        require(imported.size() == 1 && imported.first().error.isEmpty() && QFileInfo(imported.first().path).isDir(),
                "installed directory");
        require(!isolated.importFiles({sample->source}).isEmpty(), "collision");
        runnable = imported.first();
        {
            // A workspace without a runner: the failure has to reach the user.
            Studio fixture(isolated);
            fixture.load(true);
            fixture.QWidget::show();
            QApplication::processEvents();
            fixture.launch();
            Dialog *failure = nullptr;
            for (auto *w : QApplication::topLevelWidgets())
                if (auto *d = dynamic_cast<Dialog *>(w); d && d->isVisible())
                    failure = d;
            require(failure && failure->text().contains(runnable.title) && fixture.running.isEmpty(),
                    "a failed launch is reported");
            QString path = screenshot;
            require(screenshot.isEmpty() || failure->grab().save(path.insert(path.lastIndexOf('.'), "-failure")),
                    "screenshot of a failure");
            failure->reject();
        }
        checkUninstall(sample->source);
    }
    QFile bad(scratch.filePath("broken.ipa"));
    require(bad.open(QIODevice::WriteOnly) && bad.write("invalid") == 7, "temporary IPA");
    bad.close();
    require(!isolated.importFiles({bad.fileName()}).isEmpty() && isolated.scan().size() == (sample ? 1 : 0), "invalid IPA");
    const auto args =
        (sample ? isolated : lib).nativeArguments(runnable, {{"deviceState", scratch.path()}, {"network", false}}, "report");
    require(args.value(args.indexOf("--client-app") + 1) == runnable.path && args.last() == runnable.id &&
                !args.contains("--network") && args.value(args.indexOf("--device-state") + 1) == scratch.path(),
            "launch arguments");
    const int full = grid->count();
    search->setText("nonexistent-c8a04948");
    require(!grid->count() && empty->isVisible(), "search filter");
    search->clear();
    require(grid->count() == full, "clear search");
    const auto picture = [&](const QString &suffix) {
        if (screenshot.isEmpty())
            return true;
        for (auto *a : findChildren<QVariantAnimation *>())
            a->setCurrentTime(a->duration());
        QApplication::processEvents();
        layoutGrid();
        grid->doItemsLayout();
        QApplication::processEvents();
        QString path = screenshot;
        return grab().save(path.insert(path.lastIndexOf('.'), suffix));
    };
    views->choose("list");
    require(compact, "list mode");
    require(picture("-list"), "screenshot of the list");
    views->choose("grid");
    require(!compact, "grid mode");
    const auto saved = state.value("favorites"), appearance = state.value("appearance");
    markFavorite();
    chooseSection("favorites");
    const bool favOk = grid->count() == state.value("favorites").toArray().size();
    state["favorites"] = saved;
    persist();
    chooseSection("recent");
    for (const QString look : {"light", "dark"}) {
        state["appearance"] = look;
        chooseSection("library");
        grid->setCurrentRow(0);
        retheme();
        require(picture("-" + look), "screenshot");
        if (screenshot.isEmpty())
            continue;
        grid->setCurrentRow(std::min(2, grid->count() - 1));
        require(picture("-" + look + "-other"), "screenshot");
        const QSize usual = size();
        resize(usual.width(), 1180);
        settings();
        require(picture("-" + look + "-settings"), "screenshot of the settings");
        resize(usual);
        chooseSection("library");
        QTimer::singleShot(0, this, [&] {
            if (auto *menu = QApplication::activePopupWidget()) {
                QString path = screenshot;
                menu->grab().save(path.insert(path.lastIndexOf('.'), "-" + look + "-menu"));
                menu->close();
            }
        });
        contextMenu(grid->visualItemRect(grid->currentItem()).center());
        // An application that runs cannot be started again.
        running.insert(current()->key());
        refresh();
        toast->say("正在打开 " + current()->title);
        require(!hero->open->isEnabled() && picture("-" + look + "-running"), "a running application");
        running.clear();
        refresh();
        require(hero->open->isEnabled(), "an application that ended");
        Dialog ask(this, "卸载“示例”？", 480);
        ask.say("会永久删除：安装目录，以及这个应用的存档、缓存和钥匙串数据。");
        ask.addButton("取消", Button::Plate, 0);
        ask.addButton("卸载", Button::Danger, 1);
        ask.open();
        QApplication::processEvents();
        QString path = screenshot;
        require(ask.grab().save(path.insert(path.lastIndexOf('.'), "-" + look + "-dialog")), "screenshot of a dialog");
        ask.reject();
    }
    state["appearance"] = appearance;
    persist();
    chooseSection("library");
    grid->setCurrentRow(0);
    QApplication::processEvents();
    if (!screenshot.isEmpty()) {
        QString path = screenshot;
        QFile icon(path.replace(".png", ".ico"));
        require(icon.open(QIODevice::WriteOnly) && icon.write(artwork(*current())->windowsIcon()) > 0, "icon of an application");
    }
    return favOk && hero->open->isVisibleTo(this) && hero->favorite->isVisibleTo(this) &&
           hero->isAncestorOf(hero->open) && (screenshot.isEmpty() || grab().save(screenshot));
}
