#include "Diagnostics.h"

#include "../media/MediaTypes.h"
#include "../platform/PlatformPaths.h"

#include <QAbstractEventDispatcher>
#include <QCoreApplication>
#include <QDateTime>
#include <QDir>
#include <QElapsedTimer>
#include <QFile>
#include <QFileInfo>
#include <QHash>
#include <QJsonArray>
#include <QJsonDocument>
#include <QLoggingCategory>
#include <QMap>
#include <QMutex>
#include <QProcess>
#include <QRegularExpression>
#include <QSaveFile>
#include <QStandardPaths>
#include <QSysInfo>
#include <QTextStream>
#include <QThread>
#include <QTimer>

#include <algorithm>
#include <atomic>
#include <chrono>
#include <functional>
#include <initializer_list>
#include <memory>
#include <thread>

#ifdef Q_OS_UNIX
#include <signal.h>
#include <sys/types.h>
#include <unistd.h>
#endif

namespace Spool::Diagnostics {

namespace {

#ifdef SPOOL_DIAGNOSTICS
    constexpr bool kDiagnosticsEnabled = true;
#else
    constexpr bool kDiagnosticsEnabled = false;
#endif

#ifdef SPOOL_DIAGNOSTICS_STACKDUMP
    constexpr bool kStackDumpEnabled = true;
#else
    constexpr bool kStackDumpEnabled = false;
#endif

#ifdef SPOOL_DIAGNOSTICS_ABORT_ON_HANG
    constexpr bool kAbortOnHang = true;
#else
    constexpr bool kAbortOnHang = false;
#endif

    constexpr qint64 kGuiWarnMs = 4000;
    constexpr qint64 kShutdownWarnMs = 6000;
    bool diagnosticsEnabled()
    {
        return kDiagnosticsEnabled && qEnvironmentVariableIntValue("SPOOL_DIAGNOSTICS") == 1;
    }

    bool personalDataKey(const QString& key)
    {
        const QString normalized = key.toLower().remove(QLatin1Char('_')).remove(QLatin1Char('-'));
        return normalized.contains(QStringLiteral("title")) || normalized.contains(QStringLiteral("name"))
            || normalized.contains(QStringLiteral("url")) || normalized.contains(QStringLiteral("address"))
            || normalized.contains(QStringLiteral("userid")) || normalized.contains(QStringLiteral("itemid"))
            || normalized.contains(QStringLiteral("profileid")) || normalized.contains(QStringLiteral("cachekey"))
            || normalized.contains(QStringLiteral("response")) || normalized.contains(QStringLiteral("header"))
            || normalized.contains(QStringLiteral("path")) || normalized.contains(QStringLiteral("query"))
            || normalized.contains(QStringLiteral("configuration")) || normalized.contains(QStringLiteral("payload"))
            || normalized == QStringLiteral("body") || normalized == QStringLiteral("cmdline");
    }

    QJsonValue sanitizedValue(const QString& key, const QJsonValue& value)
    {
        if (value.isString() && isDiagnosticErrorCode(key, value.toString()))
            return value;
        if (isDiagnosticCredentialKey(key))
            return QStringLiteral("<redacted:credential>");
        if (key.compare(QLatin1String("error"), Qt::CaseInsensitive) == 0 && value.isString())
            return QStringLiteral("<redacted:error>");
        if (personalDataKey(key))
            return QStringLiteral("<redacted:personal>");
        if (value.isString())
            return sanitizedLogMessage(value.toString(), false);
        if (value.isArray()) {
            QJsonArray result;
            for (const QJsonValue& child : value.toArray())
                result.append(sanitizedValue({}, child));
            return result;
        }
        if (value.isObject()) {
            QJsonObject result;
            const QJsonObject object = value.toObject();
            for (auto it = object.begin(); it != object.end(); ++it)
                result.insert(it.key(), sanitizedValue(it.key(), it.value()));
            return result;
        }
        return value;
    }

    struct State {
        QString appId;
        QString root;
        QString instanceId;
        QElapsedTimer uptime;
        QMutex mutex;
        std::atomic<qint64> guiHeartbeatMs { 0 };
        std::atomic_bool shuttingDown { false };
        std::atomic<qint64> shutdownStartedMs { 0 };
        std::atomic_bool watchdogRunning { false };
        std::thread watchdogThread;
    };

