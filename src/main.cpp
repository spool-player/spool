#include "app/AccountCleanup.h"
#include "app/AppController.h"
#include "app/ArtworkImageProvider.h"
#include "app/ArtworkService.h"
#include "app/CollectionEditingController.h"
#include "app/CpuTopology.h"
#include "app/DisplayFormat.h"
#include "app/DownloadManager.h"
#include "app/GraphicsStartup.h"
#include "app/GroupPlaybackController.h"
#include "app/LaunchParameters.h"
#include "app/LocalizationManager.h"
#include "app/MemoryBudget.h"
#include "app/OpenRequests.h"
#include "app/PendingRowGuard.h"
#include "app/ReaderView.h"
#include "app/RemoteTargetsController.h"
#include "app/RouterController.h"
#include "app/SettingsSyncController.h"
#include "app/ShortcutRegistry.h"
#include "app/SignIn.h"
#include "app/TouchSpeed.h"
#include "app/TrickplayPreviewItem.h"
#include "app/TrickplayService.h"
#include "app/UserItemStateController.h"
#include "automation/LocalCommandServer.h"
#include "automation/OpenHandOff.h"
#include "cache/DatabaseManager.h"
#include "cache/StateCopy.h"
#include "common/AsyncTask.h"
#include "common/DriveTask.h"
#include "common/FileLock.h"
#include "common/HttpRequest.h"
#include "common/LogRotation.h"
#include "common/OpenSslProviderPin.h"
#include "common/StorageSpace.h"
#include "common/TlsTrust.h"
#include "common/TrimHeap.h"
#include "common/WholeCollections.h"
#include "diagnostics/Diagnostics.h"
#include "diagnostics/InputLatencyMonitor.h"
#include "diagnostics/RenderBenchmark.h"
#include "diagnostics/SystemPerformanceMonitor.h"
#include "media/MediaTypes.h"
#include "platform/CoreDumps.h"
#include "platform/NativeAppWindow.h"
#include "platform/NetworkInUse.h"
#include "platform/PlatformApplicationServices.h"
#include "platform/PlatformCapabilities.h"
#include "platform/PlatformPaths.h"
#include "platform/PlatformPlaybackRuntime.h"
#include "platform/PlatformProcess.h"
#include "platform/PlatformStartup.h"
#include "platform/ScreenSaverInhibitor.h"
#include "player/MpvVideoItem.h"
#include "player/PlayerController.h"
#include "provider/ProviderCapabilities.h"
#include "provider/ProviderQmlCache.h"
#include "provider/ProviderRegistry.h"
#include "provider/ProviderStore.h"
#include "provider/SourceHub.h"
#include "providers/local/LocalProvider.h"
#if defined(SPOOL_ANDROID) || defined(SPOOL_WEBOS)
#include "platform/UpdateController.h"
#endif
#if defined(SPOOL_ANDROID)
#include <QJniObject>
#endif
#ifdef Q_OS_TVOS
#include "platform/tvos/TvOSRemoteInput.h"
#endif

#include <QCoreApplication>
#include <QDateTime>
#include <QDir>
#include <QDirIterator>
#include <QElapsedTimer>
#include <QFile>
#include <QFileInfo>
#include <QFontDatabase>
#include <QGuiApplication>
#include <QIcon>
#include <QJsonDocument>
#include <QJsonObject>
#include <QList>
#include <QLoggingCategory>
#include <QScopeGuard>
#include <QSet>
#include <QSettings>
#include <QStandardPaths>

#if defined(SPOOL_WEBOS)
#include "platform/webos/WebOSDeviceName.h"
#endif
#include <QDeadlineTimer>
#include <QEventLoop>
#include <QMessageLogContext>
#include <QMetaObject>
#include <QNetworkAccessManager>
#include <QNetworkInformation>
#include <QPointer>
#include <QQmlComponent>
#include <QQmlContext>
#include <QQmlEngine>
#include <QQmlError>
#include <QQmlIncubationController>
#include <QQmlPropertyMap>
#include <QQuickGraphicsConfiguration>
#include <QQuickWindow>
#include <QSaveFile>
#include <QScreen>
#include <QStandardPaths>
#include <QSysInfo>
#include <QThread>
#include <QThreadPool>
#include <QTimer>
#include <QWebSocket>
#include <qqml.h>

#include <algorithm>
#include <atomic>
#include <chrono>
#include <clocale>
#include <cstdarg>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <exception>
#include <memory>
#include <mutex>
#include <utility>
#ifdef Q_OS_WIN
#include "common/FontFallbackWarmup.h"

#include <qt_windows.h>

#include <shellapi.h>
#endif
#if defined(Q_OS_LINUX) && !defined(Q_OS_ANDROID) && !defined(SPOOL_WEBOS)
#include "platform/linux/LinuxFilePermissions.h"
#endif
#ifdef Q_OS_UNIX
#include <sys/stat.h>
#endif
#ifdef SPOOL_ANDROID
#include <android/log.h>
#endif
#ifdef SPOOL_APPLE_MOBILE
#include <TargetConditionals.h>
#include <os/log.h>
#endif

namespace {

// A start-up option: `--name value` or `--name=value` on the command line,
// else the environment variable, else the fallback.
QString optionValue(
    const QStringList& arguments, const QString& option, const char *environmentVariable, const QString& fallback = {})
{
    for (qsizetype index = 1; index < arguments.size(); ++index) {
        const QString& argument = arguments.at(index);
        if (argument == option && index + 1 < arguments.size())
            return arguments.at(index + 1);
        if (argument.startsWith(option + QLatin1Char('=')))
            return argument.mid(option.size() + 1);
    }
    if (qEnvironmentVariableIsSet(environmentVariable))
        return qEnvironmentVariable(environmentVariable);
    return fallback;
}

#if !defined(SPOOL_WEBOS) && !defined(SPOOL_ANDROID) && !defined(SPOOL_APPLE_MOBILE)
constexpr auto kUsage = R"(Usage: spool [options] [FILE or URL]...

Plays each file or http(s) link, in order. If Spool is already running with the
same data directory, it plays them there. A Spool provider package (.szo) opens
its install confirmation.

Options:
  --data-dir DIR       Keep settings, accounts and caches in DIR
  --instance NAME      Name this instance for spoolet
  --no-local-control   Do not accept commands from spoolet or later launches
  --                   Treat everything after this as a file or link
  -v, --version        Show the version
  -h, --help           Show this help
)";

// main() receives names in the system code page on Windows, which cannot spell
// every file.
QStringList launchArguments(int argc, char **argv)
{
    QStringList arguments;
#ifdef Q_OS_WIN
    Q_UNUSED(argv);
    if (wchar_t **wide = CommandLineToArgvW(GetCommandLineW(), &argc)) {
        for (int index = 0; index < argc; ++index)
            arguments.append(QString::fromWCharArray(wide[index]));
        LocalFree(wide);
    }
#else
    for (int index = 0; index < argc; ++index)
        arguments.append(QFile::decodeName(argv[index]));
#endif
    return arguments;
}
#endif

// The window's stock incubation controller advances async QML construction
// ~5 ms per frame, so a page whose creation costs ~200 ms of CPU takes
// 500-700 ms of wall time to instantiate. A timer-driven controller with a
// larger slice cuts cold page construction and idle prewarming to roughly the
// CPU cost, at worst lengthening frames by the slice while incubating.
class BoostedIncubationController final : public QObject, public QQmlIncubationController {
public:
    explicit BoostedIncubationController(QObject *parent)
        : QObject(parent)
    {
        m_timer.setInterval(16);
        m_timer.setTimerType(Qt::PreciseTimer);
        QObject::connect(&m_timer, &QTimer::timeout, this, [this] { incubateFor(kSliceMs); });
    }

protected:
    void incubatingObjectCountChanged(int count) override
    {
        if (count > 0)
            m_timer.start();
        else
            m_timer.stop();
    }

private:
    static constexpr int kSliceMs = 12;
    QTimer m_timer;
};

constexpr auto kAppId = "com.sachk.spool";
constexpr auto kAppVersion = SPOOL_VERSION;

FILE *g_logFile = nullptr;
QByteArray g_logPath;
QElapsedTimer g_startupTimer;
std::mutex g_logMutex;
thread_local bool g_inLogLine = false;
std::atomic_flag g_inTerminate {};
std::terminate_handler g_previousTerminateHandler = nullptr;

#ifdef SPOOL_APPLE_MOBILE
os_log_t appleAppLog()
{
    static const os_log_t log = os_log_create(kAppId, "app");
    return log;
}

os_log_type_t appleOsLogType(QtMsgType level)
{
    switch (level) {
    case QtFatalMsg:
        return OS_LOG_TYPE_FAULT;
    case QtCriticalMsg:
        return OS_LOG_TYPE_ERROR;
    case QtWarningMsg:
    case QtInfoMsg:
    case QtDebugMsg:
        // OS_LOG_TYPE_DEFAULT persists in unified log stores captured by
        // `log show`, unlike INFO/DEBUG which are dropped by default.
        return OS_LOG_TYPE_DEFAULT;
    }
    return OS_LOG_TYPE_DEFAULT;
}

// Devices mirror only fatal and critical lines; the simulator mirrors all.
bool appleOsLogMirrors(QtMsgType level)
{
#if TARGET_OS_SIMULATOR
    Q_UNUSED(level);
    return true;
#else
    return level == QtFatalMsg || level == QtCriticalMsg;
#endif
}

void writeAppleOsLog(QtMsgType level, const QByteArray& redactedLine)
{
    if (!appleOsLogMirrors(level))
        return;
    QByteArray message = redactedLine;
    while (message.endsWith('\n'))
        message.chop(1);
    os_log_with_type(appleAppLog(), appleOsLogType(level), "%{public}s", message.constData());
}
#endif

void writeStandardError(const QByteArray& line, QtMsgType level = QtInfoMsg, const QByteArray& redactedLine = {})
{
#ifdef Q_OS_WIN
    Q_UNUSED(level);
    Q_UNUSED(redactedLine);
    // GUI-subsystem processes do not reliably have a CRT stderr descriptor.
    // Write through the Win32 handle so a missing console cannot trigger the
    // UCRT invalid-parameter fast-fail.
    const HANDLE handle = GetStdHandle(STD_ERROR_HANDLE);
    if (!handle || handle == INVALID_HANDLE_VALUE)
        return;
    DWORD written = 0;
    WriteFile(handle, line.constData(), static_cast<DWORD>(line.size()), &written, nullptr);
#elif defined(SPOOL_ANDROID)
    Q_UNUSED(level);
    Q_UNUSED(redactedLine);
    // Android discards a process's stderr, so logcat is the only place these
    // lines can be read from a device or an emulator.
    QByteArray message = line;
    while (message.endsWith('\n'))
        message.chop(1);
    __android_log_write(ANDROID_LOG_INFO, "Spool", message.constData());
#else
    fwrite(line.constData(), 1, static_cast<size_t>(line.size()), stderr);
    fflush(stderr);
#ifdef SPOOL_APPLE_MOBILE
    // iOS/tvOS simulator launches without --console discard stderr; mirror
    // strictly redacted lines to os_log so `log show --predicate 'process == "Spool"'`
    // retains startup milestones and qFatal/abort messages without ever exposing
    // --unredacted-urls to the system log.
    writeAppleOsLog(level, redactedLine.isEmpty() ? line : redactedLine);
#else
    Q_UNUSED(level);
    Q_UNUSED(redactedLine);
#endif
#endif
}

void writeLaunchTestMarker(const QString& cachePath, const QString& nonce, const char *status, bool rendered)
{
    if (cachePath.isEmpty())
        return;
    QDir().mkpath(cachePath);
    QJsonObject payload {
        { QStringLiteral("format"), 1 },
        { QStringLiteral("pid"), QCoreApplication::applicationPid() },
        { QStringLiteral("status"), QString::fromLatin1(status) },
        { QStringLiteral("rendered"), rendered },
    };
    if (!nonce.isEmpty())
        payload.insert(QStringLiteral("nonce"), nonce);
    const QByteArray bytes = QJsonDocument(payload).toJson(QJsonDocument::Compact) + '\n';
    QSaveFile marker(QDir(cachePath).filePath(QStringLiteral("launch-test-result.json")));
    if (marker.open(QIODevice::WriteOnly) && marker.setPermissions(QFileDevice::ReadOwner | QFileDevice::WriteOwner)
        && marker.write(bytes) == bytes.size()) {
        marker.commit();
    }
}

FILE *openRotatedLogFile(const QString& path)
{
    Spool::rotateLogFile(path);
#ifdef Q_OS_WIN
    return _wfopen(path.toStdWString().c_str(), L"w");
#else
    return fopen(QFile::encodeName(path).constData(), "w");
#endif
}

FILE *openAppLogFile(const QString& appRootPath)
{
    const QString fileName = Spool::appLogFileName();
    for (const QString& directory : Spool::appLogDirectories(appRootPath)) {
        if (directory.isEmpty())
            continue;
        QDir().mkpath(directory);
        QFile::setPermissions(directory, QFileDevice::ReadOwner | QFileDevice::WriteOwner | QFileDevice::ExeOwner);
        const QString path = QDir(directory).filePath(fileName);
        if (FILE *file = openRotatedLogFile(path)) {
            QFile::setPermissions(path, QFileDevice::ReadOwner | QFileDevice::WriteOwner);
            g_logPath = path.toUtf8();
            Spool::setPathEnvironment("SPOOL_LOG_DIR", directory);
            return file;
        }
    }
    return nullptr;
}

