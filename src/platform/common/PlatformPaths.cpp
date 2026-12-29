#include "platform/PlatformPaths.h"

#include <QFile>

namespace Spool {

QString appStorageLocation(QStandardPaths::StandardLocation location)
{
#ifdef Q_OS_TVOS
    Q_UNUSED(location);
    return persistentDataRoot();
#else
    return QStandardPaths::writableLocation(location);
#endif
}

QString pinStartupCacheRoot(const QString& appRootPath)
{
    const QString root = startupCacheRoot(appRootPath);
    if (!root.isEmpty())
        qputenv("SPOOL_CACHE_HOME", QFile::encodeName(root));
    return root;
}

} // namespace Spool
