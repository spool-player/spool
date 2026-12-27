#include "common/StateFile.h"

#include <QDateTime>
#include <QDebug>
#include <QDir>
#include <QElapsedTimer>
#include <QFile>
#include <QFileInfo>
#include <QJsonDocument>
#include <QSaveFile>
#include <QThread>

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

StateFile StateFile::open(const QString& path, int newestVersion, int unversioned, int waitMs, bool createDirectory)
{
    if (createDirectory)
        QDir().mkpath(QFileInfo(path).absolutePath());
    const auto lock = std::make_shared<FileLock>(path + QStringLiteral(".lock"));
    const bool busy = lock->take(waitMs) == FileLock::State::Busy;
    StateFile file = read(path, newestVersion, unversioned);
    file.busy = busy;
    if (busy)
        return file;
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
    return saveWith(changed, &QSaveFile::commit);
}

bool StateFile::saveWith(const QJsonObject& changed, const std::function<bool(QSaveFile&)>& commit) const
{
    const QByteArray data = QJsonDocument(changed).toJson(QJsonDocument::Compact);
    if (!m_lock || data.size() > MaxSize)
        return false;

    // On Windows a reader can keep the target from being replaced even
    // while we hold the write lock. A failed commit discards the temporary
    // file, so write the same bytes again, briefly, under that same lock.
    QElapsedTimer elapsed;
    elapsed.start();
    for (int pauseMs = 10;; pauseMs *= 2) {
        QSaveFile file(m_path);
        if (!file.open(QIODevice::WriteOnly) || !file.setPermissions(QFileDevice::ReadOwner | QFileDevice::WriteOwner)
            || file.write(data) != data.size())
            return false;
        if (commit(file))
            return true;
        if (file.error() != QFileDevice::RenameError || elapsed.elapsed() + pauseMs > 200)
            return false;
        QThread::msleep(pauseMs);
    }
}

} // namespace Spool