// Through 0.8 the app was "Spool for Jellyfin" from "spool-jellyfin". Its data,
// cache and settings follow it to the new name once, so the rename signs
// nobody out. Android keys storage to the package and has nothing to move.
// The log, the cache root and graphics startup's settings read all resolve
// under these names, so this runs before any of them.
void setIdentity()
{
    if (qEnvironmentVariableIsSet("SPOOL_DATA_HOME")) {
        QCoreApplication::setOrganizationName(QStringLiteral("spool"));
        QCoreApplication::setApplicationName(QStringLiteral("Spool"));
        return;
    }
#ifdef Q_OS_ANDROID
    QCoreApplication::setOrganizationName(QStringLiteral("spool"));
    QCoreApplication::setApplicationName(QStringLiteral("Spool"));
#else
#ifdef Q_OS_TVOS
    // Only the cache can have files to move on tvOS.
    const QStandardPaths::StandardLocation locations[] = { QStandardPaths::CacheLocation };
#else
    const QStandardPaths::StandardLocation locations[] = { QStandardPaths::AppDataLocation,
        QStandardPaths::AppLocalDataLocation, QStandardPaths::CacheLocation, QStandardPaths::AppConfigLocation };
#endif
    QCoreApplication::setOrganizationName(QStringLiteral("spool-jellyfin"));
    QCoreApplication::setApplicationName(QStringLiteral("Spool for Jellyfin"));
    QStringList previous;
    for (const auto location : locations)
        previous.append(QStandardPaths::writableLocation(location));
    const QSettings previousSettings;
    const QStringList keys = previousSettings.allKeys();
    QCoreApplication::setOrganizationName(QStringLiteral("spool"));
    QCoreApplication::setApplicationName(QStringLiteral("Spool"));
    for (size_t index = 0; index < std::size(locations); ++index) {
        const QString current = QStandardPaths::writableLocation(locations[index]);
        const QString old = previous.at(qsizetype(index));
        if (old != current && QFileInfo::exists(old) && !QFileInfo::exists(current)) {
            QDir().mkpath(QFileInfo(current).absolutePath());
            if (QDir().rename(old, current))
                QDir().rmdir(QFileInfo(old).absolutePath());
        }
    }
    QSettings settings;
    if (settings.allKeys().isEmpty()) {
        for (const QString& key : keys)
            settings.setValue(key, previousSettings.value(key));
    }
#endif
}

QString qmlDiskCacheName()
{
    return QStringLiteral("qmlcache-") + QString::fromLatin1(kAppVersion) + QLatin1Char('-')
        + QStringLiteral(SPOOL_PROVIDER_BUNDLE_DIGEST);
}

// Every release compiles its QML into a directory of its own; the ones left
// by earlier releases are never read again.
void pruneStaleQmlCaches(const QString& cacheRoot)
{
    const QString current = qmlDiskCacheName();
    for (const QString& name :
        QDir(cacheRoot).entryList({ QStringLiteral("qmlcache-*") }, QDir::Dirs | QDir::NoDotAndDotDot)) {
        if (name != current)
            QDir(QDir(cacheRoot).filePath(name)).removeRecursively();
    }
}

void configurePersistentStartupCaches(const QString& cacheRoot)
{
    const QString qtShaderCache = QDir(cacheRoot).filePath(QStringLiteral("qtshadercache"));
    // Resource timestamps are fixed in reproducible builds, so compiled QML
    // and provider modules are only valid for this exact version and bundle.
    const QString qmlDiskCache = QDir(cacheRoot).filePath(qmlDiskCacheName());
    QDir().mkpath(qtShaderCache);
    QDir().mkpath(qmlDiskCache);

    // Qt snapshots these locations during platform and renderer setup. Keep
    // shader caches in app-owned persistent storage and never clear them.
#ifdef SPOOL_WEBOS
    // $HOME is not app storage on webOS, so Mesa and fontconfig follow the
    // app's cache too. Desktop libraries and children keep the user's own.
    qputenv("XDG_CACHE_HOME", QFile::encodeName(cacheRoot));
#endif
    Spool::setPathEnvironment("QT_SHADER_CACHE_PATH", qtShaderCache);
    Spool::setPathEnvironment("QML_DISK_CACHE_PATH", qmlDiskCache);
}

void configurePersistentRhiPipelineCache(QQuickWindow& window, const QString& cacheRoot)
{
    const QString rhiCacheDir = QDir(cacheRoot).filePath(QStringLiteral("rhi-pipeline-cache"));
    QDir().mkpath(rhiCacheDir);

    const QString cacheFile = QDir(rhiCacheDir).filePath(QStringLiteral("qt-rhi-pipeline-cache.bin"));
    QQuickGraphicsConfiguration graphicsConfig;
    graphicsConfig.setAutomaticPipelineCache(true);
    if (QFileInfo::exists(cacheFile))
        graphicsConfig.setPipelineCacheLoadFile(cacheFile);
    graphicsConfig.setPipelineCacheSaveFile(cacheFile);
    window.setGraphicsConfiguration(graphicsConfig);
}

void logLineWithLevel(QtMsgType level, const char *fmt, va_list ap)
{
    const std::lock_guard lock(g_logMutex);
    struct InLogGuard {
        InLogGuard()
        {
            g_inLogLine = true;
        }
        ~InLogGuard()
        {
            g_inLogLine = false;
        }
    } const inLogGuard;
    const long long elapsedMs = g_startupTimer.isValid() ? static_cast<long long>(g_startupTimer.elapsed()) : 0;

    const QString formatted = QString::vasprintf(fmt, ap);
    const QByteArray prefix
        = QByteArrayLiteral("[") + QByteArray::number(elapsedMs).rightJustified(7) + QByteArrayLiteral(" ms] ");
    // Read once, so a line written without --unredacted-urls is the strict line.
    const bool unredactedUrls = Spool::diagnosticUrlsUnredacted();
    const QByteArray line = prefix + Spool::sanitizedLogMessage(formatted, unredactedUrls).toUtf8() + '\n';
#ifdef SPOOL_APPLE_MOBILE
    // os_log never carries unredacted URLs. Sanitize again only when `line`
    // disclosed them and this level reaches os_log at all.
    const QByteArray redactedLine = unredactedUrls && appleOsLogMirrors(level)
        ? prefix + Spool::sanitizedLogMessage(formatted, false).toUtf8() + '\n'
        : QByteArray();
#else
    const QByteArray redactedLine;
#endif

    if (g_logFile) {
        fwrite(line.constData(), 1, static_cast<size_t>(line.size()), g_logFile);
        fflush(g_logFile);
    }
    writeStandardError(line, level, redactedLine);
}

void logLine(const char *fmt, ...)
{
    va_list ap;
    va_start(ap, fmt);
    logLineWithLevel(QtInfoMsg, fmt, ap);
    va_end(ap);
}

void logFormattedLine(QtMsgType level, const char *fmt, ...)
{
    va_list ap;
    va_start(ap, fmt);
    logLineWithLevel(level, fmt, ap);
    va_end(ap);
}

[[noreturn]] void terminateHandler()
{
    if (!g_inTerminate.test_and_set()) {
        QByteArray reason;
        if (const std::exception_ptr current = std::current_exception()) {
            try {
                std::rethrow_exception(current);
            } catch (const std::exception& error) {
                reason = QByteArrayLiteral("[fatal] std::terminate: ")
                    + Spool::sanitizedLogMessage(QString::fromUtf8(error.what()), false).toUtf8();
            } catch (...) {
                reason = QByteArrayLiteral("[fatal] std::terminate: non-std exception");
            }
        } else {
            reason = QByteArrayLiteral("[fatal] std::terminate called without active exception");
        }
        const long long elapsedMs = g_startupTimer.isValid() ? static_cast<long long>(g_startupTimer.elapsed()) : 0;
        const QByteArray line = QByteArrayLiteral("[") + QByteArray::number(elapsedMs).rightJustified(7)
            + QByteArrayLiteral(" ms] ") + reason + '\n';
        if (!g_inLogLine) {
            const std::lock_guard lock(g_logMutex);
            if (g_logFile) {
                fwrite(line.constData(), 1, static_cast<size_t>(line.size()), g_logFile);
                fflush(g_logFile);
            }
        }
        writeStandardError(line, QtFatalMsg, line);
    }
    // Chain to the previously installed terminate handler (e.g. libobjc's
    // _objc_terminate on Apple platforms or libc++abi's default handler) so
    // uncaught NSException hooks and crash-report abort messages are preserved.
    if (g_previousTerminateHandler)
        g_previousTerminateHandler();
    std::abort();
}

#ifdef SPOOL_WEBOS
void recordWebOSPlaybackDiagnostic(const QByteArray& message)
{
    // The developer account shares the jailer group. Only publish fixed
    // milestones here. The live application log stays private to Spool.
    static constexpr struct {
        const char *prefix;
        const char *event;
    } playerEvents[] = {
        { "webOS playback diagnostics ready", "Spool started" },
        { "player: play requested", "play requested" },
        { "player: prepareForPlaybackSurface completed", "native surface ready" },
        { "player: prepareForPlaybackSurface failed", "native surface failed" },
        { "player: audio-only playback", "audio only" },
        { "player: file loaded", "file loaded" },
        { "player: playback restart", "playback restart" },
        { "player: playback failed", "playback failed" },
        { "player: end file", "file ended" },
    };
    static constexpr struct {
        const char *prefix;
        const char *event;
    } starfishEvents[] = {
        { "Using Starfish ACB display window path", "Starfish ACB window selected" },
        { "wl_webos_exported window_id_assigned=", "Starfish window assigned" },
        { "Starfish StateUpdate: LOADCOMPLETED", "Starfish load completed" },
        { "Starfish StateUpdate: PLAYING", "Starfish playing" },
        { "Starfish first displayed frame", "Starfish first displayed frame" },
        { "Starfish draw_frame:", "Starfish draw frame" },
        { "vd_starfish starting decode on keyframe", "Starfish decoding keyframe" },
        { "vd_starfish: Starfish pipeline failed", "Starfish pipeline failed" },
        { "Starfish reloading pipeline after failed load", "Starfish retrying failed load" },
    };
    QByteArray event;
    for (const auto& entry : playerEvents) {
        if (message.startsWith(entry.prefix)) {
            event = entry.event;
            break;
        }
    }
    if (message.startsWith("mpv/")) {
        const qsizetype body = message.indexOf("] ");
        if (body < 0)
            return;
        const QByteArray text = message.mid(body + 2);
        for (const auto& entry : starfishEvents) {
            if (text.startsWith(entry.prefix)) {
                event = entry.event;
                break;
            }
        }
        if (event.isEmpty()) {
            const QByteArray header = message.first(body);
            if (header.endsWith(" [error") || header.endsWith(" [fatal")) {
                if (header.startsWith("mpv/ffmpeg") || header.startsWith("mpv/demux"))
                    event = "mpv input error";
                else if (header.startsWith("mpv/vo"))
                    event = "mpv video output error";
                else if (header.startsWith("mpv/ao"))
                    event = "mpv audio output error";
                else
                    event = "mpv error";
            }
        }
    }
    if (event.isEmpty())
        return;

    static std::mutex mutex;
    static QByteArray trace;
    static QList<QByteArray> recordedEvents;
    const std::lock_guard lock(mutex);
    if (event == "play requested") {
        trace.clear();
        recordedEvents.clear();
    }
    if (recordedEvents.contains(event))
        return;
    recordedEvents.append(event);
    trace += QByteArray::number(g_startupTimer.elapsed()) + " ms " + event + '\n';

    QSaveFile file(QStringLiteral("/tmp/com.sachk.spool-playback.log"));
    if (file.open(QIODevice::WriteOnly)
        && file.setPermissions(QFileDevice::ReadOwner | QFileDevice::WriteOwner | QFileDevice::ReadGroup)
        && file.write(trace) == trace.size())
        file.commit();
}
#endif

void qtMessageHandler(QtMsgType type, const QMessageLogContext& context, const QString& message)
{
    if (type == QtWarningMsg && !qEnvironmentVariableIsSet("SPOOL_VERBOSE_QT")) {
        const QString category = context.category ? QString::fromLatin1(context.category) : QString();
        if (message.startsWith(QStringLiteral("Detected locale \"C\""))
            || (category == QStringLiteral("qt.qpa.wayland")
                && message.contains(QStringLiteral("\"wl-shell\" is a deprecated shell extension"))))
            return;
    }

    const char *level = "debug";
    switch (type) {
    case QtDebugMsg:
        level = "debug";
        break;
    case QtInfoMsg:
        level = "info";
        break;
    case QtWarningMsg:
        level = "warn";
        break;
    case QtCriticalMsg:
        level = "crit";
        break;
    case QtFatalMsg:
        level = "fatal";
        break;
    }

    const QByteArray local = Spool::sanitizedLogMessage(message).toUtf8();
#ifdef SPOOL_WEBOS
    recordWebOSPlaybackDiagnostic(local);
#endif
    if (context.category && context.category[0])
        logFormattedLine(type, "[qt:%s] %s: %s", level, context.category, local.constData());
    else
        logFormattedLine(type, "[qt:%s] %s", level, local.constData());

    if (type == QtFatalMsg)
        abort();
}

void logQmlWarnings(const QList<QQmlError>& warnings)
{
    for (const QQmlError& warning : warnings)
        logLine("[qml] %s", qUtf8Printable(Spool::sanitizedLogMessage(warning.toString(), false)));
}

