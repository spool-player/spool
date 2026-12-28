#include "platform/PlatformPaths.h"

#include <QFile>

#include <cstdlib>

namespace Spool {

void setPathEnvironment(const char *name, const QString& path)
{
#ifdef Q_OS_WIN
    // qEnvironmentVariable reads the wide CRT environment. qputenv writes
    // through the ANSI code page, which may not contain the profile name.
    _wputenv_s(QString::fromLatin1(name).toStdWString().c_str(), path.toStdWString().c_str());
#else
    qputenv(name, QFile::encodeName(path));
#endif
}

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
        setPathEnvironment("SPOOL_CACHE_HOME", root);
    return root;
}

} // namespace Spool
