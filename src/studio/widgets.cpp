#include "widgets.h"
#include <QtWidgets>
#ifdef Q_OS_WIN
#include <windows.h>
#endif

int motion(int milliseconds) {
#ifdef Q_OS_WIN
    BOOL on = TRUE;
    if (SystemParametersInfoW(SPI_GETCLIENTAREAANIMATION, 0, &on, 0) && !on)
        return 0;
#endif
    return milliseconds;
}

namespace {
QVariantAnimation *animation(QWidget *owner, int milliseconds) {
    auto *a = new QVariantAnimation(owner);
    a->setDuration(motion(milliseconds));
    a->setEasingCurve(QEasingCurve::OutCubic);
    a->setStartValue(0.);
    a->setEndValue(0.);
    QObject::connect(a, &QVariantAnimation::valueChanged, owner, [owner] { owner->update(); });
    return a;
}
void aim(QVariantAnimation *a, double target) {
    const double now = a->currentValue().toDouble();
    a->stop();
    a->setStartValue(now);
    a->setEndValue(target);
    a->start();
}
void focusRing(QPainter &p, const QRectF &r, double radius) {
    p.setPen(QPen(theme().dark ? QColor(126, 188, 255) : QColor(24, 104, 214), 2));
    p.setBrush(Qt::NoBrush);
    p.drawRoundedRect(r.adjusted(1, 1, -1, -1), radius, radius);
}
} // namespace

Button::Button(const QString &text, Kind k, const QString &g, QWidget *parent) : QAbstractButton(parent), kind(k), glyph(g) {
    setText(text);
    setCursor(Qt::PointingHandCursor);
    setFocusPolicy(Qt::StrongFocus);
    setSizePolicy(QSizePolicy::Fixed, QSizePolicy::Fixed);
    setCheckable(k == Tab);
    setAttribute(Qt::WA_Hover);
    hover = animation(this, 130);
}
void Button::setGlyph(const QString &name) {
    glyph = name;
    update();
}
void Button::setColors(const QColor &f, const QColor &i) {
    fill = f;
    ink = i;
    update();
}
QSize Button::sizeHint() const {
    const int height = kind == Tab ? 34 : 38;
    if (text().isEmpty())
        return {height, height};
    const int words = QFontMetrics(type(14, 600)).horizontalAdvance(text());
    return {words + (glyph.isEmpty() ? 0 : 25) + (kind == Tab ? 30 : 36), height};
}
bool Button::event(QEvent *e) {
    if (e->type() == QEvent::HoverEnter || e->type() == QEvent::HoverLeave)
        aim(hover, e->type() == QEvent::HoverEnter ? 1 : 0);
    if (e->type() == QEvent::FocusIn) {
        const auto reason = static_cast<QFocusEvent *>(e)->reason();
        keyboard = reason == Qt::TabFocusReason || reason == Qt::BacktabFocusReason || reason == Qt::ShortcutFocusReason;
        update();
    } else if (e->type() == QEvent::FocusOut)
        update();
    return QAbstractButton::event(e);
}
void Button::paintEvent(QPaintEvent *) {
    const auto &t = theme();
    const double over = isEnabled() ? hover->currentValue().toDouble() : 0;
    QPainter p(this);
    p.setRenderHint(QPainter::Antialiasing);
    if (!isEnabled() && kind != Primary)
        p.setOpacity(.45);
    const QRectF r = QRectF(rect()).adjusted(.5, .5, -.5, -.5);
    const double radius = std::min(12., r.height() / 2);
    QColor back = Qt::transparent, front = t.ink;
    if (kind == Primary) {
        back = fill.isValid() ? fill : t.ink;
        front = ink.isValid() ? ink : t.base;
        back = mixed(back, t.dark ? QColor(Qt::white) : QColor(Qt::black), over * .14);
    } else if (kind == Plate)
        back = dynamic_cast<Dialog *>(window()) ? mixed(faded(t.ink, .07), faded(t.ink, .12), over)
                                                : mixed(t.plate, t.plateHover, over);
    else if (kind == Danger) {
        back = mixed(faded(t.danger, .16), faded(t.danger, .28), over);
        front = t.danger;
    } else if (kind == Ghost) {
        back = faded(dynamic_cast<Dialog *>(window()) ? faded(t.ink, .07) : t.plateHover, over);
        front = mixed(t.soft, t.ink, over);
    } else {
        back = isChecked() ? t.plateHover : faded(t.plate, over);
        front = isChecked() ? t.ink : mixed(t.soft, t.ink, over);
    }
    if (kind == Primary && !isEnabled()) {
        back = faded(t.ink, .08);
        front = t.soft;
    }
    if (isDown())
        back = faded(back, .78);
    p.setPen(Qt::NoPen);
    p.setBrush(back);
    p.drawRoundedRect(r, radius, radius);
    if (hasFocus() && keyboard)
        focusRing(p, r, radius);
    const double icon = text().isEmpty() ? 19 : 17;
    p.setFont(type(14, kind == Tab && !isChecked() ? 500 : 600));
    const double words = text().isEmpty() ? 0 : QFontMetricsF(p.font()).horizontalAdvance(text());
    const double total = words + (glyph.isEmpty() ? 0 : icon + (words ? 8 : 0));
    double x = r.center().x() - total / 2;
    if (!glyph.isEmpty()) {
        drawGlyph(p, glyph, {x, r.center().y() - icon / 2, icon, icon}, front);
        x += icon + 8;
    }
    if (words) {
        p.setPen(front);
        p.drawText(QRectF(x, r.y(), words + 2, r.height()), Qt::AlignVCenter | Qt::TextSingleLine | Qt::TextHideMnemonic, text());
    }
}

