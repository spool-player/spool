#pragma once

#include <QString>
#include <QStringList>

namespace Spool {

QString resolveAppRoot(const char *argv0);
QString bundledFontsPath(const QString& appRootPath);
QString startupCacheRoot(const QString& appRootPath);
// Resolves the cache root once, after the app is named, and publishes it as
// SPOOL_CACHE_HOME so every later startupCacheRoot() call returns the same
// directory whatever start-up does to the environment afterwards.
QString pinStartupCacheRoot(const QString& appRootPath);
QString persistentDataRoot();
QStringList appLogDirectories(const QString& appRootPath);
QString appLogFileName();

} // namespace Spool
