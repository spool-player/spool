#include "platform/PlatformPaths.h"

#include <QDir>
#include <QFileInfo>
#include <QStandardPaths>

#ifdef Q_OS_MACOS
#include <mach-o/dyld.h>
#endif

// Linux and macOS. Windows keeps its storage under LOCALAPPDATA instead.
namespace Spool {

QString resolveAppRoot(const char *argv0)
{
    QString executable;
#ifdef Q_OS_MACOS
    uint32_t size = 0;
    _NSGetExecutablePath(nullptr, &size);
    QByteArray buffer(static_cast<qsizetype>(size), '\0');
    if (size > 0 && _NSGetExecutablePath(buffer.data(), &size) == 0)
        executable = QFileInfo(QString::fromLocal8Bit(buffer.constData())).canonicalFilePath();
#else
    executable = QFileInfo(QStringLiteral("/proc/self/exe")).symLinkTarget();
    // The AppImage may start the app through its bundled glibc's loader, which
    // /proc/self/exe then names; argv[0] is still the app.
    if (QFileInfo(executable).fileName().startsWith(QLatin1String("ld-linux")))
        executable.clear();
#endif
    if (executable.isEmpty() && argv0)
        executable = QFileInfo(QString::fromLocal8Bit(argv0)).canonicalFilePath();
    if (executable.isEmpty())
        return {};
    return QDir::cleanPath(QDir(QFileInfo(executable).absolutePath()).absoluteFilePath(QStringLiteral("..")));
}

QString bundledFontsPath(const QString& appRootPath)
{
    return QDir(appRootPath).filePath(QStringLiteral("fonts"));
}

// Qt appends the organisation and application names to CacheLocation and
// honours XDG_CACHE_HOME itself, so this is only right once the app is named.
QString startupCacheRoot(const QString&)
{
    const QByteArray configured = qgetenv("SPOOL_CACHE_HOME");
    if (!configured.isEmpty())
        return QString::fromLocal8Bit(configured);
    return QStandardPaths::writableLocation(QStandardPaths::CacheLocation);
}

QString persistentDataRoot()
{
    const QString configured = qEnvironmentVariable("SPOOL_DATA_HOME");
    if (!configured.isEmpty())
        return configured;
    return QStandardPaths::writableLocation(QStandardPaths::AppDataLocation);
}

QStringList appLogDirectories(const QString&)
{
    const QString configured = qEnvironmentVariable("SPOOL_DATA_HOME");
    if (!configured.isEmpty())
        return { QDir(configured).filePath(QStringLiteral("logs")) };
    return {
        QDir(QStandardPaths::writableLocation(QStandardPaths::AppLocalDataLocation)).filePath(QStringLiteral("logs"))
    };
}

QString appLogFileName()
{
    return QStringLiteral("spool.log");
}

} // namespace Spool
