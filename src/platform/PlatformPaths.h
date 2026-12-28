#pragma once

#include <QStandardPaths>
#include <QString>
#include <QStringList>

namespace Spool {

QString resolveAppRoot(const char *argv0);
QString bundledFontsPath(const QString& appRootPath);
void setPathEnvironment(const char *name, const QString& path);
QString startupCacheRoot(const QString& appRootPath);
// Resolves the cache root once, after the app is named, and publishes it as
// SPOOL_CACHE_HOME so every later startupCacheRoot() call returns the same
// directory whatever start-up does to the environment afterwards.
QString pinStartupCacheRoot(const QString& appRootPath);
QString persistentDataRoot();
#if defined(Q_OS_IOS) || defined(Q_OS_TVOS)
void excludeFromBackup(const QString& root);
#endif
// tvOS only allows files under Caches or tmp. Elsewhere preserve the caller's
// choice, including the distinction between local and roaming data on Windows.
QString appStorageLocation(QStandardPaths::StandardLocation location);
QStringList appLogDirectories(const QString& appRootPath);
QString appLogFileName();

} // namespace Spool
