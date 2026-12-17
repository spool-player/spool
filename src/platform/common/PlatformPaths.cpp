#include "platform/PlatformPaths.h"

#include <QFile>

namespace Spool {

QString pinStartupCacheRoot(const QString& appRootPath)
{
    const QString root = startupCacheRoot(appRootPath);
    if (!root.isEmpty())
        qputenv("SPOOL_CACHE_HOME", QFile::encodeName(root));
    return root;
}

} // namespace Spool
