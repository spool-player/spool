#include "platform/PlatformPaths.h"

#include "TestMain.h"
#include "TestRequire.h"

#include <QCoreApplication>
#include <QDir>
#include <QFile>
#include <QFileInfo>
#if defined(Q_OS_ANDROID) || defined(SPOOL_APPLE_MOBILE)
#include <QFontDatabase>
#include <QGuiApplication>
#endif
#include <QStandardPaths>
#include <QtGlobal>

#include <cstdlib>

namespace {

using SpoolTests::require;

} // namespace

SPOOL_TEST_MAIN("platform-paths")
{
#if defined(Q_OS_ANDROID) || defined(SPOOL_APPLE_MOBILE)
    QGuiApplication app(argc, argv);
    const QString appRoot = Spool::resolveAppRoot(argv[0]);
    const QString fontsPath = Spool::bundledFontsPath(appRoot);
#ifdef Q_OS_ANDROID
    const QString expectedFontsPath
        = QDir(QStandardPaths::writableLocation(QStandardPaths::AppDataLocation)).filePath(QStringLiteral("fonts"));
    require(fontsPath == expectedFontsPath, "Android fonts must be extracted into the app's writable data directory");
    require(Spool::bundledFontsPath(QStringLiteral("/not-a-package-root")) == fontsPath,
        "Android font extraction must not depend on a desktop package root");
#else
    require(QFileInfo(appRoot).isDir(), "Apple's native bundle resource directory must exist");
    require(fontsPath == QDir(appRoot).filePath(QStringLiteral("fonts")),
        "Apple fonts must resolve inside the native bundle's resource directory");
#endif
    // QFile must read real files for the font consumers, not a resource URL.
    // Comparing against separately packaged source fixtures detects omitted,
    // truncated or stale extracted/bundled assets before trying the font loader.
    const QStringList fontFiles {
        QStringLiteral("AtkinsonHyperlegible-Bold.otf"),
        QStringLiteral("AtkinsonHyperlegible-Regular.otf"),
        QStringLiteral("IBMPlexSans-Variable.ttf"),
        QStringLiteral("PTRootUI-Variable.ttf"),
        QStringLiteral("MaterialIcons-Regular.ttf"),
    };
    require(QDir::isAbsolutePath(fontsPath) && !fontsPath.startsWith(QLatin1Char(':')),
        "mobile fonts must be available through a real absolute filesystem path");
    for (const QString& fontFile : fontFiles) {
        const QString path = QDir(fontsPath).filePath(fontFile);
        require(QFileInfo(path).isFile(), "a shipped mobile font is missing from the filesystem");
        QFile source(QDir(SpoolTests::fixturePath("qml/fonts")).filePath(fontFile));
        QFile font(path);
        require(source.open(QIODevice::ReadOnly) && font.open(QIODevice::ReadOnly),
            "a shipped mobile font or independent font fixture could not be opened");
        const QByteArray expectedBytes = source.readAll();
        require(!expectedBytes.isEmpty() && font.readAll() == expectedBytes,
            "mobile font extraction/packaging changed the shipped font bytes");
        const int fontId = QFontDatabase::addApplicationFont(path);
        require(fontId >= 0, "the application font loader could not load a shipped mobile font");
        require(!QFontDatabase::applicationFontFamilies(fontId).isEmpty(),
            "a shipped mobile font did not provide a usable font family");
        require(QFontDatabase::removeApplicationFont(fontId), "the test font registration could not be removed");
    }
#else
    QCoreApplication app(argc, argv);
    const QString appRoot = QDir::cleanPath(QDir::temp().filePath(QStringLiteral("spool-package-root")));
    require(Spool::bundledFontsPath(appRoot) == QDir(appRoot).filePath(QStringLiteral("fonts")),
        "desktop bundled fonts must resolve to the appRoot/fonts directory");
#endif
    for (const auto location :
        { QStandardPaths::AppLocalDataLocation, QStandardPaths::AppDataLocation, QStandardPaths::DocumentsLocation }) {
#ifdef Q_OS_TVOS
        const auto expected
            = QDir(QStandardPaths::writableLocation(QStandardPaths::CacheLocation)).filePath(QStringLiteral("data"));
#else
        const auto expected = QStandardPaths::writableLocation(location);
#endif
        require(Spool::appStorageLocation(location) == expected,
            "trust bundles, diagnostics and reports must use the platform's writable location");
    }
#if !defined(Q_OS_ANDROID) && !defined(SPOOL_APPLE_MOBILE) && !defined(SPOOL_WEBOS) && !defined(Q_OS_WIN)
    // Desktop Qt appends the app's names to CacheLocation and honours
    // XDG_CACHE_HOME itself. The cache root is that directory either way, so
    // the caches start-up places agree with every CacheLocation user.
    QCoreApplication::setOrganizationName(QStringLiteral("spool"));
    QCoreApplication::setApplicationName(QStringLiteral("Spool"));
    qunsetenv("SPOOL_CACHE_HOME");
#ifdef Q_OS_LINUX
    const QString xdgCache = QDir::cleanPath(QDir::temp().filePath(QStringLiteral("spool-xdg-cache")));
    qputenv("XDG_CACHE_HOME", QFile::encodeName(xdgCache));
    require(Spool::startupCacheRoot(appRoot) == QDir(xdgCache).filePath(QStringLiteral("spool/Spool")),
        "with XDG_CACHE_HOME set, the cache root must be XDG_CACHE_HOME/spool/Spool");
    require(Spool::startupCacheRoot(appRoot) == QStandardPaths::writableLocation(QStandardPaths::CacheLocation),
        "with XDG_CACHE_HOME set, the cache root must be CacheLocation");
    qunsetenv("XDG_CACHE_HOME");
    require(Spool::startupCacheRoot(appRoot) == QDir::home().filePath(QStringLiteral(".cache/spool/Spool")),
        "with XDG_CACHE_HOME unset, the cache root must be ~/.cache/spool/Spool, never ~/.cache itself");
#endif
    require(Spool::startupCacheRoot(appRoot) == QStandardPaths::writableLocation(QStandardPaths::CacheLocation),
        "the desktop cache root must be CacheLocation");
#endif
#ifdef Q_OS_WIN
    const QString localAppData = QDir::cleanPath(QDir::temp().filePath(QStringLiteral("spool-local-app-data 日本語")));
    Spool::setPathEnvironment("LOCALAPPDATA", localAppData);
    qunsetenv("SPOOL_DATA_HOME");
    qunsetenv("SPOOL_CACHE_HOME");
    const QString spoolRoot = QDir(localAppData).filePath(QStringLiteral("spool-jellyfin"));
    require(Spool::persistentDataRoot() == QDir(spoolRoot).filePath(QStringLiteral("data")),
        "Windows persistent data must use LOCALAPPDATA/spool-jellyfin/data");
    require(Spool::startupCacheRoot(appRoot) == QDir(spoolRoot).filePath(QStringLiteral("cache")),
        "Windows caches must use LOCALAPPDATA/spool-jellyfin/cache");
    require(Spool::appLogDirectories(appRoot) == QStringList { QDir(spoolRoot).filePath(QStringLiteral("logs")) },
        "Windows logs must use LOCALAPPDATA/spool-jellyfin/logs");
    const QString cache = QDir(localAppData).filePath(QStringLiteral("別の場所"));
    Spool::setPathEnvironment("SPOOL_CACHE_HOME", cache);
    require(Spool::startupCacheRoot(appRoot) == cache, "Windows must preserve the Unicode cache override");
#endif
    // Start-up changes the environment after it resolves the root (webOS
    // points XDG_CACHE_HOME at it). Later callers, such as the player's shader
    // and TLS trust caches, must still get the same directory.
    const QString pinned = Spool::pinStartupCacheRoot(appRoot);
    require(!pinned.isEmpty(), "start-up must resolve a cache root");
    qputenv("XDG_CACHE_HOME", QFile::encodeName(pinned));
    qputenv("LOCALAPPDATA", QFile::encodeName(QDir::temp().filePath(QStringLiteral("spool-other-local-app-data"))));
    require(Spool::startupCacheRoot({}) == pinned,
        "a later call must return the pinned cache root after start-up changes the environment");
    return EXIT_SUCCESS;
}