Toggle::Toggle(const QString &name, bool on, QWidget *parent) : QAbstractButton(parent) {
    setCheckable(true);
    setChecked(on);
    setAccessibleName(name);
    setCursor(Qt::PointingHandCursor);
    setFocusPolicy(Qt::StrongFocus);
    setFixedSize(46, 28);
    slide = animation(this, 160);
    slide->setStartValue(on ? 1. : 0.);
    slide->setEndValue(on ? 1. : 0.);
    connect(this, &QAbstractButton::toggled, this, [this](bool value) { aim(slide, value ? 1 : 0); });
}
void Toggle::paintEvent(QPaintEvent *) {
    const auto &t = theme();
    const double x = slide->state() == QVariantAnimation::Running ? slide->currentValue().toDouble() : isChecked() ? 1 : 0;
    QPainter p(this);
    p.setRenderHint(QPainter::Antialiasing);
    p.setPen(Qt::NoPen);
    p.setBrush(mixed(faded(t.ink, .2), QColor(40, 186, 104), x));
    p.drawRoundedRect(QRectF(0, 0, 46, 28), 14, 14);
    p.setBrush(QColor(0, 0, 0, 36));
    p.drawEllipse(QPointF(14 + 18 * x, 15), 11.5, 11.5);
    p.setBrush(Qt::white);
    p.drawEllipse(QPointF(14 + 18 * x, 14), 11, 11);
    if (hasFocus())
        focusRing(p, QRectF(rect()), 14);
}