#if !defined(SPOOL_WEBOS) && !defined(SPOOL_ANDROID) && !defined(SPOOL_APPLE_MOBILE)
// The shell loads pages on demand. A rendered first frame alone cannot tell
// us whether a deployment dropped a plugin needed by a later page.
bool checkDesktopQml(QQmlEngine *engine)
{
    int count = 0;
    for (const auto& root : { QStringLiteral(":/qt/qml/Spool/qml"), QStringLiteral(":/startup") }) {
        QDirIterator files(root, { QStringLiteral("*.qml") }, QDir::Files, QDirIterator::Subdirectories);
        if (!files.hasNext()) {
            logLine("launch test: no QML in %s", qPrintable(root));
            return false;
        }
        while (files.hasNext()) {
            const QUrl url(QStringLiteral("qrc") + files.next());
            QQmlComponent component(engine, url);
            if (!component.isReady()) {
                logLine("launch test: failed to load %s", qPrintable(url.toString()));
                logQmlWarnings(component.errors());
                return false;
            }
            ++count;
        }
    }

    QQmlComponent page(engine);
    page.setData(R"(
        import QtQuick
        import QtQuick.Controls
        import QtQuick.Layouts
        import QtQuick.Dialogs
        import QtQml
        import QtQml.Models
        import Spool
        ColumnLayout {
            required property var provider
            Button {}
            FileDialog {}
        }
    )",
        QUrl(QStringLiteral("qrc:/ProviderPage.qml")));
    if (!page.isReady()) {
        logQmlWarnings(page.errors());
        return false;
    }
    logLine("launch test: loaded %d QML components and a provider page", count);
    return true;
}

QIcon applicationIcon(bool playerSelected)
{
    const QString variant = playerSelected ? QStringLiteral("spool-film") : QStringLiteral("spool");
    return QIcon(QStringLiteral(":/icons/%1.svg").arg(variant));
}
#endif

bool registerBundledFonts(const QString& appRootPath)
{
    static constexpr const char *fontFiles[] = {
        "AtkinsonHyperlegible-Bold.otf",
        "AtkinsonHyperlegible-Regular.otf",
        "IBMPlexSans-Variable.ttf",
        "PTRootUI-Variable.ttf",
        "MaterialIcons-Regular.ttf",
    };
    const QDir fontsDirectory(Spool::bundledFontsPath(appRootPath));
    for (const char *fileName : fontFiles) {
        const QString path = fontsDirectory.filePath(QString::fromLatin1(fileName));
        if (!QFileInfo::exists(path)) {
            logLine("font registration failed: missing bundled font: %s", qPrintable(path));
            return false;
        }
        if (QFontDatabase::addApplicationFont(path) < 0) {
            logLine("font registration failed: unloadable bundled font: %s", qPrintable(path));
            return false;
        }
    }
    return true;
}

// The size the system's launch frame drew the mark at. Android is the only
// platform that puts one up before Qt, and it draws the mark at an explicit dp
// size out of tools/manifests/splash.json, which CMake bakes in here. Every
// other platform sizes the mark against the viewport instead.
double splashCoreWidthDp()
{
#if defined(SPOOL_SPLASH_CORE_WIDTH_DP_PHONE)
    // The dp the platform's own launch frame drew the mark at. One package
    // ships both launch screens under the -television resource qualifier, so
    // this has to make the same choice the resource system just made or Qt's
    // first frame lands on different pixels than the frame it replaces.
    return static_cast<double>(
        Spool::platformCapabilities().isTV ? SPOOL_SPLASH_CORE_WIDTH_DP_TV : SPOOL_SPLASH_CORE_WIDTH_DP_PHONE);
#else
    return 0.0;
#endif
}

// webOS reads its launch image off disk, where appinfo.json already names it;
// everywhere else it is in the binary.
QUrl splashImageUrl(const QString& appRootPath)
{
#if defined(SPOOL_WEBOS)
    return QUrl::fromLocalFile(QDir(appRootPath).filePath(QStringLiteral("splash-core.png")));
#else
    Q_UNUSED(appRootPath);
    return QUrl(QStringLiteral("qrc:/startup/splash-core.png"));
#endif
}

// QML units per Android dp. Qt's own scaling already folds part of the
// display's density into the coordinate system, so divide it back out rather
// than assuming which of the two conventions this Qt build uses.
//
// Getting this wrong is not a rounding error: the mark is sized in dp to match
// the frame the system already has on screen, and falling through to the
// viewport rule instead drew it at twice the size, so the handover jumped.
// Hence the second opinion and the log line -- a zero here has to be visible.
double splashPixelsPerDp()
{
#if defined(SPOOL_ANDROID)
    // Answered once. Asking twice gave two different answers: the second call
    // failed the platform lookup and fell back to a logical-DPI reading five
    // times too small, so whichever caller ran second got a launch screen
    // sized from a number the first caller never saw.
    static const double cached = [] {
        double density = 0.0;
        const char *source = "none";
        const QJniObject context = QNativeInterface::QAndroidApplication::context();
        if (context.isValid()) {
            const QJniObject resources = context.callObjectMethod("getResources", "()Landroid/content/res/Resources;");
            const QJniObject metrics = resources.isValid()
                ? resources.callObjectMethod("getDisplayMetrics", "()Landroid/util/DisplayMetrics;")
                : QJniObject();
            if (metrics.isValid()) {
                density = static_cast<double>(metrics.getField<jfloat>("density"));
                source = "displayMetrics";
            }
        }
        const QScreen *screen = QGuiApplication::primaryScreen();
        // Android's dp is defined against 160 dpi, so Qt's own reading of the
        // display answers the same question when the platform one does not.
        if (density <= 0.0 && screen) {
            density = screen->logicalDotsPerInch() / 160.0;
            source = "logicalDpi";
        }
        const double ratio = screen ? screen->devicePixelRatio() : 1.0;
        const double perDp = density > 0.0 && ratio > 0.0 ? density / ratio : density;
        logLine("splash: density=%.3f (%s) dpr=%.3f pixelsPerDp=%.3f", density, source, ratio, perDp);
        return perDp > 0.0 ? perDp : 0.0;
    }();
    return cached;
#else
    return 0.0;
#endif
}

} // namespace

