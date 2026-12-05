// The selected application beside the device that it will run on.
#pragma once
#include "widgets.h"
#include <QtWidgets>
#include <cmath>

class Hero final : public QWidget {
  public:
    Button *open, *favorite, *more;
    std::function<void()> chooseDevice;
    explicit Hero(QWidget *parent = nullptr) : QWidget(parent) {
        setFixedHeight(252);
        setMouseTracking(true);
        open = new Button("启动", Button::Primary, "play", this);
        favorite = new Button({}, Button::Plate, "star", this);
        more = new Button({}, Button::Plate, "more", this);
        more->setToolTip("更多操作");
        more->setAccessibleName("更多操作");
        enter = new QVariantAnimation(this);
        enter->setStartValue(0.);
        enter->setEndValue(1.);
        enter->setDuration(motion(300));
        enter->setEasingCurve(QEasingCurve::OutCubic);
        connect(enter, &QVariantAnimation::valueChanged, this, [this] { update(); });
        start = new QVariantAnimation(this);
        start->setStartValue(0.);
        start->setEndValue(1.);
        start->setDuration(motion(620));
        start->setEasingCurve(QEasingCurve::OutCubic);
        connect(start, &QVariantAnimation::valueChanged, this, [this] { update(); });
    }
    void setEntry(const Entry &e, std::shared_ptr<Artwork> artwork, bool saved, bool active, const QString &opened) {
        const bool other = app.path != e.path;
        app = e;
        art = std::move(artwork);
        running = active;
        meta = QStringList{};
        if (!e.version.isEmpty())
            meta << "版本 " + e.version;
        meta << formatSize(e.bytes);
        if (!opened.isEmpty() && !active)
            meta << opened;
        open->setText(active ? "正在运行" : "启动");
        open->setGlyph(active ? "" : "play");
        open->setEnabled(!active && e.error.isEmpty());
        open->setToolTip(active ? "关闭应用的窗口即可退出" : e.error);
        open->setColors(art->accent(), art->onAccent());
        open->resize(std::max(128, open->sizeHint().width()), 42);
        favorite->resize(42, 42);
        more->resize(42, 42);
        favorite->setGlyph(saved ? "star-full" : "star");
        favorite->setAccessibleName(saved ? "取消收藏" : "收藏应用");
        favorite->setToolTip(favorite->accessibleName());
        place();
        if (other && isVisible())
            enter->start();
        update();
    }
    void setScreen(const Screen &s) {
        screen = s;
        update();
    }
    void launched() { start->start(); }

  protected:
    void resizeEvent(QResizeEvent *) override { place(); }
    void mouseMoveEvent(QMouseEvent *e) override {
        setCursor(device().contains(e->position()) ? Qt::PointingHandCursor : Qt::ArrowCursor);
    }
    void mouseReleaseEvent(QMouseEvent *e) override {
        if (device().contains(e->position()) && chooseDevice)
            chooseDevice();
    }
    void paintEvent(QPaintEvent *) override {
        if (!art)
            return;
        const auto &t = theme();
        QPainter p(this);
        p.setRenderHint(QPainter::Antialiasing);
        const double in = enter->state() == QVariantAnimation::Running ? enter->currentValue().toDouble() : 1;
        const double grown = .94 + .06 * in;
        QRectF icon(0, 0, 156 * grown, 156 * grown);
        icon.moveCenter({side + 78, 118});
        art->drawGlow(p, icon, (t.dark ? .75 : .6) * in);
        art->drawIcon(p, icon, .25 + .75 * in);

        const double x = textLeft, wide = textWidth();
        p.setOpacity(in);
        p.translate((1 - in) * 16, 0);
        int size = 42;
        while (size > 28 && QFontMetricsF(type(size, 600)).horizontalAdvance(app.title) > wide)
            size -= 2;
        p.setFont(type(size, 600));
        p.setPen(t.ink);
        p.drawText(QRectF(x, 40, wide, 58), Qt::AlignVCenter | Qt::TextSingleLine,
                   QFontMetricsF(p.font()).elidedText(app.title, Qt::ElideRight, wide));
        p.setFont(type(14, 500));
        double at = x + 2;
        if (running) {
            p.setPen(Qt::NoPen);
            p.setBrush(t.good);
            p.drawEllipse(QPointF(at + 4, 113), 4, 4);
            at += 18;
        }
        p.setPen(app.error.isEmpty() ? t.soft : t.danger);
        for (const QString &part : app.error.isEmpty() ? meta : QStringList{"无法读取这个应用：" + app.error}) {
            const double room = x + wide - at;
            if (room < 50)
                break;
            const QString fitted = QFontMetricsF(p.font()).elidedText(part, Qt::ElideRight, room);
            p.drawText(QRectF(at, 101, room, 24), Qt::AlignVCenter | Qt::TextSingleLine, fitted);
            at += QFontMetricsF(p.font()).horizontalAdvance(fitted) + 22;
        }
        p.resetTransform();
        p.setOpacity(1);

        const QRectF stand = device();
        if (stand.isNull())
            return;
        const double launch = start->state() == QVariantAnimation::Running ? start->currentValue().toDouble() : 1;
        drawDevice(p, stand.adjusted(6, 6, -6, -42), screen, art.get(), 1 + .5 * std::sin(launch * M_PI));
        p.setFont(type(13, 500));
        p.setPen(t.soft);
        p.drawText(QRectF(stand.left(), stand.bottom() - 26, stand.width(), 22), Qt::AlignCenter,
                   screen.name + (screen.landscape ? "，横屏" : "，竖屏"));
    }

  private:
    static constexpr double side = 40, textLeft = side + 190; // the glow of the icon reaches into the margin
    Entry app;
    std::shared_ptr<Artwork> art;
    Screen screen;
    QStringList meta;
    bool running = false;
    QVariantAnimation *enter, *start;
    QRectF device() const {
        if (width() < 840)
            return {};
        const double w = screen.landscape ? 290 : 200;
        return {width() - side - w, 8, w, 236};
    }
    double textWidth() const {
        const QRectF d = device();
        return (d.isNull() ? width() - side : d.left() - 24) - textLeft;
    }
    void place() {
        open->move(int(textLeft), 148);
        favorite->move(open->x() + open->width() + 10, 148);
        more->move(favorite->x() + 52, 148);
    }
};
