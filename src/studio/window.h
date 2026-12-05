#pragma once
#include "theme.h"
#include <QFutureWatcher>
#include <QMainWindow>
#include <QSet>
#include <memory>
class Backdrop;
class Button;
class EmptyView;
class Hero;
class QLabel;
class QLineEdit;
class QListWidget;
class QListWidgetItem;
class QStackedWidget;
class Segments;
class Shelf;
class Toast;

class Studio final : public QMainWindow {
  public:
    explicit Studio(Library library);
    void load(bool synchronous = false);
    bool checkInterface(const QString &screenshot);
    void checkDebugPlugins(const QString &fixtures);

  protected:
    void dragEnterEvent(QDragEnterEvent *) override;
    void dragLeaveEvent(QDragLeaveEvent *) override;
    void dropEvent(QDropEvent *) override;
    void resizeEvent(QResizeEvent *) override;
    void showEvent(QShowEvent *) override;
    void changeEvent(QEvent *) override;
    void keyPressEvent(QKeyEvent *) override;
    bool eventFilter(QObject *, QEvent *) override;
    bool nativeEvent(const QByteArray &, void *, qintptr *) override;

  private:
    Library lib;
    QVector<Entry> entries;
    QHash<QString, std::shared_ptr<Artwork>> art; // by path
    QJsonObject state;
    QString section = "library", selected;
    QSet<QString> running;
    bool compact = false, loading = false, framed = false;
    Backdrop *backdrop;
    QWidget *bar, *veil;
    QStackedWidget *pages;
    QLabel *count;
    QLineEdit *search;
    Shelf *grid;
    Hero *hero;
    EmptyView *empty;
    Button *importButton, *settingsButton;
    Segments *views;
    Toast *toast;
    QList<Button *> navigation;
    void refresh();
    void layoutGrid();
    void retheme();
    void updateDevice();
    void present(QListWidgetItem *item);
    const Entry *current() const;
    std::shared_ptr<Artwork> artwork(const Entry &entry);
    void chooseSection(const QString &);
    void markFavorite();
    void launch();
    static void checkUninstall(const QString &source);
    void debugSettings(const Entry &entry);
    void confirmUninstall(const Entry &entry);
    void importPaths(QStringList);
    void settings();
    QWidget *settingsPage();
    void persist();
    void contextMenu(const QPoint &);
};