    State& state()
    {
        static State s;
        return s;
    }

    qint64 nowMs()
    {
        return QDateTime::currentMSecsSinceEpoch();
    }

    // Started during static initialisation, so the support report's uptime
    // does not depend on the SPOOL_DIAGNOSTICS opt-in.
    QElapsedTimer startedClock()
    {
        QElapsedTimer clock;
        clock.start();
        return clock;
    }
    const QElapsedTimer processClock = startedClock();

    qint64 processMs()
    {
        return processClock.elapsed();
    }

    struct ReportState {
        QMutex mutex;
        Report::Tally categories { Report::kMaxErrorCategories };
        Report::Tally providerErrors { Report::kMaxProviderErrors };
        QHash<QString, std::function<QJsonValue()>> sections;
    };

    ReportState& reportState()
    {
        static ReportState s;
        return s;
    }

    bool lowerOrDigit(QChar ch)
    {
        return (ch >= QLatin1Char('a') && ch <= QLatin1Char('z')) || (ch >= QLatin1Char('0') && ch <= QLatin1Char('9'));
    }

    // An installed package id (a-z, digits, single dots or hyphens between
    // them), bounded; anything else is not a provider id.
    QString safeProviderId(const QString& id)
    {
        if (id.isEmpty() || id.size() > 128 || id.front() < QLatin1Char('a') || id.front() > QLatin1Char('z'))
            return QStringLiteral("unknown");
        QChar previous;
        for (const QChar ch : id) {
            const bool separator = ch == QLatin1Char('.') || ch == QLatin1Char('-');
            if (!lowerOrDigit(ch) && !(separator && lowerOrDigit(previous)))
                return QStringLiteral("unknown");
            previous = ch;
        }
        return lowerOrDigit(previous) ? id : QStringLiteral("unknown");
    }

    QString safeVersion(const QString& version)
    {
        static const QRegularExpression pattern(QStringLiteral(
            R"(\A[0-9]{1,9}\.[0-9]{1,9}\.[0-9]{1,9}(?:-[0-9A-Za-z]{1,32}(?:\.[0-9A-Za-z]{1,32}){0,4})?\z)"));
        return version.size() <= 64 && pattern.match(version).hasMatch() ? version : QStringLiteral("unknown");
    }

    QString safeCode(const QString& code, const QString& fallback)
    {
        if (code.size() < 2 || code.size() > 32 || code.front() < QLatin1Char('a') || code.front() > QLatin1Char('z'))
            return fallback;
        int digits = 0;
        for (const QChar ch : code) {
            if (!lowerOrDigit(ch) && ch != QLatin1Char('_'))
                return fallback;
            digits = ch.isDigit() ? digits + 1 : 0;
            if (digits > 3)
                return fallback;
        }
        return code;
    }

    // Outcomes the provider layer reports for a call that was cancelled,
    // superseded or is waiting for the viewer; none is a failure, so neither
    // tally counts it.
    bool notAnError(const QString& code)
    {
        for (const char *outcome : { "cancelled", "action_cancelled", "install_cancelled", "playback_cancelled",
                 "download_cancelled", "source_changed", "source_removed", "runtime_shutdown", "account_locked" }) {
            if (code == QLatin1String(outcome))
                return true;
        }
        return false;
    }

    QString allowed(const QString& value, std::initializer_list<const char *> vocabulary, const char *fallback)
    {
        for (const char *word : vocabulary) {
            if (value == QLatin1String(word))
                return value;
        }
        return QString::fromLatin1(fallback);
    }

    QJsonArray tallyJson(const Report::Tally& tally, const char *keyName, const char *subkeyName, qint64 now)
    {
        QList<Report::Tally::Entry> entries = tally.entries();
        // Most recent first, so the newest problem leads the list.
        std::stable_sort(entries.begin(), entries.end(),
            [](const Report::Tally::Entry& a, const Report::Tally::Entry& b) { return a.sequence > b.sequence; });
        QJsonArray result;
        for (const Report::Tally::Entry& entry : entries) {
            QJsonObject object { { QString::fromLatin1(keyName), entry.key } };
            if (subkeyName)
                object.insert(QString::fromLatin1(subkeyName), entry.subkey);
            object.insert(QStringLiteral("count"), entry.count);
            object.insert(QStringLiteral("lastSecondsAgo"), qMax<qint64>(0, (now - entry.lastMs) / 1000));
            result.append(object);
        }
        return result;
    }

