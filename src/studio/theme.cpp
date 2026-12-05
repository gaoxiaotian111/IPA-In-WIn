#include "theme.h"
#include <QGuiApplication>
#include <QJsonArray>
#include <QPainter>
#include <QPalette>
#include <QBuffer>
#include <QDataStream>
#include <QStyleHints>
#include <algorithm>
#include <array>
#include <cmath>
#include <vector>

namespace {
Theme current;

Theme darkTheme() {
    return {true,
            QColor(13, 16, 21),
            QColor(29, 33, 41),
            QColor(244, 246, 249),
            QColor(244, 246, 249, 176),
            QColor(244, 246, 249, 118),
            QColor(255, 255, 255, 24),
            QColor(255, 255, 255, 42),
            QColor(255, 255, 255, 30),
            QColor(255, 122, 112),
            QColor(95, 214, 140)};
}
Theme lightTheme() {
    return {false,
            QColor(240, 243, 247),
            QColor(252, 253, 254),
            QColor(17, 21, 28),
            QColor(17, 21, 28, 178),
            QColor(17, 21, 28, 128),
            QColor(255, 255, 255, 140),
            QColor(255, 255, 255, 215),
            QColor(17, 21, 28, 28),
            QColor(196, 39, 45),
            QColor(20, 134, 74)};
}

double linear(double v) { return v <= 0.04045 ? v / 12.92 : std::pow((v + 0.055) / 1.055, 2.4); }
double luminance(const QColor &c) {
    return 0.2126 * linear(c.redF()) + 0.7152 * linear(c.greenF()) + 0.0722 * linear(c.blueF());
}

// The color people would name when they see the picture: the strongest hue, not the average.
QColor strongestColor(const QImage &picture) {
    const QImage small = picture.scaled(36, 36, Qt::IgnoreAspectRatio, Qt::SmoothTransformation)
                             .convertToFormat(QImage::Format_ARGB32);
    struct Bin {
        double weight = 0, r = 0, g = 0, b = 0;
    };
    std::array<Bin, 18> bins;
    double total = 0;
    for (int y = 0; y < small.height(); ++y)
        for (int x = 0; x < small.width(); ++x) {
            const QColor c = small.pixelColor(x, y);
            total += c.alphaF();
            const double weight = c.alphaF() * c.hsvSaturationF() * c.hsvSaturationF() * c.valueF();
            if (c.hsvHueF() < 0 || weight < 0.02)
                continue;
            auto &bin = bins[std::min(17, int(c.hsvHueF() * 18))];
            bin.weight += weight;
            bin.r += weight * c.redF();
            bin.g += weight * c.greenF();
            bin.b += weight * c.blueF();
        }
    const auto &best =
        *std::max_element(bins.begin(), bins.end(), [](const Bin &a, const Bin &b) { return a.weight < b.weight; });
    if (best.weight < total * 0.012)
        return {}; // black, white or gray
    return QColor::fromRgbF(float(best.r / best.weight), float(best.g / best.weight), float(best.b / best.weight));
}

QImage monogram(const Entry &entry) {
    uint hash = 7;
    for (QChar c : entry.key())
        hash = hash * 31 + c.unicode();
    const int hue = int(hash % 12) * 30 + 8;
    QImage image(512, 512, QImage::Format_ARGB32_Premultiplied);
    QPainter p(&image);
    p.setRenderHint(QPainter::Antialiasing);
    QLinearGradient g(0, 0, 0, 512);
    g.setColorAt(0, QColor::fromHsl(hue, 150, 138));
    g.setColorAt(1, QColor::fromHsl((hue + 16) % 360, 165, 86));
    p.fillRect(image.rect(), g);
    p.setPen(QColor(255, 255, 255, 242));
    p.setFont(type(250, 600));
    p.drawText(image.rect(), Qt::AlignCenter, entry.title.left(1).toUpper());
    return image;
}

void boxBlur(std::vector<quint32> &from, std::vector<quint32> &to, int w, int h, int radius) {
    // One horizontal pass that also transposes, so two calls blur both directions.
    const int span = 2 * radius + 1;
    for (int y = 0; y < h; ++y) {
        const quint32 *row = from.data() + size_t(y) * w;
        int sum[4] = {};
        const auto add = [&](quint32 c, int sign) {
            for (int i = 0; i < 4; ++i)
                sum[i] += sign * int(c >> (8 * i) & 255);
        };
        for (int i = -radius; i <= radius; ++i)
            add(row[std::clamp(i, 0, w - 1)], 1);
        for (int x = 0; x < w; ++x) {
            quint32 c = 0;
            for (int i = 0; i < 4; ++i)
                c |= quint32((sum[i] + span / 2) / span) << (8 * i);
            to[size_t(x) * h + y] = c;
            add(row[std::clamp(x - radius, 0, w - 1)], -1);
            add(row[std::clamp(x + radius + 1, 0, w - 1)], 1);
        }
    }
}
} // namespace

