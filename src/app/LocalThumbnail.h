#pragma once

#include <QByteArray>
#include <QString>
#include <QUrl>

namespace Spool {
// Called on the dedicated thumbnail worker, never the GUI or network thread.
// Generated thumbnails are kept in directory, unless it is empty.
QByteArray localThumbnail(const QUrl& url, const QString& directory, QString& error);
// Removes the oldest thumbnails beyond maximumBytes.
void pruneLocalThumbnails(const QString& directory, qint64 maximumBytes);
}