    qint64 uptimeMs()
    {
        auto& s = state();
        return s.uptime.isValid() ? s.uptime.elapsed() : 0;
    }

    QString timestamp()
    {
        return QDateTime::currentDateTimeUtc().toString(Qt::ISODateWithMs);
    }

    void ensureDir(const QString& path)
    {
        QDir().mkpath(path);
    }

    void rotateFile(const QString& path, int keep)
    {
        if (!QFile::exists(path))
            return;
        QFileInfo info(path);
        if (info.size() < 1024 * 1024)
            return;
        for (int i = keep - 1; i >= 1; --i) {
            const QString from = QStringLiteral("%1.%2").arg(path).arg(i);
            const QString to = QStringLiteral("%1.%2").arg(path).arg(i + 1);
            if (QFile::exists(from)) {
                QFile::remove(to);
                QFile::rename(from, to);
            }
        }
        QFile::remove(path + QStringLiteral(".1"));
        QFile::rename(path, path + QStringLiteral(".1"));
    }

    QString jsonPath(const QString& name)
    {
        return state().root + QLatin1Char('/') + name;
    }

    QJsonObject baseObject(const QString& category, const QString& event)
    {
        QJsonObject object;
        object.insert(QStringLiteral("ts"), timestamp());
        object.insert(QStringLiteral("uptimeMs"), uptimeMs());
        object.insert(QStringLiteral("pid"), QCoreApplication::applicationPid());
        object.insert(QStringLiteral("instanceId"), state().instanceId);
        object.insert(QStringLiteral("category"), sanitizedLogMessage(category, false));
        object.insert(QStringLiteral("event"), sanitizedLogMessage(event, false));
        return object;
    }

    void writeJsonFile(const QString& path, const QJsonObject& object)
    {
        QFile file(path);
        if (!file.open(QIODevice::WriteOnly | QIODevice::Truncate))
            return;
        file.write(QJsonDocument(object).toJson(QJsonDocument::Indented));
    }

    QByteArray readSmallFile(const QString& path, qsizetype maxBytes = 128 * 1024)
    {
        QFile file(path);
        if (!file.open(QIODevice::ReadOnly))
            return {};
        return file.read(maxBytes);
    }

    QJsonObject procSnapshotObject(qint64 pid)
    {
        QJsonObject object;
        const QString root = QStringLiteral("/proc/%1").arg(pid);
        object.insert(QStringLiteral("pid"), pid);
        object.insert(
            QStringLiteral("status"), QString::fromLocal8Bit(readSmallFile(root + QStringLiteral("/status"))));
        object.insert(
            QStringLiteral("wchan"), QString::fromLocal8Bit(readSmallFile(root + QStringLiteral("/wchan"))).trimmed());
        object.insert(
            QStringLiteral("stat"), QString::fromLocal8Bit(readSmallFile(root + QStringLiteral("/stat"))).trimmed());
        object.insert(
            QStringLiteral("stack"), QString::fromLocal8Bit(readSmallFile(root + QStringLiteral("/stack"), 64 * 1024)));
        return object;
    }

    QJsonArray findMatchingProcesses()
    {
        QJsonArray processes;
        const QString appId = state().appId;
        const qint64 self = QCoreApplication::applicationPid();
        QDir proc(QStringLiteral("/proc"));
        const auto entries = proc.entryList(QDir::Dirs | QDir::NoDotAndDotDot);
        for (const QString& entry : entries) {
            bool ok = false;
            const qint64 pid = entry.toLongLong(&ok);
            if (!ok || pid == self)
                continue;
            const QString cmdline = QString::fromLocal8Bit(readSmallFile(QStringLiteral("/proc/%1/cmdline").arg(pid)))
                                        .replace(QLatin1Char('\0'), QLatin1Char(' '));
            if (!cmdline.contains(appId) && !cmdline.contains(QStringLiteral("spool")))
                continue;
            processes.append(procSnapshotObject(pid));
        }
        return processes;
    }

