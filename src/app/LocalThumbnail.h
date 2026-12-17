#pragma once

#include <QByteArray>
#include <QString>
#include <QUrl>

namespace Spool {
// Called on the dedicated thumbnail worker, never the GUI or network thread.
// Generated thumbnails are kept in directory, unless it is empty, which holds
// at most 32 MiB of them: beyond that the oldest go.
QByteArray localThumbnail(const QUrl& url, const QString& directory, QString& error);
}