const Theme &theme() { return current; }
void applyTheme(const QString &appearance) {
    const bool light = appearance == "light" ||
                       (appearance != "dark" && qGuiApp->styleHints()->colorScheme() == Qt::ColorScheme::Light);
    current = light ? lightTheme() : darkTheme();
    QPalette palette;
    const auto &t = current;
    palette.setColor(QPalette::Window, t.panel);
    palette.setColor(QPalette::Base, t.panel);
    palette.setColor(QPalette::Button, t.panel);
    for (auto role : {QPalette::WindowText, QPalette::Text, QPalette::ButtonText, QPalette::ToolTipText})
        palette.setColor(role, t.ink);
    palette.setColor(QPalette::ToolTipBase, t.panel);
    palette.setColor(QPalette::PlaceholderText, t.faint);
    palette.setColor(QPalette::Highlight, light ? QColor(52, 120, 214) : QColor(74, 134, 220));
    palette.setColor(QPalette::HighlightedText, Qt::white);
    qGuiApp->setPalette(palette);
}

QFont type(int px, int weight) {
    QFont f = qGuiApp->font();
    f.setPixelSize(px);
    f.setWeight(QFont::Weight(weight));
    return f;
}
QColor mixed(const QColor &a, const QColor &b, double t) {
    return QColor::fromRgbF(float(a.redF() + (b.redF() - a.redF()) * t), float(a.greenF() + (b.greenF() - a.greenF()) * t),
                            float(a.blueF() + (b.blueF() - a.blueF()) * t),
                            float(a.alphaF() + (b.alphaF() - a.alphaF()) * t));
}
QColor faded(QColor c, double opacity) {
    c.setAlphaF(float(c.alphaF() * opacity));
    return c;
}
double contrast(const QColor &a, const QColor &b) {
    const double x = luminance(a), y = luminance(b);
    return (std::max(x, y) + 0.05) / (std::min(x, y) + 0.05);
}