    void writeInstance(const QString& stateName, QJsonObject extra)
    {
        if (!diagnosticsEnabled())
            return;
        QJsonObject object;
        object.insert(QStringLiteral("instanceId"), state().instanceId);
        object.insert(QStringLiteral("appId"), state().appId);
        object.insert(QStringLiteral("pid"), QCoreApplication::applicationPid());
        object.insert(QStringLiteral("state"), sanitizedLogMessage(stateName, false));
        object.insert(QStringLiteral("ts"), timestamp());
        object.insert(QStringLiteral("uptimeMs"), uptimeMs());
        object.insert(QStringLiteral("diagnosticsRoot"), QStringLiteral("<redacted:personal>"));
        for (auto it = extra.begin(); it != extra.end(); ++it)
            object.insert(it.key(), sanitizedValue(it.key(), it.value()));
        writeJsonFile(jsonPath(QStringLiteral("current-instance.json")), object);
    }

    void runWatchdog()
    {
        auto& s = state();
        bool guiWarned = false;
        bool shutdownWarned = false;
        while (s.watchdogRunning.load()) {
            std::this_thread::sleep_for(std::chrono::milliseconds(1000));
            const qint64 lastGui = s.guiHeartbeatMs.load();
            const qint64 age = lastGui > 0 ? nowMs() - lastGui : 0;
            if (age > kGuiWarnMs && !guiWarned) {
                guiWarned = true;
                logEvent(QStringLiteral("watchdog"), QStringLiteral("gui_stall"), { { QStringLiteral("ageMs"), age } });
                dumpDiagnostics(QStringLiteral("gui-stall"));
            } else if (age <= kGuiWarnMs) {
                guiWarned = false;
            }

            if (s.shuttingDown.load()) {
                const qint64 shutdownAge = nowMs() - s.shutdownStartedMs.load();
                if (shutdownAge > kShutdownWarnMs && !shutdownWarned) {
                    shutdownWarned = true;
                    logEvent(QStringLiteral("watchdog"), QStringLiteral("shutdown_stall"),
                        { { QStringLiteral("ageMs"), shutdownAge } });
                    dumpDiagnostics(QStringLiteral("shutdown-stall"));
                    if (kAbortOnHang)
                        abort();
                }
            }
        }
    }

