#include "TestMain.h"
#include "TestRequire.h"

#include <QCoreApplication>
#include <QFile>
#include <QJsonArray>
#include <QJsonDocument>
#include <QJsonObject>
#include <QProcess>
#include <QProcessEnvironment>
#include <QRegularExpression>
#include <QTemporaryDir>
#include <QtCore/qtestsupport_core.h>
#include <algorithm>
#include <cerrno>
#include <csignal>
#include <iostream>
#include <vector>
#ifdef Q_OS_WIN
#include <windows.h>
#elif defined(Q_OS_UNIX)
#include <unistd.h>
#endif
using SpoolTests::require;

namespace {
QJsonObject journal(const QString& path)
{
    QFile file(path);
    require(file.open(QIODevice::ReadOnly), "supervisor retains its result journal");
    const auto document = QJsonDocument::fromJson(file.readAll());
    require(document.isObject(), "supervisor journal is valid JSON");
    return document.object();
}
void startSupervisor(QProcess& process, const QString& path, const QStringList& extra = {}, const QString& tree = {})
{
    auto environment = QProcessEnvironment::systemEnvironment();
    environment.remove(QStringLiteral("XDG_DATA_HOME"));
    environment.insert(QStringLiteral("SPOOL_TEST_RESUME"), QStringLiteral("0"));
    environment.insert(QStringLiteral("SPOOL_TEST_RETRY_FAILED"), QStringLiteral("0"));
    environment.remove(QStringLiteral("SPOOL_TEST_RETRY_CRASHES"));
    environment.insert(QStringLiteral("SPOOL_TEST_FIXTURE_TREE"), tree);
    process.setProcessEnvironment(environment);
    QStringList arguments { QStringLiteral("--run-all"), QStringLiteral("--fixture-suite"), QStringLiteral("--results"),
        path };
    if (!extra.contains(QStringLiteral("--workers")))
        arguments.append({ QStringLiteral("--workers"), QStringLiteral("2") });
    arguments.append(extra);
    process.start(QCoreApplication::applicationFilePath(), arguments);
    require(process.waitForStarted(10000), "start same-binary supervisor");
}
// Only fixed fixture metadata is emitted: never forward arbitrary child output
// or dump the journal's binary/path fields into the enclosing selector log.
void diagnoseWait(const QProcess& process, const QString& path, const QStringList& extra)
{
    std::cerr << "supervisor wait failed: pid=" << process.processId() << " state=" << int(process.state())
              << " processError=" << int(process.error()) << " resume=" << extra.contains(QStringLiteral("--resume"))
              << " retry=" << extra.contains(QStringLiteral("--retry-failed")) << '\n';
    QFile file(path);
    if (!file.open(QIODevice::ReadOnly)) {
        std::cerr << "fixture journal unavailable\n";
        return;
    }
    constexpr qint64 maximumJournalBytes = 64 * 1024;
    const QByteArray bytes = file.read(maximumJournalBytes + 1);
    if (bytes.size() > maximumJournalBytes) {
        std::cerr << "fixture journal exceeds diagnostic bound\n";
        return;
    }
    const auto document = QJsonDocument::fromJson(bytes);
    if (!document.isObject()) {
        std::cerr << "fixture journal is not a JSON object\n";
        return;
    }
    const auto rows = document.object().value(QStringLiteral("results")).toObject();
    for (const auto *selector : { "fixture-pass-a", "fixture-fail", "fixture-crash", "fixture-access-violation",
             "fixture-forward-crash", "fixture-exit-three", "fixture-pass-b", "fixture-skip", "fixture-hang-tree" }) {
        const auto row = rows.value(QString::fromLatin1(selector)).toObject();
        if (row.isEmpty())
            continue;
        const QString state = row.value(QStringLiteral("status")).toString();
        const char *knownStatus = "unknown";
        for (const auto *candidate : { "pending", "running", "passed", "failed", "crashed", "skipped", "timed-out",
                 "start-failed", "interrupted" }) {
            if (state == QLatin1StringView(candidate)) {
                knownStatus = candidate;
                break;
            }
        }
        std::cerr << selector << ": " << knownStatus
                  << " startedMs=" << row.value(QStringLiteral("startedMs")).toVariant().toLongLong()
                  << " finishedMs=" << row.value(QStringLiteral("finishedMs")).toVariant().toLongLong()
                  << " attempts=" << row.value(QStringLiteral("attempts")).toArray().size();
        if (row.contains(QStringLiteral("exitCode")))
            std::cerr << " exitCode=" << row.value(QStringLiteral("exitCode")).toInt();
        std::cerr << '\n';
    }
}
int run(const QString& path, const QStringList& extra = {}, const QString& tree = {})
{
    QProcess process;
    startSupervisor(process, path, extra, tree);
    const bool finished = process.waitForFinished(30000);
    if (!finished)
        diagnoseWait(process, path, extra);
    require(finished, "supervisor terminates after failed and crashed selectors");
    require(process.exitStatus() == QProcess::NormalExit, "selector crash must not crash supervisor");
    return process.exitCode();
}
QString status(const QJsonObject& rows, const QString& name)
{
    return rows.value(name).toObject().value(QStringLiteral("status")).toString();
}
template <typename Predicate> bool waitUntil(Predicate predicate, int timeout = 10000)
{
    return QTest::qWaitFor(predicate, timeout);
}
bool alive(qint64 pid)
{
#ifdef Q_OS_WIN
    struct ProcessHandle {
        HANDLE value;
        ~ProcessHandle()
        {
            if (value)
                CloseHandle(value);
        }
    } handle { OpenProcess(SYNCHRONIZE, FALSE, static_cast<DWORD>(pid)) };
    if (!handle.value) {
        require(GetLastError() == ERROR_INVALID_PARAMETER, "inspect descendant OS lifetime");
        return false;
    }
    const DWORD result = WaitForSingleObject(handle.value, 0);
    require(result != WAIT_FAILED, "observe descendant OS termination");
    return result == WAIT_TIMEOUT;
#elif defined(Q_OS_UNIX)
    if (::kill(static_cast<pid_t>(pid), 0) == -1) {
        require(errno == ESRCH || errno == EPERM, "inspect descendant OS lifetime");
        return errno == EPERM;
    }
#ifdef Q_OS_LINUX
    // A killed orphan may await init's reap. A zombie cannot execute or retain
    // resources; don't mistake its remaining PID entry for a live descendant.
    QFile stat(QStringLiteral("/proc/%1/stat").arg(pid));
    if (stat.open(QIODevice::ReadOnly)) {
        const QByteArray bytes = stat.readAll();
        const int commandEnd = bytes.lastIndexOf(')');
        if (commandEnd >= 0 && bytes.mid(commandEnd + 2, 1) == "Z")
            return false;
    }
#endif
    return true;
#else
    return false;
#endif
}
std::vector<qint64> treePids(const QString& root)
{
    std::vector<qint64> pids;
    for (const auto& selector : { "fixture-hang-tree", "fixture-hang-branch", "fixture-hang-leaf" }) {
        const QString path = root + QLatin1Char('.') + QString::fromLatin1(selector);
        qint64 pid = 0;
        require(waitUntil(
                    [&] {
                        QFile file(path);
                        if (!file.open(QIODevice::ReadOnly))
                            return false;
                        bool valid = false;
                        pid = file.readAll().toLongLong(&valid);
                        return valid && pid > 0;
                    },
                    20000),
            "descendant publishes a readable OS PID");
        pids.push_back(pid);
    }
    return pids;
}
void requireTreeStopped(const std::vector<qint64>& pids)
{
    require(waitUntil([&] { return std::none_of(pids.begin(), pids.end(), [](qint64 pid) { return alive(pid); }); }),
        "selector, child and grandchild all terminate, not just the direct QProcess");
}
}