void drawGlyph(QPainter &p, const QString &name, const QRectF &rect, const QColor &color) {
    p.save();
    p.setRenderHint(QPainter::Antialiasing);
    p.translate(rect.topLeft());
    p.scale(rect.width() / 24, rect.height() / 24);
    p.setPen(QPen(color, 1.8, Qt::SolidLine, Qt::RoundCap, Qt::RoundJoin));
    p.setBrush(Qt::NoBrush);
    const auto line = [&](std::initializer_list<QPointF> points) { p.drawPolyline(QPolygonF(points)); };
    if (name == "grid") {
        for (double y : {4., 13.5})
            for (double x : {4., 13.5})
                p.drawPath(squircle({x, y, 6.5, 6.5}));
    } else if (name == "list") {
        for (double y : {6., 12., 18.}) {
            p.drawPoint(QPointF(4.5, y));
            line({{9, y}, {20, y}});
        }
    } else if (name == "star" || name == "star-full") {
        QPolygonF points;
        for (int i = 0; i < 10; ++i) {
            const double a = i * M_PI / 5 - M_PI / 2, r = i % 2 ? 4.1 : 9;
            points << QPointF(12 + std::cos(a) * r, 12.6 + std::sin(a) * r);
        }
        if (name == "star-full")
            p.setBrush(color);
        p.drawPolygon(points);
    } else if (name == "search") {
        p.drawEllipse(QPointF(10.5, 10.5), 6.5, 6.5);
        line({{15.4, 15.4}, {20, 20}});
    } else if (name == "plus") {
        line({{12, 5}, {12, 19}});
        line({{5, 12}, {19, 12}});
    } else if (name == "minus") {
        line({{5, 12}, {19, 12}});
    } else if (name == "play") {
        p.setBrush(color);
        p.drawPolygon(QPolygonF{{7.5, 5}, {18.5, 12}, {7.5, 19}});
    } else if (name == "settings") {
        for (double y : {7., 17.})
            line({{3.5, y}, {20.5, y}});
        p.setPen(Qt::NoPen);
        p.setBrush(color);
        p.drawEllipse(QPointF(15.5, 7), 3.1, 3.1);
        p.drawEllipse(QPointF(8.5, 17), 3.1, 3.1);
    } else if (name == "more") {
        p.setPen(Qt::NoPen);
        p.setBrush(color);
        for (double x : {5.5, 12., 18.5})
            p.drawEllipse(QPointF(x, 12), 1.7, 1.7);
    } else if (name == "folder") {
        QPainterPath path(QPointF(3.5, 8));
        path.lineTo(3.5, 6.5);
        path.quadTo(3.5, 5, 5, 5);
        path.lineTo(9, 5);
        path.lineTo(11.2, 7.5);
        path.lineTo(19, 7.5);
        path.quadTo(20.5, 7.5, 20.5, 9);
        path.lineTo(20.5, 17.5);
        path.quadTo(20.5, 19, 19, 19);
        path.lineTo(5, 19);
        path.quadTo(3.5, 19, 3.5, 17.5);
        path.closeSubpath();
        p.drawPath(path);
    } else if (name == "trash") {
        line({{4.5, 7}, {19.5, 7}});
        line({{9, 7}, {9.6, 4}, {14.4, 4}, {15, 7}});
        line({{6.5, 7}, {7.4, 20}, {16.6, 20}, {17.5, 7}});
    } else if (name == "plugin") {
        p.drawPath(squircle({4, 9, 11, 11}));
        line({{12, 4}, {20, 4}, {20, 12}});
        line({{12.5, 11.5}, {20, 4}});
    } else if (name == "back") {
        line({{14.5, 5}, {7.5, 12}, {14.5, 19}});
    } else if (name == "check") {
        line({{5, 12.5}, {10, 17.5}, {19.5, 7}});
    } else if (name == "import") {
        line({{12, 3.5}, {12, 14.5}});
        line({{7.5, 10}, {12, 14.5}, {16.5, 10}});
        line({{4, 16.5}, {4, 20}, {20, 20}, {20, 16.5}});
    }
    p.restore();
}
QIcon glyphIcon(const QString &name, const QColor &color) {
    QIcon icon;
    for (int scale : {1, 2, 3}) {
        QPixmap pm(18 * scale, 18 * scale);
        pm.setDevicePixelRatio(scale);
        pm.fill(Qt::transparent);
        QPainter p(&pm);
        drawGlyph(p, name, {0, 0, 18, 18}, color);
        p.end();
        icon.addPixmap(pm);
    }
    return icon;
}
// An application leaving its package: a squircle over the open corner of a box.
void drawBrand(QPainter &p, const QRectF &rect) {
    p.save();
    p.setRenderHint(QPainter::Antialiasing);
    p.translate(rect.topLeft());
    p.scale(rect.width() / 32, rect.height() / 32);
    QLinearGradient g(0, 0, 32, 32);
    g.setColorAt(0, QColor(94, 200, 255));
    g.setColorAt(1, QColor(28, 96, 226));
    p.fillPath(squircle({0, 0, 32, 32}), g);
    p.setPen(QPen(QColor(255, 255, 255, 235), 2.7, Qt::SolidLine, Qt::RoundCap, Qt::RoundJoin));
    p.drawPolyline(QPolygonF{{14, 8.5}, {8.5, 8.5}, {8.5, 23.5}, {23.5, 23.5}, {23.5, 18}});
    p.setPen(Qt::NoPen);
    p.setBrush(Qt::white);
    p.drawPath(squircle({15.4, 7, 9.6, 9.6}));
    p.restore();
}

