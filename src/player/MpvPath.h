#pragma once

#include <QUrl>

namespace Spool {

inline QString mpvPath(const QString& location)
{
    // mpv strips "file://" itself, losing both leading slashes on a UNC share.
    // Keep signed requests and document URLs byte-for-byte as supplied.
    const QUrl url(location);
    return url.isLocalFile() ? url.toLocalFile() : location;
}

} // namespace Spool
