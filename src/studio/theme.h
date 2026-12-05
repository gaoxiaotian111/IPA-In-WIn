// Colors, type, icons and the artwork that the whole window takes its light from.
#pragma once
#include "library.h"
#include <QColor>
#include <QFont>
#include <QHash>
#include <QIcon>
#include <QPainterPath>
#include <QPixmap>

class QPainter;
class QWidget;

struct Theme {
    bool dark = true;
    QColor base, panel, ink, soft, faint, plate, plateHover, line, danger, good;
};
const Theme &theme();
// "dark", "light" or anything else for the setting of Windows.
void applyTheme(const QString &appearance);

QFont type(int px, int weight = 400);
QColor mixed(const QColor &a, const QColor &b, double amount);
QColor faded(QColor c, double opacity);
double contrast(const QColor &a, const QColor &b);

void drawGlyph(QPainter &p, const QString &name, const QRectF &rect, const QColor &color);
QIcon glyphIcon(const QString &name, const QColor &color);
void drawBrand(QPainter &p, const QRectF &rect);

// The outline of iOS icons.
QPainterPath squircle(const QRectF &rect);
// Fills a path with an image without the steps of a clip path.
void fillWithImage(QPainter &p, const QPainterPath &path, const QRectF &rect, const QImage &image);
QImage blurred(QImage image, int radius);

class Artwork {
  public:
    explicit Artwork(const Entry &entry);
    const QImage &ambient() const { return ambient_; }
    QColor accent() const; // readable on the current background
    QColor onAccent() const;
    void drawIcon(QPainter &p, const QRectF &rect, double opacity = 1) const;
    void drawGlow(QPainter &p, const QRectF &icon, double strength) const;
    // For the window that the application runs in.
    QColor barColor() const;
    QByteArray windowsIcon() const; // the contents of an .ico file

  private:
    QImage picture_, ambient_, glow_;
    QColor color_;
    mutable QHash<int, QPixmap> icons_;
};

struct Screen {
    QString key, name;
    int width = 390, height = 844;
    bool landscape = false;
};
Screen currentScreen(const Library &lib);
// The device at its real proportions, showing the launch screen of an application.
void drawDevice(QPainter &p, const QRectF &area, const Screen &screen, const Artwork *art, double iconScale = 1);
