// The applications as a grid of icons or as a list.
#pragma once
#include "widgets.h"
#include <QtWidgets>
#include <cmath>

class Shelf final : public QListWidget {
  public:
    static constexpr int indent = 26;
    bool compact = false;
    double zoom = 1;
    const QVector<Entry> &apps;
    const QSet<QString> &running;
    std::function<std::shared_ptr<Artwork>(const Entry &)> artwork;
    Shelf(const QVector<Entry> &a, const QSet<QString> &r) : apps(a), running(r) {
        setFrameShape(QFrame::NoFrame);
        setViewportMargins(indent, 0, 0, 0);
        setViewMode(QListView::IconMode);
        setFlow(QListView::LeftToRight);
        setMovement(QListView::Static);
        setResizeMode(QListView::Adjust);
        setWrapping(true);
        setUniformItemSizes(true);
        setHorizontalScrollBarPolicy(Qt::ScrollBarAlwaysOff);
        setVerticalScrollMode(QAbstractItemView::ScrollPerPixel);
        setMouseTracking(true);
        setAcceptDrops(false);
        viewport()->setAcceptDrops(false);
        viewport()->setAutoFillBackground(false);
        verticalScrollBar()->setSingleStep(28);
        setItemDelegate(new Tile(this));
        auto *timer = new QTimer(this);
        timer->setInterval(8);
        connect(timer, &QTimer::timeout, this, [this, timer] {
            const double step = motion(1) ? std::min(1., clock.restart() / 120.) : 1;
            bool moving = false;
            for (auto it = lift.begin(); it != lift.end();) {
                const double target = it.key() == under ? 1 : 0;
                it.value() += std::clamp(target - it.value(), -step, step);
                if (auto *entry = item(it.key()))
                    viewport()->update(visualItemRect(entry));
                moving |= it.value() != target;
                if (it.value() == 0 && !target)
                    it = lift.erase(it);
                else
                    ++it;
            }
            if (!moving)
                timer->stop();
        });
        glide = timer;
    }

  protected:
    void mouseMoveEvent(QMouseEvent *e) override {
        QListWidget::mouseMoveEvent(e);
        hover(row(itemAt(e->position().toPoint())));
    }
    void leaveEvent(QEvent *e) override {
        QListWidget::leaveEvent(e);
        hover(-1);
    }

  private:
    QHash<int, double> lift;
    int under = -1;
    QTimer *glide;
    QElapsedTimer clock;
    void hover(int index) {
        if (index == under)
            return;
        under = index;
        if (index >= 0 && !lift.contains(index))
            lift[index] = 0;
        clock.start();
        glide->start();
    }
    class Tile final : public QStyledItemDelegate {
      public:
        Shelf *shelf;
        explicit Tile(Shelf *s) : QStyledItemDelegate(s), shelf(s) {}
        QSize sizeHint(const QStyleOptionViewItem &, const QModelIndex &) const override { return shelf->gridSize(); }
        void paint(QPainter *painter, const QStyleOptionViewItem &o, const QModelIndex &index) const override {
            const int i = index.data(Qt::UserRole).toInt();
            if (i < 0 || i >= shelf->apps.size())
                return;
            const auto &t = theme();
            const Entry &a = shelf->apps[i];
            const auto art = shelf->artwork(a);
            const bool chosen = o.state & QStyle::State_Selected, saved = index.data(Qt::UserRole + 1).toBool();
            const bool active = shelf->running.contains(a.key());
            const double over = shelf->lift.value(index.row());
            QPainter &p = *painter;
            p.save();
            p.setRenderHint(QPainter::Antialiasing);
            const QRectF r = QRectF(o.rect).adjusted(0, 2, -6, -4);
            p.setPen(Qt::NoPen);
            p.setBrush(chosen ? t.plateHover : faded(t.plate, over));
            p.drawRoundedRect(r, 16, 16);
            if (chosen && shelf->hasFocus()) {
                p.setPen(QPen(faded(t.ink, .35), 1.2));
                p.setBrush(Qt::NoBrush);
                p.drawRoundedRect(r.adjusted(.6, .6, -.6, -.6), 16, 16);
            }
            const QString detail = a.error.isEmpty() ? formatSize(a.bytes) : "无法读取";
            const QColor detailInk = a.error.isEmpty() ? t.soft : t.danger;
            QRectF icon;
            const auto text = [&](const QRectF &box, int flags, const QString &words) {
                p.drawText(box, flags | Qt::AlignVCenter | Qt::TextSingleLine,
                           QFontMetricsF(p.font()).elidedText(words, Qt::ElideRight, box.width()));
            };
            if (shelf->compact) {
                icon = {r.x() + 12, r.center().y() - 20, 40, 40};
                art->drawIcon(p, icon);
                const double size = 92, version = r.width() > 560 ? 120 : 0, name = r.right() - icon.right() - 32 - size - version;
                p.setFont(type(15, 600));
                p.setPen(t.ink);
                const double titleWidth = std::min(name, QFontMetricsF(p.font()).horizontalAdvance(a.title) + 2);
                text({icon.right() + 16, r.y(), titleWidth, r.height()}, Qt::AlignLeft, a.title);
                if (saved)
                    drawGlyph(p, "star-full", {icon.right() + 24 + titleWidth, r.center().y() - 7, 14, 14}, QColor(246, 186, 66));
                p.setFont(type(13));
                p.setPen(t.soft);
                if (version)
                    text({r.right() - size - version - 16, r.y(), version, r.height()}, Qt::AlignLeft, a.version);
                p.setPen(detailInk);
                text({r.right() - size - 16, r.y(), size, r.height()}, Qt::AlignRight, detail);
            } else {
                const double k = shelf->zoom, size = 80 * k + 3 * over;
                icon = {0, 0, size, size};
                icon.moveCenter({r.center().x(), r.y() + 60 * k});
                art->drawGlow(p, icon, (chosen ? .5 : .28) + .2 * over);
                art->drawIcon(p, icon);
                p.setFont(type(int(14 * std::sqrt(k)), 600));
                p.setPen(t.ink);
                text({r.x() + 8, r.y() + 109 * k, r.width() - 16, 21}, Qt::AlignHCenter, a.title);
                p.setFont(type(int(12 * std::sqrt(k))));
                p.setPen(detailInk);
                text({r.x() + 8, r.y() + 109 * k + 21, r.width() - 16, 18}, Qt::AlignHCenter, detail);
                if (saved)
                    drawGlyph(p, "star-full", {r.right() - 25, r.y() + 9, 15, 15}, QColor(246, 186, 66));
            }
            if (active) {
                p.setPen(QPen(t.dark ? QColor(30, 34, 41) : QColor(Qt::white), 2.5));
                p.setBrush(t.good);
                p.drawEllipse(QPointF(icon.right() - 3, icon.bottom() - 3), 6.5, 6.5);
            }
            p.restore();
        }
    };
};