Segments::Segments(const QList<QPair<QString, QString>> &c, const QString &s, bool g, QWidget *parent)
    : QWidget(parent), choices(c), selected(s), glyphs(g) {
    setSizePolicy(QSizePolicy::Fixed, QSizePolicy::Fixed);
    setFocusPolicy(Qt::TabFocus);
    setCursor(Qt::PointingHandCursor);
    if (index() < 0)
        selected = choices.first().first;
    at = index();
    glide = animation(this, 190);
    connect(glide, &QVariantAnimation::valueChanged, this, [this](const QVariant &v) { at = v.toDouble(); });
}
int Segments::index() const {
    for (int i = 0; i < choices.size(); ++i)
        if (choices[i].first == selected)
            return i;
    return -1;
}
QSize Segments::sizeHint() const {
    int widest = 0;
    for (const auto &c : choices)
        widest = std::max(widest, glyphs ? 16 : QFontMetrics(type(13, 600)).horizontalAdvance(c.second));
    return {int(choices.size()) * (widest + (glyphs ? 20 : 34)) + 6, 36};
}
void Segments::choose(const QString &id, bool notify) {
    if (selected == id)
        return;
    selected = id;
    if (index() < 0)
        return;
    glide->stop();
    glide->setStartValue(at);
    glide->setEndValue(double(index()));
    glide->start();
    setAccessibleDescription(choices[index()].second);
    if (notify && changed)
        changed(id);
}
void Segments::mousePressEvent(QMouseEvent *e) {
    choose(choices[std::clamp(int((e->position().x() - 3) / cell()), 0, int(choices.size()) - 1)].first);
}
void Segments::keyPressEvent(QKeyEvent *e) {
    const int step = e->key() == Qt::Key_Left ? -1 : e->key() == Qt::Key_Right ? 1 : 0;
    if (!step)
        return QWidget::keyPressEvent(e);
    choose(choices[std::clamp(index() + step, 0, int(choices.size()) - 1)].first);
}
void Segments::paintEvent(QPaintEvent *) {
    const auto &t = theme();
    QPainter p(this);
    p.setRenderHint(QPainter::Antialiasing);
    p.setPen(Qt::NoPen);
    p.setBrush(t.dark ? t.plate : QColor(17, 21, 28, 18));
    p.drawRoundedRect(rect(), 11, 11);
    p.setBrush(t.dark ? QColor(255, 255, 255, 50) : QColor(Qt::white));
    p.drawRoundedRect(QRectF(3 + at * cell(), 3, cell(), height() - 6), 8.5, 8.5);
    for (int i = 0; i < choices.size(); ++i) {
        const QRectF r(3 + i * cell(), 0, cell(), height());
        const bool on = choices[i].first == selected;
        if (glyphs)
            drawGlyph(p, choices[i].first, {r.center().x() - 8, r.center().y() - 8, 16, 16}, on ? t.ink : t.soft);
        else {
            p.setFont(type(13, on ? 600 : 500));
            p.setPen(on ? t.ink : t.soft);
            p.drawText(r, Qt::AlignCenter, choices[i].second);
        }
    }
    if (hasFocus())
        focusRing(p, rect(), 11);
}

Stepper::Stepper(const QString &name, int low, int high, int step, const QString &unit, int value, QWidget *parent)
    : QWidget(parent) {
    setSizePolicy(QSizePolicy::Fixed, QSizePolicy::Fixed);
    auto *layout = new QHBoxLayout(this);
    layout->setContentsMargins(2, 0, 2, 0);
    layout->setSpacing(0);
    box = new QSpinBox;
    box->setAccessibleName(name);
    box->setRange(low, high);
    box->setSingleStep(step);
    box->setSuffix(unit);
    box->setValue(value);
    box->setButtonSymbols(QAbstractSpinBox::NoButtons);
    box->setAlignment(Qt::AlignCenter);
    box->setKeyboardTracking(false);
    box->setFixedWidth(82);
    for (int direction : {-1, 1}) {
        auto *b = new Button({}, Button::Ghost, direction < 0 ? "minus" : "plus");
        b->setFixedSize(32, 32);
        b->setAccessibleName(name + (direction < 0 ? "减小" : "增大"));
        b->setAutoRepeat(true);
        connect(b, &QAbstractButton::clicked, box, [this, direction] { box->stepBy(direction); });
        layout->addWidget(b);
        if (direction < 0)
            layout->addWidget(box);
    }
    setFixedHeight(36);
    connect(box, &QSpinBox::valueChanged, this, [this](int v) {
        if (changed)
            changed(v);
    });
}
int Stepper::value() const { return box->value(); }
void Stepper::paintEvent(QPaintEvent *) {
    QPainter p(this);
    p.setRenderHint(QPainter::Antialiasing);
    p.setPen(Qt::NoPen);
    p.setBrush(theme().dark ? theme().plate : QColor(17, 21, 28, 18));
    p.setOpacity(isEnabled() ? 1 : .5);
    p.drawRoundedRect(rect(), 11, 11);
}