QPainterPath squircle(const QRectF &r) {
    static const std::vector<QPointF> unit = [] {
        std::vector<QPointF> points;
        for (int i = 0; i < 128; ++i) {
            const double a = i * 2 * M_PI / 128, c = std::cos(a), s = std::sin(a);
            points.push_back({std::copysign(std::pow(std::abs(c), 0.4), c), std::copysign(std::pow(std::abs(s), 0.4), s)});
        }
        return points;
    }();
    QPolygonF polygon;
    for (const auto &u : unit)
        polygon << QPointF(r.center().x() + u.x() * r.width() / 2, r.center().y() + u.y() * r.height() / 2);
    QPainterPath path;
    path.addPolygon(polygon);
    path.closeSubpath();
    return path;
}
void fillWithImage(QPainter &p, const QPainterPath &path, const QRectF &rect, const QImage &image) {
    QBrush brush(image);
    QTransform t;
    t.translate(rect.x(), rect.y());
    t.scale(rect.width() / image.width(), rect.height() / image.height());
    brush.setTransform(t);
    p.setRenderHint(QPainter::SmoothPixmapTransform);
    p.fillPath(path, brush);
}
QImage blurred(QImage image, int radius) {
    image = image.convertToFormat(QImage::Format_ARGB32_Premultiplied);
    const int w = image.width(), h = image.height();
    std::vector<quint32> a(size_t(w) * h), b(a.size());
    for (int y = 0; y < h; ++y)
        std::copy_n(reinterpret_cast<const quint32 *>(image.constScanLine(y)), w, a.data() + size_t(y) * w);
    for (int i = 0; i < 3; ++i) {
        boxBlur(a, b, w, h, radius);
        boxBlur(b, a, h, w, radius);
    }
    for (int y = 0; y < h; ++y)
        std::copy_n(a.data() + size_t(y) * w, w, reinterpret_cast<quint32 *>(image.scanLine(y)));
    return image;
}