SPOOL_TEST_MAIN("test-supervisor")
{
    QCoreApplication app(argc, argv);
    QTemporaryDir temporary;
    require(temporary.isValid(), "private supervisor regression directory");
    const QString path = temporary.filePath(QStringLiteral("results.json"));
#ifdef Q_OS_UNIX
    int memoryFaultSignal = 0;
#endif
    for (const auto& selector : { "fixture-crash", "fixture-uncaught-exception", "fixture-access-violation",
             "fixture-forward-crash", "fixture-exit-three" }) {
        QProcess process;
        process.start(app.applicationFilePath(),
            { QStringLiteral("--fixture-suite"), QStringLiteral("--child"), QString::fromLatin1(selector) });
        require(process.waitForStarted(10000) && process.waitForFinished(10000),
            "real OS fixture exits promptly without dialogs");
        // Windows stderr is a text stream: lines end in CRLF there.
        const QByteArray crashLog = process.readAllStandardError().replace("\r\n", "\n");
        const bool aborted = QString::fromLatin1(selector) == QStringLiteral("fixture-crash");
        const bool uncaught = QString::fromLatin1(selector) == QStringLiteral("fixture-uncaught-exception");
        if ((aborted || uncaught) && !crashLog.contains("spool-test-crash: "))
            std::cerr << selector << " stderr:\n" << crashLog.left(4096).constData() << '\n';
        if (aborted || uncaught) {
            require(crashLog.contains("spool-test-crash: fatal signal SIGABRT\n")
                    && crashLog.contains("spool-test-crash: backtrace\n"),
                "a crashing selector names its signal and writes its stack to its own log");
        }
        if (uncaught) {
            require(
                crashLog.contains("spool-test-crash: uncaught exception") && crashLog.contains(": fixture_uncaught\n"),
                "an uncaught exception is reported with its message before the process aborts");
#ifndef Q_OS_WIN
            require(crashLog.contains(" SpoolTests::throwUncaughtFixture()+0x"),
                "the uncaught exception's backtrace names the throwing function");
#endif
        }
        const bool normalThree = QString::fromLatin1(selector) == QStringLiteral("fixture-exit-three");
        require(process.exitStatus() == (normalThree ? QProcess::NormalExit : QProcess::CrashExit),
            "abort and access violation are actual OS crashes; ordinary exit 3 is never inferred as crash");
        if (normalThree)
            require(process.exitCode() == 3, "ordinary exit 3 remains its real failure code");
#ifdef Q_OS_WIN
        else
            require(static_cast<unsigned int>(process.exitCode()) == (aborted || uncaught ? 0xC0000025u : 0xC0000005u),
                "Windows retains actual failing NTSTATUS for abort and memory access violation");
#elif defined(Q_OS_UNIX)
        else if (aborted || uncaught) {
            require(process.exitCode() == SIGABRT, "abort retains its actual terminating signal");
        } else if (QString::fromLatin1(selector) == QStringLiteral("fixture-access-violation")) {
            memoryFaultSignal = process.exitCode();
            // Darwin maps a protected mapped page to SIGBUS; Linux uses SIGSEGV.
            require(memoryFaultSignal == SIGSEGV || memoryFaultSignal == SIGBUS,
                "protected memory access is an actual native memory-fault signal");
        } else {
            require(memoryFaultSignal > 0 && process.exitCode() == memoryFaultSignal,
                "forwarded grandchild crash retains the actual observed memory-fault signal");
        }
#endif
    }
    const QString receiptPath = temporary.filePath(QStringLiteral("failure.json"));
    QProcess failure;
    failure.start(app.applicationFilePath(),
        { QStringLiteral("--fixture-suite"), QStringLiteral("--child"), QStringLiteral("fixture-fail"),
            QStringLiteral("--receipt"), receiptPath, QStringLiteral("--nonce"), QStringLiteral("test") });
    require(failure.waitForFinished(10000) && failure.exitStatus() == QProcess::NormalExit
            && failure.exitCode() == EXIT_FAILURE,
        "failed requirement bypasses teardown and retains its exit code");
    const auto receipt = journal(receiptPath);
    require(receipt.value(QStringLiteral("status")) == QStringLiteral("failed")
            && receipt.value(QStringLiteral("exitCode")).toInt() == EXIT_FAILURE
            && receipt.value(QStringLiteral("nonce")) == QStringLiteral("test"),
        "failed requirement writes the runner receipt before exiting");
    require(run(path) == 1, "normal failure and crash aggregate to failure");
    const auto first = journal(path);
    require(run(path, { QStringLiteral("--retry-failed") }) == 2, "retry without resume is rejected");
    require(journal(path) == first, "invalid retry never overwrites the journal or repeats crashed selectors");
    const auto rows = first.value(QStringLiteral("results")).toObject();
    require(rows.size() == 8, "all selectors retain terminal results despite earlier failures");
    require(status(rows, QStringLiteral("fixture-fail")) == QStringLiteral("failed"), "normal failure retained");
    const QString firstFailureLog
        = rows.value(QStringLiteral("fixture-fail")).toObject().value(QStringLiteral("log")).toString();
    QFile firstFailure(firstFailureLog);
    require(firstFailure.open(QIODevice::ReadOnly), "original failing selector retains its diagnostic output");
    const QByteArray firstFailureOutput = firstFailure.readAll();
    firstFailure.close();
    require(firstFailureOutput.trimmed() == QByteArray("spool-test-require: deliberate failure"),
        "original selector diagnostic identifies its deliberate failure");
    require(status(rows, QStringLiteral("fixture-crash")) == QStringLiteral("crashed"), "OS crash retained");
#ifdef Q_OS_WIN
    const QString abortSignal = QStringLiteral("EXCEPTION_NONCONTINUABLE_EXCEPTION");
#else
    const QString abortSignal = QStringLiteral("SIGABRT");
#endif
    require(
        rows.value(QStringLiteral("fixture-crash")).toObject().value(QStringLiteral("signal")).toString() == abortSignal
            && !rows.value(QStringLiteral("fixture-fail")).toObject().contains(QStringLiteral("signal")),
        "a crashed selector's journal row names its terminating signal");
    require(status(rows, QStringLiteral("fixture-access-violation")) == QStringLiteral("crashed"),
        "real memory fault retained");
    require(status(rows, QStringLiteral("fixture-forward-crash")) == QStringLiteral("crashed"),
        "fast nested subprocess crash propagates as an actual selector crash, not ordinary failure");
    require(status(rows, QStringLiteral("fixture-exit-three")) == QStringLiteral("failed"),
        "normal exit 3 is a failure, not crash heuristic");
    require(status(rows, QStringLiteral("fixture-skip")) == QStringLiteral("skipped"), "skip is not a pass");
    require(status(rows, QStringLiteral("fixture-pass-a")) == QStringLiteral("passed")
            && status(rows, QStringLiteral("fixture-pass-b")) == QStringLiteral("passed"),
        "noncrashing selectors continue and pass");
    const auto fixturePaths = [&rows](const QString& name) {
        QFile log(rows.value(name).toObject().value(QStringLiteral("log")).toString());
        require(log.open(QIODevice::ReadOnly), "read fixture directories");
        const auto data = log.readLine().trimmed();
#if defined(Q_OS_LINUX) && !defined(Q_OS_ANDROID) && !defined(SPOOL_WEBOS)
        const QString path = QFile::decodeName(data);
        require(!path.isEmpty() && !QFile::exists(path), "supervisor removed the selector data directory");
#endif
        const QString settings = QString::fromUtf8(log.readLine().trimmed());
        require(!settings.isEmpty() && !QFile::exists(settings), "supervisor removed the selector settings");
        return std::pair { data, settings };
    };
    const auto [firstData, firstSettings] = fixturePaths(QStringLiteral("fixture-pass-a"));
    const auto [secondData, secondSettings] = fixturePaths(QStringLiteral("fixture-pass-b"));
#if defined(Q_OS_LINUX) && !defined(Q_OS_ANDROID) && !defined(SPOOL_WEBOS)
    require(firstData != secondData, "each selector receives its own data directory");
#endif
    require(firstSettings != secondSettings, "each selector receives its own settings file");
    require(first.value(QStringLiteral("peakWorkers")).toInt() == 2, "two workers actually execute concurrently");
    struct Event {
        qint64 time;
        int delta;
    };
    std::vector<Event> events;
    for (const auto& value : rows) {
        const auto row = value.toObject();
        events.push_back({ row.value(QStringLiteral("startedMs")).toVariant().toLongLong(), 1 });
        events.push_back({ row.value(QStringLiteral("finishedMs")).toVariant().toLongLong(), -1 });
    }
    std::sort(events.begin(), events.end(),
        [](const Event& a, const Event& b) { return a.time < b.time || (a.time == b.time && a.delta < b.delta); });
    int concurrent = 0;
    for (const auto& event : events) {
        concurrent += event.delta;
        require(concurrent <= 2, "worker bound holds throughout actual selector lifetimes");
    }
    require(run(path, { QStringLiteral("--resume") }) == 1, "resume cannot turn failed/crashed run green");
    const auto resumed = journal(path).value(QStringLiteral("results")).toObject();
    for (const auto& selector : { "fixture-crash", "fixture-access-violation", "fixture-forward-crash" }) {
        const QString name = QString::fromLatin1(selector);
        const auto crashed = resumed.value(name).toObject();
        require(crashed.value(QStringLiteral("resumeSkipped")).toBool()
                && crashed.value(QStringLiteral("attempts")).toArray().size() == 1
                && status(resumed, name) == QStringLiteral("crashed"),
            "resume skips known crashing selectors without marking them passed or rerunning them");
    }
    require(run(path, { QStringLiteral("--resume"), QStringLiteral("--retry-failed") }) == 1,
        "retry failure still reports aggregate failure");
    const auto retried = journal(path).value(QStringLiteral("results")).toObject();
    require(retried.value(QStringLiteral("fixture-fail")).toObject().value(QStringLiteral("attempts")).toArray().size()
            == 2,
        "explicit retry reruns normal failure");
    const auto failures
        = retried.value(QStringLiteral("fixture-fail")).toObject().value(QStringLiteral("attempts")).toArray();
    const QString originalLog = failures[0].toObject().value(QStringLiteral("log")).toString();
    require(
        originalLog == firstFailureLog && originalLog != failures[1].toObject().value(QStringLiteral("log")).toString(),
        "each retry has its own diagnostic log");
    QFile originalFailure(originalLog);
    require(originalFailure.open(QIODevice::ReadOnly) && originalFailure.readAll() == firstFailureOutput,
        "retry preserves original failure output byte-for-byte as well as its result");
    for (const auto& selector : { "fixture-crash", "fixture-access-violation", "fixture-forward-crash" })
        require(
            retried.value(QString::fromLatin1(selector)).toObject().value(QStringLiteral("attempts")).toArray().size()
                == 1,
            "retry never repeats a known abort, access violation or forwarded crash");
    require(
        retried.value(QStringLiteral("fixture-pass-a")).toObject().value(QStringLiteral("attempts")).toArray().size()
            == 1,
        "resume retains successful selectors without repeating side effects");

    const QString timeoutPath = temporary.filePath(QStringLiteral("timeout.json"));
    const QString timeoutTree = temporary.filePath(QStringLiteral("timeout-tree"));
    const QStringList hang { QStringLiteral("--filter"), QStringLiteral("fixture-hang-tree"),
        QStringLiteral("--workers"), QStringLiteral("1"), QStringLiteral("--timeout-ms"), QStringLiteral("50") };
    require(run(timeoutPath, hang, timeoutTree) == 1, "actual hung process tree times out as failure");
    require(
        status(journal(timeoutPath).value(QStringLiteral("results")).toObject(), QStringLiteral("fixture-hang-tree"))
            == QStringLiteral("timed-out"),
        "timeout is not a fabricated crash or pass");
    requireTreeStopped(treePids(timeoutTree));
    {
        QFile timedOutLog(journal(timeoutPath)
                .value(QStringLiteral("results"))
                .toObject()
                .value(QStringLiteral("fixture-hang-tree"))
                .toObject()
                .value(QStringLiteral("log"))
                .toString());
        require(timedOutLog.open(QIODevice::ReadOnly), "read the timed-out selector's log");
        const QByteArray evidence = timedOutLog.readAll();
        const qsizetype section = evidence.indexOf("spool-test-watchdog: selector timed out; stacks of pid ");
        require(section != -1, "a timed-out selector's log names the watchdog and its stacks");
        // Where a stack tool attached, it did so before the kill: the hung
        // fixture is still in its sleep loop.
        static const QRegularExpression attached(QStringLiteral("spool-test-watchdog: \\S+:\\n"));
        const QString stacks = QString::fromUtf8(evidence.mid(section));
        require(!attached.match(stacks).hasMatch() || stacks.contains(QStringLiteral("sleep")),
            "the watchdog's stacks are the live hung selector's");
    }

    for (const bool retryInterrupted : { false, true }) {
        const QString interruptedPath = temporary.filePath(
            retryInterrupted ? QStringLiteral("retry-interrupted.json") : QStringLiteral("resume-interrupted.json"));
        const QString interruptedTree = interruptedPath + QStringLiteral("-tree");
        QProcess supervisor;
        startSupervisor(supervisor, interruptedPath,
            { QStringLiteral("--filter"), QStringLiteral("fixture-hang-tree"), QStringLiteral("--workers"),
                QStringLiteral("1") },
            interruptedTree);
        const auto pids = treePids(interruptedTree);
        require(std::all_of(pids.begin(), pids.end(), [](qint64 pid) { return alive(pid); }),
            "all three descendant levels are genuinely running before teardown");
        const auto runningRow = journal(interruptedPath)
                                    .value(QStringLiteral("results"))
                                    .toObject()
                                    .value(QStringLiteral("fixture-hang-tree"))
                                    .toObject();
        require(runningRow.value(QStringLiteral("status")).toString() == QStringLiteral("running"),
            "interrupt at a real committed running-journal boundary");
#ifdef Q_OS_WIN
        supervisor.kill(); // Closing the supervisor's last job handles kills descendants.
#else
        supervisor.terminate(); // SIGTERM asks the owning supervisor to reclaim its groups.
#endif
        require(supervisor.waitForFinished(10000), "interrupted supervisor has bounded teardown");
        requireTreeStopped(pids);
        require(status(journal(interruptedPath).value(QStringLiteral("results")).toObject(),
                    QStringLiteral("fixture-hang-tree"))
                == QStringLiteral("running"),
            "interruption never invents an observed selector crash");
        QFile interruptedEvidence(runningRow.value(QStringLiteral("log")).toString());
        require(interruptedEvidence.open(QIODevice::ReadOnly), "read original interrupted selector evidence");
        const QByteArray originalEvidence = interruptedEvidence.readAll();
        require(!originalEvidence.isEmpty(), "interrupted attempt retains real selector output");
        QStringList resumeArguments = hang;
        resumeArguments.append(QStringLiteral("--resume"));
        if (retryInterrupted)
            resumeArguments.append(QStringLiteral("--retry-failed"));
        const QString resumedTree = interruptedTree + QStringLiteral("-resumed");
        require(run(interruptedPath, resumeArguments, resumedTree) == 1,
            "interrupted selector really runs again and cannot fake a pass");
        requireTreeStopped(treePids(resumedTree));
        const auto row = journal(interruptedPath)
                             .value(QStringLiteral("results"))
                             .toObject()
                             .value(QStringLiteral("fixture-hang-tree"))
                             .toObject();
        const auto attempts = row.value(QStringLiteral("attempts")).toArray();
        require(attempts.size() == 2
                && attempts[0].toObject().value(QStringLiteral("status")).toString() == QStringLiteral("interrupted")
                && attempts[1].toObject().value(QStringLiteral("status")).toString() == QStringLiteral("timed-out")
                && !row.value(QStringLiteral("resumeSkipped")).toBool(),
            "interrupted is distinct from known crash and resumable with or without retry");
        require(attempts[0].toObject().value(QStringLiteral("log")) == runningRow.value(QStringLiteral("log"))
                && attempts[0].toObject().value(QStringLiteral("log"))
                    != attempts[1].toObject().value(QStringLiteral("log"))
                && QFile::exists(attempts[0].toObject().value(QStringLiteral("log")).toString())
                && !attempts[0].toObject().contains(QStringLiteral("exitCode")),
            "interrupted attempt preserves original evidence without inventing an exit code");
        require(interruptedEvidence.seek(0) && interruptedEvidence.readAll() == originalEvidence,
            "resume cannot overwrite the original interrupted attempt's output");
    }
    return 0;
}