    void writePreviousInstanceReport()
    {
        QJsonObject object;
        object.insert(QStringLiteral("ts"), timestamp());
        object.insert(QStringLiteral("pid"), QCoreApplication::applicationPid());
        object.insert(QStringLiteral("processes"), findMatchingProcesses());
        const QByteArray previous = readSmallFile(jsonPath(QStringLiteral("current-instance.json")));
        if (!previous.isEmpty())
            object.insert(QStringLiteral("previousCurrentInstance"),
                sanitizedValue({}, QJsonDocument::fromJson(previous).object()));
        writeJsonFile(jsonPath(QStringLiteral("stale-processes.json")), object);
        logEvent(QStringLiteral("lifecycle"), QStringLiteral("previous_instance_scan"),
            { { QStringLiteral("matches"), object.value(QStringLiteral("processes")).toArray().size() } });
    }

} // namespace

void initialize(const QString& appId, const QString& rootPath)
{
    if (!diagnosticsEnabled())
        return;
    auto& s = state();
    {
        QMutexLocker locker(&s.mutex);
        if (s.uptime.isValid())
            return;
        s.appId = appId;
        s.root = rootPath.isEmpty()
            ? appStorageLocation(QStandardPaths::AppDataLocation) + QStringLiteral("/diagnostics")
            : rootPath;
        if (s.root.isEmpty())
            s.root = QStringLiteral("/tmp/%1-diagnostics").arg(appId);
        ensureDir(s.root);
        ensureDir(s.root + QStringLiteral("/proc"));
        ensureDir(s.root + QStringLiteral("/stackdump"));
        ensureDir(s.root + QStringLiteral("/watchdog"));
        rotateFile(jsonPath(QStringLiteral("lifecycle.jsonl")), 4);
        rotateFile(s.root + QStringLiteral("/watchdog/watchdog.jsonl"), 4);
        s.instanceId = QStringLiteral("%1-%2").arg(QCoreApplication::applicationPid()).arg(nowMs());
        s.uptime.start();
        s.guiHeartbeatMs = nowMs();
    }
    writePreviousInstanceReport();
    setInstanceState(QStringLiteral("starting"));
    logEvent(
        QStringLiteral("lifecycle"), QStringLiteral("diagnostics_started"), { { QStringLiteral("root"), s.root } });
    s.watchdogRunning = true;
    s.watchdogThread = std::thread(runWatchdog);
}

QString supportReportPreview()
{
    return QString::fromUtf8(QJsonDocument(Report::build()).toJson(QJsonDocument::Indented));
}

QString saveSupportReport()
{
#if defined(Q_OS_IOS) && !defined(Q_OS_TVOS)
    QString directory = QDir::tempPath();
#elif defined(Q_OS_ANDROID)
    QString directory = QStandardPaths::writableLocation(QStandardPaths::CacheLocation);
#else
    QString directory = appStorageLocation(QStandardPaths::DocumentsLocation);
#endif
    if (directory.isEmpty())
        directory = appStorageLocation(QStandardPaths::AppDataLocation);
    if (directory.isEmpty() || !QDir().mkpath(directory))
        return {};
    const QString path = QDir(directory).filePath(QStringLiteral("Spool-Diagnostics-%1.json")
            .arg(QDateTime::currentDateTimeUtc().toString(QStringLiteral("yyyyMMdd-hhmmsszzz"))));
    QSaveFile file(path);
    if (!file.open(QIODevice::WriteOnly) || !file.setPermissions(QFileDevice::ReadOwner | QFileDevice::WriteOwner))
        return {};
    const QByteArray report = supportReportPreview().toUtf8();
    if (file.write(report) != report.size() || !file.commit())
        return {};
    return path;
}

void shutdown()
{
    if (!diagnosticsEnabled() || !state().uptime.isValid())
        return;
    setInstanceState(QStringLiteral("exited"));
    logEvent(QStringLiteral("lifecycle"), QStringLiteral("diagnostics_stopping"));
    auto& s = state();
    s.watchdogRunning = false;
    if (s.watchdogThread.joinable())
        s.watchdogThread.join();
}

QString userError(const QString& detail, UserErrorFormatter::Context context)
{
    if (detail.trimmed().isEmpty())
        return {};
    // UI errors always redact URLs, even during an explicit URL-diagnostics session.
    const QString redacted = sanitizedLogMessage(detail, false);
    qInfo().noquote() << "ui message:" << redacted;
    logEvent(QStringLiteral("ui"), QStringLiteral("problem"), { { QStringLiteral("detail"), redacted } });
    const QString category = UserErrorFormatter::familyName(UserErrorFormatter::classify(detail, context));
    if (!notAnError(detail.trimmed())) {
        auto& report = reportState();
        QMutexLocker locker(&report.mutex);
        report.categories.record(category, {}, processMs());
    }
    return UserErrorFormatter::format(detail, context);
}

void logEvent(const QString& category, const QString& event, QJsonObject data)
{
    if (!diagnosticsEnabled() || state().root.isEmpty())
        return;
    QJsonObject object = baseObject(category, event);
    for (auto it = data.begin(); it != data.end(); ++it)
        object.insert(it.key(), sanitizedValue(it.key(), it.value()));
    const QByteArray line = QJsonDocument(object).toJson(QJsonDocument::Compact) + '\n';
    const QString path = category == QStringLiteral("watchdog")
        ? state().root + QStringLiteral("/watchdog/watchdog.jsonl")
        : jsonPath(QStringLiteral("lifecycle.jsonl"));
    QMutexLocker locker(&state().mutex);
    QFile file(path);
    if (file.open(QIODevice::WriteOnly | QIODevice::Append))
        file.write(line);
}

void setInstanceState(const QString& stateName, QJsonObject extra)
{
    if (!diagnosticsEnabled())
        return;
    if (stateName == QStringLiteral("shutting_down")) {
        state().shuttingDown = true;
        state().shutdownStartedMs = nowMs();
    }
    writeInstance(stateName, std::move(extra));
    logEvent(QStringLiteral("lifecycle"), QStringLiteral("instance_state"), { { QStringLiteral("state"), stateName } });
}

void dumpDiagnostics(const QString& reason)
{
    if (!diagnosticsEnabled() || state().root.isEmpty())
        return;
    static const QRegularExpression reasonPattern(QStringLiteral("\\A[a-z][a-z0-9-]{0,63}\\z"));
    const QString safeReason = reasonPattern.match(reason).hasMatch() ? reason : QStringLiteral("manual");
    const QString stamp = QDateTime::currentDateTimeUtc().toString(QStringLiteral("yyyyMMdd-hhmmsszzz"));
    const QString procPath = state().root + QStringLiteral("/proc/%1-%2.json").arg(stamp, safeReason);
    QJsonObject proc;
    proc.insert(QStringLiteral("reason"), safeReason);
    proc.insert(QStringLiteral("self"), procSnapshotObject(QCoreApplication::applicationPid()));
    proc.insert(QStringLiteral("matchingProcesses"), findMatchingProcesses());
    writeJsonFile(procPath, proc);
    writePreviousInstanceReport();
    logEvent(QStringLiteral("watchdog"), QStringLiteral("proc_snapshot"),
        { { QStringLiteral("reason"), safeReason }, { QStringLiteral("path"), procPath } });

    if (kStackDumpEnabled) {
#if defined(Q_OS_UNIX) && QT_CONFIG(process)
        const QString output = state().root + QStringLiteral("/stackdump/%1-%2.gdb.txt").arg(stamp, safeReason);
        QProcess debugger;
        debugger.setProgram(QStringLiteral("gdb"));
        debugger.setArguments({ QStringLiteral("-nx"), QStringLiteral("-batch"), QStringLiteral("-ex"),
            QStringLiteral("set print frame-arguments none"), QStringLiteral("-ex"),
            QStringLiteral("thread apply all bt"), QStringLiteral("-p"),
            QString::number(QCoreApplication::applicationPid()) });
        debugger.setProcessChannelMode(QProcess::MergedChannels);
        debugger.setStandardOutputFile(output);
        if (debugger.startDetached())
            logEvent(QStringLiteral("watchdog"), QStringLiteral("stackdump_requested"));
#endif
    }
}

namespace Report {