Toast::Toast(QWidget *window) : QWidget(window) {
    setAttribute(Qt::WA_TransparentForMouseEvents);
    hide();
    fade = animation(this, 220);
    timer = new QTimer(this);
    timer->setSingleShot(true);
    connect(fade, &QVariantAnimation::valueChanged, this, [this](const QVariant &v) { shown = v.toDouble(); });
    connect(fade, &QVariantAnimation::finished, this, [this] {
        shown = fade->endValue().toDouble();
        setVisible(shown > 0);
    });
    connect(timer, &QTimer::timeout, this, [this] { aim(fade, 0); });
}
void Toast::say(const QString &words, int milliseconds) {
    text = words;
    const int width = std::min(QFontMetrics(type(14, 500)).horizontalAdvance(text) + 48, parentWidget()->width() - 60);
    setGeometry((parentWidget()->width() - width) / 2, parentWidget()->height() - 76, width, 56);
    show();
    raise();
    aim(fade, 1);
    timer->start(milliseconds);
    update();
}
void Toast::paintEvent(QPaintEvent *) {
    QPainter p(this);
    p.setRenderHint(QPainter::Antialiasing);
    p.setOpacity(shown);
    p.translate(0, (1 - shown) * 10);
    const QRectF r = QRectF(rect()).adjusted(4, 4, -4, -12);
    p.setPen(Qt::NoPen);
    for (int i = 4; i > 0; --i) {
        p.setBrush(QColor(0, 0, 0, 14));
        p.drawRoundedRect(r.adjusted(-i, -i + 2, i, i + 2), 14 + i, 14 + i);
    }
    p.setBrush(theme().ink);
    p.drawRoundedRect(r, 14, 14);
    p.setPen(theme().base);
    p.setFont(type(14, 500));
    p.drawText(r, Qt::AlignCenter, QFontMetrics(p.font()).elidedText(text, Qt::ElideMiddle, int(r.width()) - 28));
}

namespace {
constexpr int shadow = 30;
class Scrim final : public QWidget {
  public:
    using QWidget::QWidget;

  protected:
    void paintEvent(QPaintEvent *) override {
        QPainter(this).fillRect(rect(), theme().dark ? QColor(4, 6, 9, 130) : QColor(28, 34, 44, 84));
    }
};
} // namespace

Dialog::Dialog(QWidget *parent, const QString &title, int width) : QDialog(parent, Qt::Dialog | Qt::FramelessWindowHint) {
    setWindowTitle(title);
    setAttribute(Qt::WA_TranslucentBackground);
    setFixedWidth(width + 2 * shadow);
    auto *outer = new QVBoxLayout(this);
    outer->setContentsMargins(shadow + 28, shadow + 26, shadow + 28, shadow + 24);
    outer->setSpacing(0);
    auto *heading = new QLabel(title);
    heading->setTextFormat(Qt::PlainText);
    heading->setFont(type(20, 600));
    heading->setWordWrap(true);
    outer->addWidget(heading);
    outer->addSpacing(12);
    body = new QVBoxLayout;
    body->setSpacing(10);
    outer->addLayout(body);
    outer->addSpacing(24);
    row = new QWidget;
    auto *buttons = new QHBoxLayout(row);
    buttons->setContentsMargins(0, 0, 0, 0);
    buttons->setSpacing(10);
    buttons->addStretch();
    outer->addWidget(row);
}
QLabel *Dialog::say(const QString &text, bool soft) {
    auto *label = new QLabel(text);
    label->setTextFormat(Qt::PlainText);
    label->setWordWrap(true);
    label->setObjectName(soft ? "soft" : "plain");
    label->setFont(type(14));
    label->setTextInteractionFlags(Qt::TextSelectableByMouse);
    body->addWidget(label);
    labels << label;
    return label;
}
Button *Dialog::addButton(const QString &text, Button::Kind kind, int result) {
    auto *b = new Button(text, kind);
    static_cast<QHBoxLayout *>(row->layout())->addWidget(b);
    list << b;
    if (result >= 0)
        connect(b, &QAbstractButton::clicked, this, [this, result] { done(result); });
    if (!standard)
        standard = b;
    return b;
}
void Dialog::setDefault(Button *button) { standard = button; }
QString Dialog::text() const {
    QStringList out{windowTitle()};
    for (auto *label : labels)
        out << label->text();
    return out.join('\n');
}
void Dialog::notify(QWidget *parent, const QString &title, const QString &text) {
    Dialog d(parent && parent->isVisible() ? parent->window() : nullptr, title);
    d.say(text);
    d.addButton("知道了", Button::Primary, QDialog::Accepted);
    d.exec();
}
void Dialog::paintEvent(QPaintEvent *) {
    const auto &t = theme();
    QPainter p(this);
    p.setRenderHint(QPainter::Antialiasing);
    const QRectF r = QRectF(rect()).adjusted(shadow, shadow, -shadow, -shadow);
    p.setPen(Qt::NoPen);
    for (int i = shadow - 8; i > 0; i -= 2) {
        p.setBrush(QColor(0, 0, 0, t.dark ? 9 : 5));
        p.drawRoundedRect(r.adjusted(-i, -i + 6, i, i + 6), 20 + i, 20 + i);
    }
    p.setBrush(t.panel);
    p.setPen(QPen(t.line, 1));
    p.drawRoundedRect(r.adjusted(.5, .5, -.5, -.5), 20, 20);
}
void Dialog::showEvent(QShowEvent *e) {
    QDialog::showEvent(e);
    layout()->activate();
    setFixedHeight(layout()->hasHeightForWidth() ? layout()->totalHeightForWidth(width()) : layout()->totalSizeHint().height());
    if (auto *parent = parentWidget()) {
        const QRect frame = parent->window()->geometry();
        move(frame.center() - rect().center());
        if (isModal()) {
            scrim = new Scrim(parent->window());
            scrim->setGeometry(parent->window()->rect());
            scrim->show();
            scrim->raise();
        }
    }
    if (standard)
        standard->setFocus(Qt::OtherFocusReason);
}
void Dialog::hideEvent(QHideEvent *e) {
    QDialog::hideEvent(e);
    if (scrim)
        scrim->deleteLater();
    scrim = nullptr;
}
void Dialog::keyPressEvent(QKeyEvent *e) {
    if (e->key() == Qt::Key_Return || e->key() == Qt::Key_Enter) {
        auto *focused = qobject_cast<QAbstractButton *>(focusWidget());
        if (focused)
            focused->click();
        else if (standard)
            standard->click();
        return;
    }
    QDialog::keyPressEvent(e);
}
void Dialog::mousePressEvent(QMouseEvent *e) {
    if (e->button() == Qt::LeftButton && windowHandle())
        windowHandle()->startSystemMove();
}