Artwork::Artwork(const Entry &entry) : picture_(entry.art.isNull() ? monogram(entry) : entry.art) {
    color_ = strongestColor(picture_);
    // White and transparent icons take their own colors to the edges.
    QImage canvas(96, 64, QImage::Format_ARGB32_Premultiplied);
    canvas.fill(color_.isValid() ? mixed(color_, QColor(40, 46, 56), 0.35) : QColor(70, 78, 92));
    {
        QPainter p(&canvas);
        p.setRenderHint(QPainter::SmoothPixmapTransform);
        p.drawImage(QRectF(0, -16, 96, 96), picture_.scaled(96, 96, Qt::IgnoreAspectRatio, Qt::SmoothTransformation));
    }
    ambient_ = blurred(canvas, 9).convertToFormat(QImage::Format_RGB32);
    for (int y = 0; y < ambient_.height(); ++y) {
        auto *row = reinterpret_cast<QRgb *>(ambient_.scanLine(y));
        for (int x = 0; x < ambient_.width(); ++x) {
            QColor c(row[x]);
            c.setHsvF(std::max(0.f, c.hsvHueF()), std::min(1.f, c.hsvSaturationF() * 1.35f), c.valueF() * 0.94f);
            row[x] = c.rgb();
        }
    }
    QImage shape(160, 160, QImage::Format_ARGB32_Premultiplied);
    shape.fill(Qt::transparent);
    {
        QPainter p(&shape);
        p.setRenderHint(QPainter::Antialiasing);
        fillWithImage(p, squircle({36, 36, 88, 88}), {36, 36, 88, 88},
                      picture_.scaled(88, 88, Qt::IgnoreAspectRatio, Qt::SmoothTransformation));
    }
    glow_ = blurred(shape, 11);
}
QColor Artwork::accent() const {
    const auto &t = theme();
    if (!color_.isValid())
        return t.ink;
    QColor c = color_;
    for (int i = 0; i < 24 && contrast(c, t.base) < (t.dark ? 4.2 : 3.6); ++i)
        c = mixed(c, t.dark ? QColor(Qt::white) : QColor(Qt::black), 0.06);
    return c;
}
QColor Artwork::onAccent() const {
    const QColor light(255, 255, 255), deep(10, 13, 18), fill = accent();
    return contrast(fill, light) >= 3.6 ? light : contrast(fill, deep) > contrast(fill, light) ? deep : light;
}
void Artwork::drawIcon(QPainter &p, const QRectF &rect, double opacity) const {
    const double ratio = p.device()->devicePixelRatioF();
    const int size = qRound(rect.width() * ratio);
    if (size < 1)
        return;
    auto &pm = icons_[size];
    if (pm.isNull()) {
        // Two steps keep small sizes sharp without aliasing.
        const QImage fitted = picture_.scaled(size, size, Qt::KeepAspectRatioByExpanding, Qt::SmoothTransformation);
        pm = QPixmap(size, size);
        pm.fill(Qt::transparent);
        QPainter icon(&pm);
        icon.setRenderHint(QPainter::Antialiasing);
        const QRectF all(0, 0, size, size);
        if (fitted.hasAlphaChannel())
            icon.fillPath(squircle(all), Qt::white);
        fillWithImage(icon, squircle(all), all, fitted);
        icon.setPen(QPen(QColor(255, 255, 255, 46), std::max(1., ratio)));
        icon.drawPath(squircle(all.adjusted(.5, .5, -.5, -.5)));
    }
    p.save();
    p.setOpacity(p.opacity() * opacity);
    p.setRenderHint(QPainter::SmoothPixmapTransform);
    p.drawPixmap(rect, pm, QRectF(pm.rect()));
    p.restore();
}
void Artwork::drawGlow(QPainter &p, const QRectF &icon, double strength) const {
    p.save();
    p.setRenderHint(QPainter::SmoothPixmapTransform);
    const double scale = icon.width() / 88;
    const QRectF r(icon.x() - 36 * scale, icon.y() - 36 * scale + icon.height() * 0.1, 160 * scale, 160 * scale);
    p.setOpacity(p.opacity() * strength);
    p.drawImage(r, glow_);
    p.restore();
}

QColor Artwork::barColor() const {
    const QImage one = ambient_.scaled(1, 1, Qt::IgnoreAspectRatio, Qt::SmoothTransformation);
    return mixed(theme().base, one.pixelColor(0, 0), theme().dark ? .3 : .22);
}
QByteArray Artwork::windowsIcon() const {
    const QList<int> sizes{16, 18, 20, 24, 27, 32, 36, 48, 64, 128, 256};
    QByteArray directory, pictures;
    QDataStream head(&directory, QIODevice::WriteOnly);
    head.setByteOrder(QDataStream::LittleEndian);
    head << quint16(0) << quint16(1) << quint16(sizes.size());
    for (const int size : sizes) {
        QImage image(size, size, QImage::Format_ARGB32_Premultiplied);
        image.fill(Qt::transparent);
        {
            QPainter p(&image);
            p.setRenderHint(QPainter::Antialiasing);
            drawIcon(p, {0, 0, double(size), double(size)});
        }
        QByteArray png;
        QBuffer buffer(&png);
        buffer.open(QIODevice::WriteOnly);
        image.save(&buffer, "PNG");
        head << quint8(size) << quint8(size) << quint8(0) << quint8(0) << quint16(1) << quint16(32)
             << quint32(png.size()) << quint32(6 + 16 * sizes.size() + pictures.size()); // 256 is written as 0
        pictures += png;
    }
    return directory + pictures;
}

