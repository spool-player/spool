#include "common/StateFile.h"

#include <QDateTime>
#include <QDebug>
#include <QDir>
#include <QFile>
#include <QFileInfo>
#include <QJsonDocument>

namespace Spool {

namespace {
    bool setAside(const QString& path)
    {
        const QFileInfo info(path);
        const QString prefix = info.fileName() + QStringLiteral(".unreadable-");
        const QString time = QDateTime::currentDateTimeUtc().toString(QStringLiteral("yyyyMMdd'T'HHmmsszzz'Z'"));
        if (!QFile::rename(path, info.dir().filePath(prefix + time)))
            return false;
        // The time in the name sorts oldest first.
        const QStringList copies = info.dir().entryList({ prefix + u'*' }, QDir::Files, QDir::Name);
        for (qsizetype i = 0; i + StateFile::MaxSetAside < copies.size(); ++i)
            QFile::remove(info.dir().filePath(copies.at(i)));
        return true;
    }
}

StateFile StateFile::open(const QString& path, int newestVersion)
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

    const double version = root.value(QStringLiteral("version")).toDouble();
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

} // namespace Spool