QString themeSheet() {
    const auto &t = theme();
    const auto css = [](const QColor &c) {
        return QString("rgba(%1,%2,%3,%4)").arg(c.red()).arg(c.green()).arg(c.blue()).arg(c.alpha());
    };
    QString sheet = R"(
        QLabel {background:transparent;color:@ink;}
        QLabel#soft {color:@soft;}
        QLabel#faint {color:@faint;}
        QLineEdit#search {background:@plate;border:1px solid transparent;border-radius:11px;padding:0 12px 0 6px;color:@ink;font-size:14px;}
        QLineEdit#search:focus {background:@hover;border:1px solid @line;}
        QSpinBox {background:transparent;border:none;color:@ink;font-size:14px;font-weight:600;}
        QSpinBox:disabled {color:@faint;}
        QListWidget {background:transparent;border:none;outline:none;color:@ink;}
        QListWidget#libraries {background:@field;border-radius:12px;padding:6px;}
        QListWidget#libraries::item {padding:9px 10px;border-radius:8px;}
        QListWidget#libraries::item:selected {background:@hover;color:@ink;}
        QPlainTextEdit {background:@field;border:none;border-radius:12px;padding:8px;color:@soft;}
        QScrollArea, QScrollArea > QWidget > QWidget {background:transparent;border:none;}
        QScrollBar:vertical {background:transparent;width:10px;margin:2px;}
        QScrollBar::handle:vertical {background:@thumb;border-radius:3px;min-height:40px;}
        QScrollBar::handle:vertical:hover {background:@faint;}
        QScrollBar::add-line:vertical,QScrollBar::sub-line:vertical {height:0;}
        QScrollBar::add-page:vertical,QScrollBar::sub-page:vertical {background:transparent;}
        QMenu {background:@panel;border:1px solid @line;border-radius:12px;padding:6px;color:@ink;font-size:14px;}
        QMenu::item {padding:8px 30px 8px 12px;border-radius:7px;background:transparent;}
        QMenu::icon {padding-left:10px;}
        QMenu::item:selected {background:@select;}
        QMenu::item:disabled {color:@faint;}
        QMenu::separator {height:1px;background:@line;margin:6px 10px;}
        QToolTip {background:@panel;color:@ink;border:1px solid @line;padding:5px 8px;}
    )";
    const QList<QPair<QString, QColor>> colors{
        {"@ink", t.ink},     {"@soft", t.soft},       {"@faint", t.faint},
        {"@plate", t.plate}, {"@hover", t.plateHover}, {"@line", t.line},
        {"@panel", t.panel}, {"@field", faded(t.ink, .06)}, {"@select", faded(t.ink, .09)}, {"@thumb", faded(t.ink, .22)}};
    for (const auto &c : colors)
        sheet.replace(c.first, css(c.second));
    return sheet;
}