int main(int argc, char **argv)
{
    Spool::limitHeapArenas();
#if !defined(SPOOL_WEBOS) && !defined(SPOOL_ANDROID) && !defined(Q_OS_TVOS)
    // Not on televisions and phones: there a library costs a pause of 30 to
    // 70 ms, forty times a minute while it scrolls (estimated from a PC). We
    // build Qt for them ourselves; Qt's repair, QTBUG-152364, belongs there.
    Spool::collectGarbageWhole();
#endif
    // Before anything can hash; see OpenSslProviderPin.h.
    if (!Spool::pinOpenSslDefaultProvider())
        std::fprintf(stderr, "OpenSSL refused to load its default provider\n");
#if defined(Q_OS_LINUX) && !defined(Q_OS_ANDROID) && !defined(SPOOL_WEBOS)
    Spool::LinuxFilePermissions::makePrivate();
#elif defined(Q_OS_UNIX)
    umask(S_IRWXG | S_IRWXO);
#endif
    const Spool::ProcessStartupTiming processStartupTiming = Spool::captureProcessStartupTiming();
    g_startupTimer.start();
    g_previousTerminateHandler = std::set_terminate(terminateHandler);
    QElapsedTimer& startupTimer = g_startupTimer;
#if !defined(SPOOL_WEBOS) && !defined(SPOOL_ANDROID) && !defined(SPOOL_APPLE_MOBILE)
    const QStringList launched = launchArguments(argc, argv);
#endif
    // What follows "--" is a file or link, whatever it looks like. Nothing
    // that reads options may see it, and neither may Qt.
    argc = int(
        std::find_if(argv + std::min(argc, 1), argv + argc, [](const char *it) { return !strcmp(it, "--"); }) - argv);
    bool launchTest = false;
    QString launchTestNonce;
    int automationPort = -1;
    QString dataDirectory;
    for (int i = 1; i < argc; ++i) {
        if (strcmp(argv[i], "--version") == 0 || strcmp(argv[i], "-v") == 0) {
            printf("Spool %s\n", kAppVersion);
            return 0;
        }
        if (strcmp(argv[i], "--launch-test") == 0)
            launchTest = true;
        if (strcmp(argv[i], "--unredacted-urls") == 0)
            Spool::setDiagnosticUrlsUnredacted(true);
        const QByteArray argument(argv[i]);
        if (argument == "--launch-test-nonce" && i + 1 < argc) {
            launchTestNonce = QString::fromUtf8(argv[++i]);
        } else if (argument.startsWith("--launch-test-nonce=")) {
            launchTestNonce = QString::fromUtf8(argument.mid(sizeof("--launch-test-nonce=") - 1));
        }
        if (argument == "--automation-port" || argument.startsWith("--automation-port=")) {
            QByteArray value;
            if (argument == "--automation-port") {
                if (++i >= argc) {
                    std::fprintf(stderr, "--automation-port requires a port in 0..65535\n");
                    return 1;
                }
                value = argv[i];
            } else {
                value = argument.mid(sizeof("--automation-port=") - 1);
            }
            bool valid = false;
            const uint port = value.toUInt(&valid);
            if (!valid || port > 65535 || automationPort >= 0) {
                std::fprintf(stderr, "--automation-port requires one port in 0..65535\n");
                return 1;
            }
            automationPort = int(port);
        }
        if (strcmp(argv[i], "--data-dir") == 0) {
#if defined(SPOOL_WEBOS) || defined(SPOOL_ANDROID) || defined(SPOOL_APPLE_MOBILE)
            std::fprintf(stderr, "--data-dir is supported only on desktop platforms\n");
            return 1;
#else
            if (!dataDirectory.isEmpty() || i + 1 >= argc || launched.value(i + 1).isEmpty()) {
                std::fprintf(stderr, "supply exactly one directory after --data-dir\n");
                return 1;
            }
            dataDirectory = QDir::cleanPath(QFileInfo(launched.at(++i)).absoluteFilePath());
#endif
        }
    }
    QList<QUrl> launchUrls;
#if !defined(SPOOL_WEBOS) && !defined(SPOOL_ANDROID) && !defined(SPOOL_APPLE_MOBILE)
    const Spool::OpenArguments open = Spool::parseOpenArguments(launched, QDir::currentPath());
    if (open.help) {
        std::fputs(kUsage, stdout);
        return 0;
    }
    if (open.urls.size() > Spool::OpenRequests::MaxWaiting) {
        std::fprintf(stderr, "%s\n", qPrintable(Spool::ProviderStore::tr("Open up to 256 files at a time.")));
        return 1;
    }
    launchUrls = open.urls;
#endif
    if (!dataDirectory.isEmpty()) {
        if (!QDir().mkpath(dataDirectory)) {
            std::fprintf(stderr, "could not create the requested data directory\n");
            return 1;
        }
        dataDirectory = QFileInfo(dataDirectory).canonicalFilePath();
        if (dataDirectory.isEmpty()) {
            std::fprintf(stderr, "could not resolve the requested data directory\n");
            return 1;
        }
        const QDir root(dataDirectory);
        Spool::setPathEnvironment("SPOOL_DATA_HOME", dataDirectory);
        Spool::setPathEnvironment("SPOOL_CACHE_HOME", root.filePath(QStringLiteral("cache")));
        Spool::setPathEnvironment("SPOOL_DIAGNOSTICS_DIR", root.filePath(QStringLiteral("diagnostics")));
        QSettings::setDefaultFormat(QSettings::IniFormat);
        const QString settingsDirectory = root.filePath(QStringLiteral("settings"));
        QSettings::setPath(QSettings::IniFormat, QSettings::UserScope, settingsDirectory);
        QSettings::setPath(QSettings::IniFormat, QSettings::SystemScope, settingsDirectory);
    }

    // Qt appends these names to the desktop and Apple log, data and cache
    // locations, so name the app before opening the log or resolving the root.
    setIdentity();
    QCoreApplication::setApplicationVersion(QString::fromLatin1(kAppVersion));

#if !defined(SPOOL_WEBOS) && !defined(SPOOL_ANDROID) && !defined(SPOOL_APPLE_MOBILE)
    // Before this process touches the running app's log or database.
    std::unique_ptr<Spool::InstanceLock> runningLock;
    switch (Spool::handOffOpenRequest(launchUrls, Spool::persistentDataRoot(), runningLock,
        launchTest ? std::chrono::milliseconds::zero() : Spool::OpenHandOffWait)) {
    case Spool::HandOff::OpenHere:
        break;
    case Spool::HandOff::Delivered:
        return 0;
    case Spool::HandOff::Unreachable:
        std::fprintf(stderr, "%s\n",
            qPrintable(QCoreApplication::translate(
                "Main", "Spool is already running and did not confirm opening the files.")));
        return 1;
    case Spool::HandOff::CannotLock:
        std::fprintf(stderr, "Nothing was opened: the data directory cannot be locked, so Spool may be using it.\n");
        return 1;
    }
#endif

    const QString appRootPath = Spool::resolveAppRoot(argv[0]);
    if (appRootPath.isEmpty())
        return 1;

    g_logFile = openAppLogFile(appRootPath);
    qInstallMessageHandler(qtMessageHandler);
    logLine("%s starting", kAppId);
#ifdef SPOOL_WEBOS
    recordWebOSPlaybackDiagnostic("webOS playback diagnostics ready");
#endif
    logLine("startup: exec_to_main_ms=%lld static_init_ms=%.2f",
        static_cast<long long>(processStartupTiming.execToMainMs), processStartupTiming.staticInitializationMs);
    if (!g_logPath.isEmpty())
        logLine("log file: %s", g_logPath.constData());
    // webOS writes core dumps into the working directory, on a partition the
    // OS and every developer app share; four of them once filled it.
    const QByteArray corePattern = Spool::CoreDumps::corePattern();
    const bool coreDumpsInWorkingDirectory = Spool::CoreDumps::landInWorkingDirectory(corePattern);
    if (coreDumpsInWorkingDirectory) {
        Spool::CoreDumps::limit();
        const QString executable = QFileInfo(QStringLiteral("/proc/self/exe")).symLinkTarget();
        if (Spool::CoreDumps::sweepable(corePattern)) {
            for (const QString& removed :
                Spool::CoreDumps::removeStale({ QDir::currentPath(), QDir::homePath() }, executable))
                logLine("startup: removed stale core dump %s", qPrintable(removed));
        }
    }
    if (Spool::diagnosticUrlsUnredacted())
        logLine("WARNING: --unredacted-urls exposes full URLs and URL credentials in local logs. "
                "Keep these logs private; do not share them without redacting secrets.");

    // libmpv parses option strings (and many internal numeric values) with the
    // C locale assumption — under any other LC_NUMERIC playback fails to start
    // because option parsing rejects floating-point arguments. Force LC_NUMERIC
    // to C for both this process and any inherited child env so the user does
    // not have to set LC_NUMERIC=C themselves.
    setlocale(LC_NUMERIC, "C");
    qputenv("LC_NUMERIC", QByteArrayLiteral("C"));
    if (setlocale(LC_CTYPE, "C.UTF-8")) {
        qputenv("LANG", QByteArrayLiteral("C.UTF-8"));
        qputenv("LC_CTYPE", QByteArrayLiteral("C.UTF-8"));
    } else if (setlocale(LC_CTYPE, "en_US.UTF-8")) {
        qputenv("LANG", QByteArrayLiteral("en_US.UTF-8"));
        qputenv("LC_CTYPE", QByteArrayLiteral("en_US.UTF-8"));
    }

    // Basic is the only Quick Controls style shipped on every platform.
    qputenv("QT_QUICK_CONTROLS_STYLE", QByteArrayLiteral("Basic"));
    if (!Spool::configurePlatformEnvironment(appRootPath))
        return 1;
    if (!qgetenv("QSG_RENDER_LOOP").isEmpty())
        logLine("QSG_RENDER_LOOP=%s", qgetenv("QSG_RENDER_LOOP").constData());

    const QString cachePath = Spool::pinStartupCacheRoot(appRootPath);
    configurePersistentStartupCaches(cachePath);
    if (launchTest)
        writeLaunchTestMarker(cachePath, launchTestNonce, "starting", false);

    logLine("app root: %s", qPrintable(appRootPath));
    logLine("QT_QPA_PLATFORM=%s", qgetenv("QT_QPA_PLATFORM").constData());
    logLine("QT_PLUGIN_PATH=%s", qUtf8Printable(qEnvironmentVariable("QT_PLUGIN_PATH")));
    logLine("QML2_IMPORT_PATH=%s", qUtf8Printable(qEnvironmentVariable("QML2_IMPORT_PATH")));
    if (!qgetenv("QT_IM_MODULE").isEmpty())
        logLine("QT_IM_MODULE=%s", qgetenv("QT_IM_MODULE").constData());

    // Keep setFilterRules after configurePlatformEnvironment: QLoggingRegistry
    // reads QT_LOGGING_RULES once on first creation, so SPOOL_VERBOSE_QT and
    // webOS's unsetenv("QT_LOGGING_RULES") must run first.
    QLoggingCategory::setFilterRules(QStringLiteral("qt.*.debug=false\nqt.*.info=false"));

    const auto graphicsApi = Spool::GraphicsStartup::configureBeforeApplication(launchTest);

    logLine("startup: constructing QGuiApplication");
    QGuiApplication app(argc, argv);
    // The name, version and organisation are set above, before the settings
    // store is read.
    app.setApplicationDisplayName(QStringLiteral("Spool"));
    Spool::TerminationSignalHandler terminationSignals(app);
    // Before the first event is processed: macOS sends the files a launch was
    // for as soon as there is an event loop.
    Spool::OpenRequests openRequests;
    openRequests.add(launchUrls);
    logLine("startup: QGuiApplication constructed");

    QString autoplayItemId;
    for (int i = 1; i < argc; ++i) {
        const QString arg = QString::fromLocal8Bit(argv[i]);
        if (arg == QStringLiteral("--play") && i + 1 < argc) {
            autoplayItemId = QString::fromLocal8Bit(argv[++i]);
        }
    }

    const QByteArray hdrRequest = Spool::GraphicsStartup::prepareBeforeWindow(graphicsApi, launchTest);

    // Native-window and scene-graph setup stay on the GUI thread. Put a surface
    // on screen now so later startup work can overlap its first frame.
    Spool::InputLatencyMonitor inputLatencyMonitor;
    Spool::NativeAppWindow window(QString::fromLatin1(kAppId));
    Spool::GraphicsStartup::attachToWindow(window, hdrRequest);
    window.rootContext()->setContextProperty(QStringLiteral("startupNativeWindow"), &window);
    // The launch screen. Everything that draws it -- the frame put up before
    // the shell exists, the shell's own overlay, the slow-start page -- reads
    // these, so all three land on the same pixels and the handover from the
    // system's launch frame shows nothing.
    window.rootContext()->setContextProperty(QStringLiteral("startupSplashImageUrl"), splashImageUrl(appRootPath));
    window.rootContext()->setContextProperty(
        QStringLiteral("startupSplashCoreAspect"), static_cast<double>(SPOOL_SPLASH_CORE_ASPECT));
    window.rootContext()->setContextProperty(
        QStringLiteral("startupSplashCoreWidthFraction"), static_cast<double>(SPOOL_SPLASH_CORE_WIDTH_FRACTION));
    window.rootContext()->setContextProperty(QStringLiteral("startupSplashCoreWidthDp"), splashCoreWidthDp());
    window.rootContext()->setContextProperty(QStringLiteral("startupSplashPixelsPerDp"), splashPixelsPerDp());
    Spool::configurePlatformWindow(window);
#ifdef Q_OS_TVOS
    Spool::installTvOSRemoteInput(window);
#endif
    inputLatencyMonitor.attachWindow(&window);
    window.setInputLatencyMonitor(&inputLatencyMonitor);
    const auto directSingleShot = static_cast<Qt::ConnectionType>(Qt::DirectConnection | Qt::SingleShotConnection);
    const auto traceFirstFrameSignal = [&window, &startupTimer, directSingleShot](auto signal, const char *name) {
        QObject::connect(
            &window, signal, &window,
            [&window, &startupTimer, name] {
                const qint64 elapsedMs = startupTimer.elapsed();
                QMetaObject::invokeMethod(
                    &window, [elapsedMs, name] { logLine("startup: first frame %s at %lld ms", name, elapsedMs); },
                    Qt::QueuedConnection);
            },
            directSingleShot);
    };
    traceFirstFrameSignal(&QQuickWindow::beforeFrameBegin, "begin");
    traceFirstFrameSignal(&QQuickWindow::beforeSynchronizing, "sync_begin");
    traceFirstFrameSignal(&QQuickWindow::afterSynchronizing, "sync_end");
    traceFirstFrameSignal(&QQuickWindow::beforeRendering, "render_begin");
    traceFirstFrameSignal(&QQuickWindow::afterRendering, "render_end");
    traceFirstFrameSignal(&QQuickWindow::frameSwapped, "swapped");
    traceFirstFrameSignal(&QQuickWindow::afterFrameEnd, "end");
    configurePersistentRhiPipelineCache(window, cachePath);
#if !defined(SPOOL_ANDROID)
    window.setSource(QUrl(QStringLiteral("qrc:/startup/StartupSplash.qml")));
    if (window.status() == QQuickView::Error) {
        logQmlWarnings(window.errors());
        return 1;
    }
    if (!window.prepareForUiSurface()) {
        logLine("failed to initialize the native UI surface");
        return 1;
    }
    logLine("startup: prepareForUiSurface completed in %lld ms", static_cast<long long>(startupTimer.elapsed()));
#endif

    if (!registerBundledFonts(appRootPath))
        return 1;
#if !defined(SPOOL_WEBOS) && !defined(SPOOL_ANDROID) && !defined(SPOOL_APPLE_MOBILE)
    const QIcon defaultApplicationIcon = applicationIcon(false);
    const QIcon playerApplicationIcon = applicationIcon(true);
    app.setWindowIcon(defaultApplicationIcon);
    app.setDesktopFileName(QStringLiteral("com.sachk.spool"));
#endif
    const auto& capabilities = Spool::platformCapabilities();

    Spool::Diagnostics::initialize(QString::fromLatin1(kAppId), qEnvironmentVariable("SPOOL_DIAGNOSTICS_DIR"));
    Spool::Diagnostics::EventLoopWatchdog eventLoopWatchdog(&app);

    const QStringList arguments = app.arguments();
    for (int i = 1; i < arguments.size(); ++i) {
        const Spool::LaunchParameters launch = Spool::parseLaunchParameters(arguments.at(i));
        for (auto it = launch.accepted.cbegin(); it != launch.accepted.cend(); ++it)
            qputenv(it.key().toUtf8(), it.value().toUtf8());
        for (const QString& key : launch.ignored)
            logLine("launch parameter ignored: %s", qPrintable(key));
    }
    // Luna JSON launch parameters are applied above, after the early argv pass.
    // Parse the opt-in here as well so a normal packaged webOS launch can use it.
    if (automationPort < 0 && qEnvironmentVariableIsSet("SPOOL_AUTOMATION_PORT")) {
        bool valid = false;
        const uint port = qEnvironmentVariable("SPOOL_AUTOMATION_PORT").toUInt(&valid);
        if (!valid || port > 65535) {
            std::fprintf(stderr, "SPOOL_AUTOMATION_PORT requires a port in 0..65535\n");
            return 1;
        }
        automationPort = int(port);
    }
    // A launch parameter may ask for one capped dump (SPOOL_CORE_DUMPS=1).
    if (coreDumpsInWorkingDirectory)
        Spool::CoreDumps::limit();
    if (arguments.contains(QStringLiteral("--diagnose-and-exit"))
        || arguments.contains(QStringLiteral("--dump-diagnostics"))) {
        Spool::Diagnostics::dumpDiagnostics(QStringLiteral("command-line"));
        Spool::Diagnostics::shutdown();
        return 0;
    }
    if (qEnvironmentVariableIntValue("SPOOL_DIAGNOSTICS_BLOCK_GUI_MS") > 0) {
        const int blockMs = qEnvironmentVariableIntValue("SPOOL_DIAGNOSTICS_BLOCK_GUI_MS");
        QTimer::singleShot(1000, &app, [blockMs]() {
            Spool::Diagnostics::logEvent(QStringLiteral("simulation"), QStringLiteral("block_gui_begin"),
                { { QStringLiteral("durationMs"), blockMs } });
            QThread::msleep(static_cast<unsigned long>(blockMs));
            Spool::Diagnostics::logEvent(QStringLiteral("simulation"), QStringLiteral("block_gui_end"));
        });
    }

    const Spool::MemoryBudget memoryBudget = Spool::MemoryBudget::detect();
    window.setSystemMemoryBytes(memoryBudget.memTotalBytes);
    logLine("memory budget: memTotal=%lld qmlImageDisk=%lld artworkBytes=%d demuxer=%lld/%lld",
        static_cast<long long>(memoryBudget.memTotalBytes), static_cast<long long>(memoryBudget.qmlImageDiskCacheBytes),
        memoryBudget.artworkByteCacheBytes, static_cast<long long>(memoryBudget.demuxerCache.forwardBytes),
        static_cast<long long>(memoryBudget.demuxerCache.backBytes));

    // A full volume must cost caches, never accounts and settings: free the
    // app's own regenerable files before SQLite runs out of room.
    if (Spool::StorageSpace::isLow(Spool::persistentDataRoot()) || Spool::StorageSpace::isLow(cachePath)) {
        QStringList logs;
        for (const QString& directory : Spool::appLogDirectories(appRootPath))
            logs << QDir(directory).filePath(Spool::appLogFileName());
        Spool::StorageSpace::removeRetiredCaches(cachePath);
        const qint64 freed = Spool::StorageSpace::removeRegenerable(
            { QDir(cachePath).filePath(QStringLiteral("qml-image-cache")) }, logs);
        logLine("storage: under %lld MB free; removed %lld bytes of caches and old logs",
            static_cast<long long>(Spool::StorageSpace::LowThresholdBytes / (1024 * 1024)),
            static_cast<long long>(freed));
    }
    // No disk cache: the update check and the provider store want the
    // server's answer, never a stored one.
    auto *networkAccessManager = new QNetworkAccessManager(&app);
    auto& caches = Spool::Http::ConnectionCaches::instance();
    caches.watch(networkAccessManager);
    const QString qmlImageCachePath = cachePath + QStringLiteral("/qml-image-cache");
    QDir().mkpath(cachePath);
    QObject *platformUpdateController = nullptr;
#if defined(SPOOL_ANDROID) || defined(SPOOL_WEBOS)
    // QML binds before the shell exists. Checks wait for settings to load.
    auto updateController = std::make_unique<Spool::UpdateController>(networkAccessManager, cachePath);
    platformUpdateController = updateController.get();
#endif

    // Unwind the controllers and database first. Keep Qt and translations
    // alive until even a late scan has stopped using them.
    std::unique_ptr<Spool::LocalizationManager> localization;
    int result = 1;
    const auto stopDrives = qScopeGuard([&] {
        if (!Spool::Async::stopDriveThreads()) {
            // Local playback state is saved on the global pool.
            QThreadPool::globalInstance()->waitForDone();
            if (std::ranges::all_of(Spool::Async::driveThreads, [](auto *thread) { return thread->wait(0); }))
                return;
            logLine("shutdown: drive still blocked, skipping static destruction");
            std::_Exit(result);
        }
    });
    Spool::DatabaseManager database;
    bool databaseInitFailed = false;
    QString databaseInitError;
    QPointer<Spool::AppController> appController;
    QObject::connect(&database, &Spool::DatabaseManager::initializationFailed, &app,
        [&databaseInitFailed, &databaseInitError, &appController](const QString& message) {
            logLine("database initialization failed: %s", qPrintable(message));
            databaseInitFailed = true;
            databaseInitError = message;
            if (appController)
                appController->setStartupError(message);
        });
    Spool::SystemPerformanceMonitor systemPerformanceMonitor;
    systemPerformanceMonitor.setAudioDecodeCpuTimeProvider([] { return Spool::platformAudioDecodeCpuTimeNs(); });
    // Start the SQLite worker before constructing the controllers. Device
    // identity and session reads are awaited after the first frame.
    {
        Spool::Diagnostics::Phase phase(QStringLiteral("startup"), QStringLiteral("database_initialize"));
        const QString databasePath = Spool::persistentDataRoot() + QStringLiteral("/cache.sqlite");
        std::shared_ptr<Spool::StateCopyStore> copy;
#ifdef Q_OS_TVOS
        copy = Spool::tvStateCopy(QStringLiteral("SpoolState"));
        QObject::connect(
            &app, &QGuiApplication::applicationStateChanged, &database, [&database](Qt::ApplicationState state) {
                if (state != Qt::ApplicationActive)
                    database.flush();
            });
#endif
        if (!database.initialize(databasePath, std::move(copy))) {
            databaseInitFailed = true;
            databaseInitError = QCoreApplication::translate("AppController",
                "Spool couldn’t open its storage. Restart Spool; if it keeps failing, check free space and folder "
                "permissions.");
        }
    }

    Spool::TlsTrustController tlsTrust;
    // Accounts outlive the player and the app controller, which hold their
    // parts by pointer, so the registry and the hub come first.
    // Chosen by SPOOL_PROVIDER_SOURCES at configure time, which rejects
    // anything else; an unknown name would fall to the narrowest.
    const Spool::ProviderSources providerSources
        = Spool::providerSourcesFromName(QString::fromLatin1(SPOOL_PROVIDER_SOURCES))
              .value_or(Spool::ProviderSources::Bundled);
    logLine("providers: sources=%s", SPOOL_PROVIDER_SOURCES);
    // The name providers register this device under. webOS reports the set's
    // own name later, on a luna thread, and again whenever it is renamed.
    QString deviceName = capabilities.deviceName;
    Spool::ProviderRegistry providers(&database);
#if defined(SPOOL_WEBOS)
    Spool::requestWebOSDeviceName(
        [registry = QPointer<Spool::ProviderRegistry>(&providers), &deviceName](const QString& name) {
            if (!registry)
                return;
            QMetaObject::invokeMethod(
                registry.data(),
                [registry, &deviceName, name] {
                    deviceName = name;
                    registry->setDeviceName(name);
                },
                Qt::QueuedConnection);
        });
#endif
    if (providerSources != Spool::ProviderSources::Bundled)
        providers.setInstallDirectory(QDir(Spool::persistentDataRoot()).filePath(QStringLiteral("providers")));
    providers.loadModules();
    localization = std::make_unique<Spool::LocalizationManager>();
#if !defined(SPOOL_WEBOS) && !defined(SPOOL_ANDROID) && !defined(SPOOL_APPLE_MOBILE)
    {
        Spool::ProviderManifest folder;
        folder.id = QStringLiteral("spool.local");
        folder.name = QCoreApplication::translate("Main", "This computer");
        folder.summary = QCoreApplication::translate("Main", "Combine selected video and music folders into a library");
        folder.publisher = QStringLiteral("Spool");
        folder.version = QString::fromLatin1(kAppVersion);
        folder.capabilities = { QStringLiteral("search"), QStringLiteral("userState"), QStringLiteral("reporting") };
        folder.ui = { { QStringLiteral("login"), QStringLiteral("LocalFolders.qml") },
            { QStringLiteral("settings"), QStringLiteral("LocalFolders.qml") } };
        providers.addNativeModule(
            folder,
            [&window](
                const QString& accountId, const QVariantMap& configuration, QObject *parent) -> Spool::Provider * {
                auto *local
                    = new Spool::LocalProvider(accountId, configuration.value(QStringLiteral("folders")).toStringList(),
                        parent, {}, Spool::localStateDirectory(Spool::persistentDataRoot(), accountId));
                const auto visibility = [local](QWindow::Visibility state) {
                    local->setWindowVisible(state != QWindow::Hidden && state != QWindow::Minimized);
                };
                QObject::connect(&window, &QWindow::visibilityChanged, local, visibility);
                visibility(window.visibility());
                return local;
            },
            QUrl(QStringLiteral("qrc:/qt/qml/Spool/qml/pages/")));
    }
#endif
    Spool::SourceHub hub(&providers);
    Spool::DownloadManager downloads(&hub, Spool::persistentDataRoot(), &tlsTrust);
    const QString offlineAccountId = QStringLiteral("spool-downloads");
    // A playing download reports to this source until its last position.
    Spool::LocalProvider offlineLibrary(offlineAccountId, {}, nullptr, downloads.libraryFiles(),
        QDir(Spool::persistentDataRoot()).filePath(QStringLiteral("offline-state")));
    hub.addSource(&offlineLibrary);
    QObject::connect(
        &downloads, &Spool::DownloadManager::pictureReady, &offlineLibrary, &Spool::LocalProvider::setDownloadPicture);
    QObject::connect(&downloads, &Spool::DownloadManager::libraryChanged, &offlineLibrary,
        [&] { offlineLibrary.setDownloadedFiles(downloads.libraryFiles()); });
    Spool::CollectionEditingController collectionEditing(&hub);
    Spool::ProviderCapabilities providerCapabilities;
    QObject::connect(&hub, &Spool::Provider::capabilitiesChanged, &providerCapabilities,
        [&hub, &providerCapabilities] { providerCapabilities.setFlags(hub.capabilities()); });
    if (const auto codecs = Spool::platformVideoCodecs(); !codecs.isEmpty())
        hub.setVideoCodecs(codecs, true);
    // Only an open build may be pointed at another store; a curated one is
    // curated by this one.
    const QString officialStore = QStringLiteral("https://spool-player.github.io/spool-providers/");
    Spool::ProviderStore store(&providers, &database, networkAccessManager,
        QUrl(providerSources == Spool::ProviderSources::Open
                ? optionValue(arguments, QStringLiteral("--provider-store"), "SPOOL_PROVIDER_STORE", officialStore)
                : officialStore),
        providerSources);

    const Spool::CpuTopology cpuTopology = Spool::detectCpuTopology();
    logLine("artwork: cpu logical=%d physical=%d smt=%s source=%s decodeThreads=%d", cpuTopology.logicalCpus,
        cpuTopology.physicalCores, cpuTopology.smtDetected ? "true" : "false", qPrintable(cpuTopology.source),
        cpuTopology.artworkDecodeThreads);
    auto artworkService
        = std::make_unique<Spool::ArtworkService>(qmlImageCachePath, memoryBudget.qmlImageDiskCacheBytes,
            memoryBudget.artworkByteCacheBytes, cpuTopology.artworkDecodeThreads, &tlsTrust);
    artworkService->setLowMemory(memoryBudget.lowMemory);
    artworkService->setUiWidth(window.width());
    artworkService->setSource(hub.artwork());
    artworkService->setOffline(providers.offline());
    QObject::connect(
        &hub, &Spool::SourceHub::sourceAvailable, artworkService.get(), &Spool::ArtworkService::retryFailed);
    QObject::connect(&hub, &Spool::SourceHub::catalogueRead, artworkService.get(), &Spool::ArtworkService::retryFailed);
    QObject::connect(
        &hub, &Spool::SourceHub::sourceRanksChanged, artworkService.get(), &Spool::ArtworkService::retryFailed);
    QObject::connect(&providers, &Spool::ProviderRegistry::offlineChanged, artworkService.get(),
        [&] { artworkService->setOffline(providers.offline()); });
    artworkService->setNetworkProfileLookup(
        [&providers](const QUrl& origin) { return providers.playbackNetworkProfile({}, origin); });
    Spool::TrickplayService trickplay(hub.artwork(), &tlsTrust);
    Spool::TrickplayService remoteTrickplay(hub.artwork(), &tlsTrust);

    auto player = std::make_unique<Spool::PlayerController>(
        &window, hub.playback(), &tlsTrust, Spool::bundledFontsPath(appRootPath));
    player->setTrickplayService(&trickplay);
    const auto updateBackgroundNetwork = [player = player.get(), art = artworkService.get(), &remoteTrickplay, &hub] {
        player->setBackgroundNetwork(art->fetching() || remoteTrickplay.fetching());
        hub.setPicturesLoading(art->fetching() || remoteTrickplay.fetching());
    };
    QObject::connect(
        artworkService.get(), &Spool::ArtworkService::fetchingChanged, player.get(), updateBackgroundNetwork);
    QObject::connect(
        &remoteTrickplay, &Spool::TrickplayService::fetchingChanged, player.get(), updateBackgroundNetwork);
    updateBackgroundNetwork();
    player->setDemuxerBudget(memoryBudget.demuxerCache);
    Spool::ScreenSaverInhibitor screenSaverInhibitor;
    const auto updateScreenSaver = [&screenSaverInhibitor, player = player.get()] {
        bool active = player && player->sessionActive();
#if defined(SPOOL_APPLE_MOBILE)
        active = active && player->mediaKind() != QStringLiteral("audio");
#endif
        screenSaverInhibitor.setInhibited(Spool::screenSaverShouldBeInhibited(active, player && player->paused()));
    };
    QObject::connect(player.get(), &Spool::PlayerController::playbackStateChanged, &app, updateScreenSaver);
    QObject::connect(player.get(), &Spool::PlayerController::sessionActiveChanged, &app, updateScreenSaver);
#if !defined(SPOOL_WEBOS) && !defined(SPOOL_ANDROID) && !defined(SPOOL_APPLE_MOBILE)
    std::unique_ptr<QObject> downloadSleep;
    QTimer checkPower;
    checkPower.setInterval(5000);
    const auto updateDownloadSleep = [&] {
        const auto last = downloads.lastTransferProgressMs();
        if (last < 0) {
            checkPower.stop();
            downloadSleep.reset();
            return;
        }
        // Progress notifications are frequent. Read power only at the
        // start and on the timer, including when bytes stop arriving.
        if (checkPower.isActive())
            return;
        checkPower.start();
        if (!Spool::inhibitDownloadSleep(last, QDeadlineTimer::current().deadline(), Spool::powerSupply()))
            downloadSleep.reset();
        else if (!downloadSleep)
            downloadSleep = Spool::preventDownloadSleep();
    };
    checkPower.setSingleShot(true);
    QObject::connect(&checkPower, &QTimer::timeout, &checkPower, updateDownloadSleep);
    QObject::connect(&downloads, &Spool::DownloadManager::changed, &checkPower, updateDownloadSleep);
    updateDownloadSleep();

    const auto updateApplicationIcon
        = [&app, &window, player = player.get(), &defaultApplicationIcon, &playerApplicationIcon] {
              const QIcon& icon = player->sessionActive() ? playerApplicationIcon : defaultApplicationIcon;
              app.setWindowIcon(icon);
              window.setIcon(icon);
          };
    QObject::connect(player.get(), &Spool::PlayerController::sessionActiveChanged, &app, updateApplicationIcon);
    updateApplicationIcon();
#endif
    auto controller = std::make_unique<Spool::AppController>(&database, &hub, artworkService.get(), player.get());
    for (auto *service : { &trickplay, &remoteTrickplay })
        QObject::connect(controller.get(), &Spool::AppController::releasePreviewMemory, service,
            &Spool::TrickplayService::releaseMemory);
    appController = controller.get();
    QObject::connect(controller.get(), &Spool::AppController::woke, &caches, &Spool::Http::ConnectionCaches::reset);
    if (!databaseInitError.isEmpty())
        controller->setStartupError(databaseInitError);
    controller->attachDownloads(&downloads);
    QObject::connect(&downloads, &Spool::DownloadManager::downloadStateRead, &offlineLibrary,
        &Spool::LocalProvider::setDownloadState);
    // The support report's provider sections, read when the viewer opens the
    // export; cleared before the registry, store and settings go away.
    Spool::Diagnostics::Report::setSection(QStringLiteral("providers"), [&providers, &store] {
        return Spool::Diagnostics::Report::providers(
            providers.modules(), providers.accounts(), store.installedProviders());
    });
    Spool::Diagnostics::Report::setSection(QStringLiteral("updates"), [&store, settings = controller->settings()] {
        return Spool::Diagnostics::Report::updates(
            settings->value(QStringLiteral("providers/updates")).toString(), int(store.updates().size()));
    });
    Spool::Diagnostics::Report::setSection(QStringLiteral("accountIssues"),
        [&providers] { return Spool::Diagnostics::Report::accountIssues(providers.accounts()); });
    const auto clearReportSections = qScopeGuard([] { Spool::Diagnostics::Report::clearSections(); });
    QObject::connect(&providers, &Spool::ProviderRegistry::accountsChanged, controller.get(),
        [&providers, offlineAccountId, history = controller->watchHistory()] {
            if (!providers.restored())
                return;
            // Downloads are a built-in account outside the registry.
            QSet<QString> retained = providers.keptAccountIds();
            retained.insert(offlineAccountId);
            QSet<QString> visible { offlineAccountId };
            for (const auto& account : providers.accountList()) {
                if (account.enabled && providers.sourceRunning(account.id))
                    visible.insert(account.id);
            }
            history->setAccounts(retained, visible);
        });
    Spool::connectAccountCleanup(providers, *controller->libraries(), tlsTrust, *artworkService,
        *controller->watchHistory(), Spool::persistentDataRoot(),
        Spool::appStorageLocation(QStandardPaths::AppLocalDataLocation));
    QObject::connect(&tlsTrust, &Spool::TlsTrustController::endpointResolved, &providers,
        [&providers](const QString&, bool trusted) {
            if (trusted && providers.restored())
                providers.resume();
        });
    Spool::SettingsSyncController settingsSync(controller->settings(), &database, &providers);
    Spool::RemoteTargetsController remoteTargets(&hub, &providers, controller->group());
    remoteTargets.setTrickplayService(&remoteTrickplay);
    controller->attachRemoteTargets(&remoteTargets);
    controller->attachSettingsSync(&settingsSync);
    controller->settings()->attachSync(&settingsSync);
#if defined(SPOOL_WEBOS)
    const auto updateDownloadsEnabled = [&downloads, settings = controller->settings()] {
        downloads.setEnabled(settings->value(QStringLiteral("downloads/enabled")).toBool());
    };
    QObject::connect(
        controller->settings(), &Spool::SettingsController::settingsValuesChanged, &app, updateDownloadsEnabled);
    updateDownloadsEnabled();
#endif
    // A phone in a pocket sleeps through its retries.
    QObject::connect(&app, &QGuiApplication::applicationStateChanged, &downloads,
        [&downloads, &providers](Qt::ApplicationState state) {
#ifndef SPOOL_WEBOS
            // On webOS, opening Downloads also discovers and relocates USB files.
            if (state == Qt::ApplicationActive)
                downloads.refreshFiles();
#endif
            if (state == Qt::ApplicationActive && !providers.offline())
                downloads.retryWaiting();
            else if (state == Qt::ApplicationHidden || state == Qt::ApplicationSuspended)
                downloads.flush();
            downloads.setBackground(Spool::DownloadManager::mobile()
                && (state == Qt::ApplicationHidden || state == Qt::ApplicationSuspended));
        });
#ifdef Q_OS_MACOS
    constexpr bool monitorsDataCost = true;
#else
    const bool monitorsDataCost = Spool::DownloadManager::mobile();
#endif
    if (monitorsDataCost) {
        const auto updateMobileData = [&downloads, settings = controller->settings()] {
            downloads.setAllowMobileData(settings->value(QStringLiteral("downloads/onMobileData")).toBool());
        };
        QObject::connect(
            controller->settings(), &Spool::SettingsController::settingsValuesChanged, &app, updateMobileData);
        updateMobileData();
    }
    bool meteredPreviews = monitorsDataCost;
    bool previewNetworkOnline = true;
    const auto updateWarming = [&remoteTrickplay, &meteredPreviews, &previewNetworkOnline, player = player.get(),
                                   settings = controller->settings()] {
        const bool playing = player->sessionActive() && !player->paused();
        remoteTrickplay.setWarmingAllowed(previewNetworkOnline && !playing
            && (!meteredPreviews || settings->value(QStringLiteral("downloads/onMobileData")).toBool()));
    };
    QObject::connect(player.get(), &Spool::PlayerController::playbackStateChanged, controller.get(), updateWarming);
    QObject::connect(player.get(), &Spool::PlayerController::sessionActiveChanged, controller.get(), updateWarming);
    const auto updateTrickplayDecoding
        = [&hub, &trickplay, &remoteTrickplay, updateWarming, settings = controller->settings()] {
              const bool accurate = settings->value(QStringLiteral("playback/accurateTrickplay")).toBool();
              const bool enabled = settings->value(QStringLiteral("playback/seekPreviews")).toBool();
              hub.setVideoPreviewsEnabled(enabled);
              trickplay.setEnabled(enabled);
              updateWarming();
              remoteTrickplay.setEnabled(enabled);
              trickplay.setAccurateDecoding(accurate);
              remoteTrickplay.setAccurateDecoding(accurate);
          };
    QObject::connect(
        controller->settings(), &Spool::SettingsController::settingsValuesChanged, &app, updateTrickplayDecoding);
    updateTrickplayDecoding();
    // Apple delivers its first path asynchronously. Give it a short head
    // start alongside local initialization, then assume connected.
    QTimer firstPath;
    firstPath.setSingleShot(true);
    firstPath.start(350);
    if (monitorsDataCost) {
        hub.setMetered(true);
        downloads.setMetered(true);
    }
    std::function<void()> restoreWithPath;
    QObject::connect(&firstPath, &QTimer::timeout, &providers, [&] {
        providers.networkChanged(true);
        if (restoreWithPath)
            std::exchange(restoreWithPath, {})();
    });
    Spool::watchNetworkInUse(&firstPath, [&](bool metered, bool connected) {
        firstPath.stop();
        meteredPreviews = monitorsDataCost && metered;
        if (connected && !previewNetworkOnline)
            remoteTrickplay.networkRestored();
        previewNetworkOnline = connected;
        updateWarming();
        emit caches.reset();
        providers.networkChanged(connected);
        if (connected)
            artworkService->retryFailed();
        if (restoreWithPath)
            std::exchange(restoreWithPath, {})();
        hub.setMetered(metered);
        if (monitorsDataCost) {
            artworkService->setMetered(metered);
            downloads.setMetered(metered);
            if (!providers.offline())
                downloads.retryWaiting();
        }
    });
    if (auto *network = QNetworkInformation::instance())
        QObject::connect(
            network, &QNetworkInformation::transportMediumChanged, &hub, &Spool::SourceHub::networkKindChanged);
    controller->settings()->attachInputLatency(&inputLatencyMonitor);
    const auto updateSync
        = [&] { settingsSync.setForeground(!providers.offline() && app.applicationState() == Qt::ApplicationActive); };
    updateSync();
    QObject::connect(&app, &QGuiApplication::applicationStateChanged, &settingsSync, updateSync);
    QObject::connect(&providers, &Spool::ProviderRegistry::offlineChanged, &settingsSync, updateSync);
    QObject::connect(controller->settings(), &Spool::SettingsController::playbackPreferencesChanged, &hub,
        &Spool::SourceHub::setPlaybackPreferences);
    hub.setPlaybackPreferenceResolver([settings = controller->settings()](const QString& account) {
        const auto get = [&](const char *key) { return settings->effectiveValue(QString::fromLatin1(key), account); };
        return QVariantMap { { QStringLiteral("preferredMaxBitrate"),
                                 get("playback/manualStreamingBitrate").toBool()
                                     ? get("playback/maxStreamingBitrateMbps").toLongLong() * 1000000
                                     : qint64(0) },
            { QStringLiteral("unlimitedLocalNetwork"), get("playback/unlimitedLocalBitrate") },
            { QStringLiteral("preferRemux"), get("playback/preferRemux") },
            { QStringLiteral("preferredMaxHeight"), get("playback/maxStreamingHeight").toInt() } };
    });
    QObject::connect(controller->settings(), &Spool::SettingsController::serverOverridesChanged, &hub,
        &Spool::SourceHub::refreshPlaybackPreferences);
    QObject::connect(
        &providers, &Spool::ProviderRegistry::problem, controller.get(), &Spool::AppController::showAccountProblem);
    player->setLentFiles([&store](const QUrl& url) { return store.takeLentFile(url); });
    QObject::connect(&store, &Spool::ProviderStore::problem, controller.get(), &Spool::AppController::showProblem);
    // The update schedule hears the preference, the foreground and playback;
    // consent for a film's server hears whose player configuration it is.
    const auto updateProviderPolicy = [&store, &providers, settings = controller->settings()] {
        store.setUpdatePolicy(providers.offline() ? QStringLiteral("manual")
                                                  : settings->value(QStringLiteral("providers/updates")).toString());
        providers.setOwnPlayerConfiguration(settings->mpvConfigMode() != QStringLiteral("disabled"));
    };
    QObject::connect(
        controller->settings(), &Spool::SettingsController::settingsValuesChanged, &store, updateProviderPolicy);
    QObject::connect(&providers, &Spool::ProviderRegistry::offlineChanged, &store, updateProviderPolicy);
    updateProviderPolicy();
    store.setForeground(app.applicationState() == Qt::ApplicationActive);
    QObject::connect(&app, &QGuiApplication::applicationStateChanged, &store,
        [&store](Qt::ApplicationState state) { store.setForeground(state == Qt::ApplicationActive); });
    QObject::connect(player.get(), &Spool::PlayerController::sessionActiveChanged, &store,
        [&store, player = player.get()] { store.setPlaybackActive(player->sessionActive()); });
    store.setPlaybackActive(player->sessionActive());
#ifdef Q_OS_TVOS
    QObject::connect(player.get(), &Spool::PlayerController::sessionActiveChanged, &database,
        [&database, player = player.get()] { database.setPlaybackActive(player->sessionActive()); });
#endif
#if defined(SPOOL_ANDROID) || defined(SPOOL_WEBOS)
    const auto updateChecks = [updater = updateController.get(), player = player.get(), &providers] {
        updater->setChecksBlocked(providers.offline() || player->sessionActive());
    };
    updateChecks();
    QObject::connect(&providers, &Spool::ProviderRegistry::offlineChanged, updateController.get(), updateChecks);
    QObject::connect(
        player.get(), &Spool::PlayerController::sessionActiveChanged, updateController.get(), updateChecks);
    QObject::connect(controller->settings(), &Spool::SettingsController::automaticUpdatesChanged,
        updateController.get(), &Spool::UpdateController::setAutomaticUpdatesEnabled);
    QObject::connect(&app, &QGuiApplication::applicationStateChanged, updateController.get(),
        [updater = updateController.get()](Qt::ApplicationState state) {
            if (state == Qt::ApplicationActive)
                updater->checkOnReturn();
        });
#endif
    QObject::connect(controller.get(), &Spool::AppController::clearLogsRequested, &app, [appRootPath]() {
        const std::lock_guard lock(g_logMutex);
        if (g_logFile) {
            fclose(g_logFile);
            g_logFile = nullptr;
        }
        const QString fileName = Spool::appLogFileName();
        for (const QString& directory : Spool::appLogDirectories(appRootPath)) {
            if (directory.isEmpty())
                continue;
            const QString path = QDir(directory).filePath(fileName);
            QFile::remove(path);
            QFile::remove(path + QStringLiteral(".1"));
            QFile::remove(path + QStringLiteral(".2"));
        }
        g_logFile = openAppLogFile(appRootPath);
    });
    auto router = std::make_unique<Spool::RouterController>(QStringLiteral("home"));
    // Subscribe before playback teardown, which can process socket events.
    Spool::LocalCommandServer localCommands(controller.get(), router.get(), &window, &downloads, &hub, &openRequests);
    // A desktop close event arrives while the scene graph is still rendering.
    // Tear down here so the mpv render-context handoff completes immediately;
    // aboutToQuit is too late because the window no longer produces frames.
    QObject::connect(
        &window, &Spool::NativeAppWindow::closeRequested, controller.get(),
        [controller = controller.get()]() {
            logLine("window close requested: stopping controllers");
            controller->shutdown(true);
        },
        Qt::DirectConnection);

    // Shutdown sequence (runs while the event loop and scene graph are still
    // alive, before any of the unique_ptrs below get destructed):
    //   1. Tear mpv down — stops audio/decode threads and frees the render
    //      context. In a window that shows nothing, the renderer keeps the
    //      unloaded core until the scene graph goes with `window`. `app` waits
    //      for the end of every core before it goes.
    //   2. Clear the QQuickView's source so QML items unbind from the
    //      `appController` / `nativeWindow` context properties before those
    //      objects are destroyed. Otherwise the bindings keep evaluating
    //      against null pointers and emit a flood of "Cannot read property
    //      'X' of null" warnings during the unwind.
    QObject::connect(&app, &QCoreApplication::aboutToQuit, &app, [controller = controller.get(), &window]() {
        Spool::Diagnostics::setInstanceState(QStringLiteral("shutting_down"));
        Spool::Diagnostics::Phase shutdownPhase(QStringLiteral("shutdown"), QStringLiteral("aboutToQuit"));
        logLine("aboutToQuit: stopping controllers");
        if (qEnvironmentVariableIntValue("SPOOL_DIAGNOSTICS_SHUTDOWN_HANG_MS") > 0) {
            const int hangMs = qEnvironmentVariableIntValue("SPOOL_DIAGNOSTICS_SHUTDOWN_HANG_MS");
            Spool::Diagnostics::logEvent(QStringLiteral("simulation"), QStringLiteral("shutdown_hang_begin"),
                { { QStringLiteral("durationMs"), hangMs } });
            QThread::msleep(static_cast<unsigned long>(hangMs));
            Spool::Diagnostics::logEvent(QStringLiteral("simulation"), QStringLiteral("shutdown_hang_end"));
        }
        {
            Spool::Diagnostics::Phase phase(QStringLiteral("shutdown"), QStringLiteral("controller_shutdown"));
            controller->shutdown();
        }
        logLine("aboutToQuit: clearing QML source");
        {
            Spool::Diagnostics::Phase phase(QStringLiteral("shutdown"), QStringLiteral("clear_qml_source"));
            window.setSource(QUrl());
        }
        logLine("aboutToQuit: QML source cleared");
    });

#ifdef Q_OS_WIN
    // DirectWrite populates font families lazily, and the first text a bundled
    // font cannot map (the player seek bar's "Ends at" time) makes Qt populate
    // every installed family on the GUI thread. Do that once after the first
    // frame, off the GUI thread. The families are Typography.sans and .subtitle.
    Spool::FontFallbackWarmup fontFallbackWarmup;
    QObject::connect(&fontFallbackWarmup, &Spool::FontFallbackWarmup::finished, &app,
        [](int populated, qint64 elapsedMs, bool interrupted) {
            logLine("fonts: fallback warm-up %s: %d families in %lld ms", interrupted ? "interrupted" : "finished",
                populated, static_cast<long long>(elapsedMs));
        });
    QObject::connect(
        &window, &QQuickWindow::frameSwapped, &fontFallbackWarmup,
        [&fontFallbackWarmup] {
            fontFallbackWarmup.start({ QStringLiteral("PT Root UI VF"), QStringLiteral("Atkinson Hyperlegible") });
        },
        Qt::SingleShotConnection);
    QObject::connect(&app, &QCoreApplication::aboutToQuit, &fontFallbackWarmup, &Spool::FontFallbackWarmup::stop);
#endif
    // Parented to the engine so it outlives every incubator and dies with it.
    window.engine()->setIncubationController(new BoostedIncubationController(window.engine()));
    // Warm all QML in selected provider packages after the first frame. Low-priority,
    // asynchronous compilation retains code only, never live provider screens.
    auto *providerQmlCache = new Spool::ProviderQmlCache(window.engine());
    const auto warmProviderComponents = [providerQmlCache, &providers] {
        QList<QUrl> roots;
        for (const QString& id : providers.moduleIds()) {
            const Spool::ProviderModule *module = providers.module(id);
            if (!module->native)
                roots.append(module->root);
        }
        providerQmlCache->setPackages(roots);
    };
    warmProviderComponents();
    QObject::connect(&providers, &Spool::ProviderRegistry::modulesChanged, providerQmlCache, warmProviderComponents);
    QObject::connect(providerQmlCache, &Spool::ProviderQmlCache::finished, &app,
        [providerQmlCache] { logLine("provider QML: warmed %d components", providerQmlCache->retainedCount()); });
    QObject::connect(
        &window, &QQuickWindow::frameSwapped, providerQmlCache, [providerQmlCache] { providerQmlCache->start(); },
        Qt::SingleShotConnection);
    QObject::connect(controller.get(), &Spool::AppController::aggressiveMemoryPressure, providerQmlCache,
        &Spool::ProviderQmlCache::clear);
    QObject::connect(&app, &QCoreApplication::aboutToQuit, providerQmlCache, &Spool::ProviderQmlCache::clear);
    window.engine()->addImageProvider(QStringLiteral("artwork"), new Spool::ArtworkImageProvider(artworkService.get()));
    window.engine()->addImageProvider(QStringLiteral("trickplay"), new Spool::TrickplayImageProvider(&trickplay));
    window.engine()->addImageProvider(
        QStringLiteral("remote-trickplay"), new Spool::TrickplayImageProvider(&remoteTrickplay));
    window.engine()->addImageProvider(QStringLiteral("mpv-overlay"), window.createOverlayImageProvider());
#if !defined(SPOOL_WEBOS) && !defined(SPOOL_ANDROID)
    window.engine()->addImportPath(appRootPath + QStringLiteral("/qt-qml"));
#endif
    QObject::connect(window.engine(), &QQmlEngine::warnings, &logQmlWarnings);
    QObject::connect(&window, &QQuickView::statusChanged,
        [](QQuickView::Status status) { logLine("view status changed: %d", static_cast<int>(status)); });
    localization->attachToEngine(window.engine());
    controller->settings()->attachLocalization(localization.get());
    // Start provider restoration as soon as the device identity is known,
    // without waiting for the full QML shell to finish loading.
    QObject::connect(controller.get(), &Spool::AppController::deviceIdentityReady, &providers,
        [&providers, &store, &deviceName, &tlsTrust, &firstPath, &restoreWithPath, loc = localization.get()](
            const QString& deviceId) {
            logLine("startup: restoring saved provider accounts");
            providers.setRuntimeEnvironment(
                { { QStringLiteral("id"), deviceId }, { QStringLiteral("name"), deviceName },
                    { QStringLiteral("app"), QStringLiteral("Spool") },
                    { QStringLiteral("version"), QString::fromLatin1(kAppVersion) },
                    { QStringLiteral("platform"), QSysInfo::productType() },
                    { QStringLiteral("locale"), loc->bcp47Locale() } },
                { [&tlsTrust](QNetworkAccessManager *network) {
                     tlsTrust.attachNetworkAccessManager(network, QStringLiteral("Provider"));
                 },
                    [&tlsTrust](QWebSocket *socket, QUrl url) {
                        tlsTrust.attachWebSocket(socket, [url] { return url; }, QStringLiteral("Provider"));
                    },
                    {} });
            const auto restore = [&providers] {
                Spool::Async::runScoped(
                    &providers, providers.restore(), [] { }, [](const std::exception_ptr&) { }, "provider restore");
            };
            if (firstPath.isActive())
                restoreWithPath = restore;
            else
                restore();
            // The first check waits for the launch to settle, so it never
            // competes with the first page for the network.
            store.startUpdateSchedule();
        });
    controller->initialize();
    router->followAccounts(&providers);
    Spool::ApplicationHooks applicationHooks;
    applicationHooks.player = player.get();
    applicationHooks.downloads = &downloads;
    applicationHooks.settings = controller->settings();
    applicationHooks.playQueue = controller->playQueue();
    applicationHooks.artwork = controller->artwork();
    applicationHooks.memoryPressure
        = [controller = controller.get()](const QString& level) { controller->onMemoryPressure(level); };
    applicationHooks.playbackTransition
        = [controller = controller.get()] { return controller->property("playbackTransition").toBool(); };
    applicationHooks.stopPlayback = [controller = controller.get()] { controller->stopPlayback(); };
    applicationHooks.playNext = [controller = controller.get()] { controller->stepLocalPlaybackQueue(1); };
    applicationHooks.playPrevious = [controller = controller.get()] { controller->stepLocalPlaybackQueue(-1); };
    applicationHooks.openUrls = [&openRequests](const QList<QUrl>& urls) { openRequests.add(urls); };
    QObject::connect(controller.get(), &Spool::AppController::playbackTransitionChanged, &applicationHooks,
        &Spool::ApplicationHooks::playbackTransitionChanged);
    QObject::connect(controller.get(), &Spool::AppController::aggressiveMemoryPressure, &applicationHooks,
        &Spool::ApplicationHooks::aggressiveMemoryPressure);
    QObject::connect(controller.get(), &Spool::AppController::diagnosticsReportSaved, &applicationHooks,
        &Spool::ApplicationHooks::diagnosticsReportSaved);
    QObject::connect(&applicationHooks, &Spool::ApplicationHooks::toastRequested, controller.get(),
        &Spool::AppController::showErrorToast);
    QObject::connect(
        &downloads, &Spool::DownloadManager::toastRequested, controller.get(), &Spool::AppController::showToast);
    QObject::connect(&collectionEditing, &Spool::CollectionEditingController::toastRequested, controller.get(),
        &Spool::AppController::showToast);
    Spool::PlatformApplicationServices platformServices(app, window, applicationHooks, *router);
    platformServices.start();
    QQmlPropertyMap *platformInfo = QQmlPropertyMap::create(&app);
    platformInfo->insert(QStringLiteral("isTV"), capabilities.isTV);
    platformInfo->insert(QStringLiteral("isWebOS"), capabilities.isWebOS);
    platformInfo->insert(QStringLiteral("isAndroid"), capabilities.isAndroid);
    platformInfo->insert(QStringLiteral("isMobile"), capabilities.isMobile);
    platformInfo->insert(QStringLiteral("monitorsDataCost"), monitorsDataCost);
#ifdef Q_OS_TVOS
    platformInfo->insert(QStringLiteral("isTVOS"), true);
#else
    platformInfo->insert(QStringLiteral("isTVOS"), false);
#endif
#ifdef TOUCHSCREEN
    platformInfo->insert(QStringLiteral("touchscreen"), !capabilities.isTV);
#else
    platformInfo->insert(QStringLiteral("touchscreen"), false);
#endif
    platformInfo->insert(QStringLiteral("hasSystemFonts"), capabilities.hasSystemFonts);
    platformInfo->insert(QStringLiteral("hasDesktopPointer"), capabilities.hasDesktopPointer);
    platformInfo->insert(QStringLiteral("hasPointer"), capabilities.hasPointer);
    platformInfo->insert(QStringLiteral("deviceName"), capabilities.deviceName);
    platformInfo->insert(QStringLiteral("updateController"), QVariant::fromValue(platformUpdateController));
    // The launch screen's geometry, alongside the context properties the
    // pre-shell frame reads. The shell reaches it through this singleton
    // instead, because that is what reliably resolves from a component the
    // shell loads rather than one the view loads itself.
    platformInfo->insert(QStringLiteral("splashPixelsPerDp"), splashPixelsPerDp());
    platformInfo->insert(QStringLiteral("splashCoreWidthDp"), splashCoreWidthDp());
    platformInfo->insert(
        QStringLiteral("splashCoreWidthFraction"), static_cast<double>(SPOOL_SPLASH_CORE_WIDTH_FRACTION));
    platformInfo->insert(QStringLiteral("splashCoreAspect"), static_cast<double>(SPOOL_SPLASH_CORE_ASPECT));
    platformInfo->insert(QStringLiteral("splashImageUrl"), splashImageUrl(appRootPath));
    qmlRegisterSingletonInstance("Spool", 1, 0, "App", controller.get());
    qmlRegisterSingletonInstance("Spool", 1, 0, "ProviderCapabilities", &providerCapabilities);
    qmlRegisterSingletonInstance("Spool", 1, 0, "Providers", &providers);
    qmlRegisterSingletonInstance("Spool", 1, 0, "Downloads", &downloads);
    qmlRegisterSingletonInstance("Spool", 1, 0, "Sources", &hub);
    qmlRegisterSingletonInstance("Spool", 1, 0, "CollectionEditing", &collectionEditing);
    qmlRegisterSingletonInstance("Spool", 1, 0, "SettingsSync", &settingsSync);
    qmlRegisterSingletonInstance("Spool", 1, 0, "RemoteTargets", &remoteTargets);
    qmlRegisterSingletonInstance("Spool", 1, 0, "Store", &store);
    qmlRegisterSingletonInstance("Spool", 1, 0, "OpenRequests", &openRequests);
    qmlRegisterSingletonInstance("Spool", 1, 0, "Group", controller->group());
    qmlRegisterSingletonInstance("Spool", 1, 0, "Art", artworkService.get());
    qmlRegisterSingletonInstance("Spool", 1, 0, "Browse", controller->browse());
    qmlRegisterSingletonInstance("Spool", 1, 0, "Home", controller->home());
    qmlRegisterSingletonInstance("Spool", 1, 0, "LiveTv", controller->liveTv());
    qmlRegisterSingletonInstance("Spool", 1, 0, "Content", controller->content());
    qmlRegisterSingletonInstance("Spool", 1, 0, "ItemState", controller->itemState());
    qmlRegisterSingletonInstance("Spool", 1, 0, "Search", controller->search());
    qmlRegisterSingletonInstance("Spool", 1, 0, "Libraries", controller->libraries());
    qmlRegisterSingletonInstance("Spool", 1, 0, "TlsTrust", &tlsTrust);
    qmlRegisterSingletonInstance("Spool", 1, 0, "Settings", controller->settings());
    qmlRegisterSingletonInstance("Spool", 1, 0, "Player", controller->player());
    qmlRegisterSingletonInstance("Spool", 1, 0, "PlayQueue", controller->playQueue());
    qmlRegisterSingletonInstance("Spool", 1, 0, "Router", router.get());
    qmlRegisterSingletonInstance("Spool", 1, 0, "NativeWindow", &window);
    qmlRegisterSingletonInstance("Spool", 1, 0, "InputLatency", &inputLatencyMonitor);
    qmlRegisterSingletonInstance("Spool", 1, 0, "SystemPerformance", &systemPerformanceMonitor);
    qmlRegisterSingletonInstance("Spool", 1, 0, "I18n", localization.get());
    qmlRegisterSingletonInstance("Spool", 1, 0, "Platform", platformInfo);
    qmlRegisterSingletonType<Spool::DisplayFormat>(
        "Spool", 1, 0, "Format", [](QQmlEngine *, QJSEngine *) { return new Spool::DisplayFormat; });
    qmlRegisterSingletonType<Spool::ShortcutRegistry>(
        "Spool", 1, 0, "Shortcuts", [](QQmlEngine *, QJSEngine *) { return new Spool::ShortcutRegistry; });
    qmlRegisterSingletonType<Spool::SignIn>(
        "Spool", 1, 0, "SignIn", [](QQmlEngine *, QJSEngine *) { return new Spool::SignIn; });
    qmlRegisterType<Spool::MpvVideoItem>("Spool", 1, 0, "MpvVideoItem");
    qmlRegisterType<Spool::TrickplayPreviewItem>("Spool", 1, 0, "TrickplayPreviewItem");
    qmlRegisterType<Spool::PendingRowGuard>("Spool", 1, 0, "PendingRowGuard");
    Spool::ReaderView::install();
    qmlRegisterType<Spool::TouchSpeed>("Spool", 1, 0, "TouchSpeed");
    // Give completed identity/credential reads a chance to start provider HTTP
    // work before compiling the full shell. Never wait on network or user input.
    QCoreApplication::processEvents(QEventLoop::ExcludeUserInputEvents, QDeadlineTimer(5));

    QObject::connect(
        &app, &QCoreApplication::aboutToQuit, router.get(), [router = router.get()] { router->markCleanShutdown(); });

#if defined(SPOOL_ANDROID)
    // Hand the launch screen over on the first frame Qt swaps. Register before
    // QML loads and prepareForUiSurface() shows the window so the matching Qt
    // splash takes over on that frame.
    QObject::connect(
        &window, &QQuickWindow::frameSwapped, &app, [] { QNativeInterface::QAndroidApplication::hideSplashScreen(); },
        Qt::SingleShotConnection);
#endif
    logLine("startup: loading QML shell at %lld ms", static_cast<long long>(startupTimer.elapsed()));
    {
        Spool::Diagnostics::Phase phase(QStringLiteral("startup"), QStringLiteral("load_qml"));
        // Load through the module registry so AOT QML units are used and
        // constrained devices do not retain compiler buffers.
        window.loadFromModule("Spool", "Main");
    }
    if (window.status() == QQuickView::Error) {
        logQmlWarnings(window.errors());
        return 1;
    }
#if defined(SPOOL_ANDROID)
    if (!window.prepareForUiSurface()) {
        logLine("failed to initialize the native UI surface");
        return 1;
    }
#endif
    logLine("startup: QML source loaded in %lld ms", static_cast<long long>(startupTimer.elapsed()));

    // What the launch screen actually resolved. QML's own console does not
    // reach logcat on Android, and this is precisely the platform where the
    // mark has to agree with a frame the system drew, so read it back here.
    QObject::connect(
        &window, &QQuickWindow::frameSwapped, &app,
        [&window] {
            QObject *root = window.rootObject();
            if (!root) {
                logLine("splash: no root object when reading back");
                return;
            }
            QObject *splash = root->findChild<QObject *>(QStringLiteral("startupSplashCore"));
            if (!splash) {
                logLine("splash: launch screen item absent from a tree of %lld objects",
                    static_cast<long long>(root->findChildren<QObject *>().size()));
                return;
            }
            logLine("splash: coreWidth=%.1f pixelsPerDp=%.3f coreWidthDp=%.1f fraction=%.4f viewport=%.0fx%.0f",
                splash->property("coreWidth").toDouble(), splash->property("pixelsPerDp").toDouble(),
                splash->property("coreWidthDp").toDouble(), splash->property("coreWidthFraction").toDouble(),
                splash->property("width").toDouble(), splash->property("height").toDouble());
        },
        static_cast<Qt::ConnectionType>(Qt::QueuedConnection | Qt::SingleShotConnection));

    // Inert unless SPOOL_BENCH names a script. When it does, the app comes up
    // as it always does and is then walked through a set of route switches
    // with what each one cost written out, so page-switch cost is a number in
    // CI rather than an impression.
    Spool::RenderBenchmarkHooks benchmarkHooks;
    // Sorted: module ids come from a hash, and two runs of one build must
    // report the same runtime to be comparable.
    QStringList benchmarkProviders = providers.moduleIds();
    benchmarkProviders.sort();
    benchmarkHooks.providerId = benchmarkProviders.join(QLatin1Char(','));
    benchmarkHooks.providerRuntime = QStringLiteral("js");
    benchmarkHooks.libraries = controller->libraries();
    benchmarkHooks.openLibrary = [controller = controller.get()](int index) { controller->openLibrary(index); };
    benchmarkHooks.outstandingArtworkRequests
        = [artwork = artworkService.get()] { return artwork->outstandingRequests(); };
    benchmarkHooks.artworkDecodeTotals = [artwork = artworkService.get()] {
        const auto totals = artwork->decodeTotals();
        return QVariantMap { { QStringLiteral("decodeMsTotal"), static_cast<double>(totals.decodeNs) / 1000000.0 },
            { QStringLiteral("decodedPixelsTotal"), static_cast<double>(totals.pixels) },
            { QStringLiteral("decodedImagesTotal"), totals.images } };
    };
    benchmarkHooks.forceColdCaches
        = [controller = controller.get()] { controller->onMemoryPressure(QStringLiteral("critical")); };
    benchmarkHooks.setSearchQuery
        = [controller = controller.get()](const QString& query) { controller->search()->search(query); };
    benchmarkHooks.cardsDataReady = [controller = controller.get()] {
        return !controller->home()->loading() && controller->home()->latestLibraryRows().size() >= 2
            && controller->home()->resumeItems()->rowCount() > 0 && controller->browse()->items()->rowCount() >= 300
            && !controller->browse()->loadingMore() && !controller->search()->busy()
            && controller->search()->resultCount() > 0;
    };
    if (auto *benchmark = Spool::RenderBenchmark::createIfRequested(
            std::move(benchmarkHooks), router.get(), &inputLatencyMonitor, &window, &app)) {
        // The shell picks its first route once accounts are restored; a walk
        // that starts before then races that choice.
        const auto started = std::make_shared<bool>(false);
        const auto begin = [benchmark, started, controller = controller.get(), &providers] {
            if (*started || !controller->initialized() || !providers.restored())
                return;
            *started = true;
            benchmark->start();
        };
        QObject::connect(controller.get(), &Spool::AppController::initializedChanged, benchmark, begin);
        QObject::connect(&providers, &Spool::ProviderRegistry::restoredChanged, benchmark, begin, Qt::QueuedConnection);
        begin();
    }

    if (launchTest) {
        QObject::connect(
            &window, &QQuickWindow::frameSwapped, &app,
            [&app, &window, &databaseInitFailed, appController, cachePath, launchTestNonce] {
                // frameSwapped may be emitted by the render thread. Return to
                // the GUI thread before inspecting QML or beginning shutdown.
                QMetaObject::invokeMethod(
                    &app,
                    [&app, &window, &databaseInitFailed, appController, cachePath, launchTestNonce] {
                        if (databaseInitFailed || (appController && !appController->startupError().isEmpty())) {
                            writeLaunchTestMarker(cachePath, launchTestNonce, "database_failed", false);
                            Spool::Diagnostics::setInstanceState(QStringLiteral("launch_test_database_failed"));
                            app.exit(1);
                            return;
                        }
                        QObject *rootObject = window.rootObject();
                        QObject *contentLayer = rootObject
                            ? rootObject->findChild<QObject *>(QStringLiteral("shellContentLayer"))
                            : nullptr;
                        QObject *navBar = rootObject
                            ? rootObject->findChild<QObject *>(QStringLiteral("shellNavigationBar"))
                            : nullptr;
                        QObject *routeStack = rootObject
                            ? rootObject->findChild<QObject *>(QStringLiteral("shellRouteStack"))
                            : nullptr;
                        const double contentHeight = contentLayer ? contentLayer->property("height").toDouble() : 0.0;
                        const double contentWidth = contentLayer ? contentLayer->property("width").toDouble() : 0.0;
                        const double navHeight = navBar ? navBar->property("height").toDouble() : 0.0;
                        const double navY = navBar ? navBar->property("y").toDouble() : 0.0;
                        const double routeHeight = routeStack ? routeStack->property("height").toDouble() : 0.0;
                        const double routeWidth = routeStack ? routeStack->property("width").toDouble() : 0.0;
                        const double routeY = routeStack ? routeStack->property("y").toDouble() : 0.0;
                        const bool navAtTop = navY <= 1.0 && routeY + 1.0 >= navHeight;
                        const bool navAtBottom = routeY <= 1.0 && navY + 1.0 >= routeHeight;
                        const bool shellGeometryValid = contentWidth > 0.0 && contentHeight > 0.0 && navHeight >= 0.0
                            && navHeight < contentHeight && routeWidth + 1.0 >= contentWidth && routeHeight > 0.0
                            && routeHeight + navHeight + 1.0 >= contentHeight && routeY >= 0.0 && navY >= 0.0
                            && routeY + routeHeight <= contentHeight + 1.0 && navY + navHeight <= contentHeight + 1.0
                            && (navAtTop || navAtBottom);
                        if (!shellGeometryValid) {
                            writeLaunchTestMarker(cachePath, launchTestNonce, "invalid_shell", false);
                            logLine("launch test: invalid shell geometry content=%.1fx%.1f nav=%.1f@%.1f "
                                    "route=%.1fx%.1f@%.1f",
                                contentWidth, contentHeight, navHeight, navY, routeWidth, routeHeight, routeY);
                            Spool::Diagnostics::setInstanceState(QStringLiteral("launch_test_invalid_shell"));
                            app.exit(1);
                            return;
                        }
#if !defined(SPOOL_WEBOS) && !defined(SPOOL_ANDROID) && !defined(SPOOL_APPLE_MOBILE)
                        if (!checkDesktopQml(window.engine())) {
                            writeLaunchTestMarker(cachePath, launchTestNonce, "qml_failed", false);
                            app.exit(1);
                            return;
                        }
#endif
                        writeLaunchTestMarker(cachePath, launchTestNonce, "rendered", true);
                        logLine("launch test: application UI rendered");
                        Spool::Diagnostics::setInstanceState(QStringLiteral("launch_test_rendered"));
                        app.exit(0);
                    },
                    Qt::QueuedConnection);
            },
            directSingleShot);
        QTimer::singleShot(30'000, &app, [&app, cachePath, launchTestNonce] {
            writeLaunchTestMarker(cachePath, launchTestNonce, "timeout", false);
            logLine("launch test: application UI did not render within 30 seconds");
            app.exit(1);
        });
        window.requestUpdate();
    }
    if (!autoplayItemId.isEmpty()) {
        QObject::connect(controller.get(), &Spool::AppController::initializedChanged, controller.get(),
            [autoplayItemId, c = controller.get()]() {
                if (c->initialized()) {
                    logLine("startup: autoplay requested for item %s", qPrintable(autoplayItemId));
                    QTimer::singleShot(300, c, [autoplayItemId, c]() { c->playLocalItemId(autoplayItemId); });
                }
            });
    }

    QTimer::singleShot(1000, router.get(), [router = router.get(), &databaseInitFailed, appController] {
        if (!databaseInitFailed && (!appController || appController->startupError().isEmpty()))
            router->beginSession(false);
    });
    // Caches earlier releases kept go once the window is up (at once on a
    // nearly full volume, above).
    QTimer::singleShot(15'000, &app, [cachePath] {
        QThreadPool::globalInstance()->start([cachePath] {
            pruneStaleQmlCaches(cachePath);
            Spool::StorageSpace::removeRetiredCaches(cachePath);
        });
    });
    const bool controlDisabled = app.arguments().contains(QStringLiteral("--no-local-control"));
    if (automationPort >= 0 && controlDisabled) {
        std::fprintf(stderr, "--automation-port conflicts with --no-local-control\n");
        return 1;
    }
