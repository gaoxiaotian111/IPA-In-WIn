#pragma once
#include <QImage>
#include <QJsonObject>
#include <QStringList>
#include <QVector>
#include <memory>

class QProcess;

struct Entry {
    QString path, source, title, id, version, error;
    qint64 bytes = 0;
    bool debugPlugins = false;
    QImage art;
    QString key() const { return id.isEmpty() ? path : id; }
};

struct Library {
    QString workspace;
    QString preferencesOverride;
    QString appRoot() const;
    QString settingsPath() const;
    QString statePath() const;
    QString devicePath(const QJsonObject &state) const;
    void rememberDevice(const QString &id, const QString &device) const;
    QString removalRecord(const QString &slot) const;
    std::shared_ptr<void> appLease(const QString &id, bool exclusive) const;
    QString checkedSlot(const Entry &entry) const;
    QStringList debugLibraries(const Entry &entry) const;
    void addDebugLibrary(const Entry &entry, const QString &file) const;
    void removeDebugLibrary(const Entry &entry, const QString &name) const;
    void uninstall(const Entry &entry, const QJsonObject &state) const;
    QVector<Entry> scan() const;
    QVector<Entry> installedEntries() const;
    QStringList importFiles(const QStringList &paths) const;
    QString prepareLaunch(QProcess &process, const Entry &entry, const QJsonObject &state) const;
    QStringList nativeArguments(const Entry &entry, const QJsonObject &state, const QString &report) const;
};
Entry inspectPackage(const QString &path, bool artwork = true);
QJsonObject readObject(const QString &path);
void saveObject(const QString &path, const QJsonObject &object);
QString formatSize(qint64 bytes);
QImage readIconImage(const QByteArray &bytes);

void requirePlainPath(const QString &path);