    Tally::Tally(int capacity)
        : m_capacity(qMax(1, capacity))
    {
        m_entries.reserve(m_capacity);
    }

    void Tally::record(const QString& key, const QString& subkey, qint64 nowMs)
    {
        const quint64 sequence = ++m_sequence;
        for (Entry& entry : m_entries) {
            if (entry.key == key && entry.subkey == subkey) {
                ++entry.count;
                entry.lastMs = nowMs;
                entry.sequence = sequence;
                return;
            }
        }
        if (m_entries.size() < m_capacity) {
            m_entries.append({ key, subkey, 1, nowMs, sequence });
            return;
        }
        auto oldest = std::min_element(
            m_entries.begin(), m_entries.end(), [](const Entry& a, const Entry& b) { return a.sequence < b.sequence; });
        *oldest = { key, subkey, 1, nowMs, sequence };
    }

    void recordProviderError(const QString& providerId, const QString& code)
    {
        if (notAnError(code.trimmed()))
            return;
        const QString provider = safeProviderId(providerId);
        const QString safe = safeCode(code.trimmed(), QStringLiteral("provider_error"));
        auto& report = reportState();
        QMutexLocker locker(&report.mutex);
        report.providerErrors.record(provider, safe, processMs());
    }

    void setSection(const QString& key, std::function<QJsonValue()> build)
    {
        if (key != QLatin1String("providers") && key != QLatin1String("updates")
            && key != QLatin1String("accountIssues"))
            return;
        auto& report = reportState();
        QMutexLocker locker(&report.mutex);
        report.sections.insert(key, std::move(build));
    }

    void clearSections()
    {
        auto& report = reportState();
        QMutexLocker locker(&report.mutex);
        report.sections.clear();
    }