Screen currentScreen(const Library &lib) {
    const auto cfg = readObject(lib.settingsPath());
    Screen s;
    s.key = cfg.value("profile").toString("iphone13");
    s.landscape = cfg.value("orientation").toString() == "landscape";
    const auto a = readObject(lib.workspace + "/src/display_profiles.json").value("profiles").toObject().value(s.key).toArray();
    s.name = a.isEmpty() ? s.key : a.at(0).toString().section(" · ", 0, 0);
    s.width = s.key == "custom" ? cfg.value("width").toInt(390) : a.at(1).toInt(390);
    s.height = s.key == "custom" ? cfg.value("height").toInt(844) : a.at(2).toInt(844);
    return s;
}
void drawDevice(QPainter &p, const QRectF &area, const Screen &screen, const Artwork *art, double iconScale) {
    const bool home = screen.key == "iphone_se", tablet = screen.key == "ipad", custom = screen.key == "custom";
    double w = std::min(screen.width, screen.height), h = std::max(screen.width, screen.height);
    if (custom) {
        w = screen.width;
        h = screen.height;
    }
    const double side = std::min(w, h) * (tablet ? .045 : .04), end = home ? h * .12 : side;
    QSizeF body(w + 2 * side, h + 2 * end);
    if (screen.landscape)
        body.transpose();
    const double k = std::min(area.width() / body.width(), area.height() / body.height());
    QRectF outer(0, 0, body.width() * k, body.height() * k);
    outer.moveCenter(area.center());
    const double dx = (screen.landscape ? end : side) * k, dy = (screen.landscape ? side : end) * k;
    const QRectF glass = outer.adjusted(dx, dy, -dx, -dy);
    const double radius = std::min(outer.width(), outer.height()) * (tablet ? .06 : custom ? .05 : .15);
    const double inner = home ? 1.5 : std::max(1., radius - std::min(dx, dy));
    p.save();
    p.setRenderHint(QPainter::Antialiasing);
    p.setPen(Qt::NoPen);
    for (int i = 10; i > 0; --i) {
        p.setBrush(QColor(0, 0, 0, theme().dark ? 9 : 5));
        p.drawRoundedRect(outer.adjusted(-i, -i + 5, i, i + 7), radius + i, radius + i);
    }
    QLinearGradient metal(outer.topLeft(), outer.bottomRight());
    metal.setColorAt(0, QColor(92, 99, 110));
    metal.setColorAt(.5, QColor(48, 53, 61));
    metal.setColorAt(1, QColor(78, 84, 94));
    p.setBrush(metal);
    p.drawRoundedRect(outer.adjusted(-1.6, -1.6, 1.6, 1.6), radius + 1.6, radius + 1.6);
    p.setBrush(QColor(8, 9, 12));
    p.drawRoundedRect(outer, radius, radius);
    QPainterPath face;
    face.addRoundedRect(glass, inner, inner);
    if (art) {
        fillWithImage(p, face, glass, art->ambient());
        p.fillPath(face, QColor(8, 10, 14, 70));
        const double size = std::min(std::min(glass.width(), glass.height()) * .36, 60.) * iconScale;
        QRectF icon(0, 0, size, size);
        icon.moveCenter(glass.center());
        art->drawIcon(p, icon);
    } else {
        QLinearGradient g(glass.topLeft(), glass.bottomRight());
        g.setColorAt(0, QColor(66, 120, 190));
        g.setColorAt(1, QColor(26, 44, 82));
        p.fillPath(face, g);
    }
    const double pill = std::min(glass.width(), glass.height());
    p.setBrush(QColor(8, 9, 12));
    if (home) {
        p.setPen(QPen(QColor(255, 255, 255, 70), 1));
        p.setBrush(Qt::NoBrush);
        const QPointF c = screen.landscape ? QPointF(outer.right() - dx / 2, outer.center().y())
                                           : QPointF(outer.center().x(), outer.bottom() - dy / 2);
        const double r = std::min(dx, dy) < 1 ? 1 : std::max(dx, dy) * .33;
        p.drawEllipse(c, r, r);
    } else if (!tablet && !custom) {
        QRectF island(0, 0, pill * .3, std::max(2., pill * .075));
        if (screen.landscape) {
            island = island.transposed();
            island.moveCenter({glass.left() + pill * .075, glass.center().y()});
        } else
            island.moveCenter({glass.center().x(), glass.top() + pill * .075});
        const double r = std::min(island.width(), island.height()) / 2;
        p.drawRoundedRect(island, r, r);
    }
    p.restore();
}