#if defined(SPOOL_WEBOS) || defined(SPOOL_ANDROID) || defined(SPOOL_APPLE_MOBILE)
    const bool startLocalControl = automationPort >= 0;
#else
    const bool startLocalControl = !controlDisabled;
#endif
    if (startLocalControl) {
        QString error;
        const QString instance = optionValue(app.arguments(), QStringLiteral("--instance"), "SPOOL_AUTOMATION_INSTANCE",
            qEnvironmentVariable("SPOOL_INSTANCE"));
        const bool started = automationPort >= 0 ? localCommands.startTcp(instance, quint16(automationPort), &error)
                                                 : localCommands.start(instance, &error);
        if (!started) {
            logLine("local control unavailable: %s", qPrintable(error));
            // An explicitly named launch must not silently target a different instance.
            if (!instance.isEmpty() || automationPort >= 0)
                return 1;
        }
    }

    QTimer::singleShot(0, &window, [&startupTimer]() {
        logLine("startup: first event-loop turn at %lld ms", static_cast<long long>(startupTimer.elapsed()));
        Spool::Diagnostics::setInstanceState(QStringLiteral("running"));
    });

    logLine("startup: entering event loop at %lld ms", static_cast<long long>(startupTimer.elapsed()));
    const int exitCode = app.exec();
    const bool failedAtStartup = databaseInitFailed || (appController && !appController->startupError().isEmpty());
    logLine("app.exec returned: %d", exitCode);
    Spool::Diagnostics::setInstanceState(
        QStringLiteral("app_exec_returned"), { { QStringLiteral("exitCode"), exitCode } });
    Spool::Diagnostics::shutdown();
    result = failedAtStartup ? 1 : exitCode;
    return result;
}
