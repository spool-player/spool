#include "common/StateFile.h"

#include <QDateTime>
#include <QDebug>
#include <QDir>
#include <QFile>
#include <QFileInfo>
#include <QJsonDocument>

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
    const QString name = QFileInfo(path).fileName();
    QFile file(path);
    if (!file.exists())
        return {};
    if (!file.open(QIODevice::ReadOnly)) {
        qWarning() << "state: left unchanged, could not be opened:" << name;
        return { Status::Unavailable, {} };
    }
    QJsonObject root;
    if (file.size() <= MaxSize) {
        const QByteArray data = file.readAll();
        if (file.error() != QFileDevice::NoError) {
            qWarning() << "state: left unchanged, could not be read:" << name;
            return { Status::Unavailable, {} };
        }
        root = QJsonDocument::fromJson(data).object();
    }
    file.close();

    const QJsonValue saved = root.value(QStringLiteral("version"));
    const double version = saved.isUndefined() && !root.isEmpty() ? unversioned : saved.toDouble();
    if (version > newestVersion) {
        qWarning() << "state: left unchanged, from a newer version:" << name;
        return { Status::Newer, {} };
    }
    if (version >= 1)
        return { Status::Ready, root };
    const bool moved = setAside(path);
    qWarning() << "state: unreadable," << (moved ? "set aside:" : "left unchanged:") << name;
    return { moved ? Status::Missing : Status::Unavailable, {} };
}

std::unique_ptr<QLockFile> StateFile::lock(const QString& path)
{
    QDir().mkpath(QFileInfo(path).absolutePath());
    auto lock = std::make_unique<QLockFile>(path + QStringLiteral(".lock"));
    if (!lock->tryLock(2000) && lock->error() == QLockFile::LockFailedError)
        qWarning() << "state: saving without a lock:" << QFileInfo(path).fileName();
    return lock;
}

} // namespace Spool