    QJsonValue providers(const QVariantList& modules, const QVariantList& accounts, const QVariantList& installed)
    {
        QHash<QString, QString> channels;
        for (const QVariant& value : installed) {
            const QVariantMap row = value.toMap();
            channels.insert(
                row.value(QStringLiteral("id")).toString(), row.value(QStringLiteral("provenance")).toString());
        }
        struct Counts {
            int total = 0;
            int running = 0;
            int needsSignIn = 0;
            int failed = 0;
        };
        QHash<QString, Counts> counts;
        for (const QVariant& value : accounts) {
            const QVariantMap row = value.toMap();
            Counts& count = counts[row.value(QStringLiteral("moduleId")).toString()];
            ++count.total;
            const bool signIn = row.value(QStringLiteral("needsSignIn")).toBool();
            count.running += row.value(QStringLiteral("running")).toBool() ? 1 : 0;
            count.needsSignIn += signIn ? 1 : 0;
            // Failed for any reason other than an expired sign-in.
            count.failed
                += !signIn && row.value(QStringLiteral("connectionState")).toString() == QLatin1String("failed") ? 1
                                                                                                                 : 0;
        }
        QList<QJsonObject> rows;
        for (const QVariant& value : modules) {
            const QVariantMap module = value.toMap();
            const QString id = module.value(QStringLiteral("id")).toString();
            const Counts count = counts.value(id);
            rows.append(QJsonObject { { QStringLiteral("id"), safeProviderId(id) },
                { QStringLiteral("version"), safeVersion(module.value(QStringLiteral("version")).toString()) },
                { QStringLiteral("channel"),
                    allowed(channels.value(id), { "native", "bundled", "official", "community", "url", "file" },
                        "unknown") },
                { QStringLiteral("state"),
                    module.value(QStringLiteral("failed")).toBool() ? QStringLiteral("stopped")
                                                                    : QStringLiteral("ok") },
                { QStringLiteral("accounts"),
                    QJsonObject { { QStringLiteral("total"), count.total },
                        { QStringLiteral("running"), count.running },
                        { QStringLiteral("needsSignIn"), count.needsSignIn },
                        { QStringLiteral("failed"), count.failed } } } });
        }
        std::stable_sort(rows.begin(), rows.end(), [](const QJsonObject& a, const QJsonObject& b) {
            return a.value(QStringLiteral("id")).toString() < b.value(QStringLiteral("id")).toString();
        });
        QJsonArray result;
        for (const QJsonObject& row : rows)
            result.append(row);
        return result;
    }

    QJsonValue updates(const QString& policy, int pending)
    {
        // An unset policy is the settings default.
        return QJsonObject {
            { QStringLiteral("policy"),
                policy.isEmpty() ? QStringLiteral("auto") : allowed(policy, { "auto", "ask", "manual" }, "other") },
            { QStringLiteral("pending"), qMax(0, pending) },
        };
    }

    QJsonValue accountIssues(const QVariantList& accounts)
    {
        QMap<QString, QJsonArray> byProvider;
        for (const QVariant& value : accounts) {
            const QVariantMap row = value.toMap();
            const QVariantList issues = row.value(QStringLiteral("issues")).toList();
            if (issues.isEmpty())
                continue;
            QJsonArray& list = byProvider[safeProviderId(row.value(QStringLiteral("moduleId")).toString())];
            for (qsizetype i = 0; i < issues.size() && i < kMaxIssuesPerAccount; ++i) {
                const QVariantMap issue = issues.at(i).toMap();
                list.append(QJsonObject {
                    { QStringLiteral("code"),
                        safeCode(issue.value(QStringLiteral("code")).toString(), QStringLiteral("issue")) },
                    { QStringLiteral("severity"),
                        allowed(issue.value(QStringLiteral("severity")).toString(), { "info", "warning", "error" },
                            "unknown") } });
            }
        }
        QJsonArray result;
        for (auto it = byProvider.cbegin(); it != byProvider.cend(); ++it)
            result.append(
                QJsonObject { { QStringLiteral("provider"), it.key() }, { QStringLiteral("issues"), it.value() } });
        return result;
    }

