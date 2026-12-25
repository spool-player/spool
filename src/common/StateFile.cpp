#include "common/StateFile.h"

#include <QDateTime>
#include <QDebug>
#include <QDir>
#include <QFile>
#include <QFileInfo>
#include <QJsonDocument>
#include <QSaveFile>

namespace Spool {

namespace {
    // False when the file is still in place.
    bool setAside(const QString& path)
    {
        const QFileInfo info(path);
        const QString prefix = info.fileName() + QStringLiteral(".unreadable-");
        const QString time = QDateTime::currentDateTimeUtc().toString(QStringLiteral("yyyyMMdd'T'HHmmsszzz'Z'"));
        QString name = prefix + time;
        for (int i = 1; i < 10 && info.dir().exists(name); ++i)
            name = prefix + time + u'-' + QString::number(i);
        // Another Spool may have moved it first.
        if (!QFile::rename(path, info.dir().filePath(name)))
            return !QFile::exists(path);
        // The time in the name sorts oldest first, unless the clock was moved:
        // the copy just made always stays.
        QStringList copies = info.dir().entryList({ prefix + u'*' }, QDir::Files, QDir::Name);
        copies.removeOne(name);
        for (qsizetype i = 0; i + StateFile::MaxSetAside - 1 < copies.size(); ++i)
            QFile::remove(info.dir().filePath(copies.at(i)));
        return true;
    }
}

StateFile StateFile::open(const QString& path, int newestVersion, int unversioned)
{
    QDir().mkpath(QFileInfo(path).absolutePath());
    const auto lock = std::make_shared<QLockFile>(path + QStringLiteral(".lock"));
    // Only a lock whose window is gone is stale, however long one has stood still.
    lock->setStaleLockTime(0);
    const bool held = lock->tryLock(2000);
    StateFile file = read(path, newestVersion, unversioned);
    if (!held) {
        qWarning() << "state: in use by another window:" << QFileInfo(path).fileName();
        return file;
    }
    if (file.m_damaged) {
        const bool moved = setAside(path);
        qWarning() << "state: unreadable," << (moved ? "set aside:" : "left unchanged:") << QFileInfo(path).fileName();
        file.status = moved ? Status::Missing : Status::Unavailable;
    }
    file.m_path = path;
    file.m_lock = lock;
    return file;
}

StateFile StateFile::read(const QString& path, int newestVersion, int unversioned)
{
    const QString name = QFileInfo(path).fileName();
    QFile file(path);
    if (!file.exists())
        return {};
    if (!file.open(QIODevice::ReadOnly)) {
        qWarning() << "state: left unchanged, could not be opened:" << name;
        return { Status::Unavailable };
    }
    QJsonObject root;
    if (file.size() <= MaxSize) {
        const QByteArray data = file.readAll();
        if (file.error() != QFileDevice::NoError) {
            qWarning() << "state: left unchanged, could not be read:" << name;
            return { Status::Unavailable };
        }
        root = QJsonDocument::fromJson(data).object();
    }
    file.close();

    const QJsonValue saved = root.value(QStringLiteral("version"));
    const double version = saved.isUndefined() && !root.isEmpty() ? unversioned : saved.toDouble();
    if (version > newestVersion) {
        qWarning() << "state: left unchanged, from a newer version:" << name;
        return { Status::Newer };
    }
    if (version >= 1)
        return { Status::Ready, root };
    StateFile damaged { Status::Unavailable };
    damaged.m_damaged = true;
    return damaged;
}

bool StateFile::save(const QJsonObject& changed) const
{
    const QByteArray data = QJsonDocument(changed).toJson(QJsonDocument::Compact);
    QSaveFile file(m_path);
    return m_lock && data.size() <= MaxSize && file.open(QIODevice::WriteOnly)
        && file.setPermissions(QFileDevice::ReadOwner | QFileDevice::WriteOwner) && file.write(data) == data.size()
        && file.commit();
}

} // namespace Spool
