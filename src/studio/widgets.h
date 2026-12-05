// Controls painted in the style of the window.
#pragma once
#include "theme.h"
#include <QAbstractButton>
#include <QDialog>
#include <QWidget>
#include <functional>

class QLabel;
class QSpinBox;
class QTimer;
class QVariantAnimation;
class QVBoxLayout;

// Milliseconds, or 0 when animations are switched off in Windows.
int motion(int milliseconds);

class Button final : public QAbstractButton {
  public:
    enum Kind { Primary, Plate, Ghost, Tab, Danger };
    explicit Button(const QString &text, Kind kind = Plate, const QString &glyph = {}, QWidget *parent = nullptr);
    void setGlyph(const QString &name);
    void setColors(const QColor &fill, const QColor &ink); // of a primary button
    QSize sizeHint() const override;

  protected:
    void paintEvent(QPaintEvent *) override;
    bool event(QEvent *) override;

  private:
    Kind kind;
    QString glyph;
    QColor fill, ink;
    QVariantAnimation *hover;
    bool keyboard = false;
};

class Toggle final : public QAbstractButton {
  public:
    explicit Toggle(const QString &name, bool on, QWidget *parent = nullptr);
    QSize sizeHint() const override { return {46, 28}; }

  protected:
    void paintEvent(QPaintEvent *) override;

  private:
    QVariantAnimation *slide;
};

// One of a few choices; the plate glides to the new one.
class Segments final : public QWidget {
  public:
    Segments(const QList<QPair<QString, QString>> &choices, const QString &selected, bool glyphs = false,
             QWidget *parent = nullptr);
    QString value() const { return selected; }
    void choose(const QString &id, bool notify = true);
    std::function<void(const QString &)> changed;
    QSize sizeHint() const override;

  protected:
    void paintEvent(QPaintEvent *) override;
    void mousePressEvent(QMouseEvent *) override;
    void keyPressEvent(QKeyEvent *) override;

  private:
    QList<QPair<QString, QString>> choices;
    QString selected;
    bool glyphs;
    double at = 0;
    QVariantAnimation *glide;
    int index() const;
    double cell() const { return (width() - 6.) / choices.size(); }
};

class Stepper final : public QWidget {
  public:
    Stepper(const QString &name, int low, int high, int step, const QString &unit, int value, QWidget *parent = nullptr);
    int value() const;
    std::function<void(int)> changed;

  protected:
    void paintEvent(QPaintEvent *) override;

  private:
    QSpinBox *box;
};

// A short message over the lower edge of the window.
class Toast final : public QWidget {
  public:
    explicit Toast(QWidget *window);
    void say(const QString &text, int milliseconds = 4200);

  protected:
    void paintEvent(QPaintEvent *) override;

  private:
    QString text;
    double shown = 0;
    QVariantAnimation *fade;
    QTimer *timer;
};

class Dialog : public QDialog {
  public:
    Dialog(QWidget *parent, const QString &title, int width = 460);
    QVBoxLayout *body;
    QLabel *say(const QString &text, bool soft = true);
    // A negative result leaves the dialog open.
    Button *addButton(const QString &text, Button::Kind kind, int result);
    void setDefault(Button *button);
    Button *defaultButton() const { return standard; }
    QList<Button *> buttons() const { return list; }
    QString text() const; // everything the dialog says
    static void notify(QWidget *parent, const QString &title, const QString &text);

  protected:
    void paintEvent(QPaintEvent *) override;
    void showEvent(QShowEvent *) override;
    void hideEvent(QHideEvent *) override;
    void keyPressEvent(QKeyEvent *) override;
    void mousePressEvent(QMouseEvent *) override;

  private:
    QWidget *scrim = nullptr;
    QWidget *row = nullptr;
    QList<Button *> list;
    QList<QLabel *> labels;
    Button *standard = nullptr;
};

QString themeSheet();