    QJsonObject build()
    {
        auto& report = reportState();
        const qint64 now = processMs();
        QJsonArray categories;
        QJsonArray providerErrors;
        QHash<QString, std::function<QJsonValue()>> sections;
        {
            QMutexLocker locker(&report.mutex);
            categories = tallyJson(report.categories, "category", nullptr, now);
            providerErrors = tallyJson(report.providerErrors, "provider", "code", now);
            sections = report.sections;
        }
        // Builders read GUI-thread objects, so they run outside the lock.
        const auto section = [&sections](const QString& key, const QJsonValue& empty) {
            const auto build = sections.value(key);
            const QJsonValue value = build ? build() : empty;
            return value.type() == empty.type() ? value : empty;
        };

        QJsonObject object;
        object.insert(QStringLiteral("schemaVersion"), kSchemaVersion);
        object.insert(QStringLiteral("disclosure"),
            QStringLiteral("Contains app and platform versions, architecture, uptime, counts of the kinds of errors "
                           "Spool showed, provider error codes, the ids and versions of installed providers with "
                           "counts and health codes of their accounts, and the provider update setting. Excludes "
                           "account, media, server, network, path, credential, cookie, and header data."));
        object.insert(QStringLiteral("appVersion"), QCoreApplication::applicationVersion());
        object.insert(QStringLiteral("platform"), QSysInfo::productType());
        object.insert(QStringLiteral("platformVersion"), QSysInfo::productVersion());
        object.insert(QStringLiteral("architecture"), QSysInfo::currentCpuArchitecture());
        object.insert(QStringLiteral("qtVersion"), QString::fromLatin1(qVersion()));
        object.insert(QStringLiteral("diagnosticsOptIn"), diagnosticsEnabled());
        object.insert(QStringLiteral("uptimeSeconds"), now / 1000);
        object.insert(QStringLiteral("errorCategories"), categories);
        object.insert(QStringLiteral("providerErrors"), providerErrors);
        object.insert(QStringLiteral("providers"), section(QStringLiteral("providers"), QJsonArray {}));
        object.insert(QStringLiteral("updates"), section(QStringLiteral("updates"), QJsonObject {}));
        object.insert(QStringLiteral("accountIssues"), section(QStringLiteral("accountIssues"), QJsonArray {}));
        return object;
    }

} // namespace Report

EventLoopWatchdog::EventLoopWatchdog(QObject *parent)
    : QObject(parent)
{
    if (!diagnosticsEnabled())
        return;
    state().guiHeartbeatMs = nowMs();
    if (auto *dispatcher = QAbstractEventDispatcher::instance(QThread::currentThread())) {
        connect(dispatcher, &QAbstractEventDispatcher::awake, this, []() { state().guiHeartbeatMs = nowMs(); });
        connect(dispatcher, &QAbstractEventDispatcher::aboutToBlock, this, []() { state().guiHeartbeatMs = nowMs(); });
    }
    auto *timer = new QTimer(this);
    timer->setInterval(500);
    connect(timer, &QTimer::timeout, this, []() { state().guiHeartbeatMs = nowMs(); });
    timer->start();
    logEvent(QStringLiteral("watchdog"), QStringLiteral("event_loop_watchdog_started"));
}

EventLoopWatchdog::~EventLoopWatchdog()
{
    logEvent(QStringLiteral("watchdog"), QStringLiteral("event_loop_watchdog_stopped"));
}

Phase::Phase(QString category, QString name, QJsonObject data)
    : m_category(std::move(category))
    , m_name(std::move(name))
    , m_startedMs(nowMs())
    , m_active(diagnosticsEnabled())
{
    if (m_active) {
        data.insert(QStringLiteral("phase"), m_name);
        logEvent(m_category, QStringLiteral("phase_begin"), data);
    }
}

Phase::~Phase()
{
    if (m_active) {
        const qint64 durationMs = nowMs() - m_startedMs;
        logEvent(m_category, QStringLiteral("phase_end"),
            { { QStringLiteral("phase"), m_name }, { QStringLiteral("durationMs"), durationMs } });
        if (m_category == QLatin1String("startup") || m_category == QLatin1String("shutdown"))
            qInfo().noquote() << QStringLiteral("phase_end: category=%1 phase=%2 duration_ms=%3")
                                     .arg(m_category, m_name)
                                     .arg(durationMs);
    }
}

Task::Task(QString name, QJsonObject data)
    : m_name(std::move(name))
    , m_id(QStringLiteral("task-%1-%2").arg(QCoreApplication::applicationPid()).arg(nowMs()))
    , m_startedMs(nowMs())
    , m_active(diagnosticsEnabled())
{
    if (m_active) {
        data.insert(QStringLiteral("task"), m_name);
        data.insert(QStringLiteral("taskId"), m_id);
        logEvent(QStringLiteral("task"), QStringLiteral("begin"), data);
    }
}

Task::~Task()
{
    if (m_active)
        logEvent(QStringLiteral("task"), QStringLiteral("end"),
            { { QStringLiteral("task"), m_name }, { QStringLiteral("taskId"), m_id },
                { QStringLiteral("durationMs"), nowMs() - m_startedMs } });
}

} // namespace Spool::Diagnostics
