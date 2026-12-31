#include "CrashReport.h"
#include "TestMain.h"
#include "TestRequire.h"
#if !defined(SPOOL_DEVICE_JOURNEY_ONLY)
#include "common/DriveTask.h"
#include "common/OpenSslProviderPin.h"
#include "common/TrimHeap.h"
#include "common/WholeCollections.h"
#include <QSqlDatabase>
#include <QThreadPool>
#endif

#include <QCoreApplication>
#include <QDateTime>
#include <QDir>
#include <QElapsedTimer>
#include <QFile>
#include <QFileInfo>
#include <QJsonArray>
#include <QJsonDocument>
#include <QJsonObject>
#include <QLocale>
#include <QLoggingCategory>
#include <QRegularExpression>
#ifndef SPOOL_MOBILE_TEST_BUNDLE
#include <QProcess>
#endif
#include <QSaveFile>
#include <QSettings>
#include <QStandardPaths>
#include <QTemporaryDir>
#include <QThread>
#include <algorithm>
#include <cerrno>
#include <csignal>
#include <cstdlib>
#include <iostream>
#include <map>
#include <memory>
#include <optional>
#include <stdexcept>
#include <string>
#include <string_view>
#include <vector>
#ifdef SPOOL_MOBILE_TEST_BUNDLE
#include "platform/MobileTestFixtures.h"
#endif
#ifdef Q_OS_WIN
#include <windows.h>
#endif
#ifdef Q_OS_UNIX
#include <fcntl.h>
#include <sys/mman.h>
#include <unistd.h>
extern char **environ;
#endif
#ifdef Q_OS_LINUX
#include <sys/prctl.h>
#endif

namespace SpoolTests {
namespace {
    std::map<std::string, Entry>& registry()
    {
        static std::map<std::string, Entry> tests;
        return tests;
    }
} // namespace
bool registerTest(const char *name, Entry entry)
{
    // CMake adds each selector's source; SPOOL_TEST_MAIN registers it here for
    // --list, --child and --run-all without a second hand-maintained name list.
    if (!registry().emplace(name, entry).second)
        std::abort();
    return true;
}
int invoke(const char *name, int argc, char **argv)
{
    const auto selected = registry().find(name);
    return selected == registry().end() ? 2 : selected->second(argc, argv);
}
QString fixturePath(const char *relativePath)
{
#ifdef SPOOL_MOBILE_TEST_BUNDLE
    const QDir root(mobileFixtureRoot());
#else
    const QDir root(QStringLiteral(TEST_SOURCE_DIR));
#endif
    return root.filePath(QString::fromUtf8(relativePath));
}
// External and never inlined so a crash report can name its frame.
[[noreturn]] Q_NEVER_INLINE void throwUncaughtFixture()
{
    throw std::runtime_error("fixture_uncaught");
}
[[noreturn]] void propagateCrash(int exitCode)
{
#ifdef Q_OS_WIN
    TerminateProcess(GetCurrentProcess(), static_cast<UINT>(exitCode));
    std::_Exit(1); // Only reachable if the OS rejected termination.
#else
    std::signal(exitCode, SIG_DFL);
    std::raise(exitCode);
    std::abort();
#endif
}
} // namespace SpoolTests

namespace {
constexpr int skipExitCode = 77;

#ifdef Q_OS_WIN
void abortAsOsCrash(int)
{
    // STATUS_FATAL_APP_EXIT is informational and Qt treats it as a normal exit.
    // STATUS_NONCONTINUABLE_EXCEPTION is an actual failing NTSTATUS instead.
    SpoolTests::propagateCrash(static_cast<int>(0xC0000025u));
}
#endif

// Some desktops export the XDG default itself. Only a custom location
// requests persistent test data (for example, to inspect a failed run).
bool prepareDataHome(std::optional<QTemporaryDir>& home)
{
#if defined(Q_OS_LINUX) && !defined(Q_OS_ANDROID) && !defined(SPOOL_WEBOS)
    const QString configured = qEnvironmentVariable("XDG_DATA_HOME");
    if (configured.isEmpty() || configured == QDir::home().filePath(QStringLiteral(".local/share"))) {
        home.emplace(QDir::temp().filePath(QStringLiteral("spool-test-XXXXXX")));
        if (!home->isValid()) {
            std::cerr << "cannot create selector data directory\n";
            return false;
        }
    }
#endif
    return true;
}

bool useDataHome(std::optional<QTemporaryDir>& home)
{
    return prepareDataHome(home) && (!home || qputenv("XDG_DATA_HOME", QFile::encodeName(home->path())));
}

#ifndef SPOOL_MOBILE_TEST_BUNDLE
#ifdef Q_OS_UNIX
volatile std::sig_atomic_t interruptedSignal = 0;
void interruptSupervisor(int signal)
{
    interruptedSignal = signal;
}
#endif

// The owner outlives QProcess and every descendant, including on early returns.
// Windows assigns the job atomically at CreateProcess, before any child code can
// spawn an unowned grandchild. Unix descendants inherit the selector's session.
class SelectorProcess final : public QProcess {
public:
    SelectorProcess()
    {
        connect(this, &QProcess::started, this, [this] { treePid = processId(); });
#ifdef Q_OS_WIN
        job.value = CreateJobObjectW(nullptr, nullptr);
        if (!job.value)
            return;
        JOBOBJECT_EXTENDED_LIMIT_INFORMATION limits {};
        limits.BasicLimitInformation.LimitFlags = JOB_OBJECT_LIMIT_KILL_ON_JOB_CLOSE;
        if (!SetInformationJobObject(job.value, JobObjectExtendedLimitInformation, &limits, sizeof(limits)))
            return;
        SIZE_T bytes = 0;
        InitializeProcThreadAttributeList(nullptr, 1, 0, &bytes);
        attributes.reset(new unsigned char[bytes]);
        startup.lpAttributeList = reinterpret_cast<LPPROC_THREAD_ATTRIBUTE_LIST>(attributes.get());
        if (!InitializeProcThreadAttributeList(startup.lpAttributeList, 1, 0, &bytes)) {
            startup.lpAttributeList = nullptr;
            return;
        }
        if (!UpdateProcThreadAttribute(startup.lpAttributeList, 0, PROC_THREAD_ATTRIBUTE_JOB_LIST, &job.value,
                sizeof(job.value), nullptr, nullptr))
            return;
        setCreateProcessArgumentsModifier([this](CreateProcessArguments *arguments) {
            startup.StartupInfo = *arguments->startupInfo;
            startup.StartupInfo.cb = sizeof(startup);
            arguments->startupInfo = &startup.StartupInfo;
            arguments->flags |= EXTENDED_STARTUPINFO_PRESENT;
        });
        ready = true;
#elif defined(Q_OS_UNIX)
        setChildProcessModifier([this] {
            if (::setsid() == -1)
                failChildProcessModifier("setsid", errno);
        });
#endif
    }
    ~SelectorProcess() override
    {
        if (!stopTree())
            std::fprintf(stderr, "cannot terminate selector process tree\n");
        if (state() != NotRunning)
            waitForFinished(10000);
#ifdef Q_OS_WIN
        if (startup.lpAttributeList)
            DeleteProcThreadAttributeList(startup.lpAttributeList);
#endif
    }
    // Keep the directory in the parent until the entire process tree is gone,
    // even when a selector crashes or the watchdog has to kill it.
    bool prepareEnvironment()
    {
        if (!prepareDataHome(dataHome) || !settings.isValid())
            return false;
        auto environment = QProcessEnvironment::systemEnvironment();
        if (dataHome)
            environment.insert(QStringLiteral("XDG_DATA_HOME"), dataHome->path());
        environment.insert(QStringLiteral("SPOOL_TEST_SETTINGS_DIR"), settings.path());
        setProcessEnvironment(environment);
        return true;
    }
    bool ownershipReady() const
    {
#ifdef Q_OS_WIN
        return ready;
#else
        return true;
#endif
    }
    bool stopTree()
    {
        if (!treePid)
            return true;
#ifdef Q_OS_WIN
        if (!TerminateJobObject(job.value, 1))
            return false;
#elif defined(Q_OS_UNIX)
        if (::kill(-static_cast<pid_t>(treePid), SIGKILL) == -1 && errno != ESRCH)
            return false;
#else
        kill();
#endif
        treePid = 0;
        return true;
    }

private:
    std::optional<QTemporaryDir> dataHome;
    QTemporaryDir settings;
    qint64 treePid = 0;
#ifdef Q_OS_WIN
    struct JobHandle {
        HANDLE value = nullptr;
        JobHandle() = default;
        JobHandle(const JobHandle&) = delete;
        JobHandle& operator=(const JobHandle&) = delete;
        ~JobHandle()
        {
            if (value)
                CloseHandle(value);
        }
    } job;
    STARTUPINFOEXW startup {};
    std::unique_ptr<unsigned char[]> attributes;
    bool ready = false;
#endif
};

// A selector the watchdog is about to kill leaves every thread's stack in its
// own log, so a hang names the wait it never left instead of ending in silence.
// Each tool is bounded; when none can attach, the log says that instead.
void appendStuckStacks(qint64 pid, const QString& logPath)
{
    struct Tool {
        QString program;
        QStringList arguments;
        QString reportPath;
    };
    const QString id = QString::number(pid);
    std::vector<Tool> tools;
#if defined(Q_OS_MACOS)
    const QString report = logPath + QStringLiteral(".sample.txt");
    tools.push_back({ QStringLiteral("/usr/bin/sample"),
        { id, QStringLiteral("2"), QStringLiteral("-mayDie"), QStringLiteral("-file"), report }, report });
#elif defined(Q_OS_LINUX)
    tools.push_back({ QStringLiteral("gdb"),
        { QStringLiteral("-nx"), QStringLiteral("-batch"), QStringLiteral("-ex"),
            QStringLiteral("set print frame-arguments none"), QStringLiteral("-ex"),
            QStringLiteral("thread apply all bt"), QStringLiteral("-p"), id },
        {} });
    tools.push_back({ QStringLiteral("eu-stack"), { QStringLiteral("-p"), id }, {} });
#endif
    QByteArray section = "\nspool-test-watchdog: selector timed out; stacks of pid " + id.toUtf8() + ":\n";
    for (const Tool& tool : tools) {
        QProcess dumper;
        dumper.setProcessChannelMode(QProcess::MergedChannels);
        dumper.start(tool.program, tool.arguments);
        if (!dumper.waitForStarted(5000)) {
            section += "spool-test-watchdog: " + tool.program.toUtf8() + " unavailable\n";
            continue;
        }
        const bool finished = dumper.waitForFinished(20000);
        if (!finished) {
            dumper.kill();
            dumper.waitForFinished(1000);
        }
        QByteArray output = dumper.readAll();
        if (!tool.reportPath.isEmpty()) {
            QFile reportFile(tool.reportPath);
            if (reportFile.open(QIODevice::ReadOnly))
                output += reportFile.readAll();
            QFile::remove(tool.reportPath);
        }
        const bool dumped = finished && dumper.exitStatus() == QProcess::NormalExit && dumper.exitCode() == 0;
        section += "spool-test-watchdog: " + tool.program.toUtf8()
            + (dumped ? QByteArray(":\n")
                      : (finished ? QByteArray(" failed:\n") : QByteArray(" did not finish in 20 s:\n")))
            + output;
        if (dumped)
            break;
    }
    if (tools.empty())
        section += "spool-test-watchdog: no stack tool on this platform\n";
    QFile log(logPath);
    if (log.open(QIODevice::WriteOnly | QIODevice::Append))
        log.write(section);
}

// These selectors are only available to the runner's own subprocess regression.
// They exercise OS exit/crash semantics rather than mocking QProcess results.
int fixture(const QString& name, int argc, char **argv)
{
#ifdef Q_OS_LINUX
    // The crash selectors crash on purpose. Keep them out of systemd-coredump,
    // which otherwise files each one as a desktop crash report. The supervisor
    // still sees the signal, which is all it asserts.
    if (name == QStringLiteral("fixture-crash") || name == QStringLiteral("fixture-access-violation")
        || name == QStringLiteral("fixture-forward-crash") || name == QStringLiteral("fixture-uncaught-exception"))
        ::prctl(PR_SET_DUMPABLE, 0);
#endif
    if (name == QStringLiteral("fixture-crash"))
        std::abort();
    if (name == QStringLiteral("fixture-uncaught-exception"))
        SpoolTests::throwUncaughtFixture();
    if (name == QStringLiteral("fixture-access-violation")) {
#ifdef Q_OS_WIN
        void *page = VirtualAlloc(nullptr, 4096, MEM_RESERVE | MEM_COMMIT, PAGE_NOACCESS);
        if (!page)
            return 2;
        *static_cast<volatile unsigned char *>(page) = 1;
#else
        std::signal(SIGSEGV, SIG_DFL);
        void *page = ::mmap(nullptr, 4096, PROT_NONE, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
        if (page == MAP_FAILED)
            return 2;
        *static_cast<volatile unsigned char *>(page) = 1;
#endif
        return 2;
    }
    if (name == QStringLiteral("fixture-forward-crash")) {
        QCoreApplication app(argc, argv);
        QProcess child;
        child.start(app.applicationFilePath(),
            { QStringLiteral("--fixture-suite"), QStringLiteral("--child"),
                QStringLiteral("fixture-access-violation") });
        if (!child.waitForStarted(10000) || !child.waitForFinished(10000))
            return 2;
        if (child.exitStatus() == QProcess::CrashExit)
            SpoolTests::propagateCrash(child.exitCode());
        return 1;
    }
    if (name == QStringLiteral("fixture-exit-three"))
        return 3;
    if (name == QStringLiteral("fixture-hang-tree") || name == QStringLiteral("fixture-hang-branch")
        || name == QStringLiteral("fixture-hang-leaf")) {
        if (argc < 2)
            return 2;
        QCoreApplication app(argc, argv);
        const QString root = qEnvironmentVariable("SPOOL_TEST_FIXTURE_TREE");
        if (root.isEmpty())
            return 2;
        std::cout << name.toStdString() << ": deliberate hang\n" << std::flush;
        QSaveFile pidFile(root + QLatin1Char('.') + name);
        if (!pidFile.open(QIODevice::WriteOnly))
            return 2;
        const QByteArray pid = QByteArray::number(QCoreApplication::applicationPid());
        if (pidFile.write(pid) != pid.size() || !pidFile.commit())
            return 2;
        // Starting the child after committing our PID makes the leaf's PID
        // file the readiness signal for all three levels of the tree.
        QProcess child;
        if (name != QStringLiteral("fixture-hang-leaf")) {
            const QString descendant = name == QStringLiteral("fixture-hang-tree")
                ? QStringLiteral("fixture-hang-branch")
                : QStringLiteral("fixture-hang-leaf");
            child.start(app.applicationFilePath(),
                { QStringLiteral("--fixture-suite"), QStringLiteral("--child"), descendant });
            if (!child.waitForStarted(10000))
                return 2;
        }
        for (;;) {
            QThread::msleep(20);
        }
    }
    if (name.startsWith(QStringLiteral("fixture-pass-"))) {
        QCoreApplication app(argc, argv);
        QSettings settings;
        SpoolTests::require(settings.allKeys().isEmpty(), "selector starts with empty settings");
        settings.setValue(QStringLiteral("fixture"), name);
        settings.sync();
        SpoolTests::require(settings.status() == QSettings::NoError && settings.format() == QSettings::IniFormat,
            "selector settings are writable INI files");
        std::cout << qgetenv("XDG_DATA_HOME").constData() << '\n' << settings.fileName().toStdString() << '\n';
    }
    QThread::msleep(120);
    if (name == QStringLiteral("fixture-fail")) {
        // Model a teardown crash if require runs exit handlers.
        std::atexit([] { std::abort(); });
        SpoolTests::require(false, "deliberate failure");
    }
    if (name == QStringLiteral("fixture-skip"))
        return skipExitCode;
    return name == QStringLiteral("fixture-pass-a") || name == QStringLiteral("fixture-pass-b") ? 0 : 2;
}
#endif

bool save(const QString& path, const QJsonObject& state)
{
    QSaveFile file(path);
    if (!file.open(QIODevice::WriteOnly))
        return false;
    file.setPermissions(QFileDevice::ReadOwner | QFileDevice::WriteOwner);
    const auto bytes = QJsonDocument(state).toJson(QJsonDocument::Indented);
    return file.write(bytes) == bytes.size() && file.commit();
}

std::optional<QTemporaryDir> selectorDataHome;
std::optional<QTemporaryDir> selectorSettings;

bool prepareSelector()
{
    if (!useDataHome(selectorDataHome))
        return false;
    // The supervisor owns the directory for a child and its descendants.
    // Standalone selectors and each batch entry own theirs here.
    QString path = qEnvironmentVariable("SPOOL_TEST_SETTINGS_DIR");
    if (path.isEmpty()) {
        selectorSettings.emplace();
        if (!selectorSettings->isValid())
            return false;
        path = selectorSettings->path();
#ifdef Q_OS_WIN
        if (_wputenv_s(L"SPOOL_TEST_SETTINGS_DIR", path.toStdWString().c_str()) != 0)
            return false;
#else
        if (!qputenv("SPOOL_TEST_SETTINGS_DIR", QFile::encodeName(path)))
            return false;
#endif
    }
    QCoreApplication::setOrganizationName(QStringLiteral("SpoolTests"));
    QSettings::setDefaultFormat(QSettings::IniFormat);
    QSettings::setPath(QSettings::IniFormat, QSettings::UserScope, path);
    QSettings::setPath(QSettings::IniFormat, QSettings::SystemScope, path);
    return true;
}

QString receiptPath;
QJsonObject receipt;
#ifdef SPOOL_MOBILE_TEST_BUNDLE
bool diagnosticLogReady = false;
void nativeStage(const char *stage)
{
    if (!diagnosticLogReady)
        return;
    std::fprintf(stderr, "native stage: %s\n", stage);
    std::fflush(stderr);
}
#endif
void finishReceipt()
{
    if (receiptPath.isEmpty())
        return;
    const QString targetPath = receiptPath;
    receiptPath.clear();
#ifdef SPOOL_MOBILE_TEST_BUNDLE
    nativeStage("receipt-handler-entry");
#endif
    const bool saved = save(targetPath, receipt);
#ifdef SPOOL_MOBILE_TEST_BUNDLE
    if (diagnosticLogReady) {
        std::fprintf(stderr, "native stage: receipt-handler-return saved=%d\n", int(saved));
        std::fflush(stderr);
    }
#endif
    if (!saved)
        std::fprintf(stderr, "cannot write native test receipt\n");
}

bool initializeDiagnosticLog(int argc, char **argv)
{
    for (int index = 1; index + 1 < argc; ++index) {
        if (std::string_view(argv[index]) != "--log")
            continue;
        const QString path = QString::fromUtf8(argv[index + 1]);
        if (!QDir::isAbsolutePath(path))
            return false;
        QFile file(path);
        if (!file.open(QIODevice::WriteOnly | QIODevice::Truncate)
            || !file.setPermissions(QFileDevice::ReadOwner | QFileDevice::WriteOwner))
            return false;
        file.close();
        const QByteArray nativePath = QFile::encodeName(path);
#ifdef Q_OS_UNIX
        // dup2() replaces fds 1 and 2 in one step. Bionic's freopen() closes
        // the old descriptor first and dup3()s over the gap afterwards, and an
        // Android app opens files on other threads while main() starts: one
        // handed fd 1 in that gap tags it for fdsan, and freopen's own
        // ownership check then aborts the process before any selector runs.
        const int log = ::open(nativePath.constData(), O_WRONLY | O_APPEND | O_CLOEXEC);
        if (log < 0)
            return false;
        std::fflush(stdout);
        std::fflush(stderr);
        const bool redirected = ::dup2(log, STDOUT_FILENO) >= 0 && ::dup2(log, STDERR_FILENO) >= 0;
        ::close(log);
        if (!redirected)
            return false;
#else
        if (!std::freopen(nativePath.constData(), "ab", stdout) || !std::freopen(nativePath.constData(), "ab", stderr))
            return false;
#endif
        std::setvbuf(stdout, nullptr, _IOLBF, 0);
        std::setvbuf(stderr, nullptr, _IONBF, 0);
#ifdef SPOOL_MOBILE_TEST_BUNDLE
        diagnosticLogReady = true;
#endif
        return true;
    }
    return true;
}

bool initializeReceipt(int argc, char **argv)
{
    QString nonce;
    for (int index = 1; index + 1 < argc; ++index) {
        if (std::string_view(argv[index]) == "--receipt")
            receiptPath = QString::fromUtf8(argv[index + 1]);
        if (std::string_view(argv[index]) == "--nonce")
            nonce = QString::fromUtf8(argv[index + 1]);
    }
    if (receiptPath.isEmpty())
        return true;
    if (!QDir::isAbsolutePath(receiptPath) || nonce.isEmpty() || nonce.size() > 128)
        return false;
    receipt = { { QStringLiteral("format"), 1 }, { QStringLiteral("nonce"), nonce },
        { QStringLiteral("status"), QStringLiteral("failed") }, { QStringLiteral("exitCode"), 1 } };
#ifdef Q_OS_ANDROID
    // The nonce-correlated running receipt identifies the crashing process
    // even if it exits before the supervisor's first pidof observation.
    receipt.insert(QStringLiteral("pid"), QCoreApplication::applicationPid());
#endif
    std::atexit(finishReceipt);
    return true;
}

#ifdef Q_OS_UNIX
// Process-wide state a selector may change, captured before the first one runs.
class ProcessState {
public:
    ProcessState()
        : directory(QDir::currentPath())
    {
        for (char **entry = environ; *entry; ++entry)
            environment.emplace_back(*entry);
    }

    void restore() const
    {
        std::vector<std::string> names;
        for (char **entry = environ; *entry; ++entry) {
            const std::string_view variable(*entry);
            names.emplace_back(variable.substr(0, variable.find('=')));
        }
        for (const auto& name : names)
            unsetenv(name.c_str());
        for (const auto& variable : environment) {
            const auto separator = variable.find('=');
            setenv(variable.substr(0, separator).c_str(), variable.substr(separator + 1).c_str(), 1);
        }
        QDir::setCurrent(directory);
        QCoreApplication::setOrganizationName({});
        QCoreApplication::setOrganizationDomain({});
        QCoreApplication::setApplicationName({});
        QCoreApplication::setApplicationVersion({});
        QStandardPaths::setTestModeEnabled(false);
        QLocale::setDefault(QLocale::system());
        QLoggingCategory::setFilterRules({});
        qInstallMessageHandler(nullptr);
    }

private:
    std::vector<std::string> environment;
    QString directory;
};

// Point stdout and stderr at the next selector's log. dup2() swaps each
// descriptor in one step, so another thread can never be handed fd 1 or 2.
bool redirectSelectorLog(const QString& path)
{
    const QByteArray nativePath = QFile::encodeName(path);
    const int log = ::open(nativePath.constData(), O_WRONLY | O_CREAT | O_TRUNC | O_CLOEXEC, 0600);
    if (log < 0)
        return false;
    std::fflush(stdout);
    std::fflush(stderr);
    const bool redirected = ::dup2(log, STDOUT_FILENO) >= 0 && ::dup2(log, STDERR_FILENO) >= 0;
    ::close(log);
    return redirected;
}

// Run several selectors in one process, in order. Every simctl launch is a
// CoreSimulator round trip that can stall or be killed, so the Apple host
// batches traditional selectors instead of launching each one. Each selector
// still gets a fresh application object, its own receipt and log, restored
// process state and freshly extracted fixtures. One that exits or crashes ends
// the process; its receipt says so and the host relaunches the rest.
int runBatch(const char *program, const QString& selectors, const QString& directory, const QString& nonce)
{
    const QStringList names = selectors.split(QLatin1Char(','));
    const auto& tests = SpoolTests::registry();
    for (const QString& name : names) {
        if (!QRegularExpression(QStringLiteral("^[a-zA-Z0-9_-]+$")).match(name).hasMatch()
            || !tests.contains(name.toStdString()) || names.count(name) != 1) {
            std::cerr << "batch selectors must be distinct registered names\n";
            return 2;
        }
    }
    if (!QDir::isAbsolutePath(directory) || nonce.isEmpty() || nonce.size() > 128)
        return 2;
    const QDir root(directory);
    const ProcessState state;
    std::atexit(finishReceipt);
    int result = 0;
    for (qsizetype index = 0; index < names.size(); ++index) {
        const QString& name = names[index];
        if (!redirectSelectorLog(root.filePath(name + QStringLiteral(".log"))))
            return 2;
        receipt = { { QStringLiteral("format"), 1 }, { QStringLiteral("nonce"), nonce },
            { QStringLiteral("selector"), name }, { QStringLiteral("pid"), QCoreApplication::applicationPid() },
            { QStringLiteral("status"), QStringLiteral("failed") }, { QStringLiteral("exitCode"), 1 } };
        QJsonObject started = receipt;
        started.insert(QStringLiteral("status"), QStringLiteral("running"));
        receiptPath = root.filePath(name + QStringLiteral(".json"));
        if (!save(receiptPath, started))
            return 2;
        // Reset after this selector's log and receipt exist: a failed fixture
        // re-extraction is then its failed receipt and log line, never a
        // receipt-less, breadcrumb-less exit the host reads as a startup kill.
        if (index > 0) {
            state.restore();
#ifdef SPOOL_MOBILE_TEST_BUNDLE
            SpoolTests::cleanupMobileFixtures();
            if (!SpoolTests::prepareMobileFixtures()) {
                std::cerr << "cannot re-extract mobile test fixtures\n";
                return 2;
            }
            nativeStage("fixtures-ready");
#endif
        }
#ifdef SPOOL_MOBILE_TEST_BUNDLE
        nativeStage("selector-entry");
#endif
        qunsetenv("SPOOL_TEST_SETTINGS_DIR");
        if (!prepareSelector())
            return 2;
        std::string argument0(program);
        // The credentials consumer echoes the launch nonce in its own receipt.
        QByteArray credentialNonce = nonce.toUtf8();
        char *arguments[] = { argument0.data(), nullptr, nullptr };
        int count = 1;
        if (name == QLatin1String("tvos-credentials"))
            arguments[count++] = credentialNonce.data();
        result = tests.at(name.toStdString())(count, arguments);
#ifdef SPOOL_MOBILE_TEST_BUNDLE
        std::fprintf(stderr, "native stage: selector-return exitCode=%d\n", result);
        std::fflush(stderr);
#endif
        // Without this mark the selector ended the process itself (exit or
        // a failed requirement) and wrote its own failure receipt.
        receipt.insert(QStringLiteral("returned"), true);
        receipt.insert(QStringLiteral("exitCode"), result);
        receipt.insert(QStringLiteral("status"),
            result == 0                  ? QStringLiteral("passed")
                : result == skipExitCode ? QStringLiteral("skipped")
                                         : QStringLiteral("failed"));
#ifdef SPOOL_MOBILE_TEST_BUNDLE
        nativeStage("status-assigned");
#endif
        finishReceipt();
        selectorDataHome.reset();
        selectorSettings.reset();
    }
#ifdef SPOOL_MOBILE_TEST_BUNDLE
    SpoolTests::cleanupMobileFixtures();
#endif
    return result;
}
#endif

#ifndef SPOOL_MOBILE_TEST_BUNDLE
int supervise(QCoreApplication& app)
{
#ifndef SPOOL_DEVICE_JOURNEY_ONLY
    // Check the actual plugin before scheduling children. A plugin can
    // advertise QSQLITE yet fail to load against the shell's Qt.
    const auto probe = QStringLiteral("sqlite-probe");
    const bool available = QSqlDatabase::addDatabase(QStringLiteral("QSQLITE"), probe).isValid();
    QSqlDatabase::removeDatabase(probe);
    if (!available) {
        std::cerr << "Qt cannot load its SQLite driver (QSQLITE), so Spool tests cannot run.\n";
        return 2;
    }
#endif
    const QStringList arguments = app.arguments();
    const auto option = [&arguments](const QString& name, const QString& fallback) {
        const int index = arguments.indexOf(name);
        return index >= 0 && index + 1 < arguments.size() ? arguments[index + 1] : fallback;
    };
    // Traditional selectors spend much of their time waiting for playback,
    // timers and I/O. Twelve children keep four cores busy without a long tail.
    // Not on Windows: beside so many, a slow runner spoils the measured speeds.
    int defaultWorkers = 4;
#if defined(SPOOL_TEST_RUNNER) && defined(Q_OS_LINUX)
    if (QThread::idealThreadCount() >= 4)
        defaultWorkers = 12;
#endif
    bool validWorkers = false;
    const int workers = option(
        QStringLiteral("--workers"), qEnvironmentVariable("SPOOL_TEST_WORKERS", QString::number(defaultWorkers)))
                            .toInt(&validWorkers);
    bool validTimeout = false;
    const int timeout = option(QStringLiteral("--timeout-ms"), QStringLiteral("180000")).toInt(&validTimeout);
    if (!validWorkers || workers < 1 || workers > 32 || !validTimeout || timeout < 1) {
        std::cerr << "workers must be 1..32 and timeout-ms must be positive\n";
        return 2;
    }
    const QString path
        = QFileInfo(option(QStringLiteral("--results"), QDir::current().filePath(QStringLiteral("test-results.json"))))
              .absoluteFilePath();
    if (!QDir().mkpath(QFileInfo(path).absolutePath()))
        return 2;
    const bool resume
        = arguments.contains(QStringLiteral("--resume")) || qEnvironmentVariableIntValue("SPOOL_TEST_RESUME") != 0;
    const bool retry = arguments.contains(QStringLiteral("--retry-failed"))
        || qEnvironmentVariableIntValue("SPOOL_TEST_RETRY_FAILED") != 0;
    if (retry && !resume) {
        std::cerr << "--retry-failed requires --resume; the previous journal must remain intact\n";
        return 2;
    }
    const bool fixtures = arguments.contains(QStringLiteral("--fixture-suite"));
    QStringList names;
    if (fixtures) {
        names = { QStringLiteral("fixture-pass-a"), QStringLiteral("fixture-fail"), QStringLiteral("fixture-crash"),
            QStringLiteral("fixture-access-violation"), QStringLiteral("fixture-forward-crash"),
            QStringLiteral("fixture-exit-three"), QStringLiteral("fixture-pass-b"), QStringLiteral("fixture-skip"),
            QStringLiteral("fixture-hang-tree") };
    } else {
        for (const auto& [name, entry] : SpoolTests::registry())
            names.append(QString::fromStdString(name));
    }
    const QString filter = option(QStringLiteral("--filter"), {});
    if (fixtures && filter.isEmpty())
        names.removeAll(QStringLiteral("fixture-hang-tree"));
    if (!filter.isEmpty()) {
        const QStringList requested = filter.split(QLatin1Char(','));
        for (const auto& name : requested) {
            if (!names.contains(name)) {
                std::cerr << "unknown selector in --filter\n";
                return 2;
            }
        }
        names = requested;
        names.removeDuplicates();
    }
    QJsonObject state;
    if (resume && QFileInfo::exists(path)) {
        QFile file(path);
        if (!file.open(QIODevice::ReadOnly))
            return 2;
        QJsonParseError error;
        const QJsonDocument document = QJsonDocument::fromJson(file.readAll(), &error);
        if (error.error != QJsonParseError::NoError || !document.isObject()
            || document.object().value(QStringLiteral("format")).toInt() != 1
            || document.object().value(QStringLiteral("binary")).toString() != app.applicationFilePath()) {
            std::cerr << "result journal is invalid or belongs to another binary\n";
            return 2;
        }
        state = document.object();
    } else {
        state = { { QStringLiteral("format"), 1 }, { QStringLiteral("binary"), app.applicationFilePath() },
            { QStringLiteral("results"), QJsonObject {} } };
    }
    QJsonObject results = state.value(QStringLiteral("results")).toObject();
    QStringList pending;
    for (const auto& name : names) {
        QJsonObject row = results.value(name).toObject();
        QString status = row.value(QStringLiteral("status")).toString();
        if (status == QStringLiteral("running")) {
            status = QStringLiteral("interrupted");
            row.insert(QStringLiteral("status"), status);
            const QString reason = QStringLiteral("supervisor interrupted while selector was running");
            row.insert(QStringLiteral("reason"), reason);
            QJsonArray attempts = row.value(QStringLiteral("attempts")).toArray();
            attempts.append(QJsonObject { { QStringLiteral("status"), status }, { QStringLiteral("reason"), reason },
                { QStringLiteral("startedMs"), row.value(QStringLiteral("startedMs")) },
                { QStringLiteral("log"), row.value(QStringLiteral("log")) } });
            row.insert(QStringLiteral("attempts"), attempts);
        }
        if (resume && status == QStringLiteral("crashed")) {
            row.insert(QStringLiteral("resumeSkipped"), true);
        } else if (!resume || status.isEmpty() || status == QStringLiteral("pending")
            || status == QStringLiteral("interrupted")
            || (retry
                && (status == QStringLiteral("failed") || status == QStringLiteral("timed-out")
                    || status == QStringLiteral("start-failed")))) {
            row.insert(QStringLiteral("status"), QStringLiteral("pending"));
            row.remove(QStringLiteral("reason"));
            row.remove(QStringLiteral("resumeSkipped"));
            pending.append(name);
        }
        results.insert(name, row);
    }
    state.insert(QStringLiteral("results"), results);
    if (!save(path, state))
        return 2;

    // Start the long traditional selectors while other workers still have
    // short jobs to fill the gaps. Keep an explicit --filter in caller order.
    if (filter.isEmpty() && workers > 1) {
        qsizetype nextLong = 0;
        for (const char *name :
            { "script-runtime", "download-manager", "play-sequences", "play-problem-start", "play-problem-recovery",
                "app-stop-and-retry", "play-outbox-history", "play-outbox-reconnect", "group-playback-controller",
                "app-state-refresh", "app-source-state", "remote-targets", "state-files", "play-outbox-shutdown",
                "app-browse-and-queue", "settings-sync-controller", "live-tv-models", "live-tv-app",
                "audio-filters-lavfi", "content-model-controller", "source-hub-speed-test", "provider-store" }) {
            const auto index = pending.indexOf(QLatin1String(name));
            if (index >= 0)
                pending.move(index, nextLong++);
        }
    }

    struct Running {
        QString name;
        std::unique_ptr<SelectorProcess> process;
        qint64 started;
        QElapsedTimer elapsed;
        QString fixtureReadyPath;
    };
    std::vector<Running> running;
    running.reserve(size_t(workers));
    int next = 0;
    int peakWorkers = 0;
    bool journalFailed = false;
    bool treeFailed = false;
#ifdef Q_OS_UNIX
    const auto previousTerm = std::signal(SIGTERM, interruptSupervisor);
    const auto previousInt = std::signal(SIGINT, interruptSupervisor);
#endif
    const auto persist = [&] {
        state.insert(QStringLiteral("results"), results);
        state.insert(QStringLiteral("peakWorkers"), peakWorkers);
        if (!save(path, state))
            journalFailed = true;
    };
    while (next < pending.size() || !running.empty()) {
#ifdef Q_OS_UNIX
        if (interruptedSignal) {
            // Leave running rows intact: resume records interrupted evidence,
            // not a genuine crash that this supervisor never observed.
            running.clear();
            std::signal(SIGTERM, previousTerm);
            std::signal(SIGINT, previousInt);
            return 1;
        }
#endif
        while (!journalFailed && next < pending.size() && int(running.size()) < workers) {
            const QString name = pending[next++];
            auto process = std::make_unique<SelectorProcess>();
            if (!process->prepareEnvironment())
                return 2;
            const int attempt = results.value(name).toObject().value(QStringLiteral("attempts")).toArray().size() + 1;
            const QString logPath
                = path + QLatin1Char('.') + name + QLatin1Char('.') + QString::number(attempt) + QStringLiteral(".log");
            QFile logFile(logPath);
            if (!logFile.open(QIODevice::WriteOnly | QIODevice::Truncate)
                || !logFile.setPermissions(QFileDevice::ReadOwner | QFileDevice::WriteOwner)) {
                journalFailed = true;
                break;
            }
            logFile.close();
            process->setProcessChannelMode(QProcess::MergedChannels);
            process->setStandardOutputFile(logPath, QIODevice::Truncate);
            const qint64 started = QDateTime::currentMSecsSinceEpoch();
            QJsonObject row = results.value(name).toObject();
            row.insert(QStringLiteral("status"), QStringLiteral("running"));
            row.remove(QStringLiteral("exitCode"));
            row.remove(QStringLiteral("finishedMs"));
            row.insert(QStringLiteral("startedMs"), started);
            row.insert(QStringLiteral("log"), logPath);
            results.insert(name, row);
            persist();
            if (journalFailed)
                break;
            QStringList childArguments { QStringLiteral("--child"), name };
            if (fixtures)
                childArguments.prepend(QStringLiteral("--fixture-suite"));
            if (process->ownershipReady())
                process->start(app.applicationFilePath(), childArguments);
            if (!process->ownershipReady() || !process->waitForStarted(10000)) {
                row.insert(QStringLiteral("status"), QStringLiteral("start-failed"));
                row.insert(QStringLiteral("reason"),
                    process->ownershipReady() ? process->errorString()
                                              : QStringLiteral("cannot establish isolated selector process tree"));
                row.insert(QStringLiteral("finishedMs"), QDateTime::currentMSecsSinceEpoch());
                QJsonArray attempts = row.value(QStringLiteral("attempts")).toArray();
                attempts.append(QJsonObject { { QStringLiteral("status"), QStringLiteral("start-failed") },
                    { QStringLiteral("startedMs"), started },
                    { QStringLiteral("finishedMs"), row.value(QStringLiteral("finishedMs")) },
                    { QStringLiteral("log"), logPath }, { QStringLiteral("exitCode"), -1 },
                    { QStringLiteral("reason"), row.value(QStringLiteral("reason")) } });
                row.insert(QStringLiteral("attempts"), attempts);
                results.insert(name, row);
                persist();
                continue;
            }
            QElapsedTimer elapsed;
            elapsed.start();
            QString fixtureReadyPath;
            if (fixtures && name == QStringLiteral("fixture-hang-tree"))
                fixtureReadyPath
                    = qEnvironmentVariable("SPOOL_TEST_FIXTURE_TREE") + QStringLiteral(".fixture-hang-leaf");
            running.push_back({ name, std::move(process), started, elapsed, fixtureReadyPath });
            peakWorkers = std::max(peakWorkers, int(running.size()));
        }
        for (auto it = running.begin(); it != running.end();) {
            QProcess& process = *it->process;
            process.waitForFinished(0);
            if (!it->fixtureReadyPath.isEmpty() && QFileInfo::exists(it->fixtureReadyPath)) {
                it->fixtureReadyPath.clear();
                it->elapsed.restart();
            }
            const bool active = process.state() != QProcess::NotRunning;
            const bool waitingForTree = !it->fixtureReadyPath.isEmpty();
            const bool fixtureStartupFailed = active && waitingForTree && it->elapsed.hasExpired(20000);
            const bool timedOut = active && !waitingForTree && it->elapsed.hasExpired(timeout);
            if (timedOut || fixtureStartupFailed || journalFailed) {
                if (timedOut)
                    appendStuckStacks(process.processId(),
                        results.value(it->name).toObject().value(QStringLiteral("log")).toString());
                treeFailed |= !it->process->stopTree();
                process.waitForFinished(10000);
            } else {
                process.waitForFinished(5);
            }
            if (process.state() != QProcess::NotRunning) {
                ++it;
                continue;
            }
            const bool cleanupFailed = !it->process->stopTree();
            treeFailed |= cleanupFailed;
            const QString status = fixtureStartupFailed       ? QStringLiteral("start-failed")
                : timedOut                                    ? QStringLiteral("timed-out")
                : process.exitStatus() == QProcess::CrashExit ? QStringLiteral("crashed")
                : !cleanupFailed && process.exitCode() == 0   ? QStringLiteral("passed")
                : cleanupFailed                               ? QStringLiteral("failed")
                : process.exitCode() == skipExitCode          ? QStringLiteral("skipped")
                                                              : QStringLiteral("failed");
            QJsonObject row = results.value(it->name).toObject();
            row.insert(QStringLiteral("status"), status);
            // QProcess reports the terminating signal (Unix) or NTSTATUS (Windows).
            const char *crash
                = status == QStringLiteral("crashed") ? SpoolTests::crashName(process.exitCode()) : nullptr;
            if (crash)
                row.insert(QStringLiteral("signal"), QString::fromLatin1(crash));
            else
                row.remove(QStringLiteral("signal"));
            if (cleanupFailed)
                row.insert(QStringLiteral("reason"), QStringLiteral("cannot terminate selector process tree"));
            else if (fixtureStartupFailed)
                row.insert(QStringLiteral("reason"), QStringLiteral("fixture process tree did not publish its PIDs"));
            row.insert(QStringLiteral("exitCode"), process.exitCode());
            row.insert(QStringLiteral("finishedMs"), QDateTime::currentMSecsSinceEpoch());
            QJsonArray attempts = row.value(QStringLiteral("attempts")).toArray();
            QJsonObject attempt { { QStringLiteral("status"), status }, { QStringLiteral("startedMs"), it->started },
                { QStringLiteral("finishedMs"), row.value(QStringLiteral("finishedMs")) },
                { QStringLiteral("exitCode"), process.exitCode() },
                { QStringLiteral("log"), row.value(QStringLiteral("log")) } };
            if (crash)
                attempt.insert(QStringLiteral("signal"), QString::fromLatin1(crash));
            attempts.append(attempt);
            row.insert(QStringLiteral("attempts"), attempts);
            results.insert(it->name, row);
            std::cout << it->name.toStdString() << ": " << status.toStdString() << '\n';
            if (status == QStringLiteral("failed") || status == QStringLiteral("crashed")) {
                QFile diagFile(row.value(QStringLiteral("log")).toString());
                if (diagFile.open(QIODevice::ReadOnly)) {
                    int emitted = 0;
                    while (!diagFile.atEnd() && emitted < 10) {
                        const QByteArray raw = diagFile.readLine().trimmed();
                        // A crash's cause lines; its backtrace stays in the log.
                        if ((raw.startsWith("spool-test-require: ") || raw.startsWith("app-journey: ")
                                || (raw.startsWith("spool-test-crash: ") && raw != "spool-test-crash: backtrace"))
                            && !raw.contains("private failure artifacts") && !raw.contains("://")) {
                            std::cerr << raw.constData() << '\n';
                            ++emitted;
                        }
                    }
                }
            }
            persist();
            it = running.erase(it);
        }
        if (journalFailed) {
            next = pending.size();
        }
        QCoreApplication::processEvents();
    }
#ifdef Q_OS_UNIX
    std::signal(SIGTERM, previousTerm);
    std::signal(SIGINT, previousInt);
#endif
    bool failed = journalFailed || treeFailed;
    for (const auto& name : names) {
        const QString status = results.value(name).toObject().value(QStringLiteral("status")).toString();
        failed |= status != QStringLiteral("passed") && status != QStringLiteral("skipped");
    }
    if (journalFailed)
        std::cerr << "cannot retain supervisor journal; remaining selectors were not run\n";
    return failed ? 1 : 0;
}
#endif
} // namespace

#if defined(Q_OS_LINUX) && !defined(Q_OS_ANDROID)
// The sanitizer build links LeakSanitizer through AddressSanitizer.
extern "C" int __lsan_do_recoverable_leak_check() __attribute__((weak));
#endif

[[noreturn]] void SpoolTests::failRequirement(const char *message)
{
    std::cerr << "spool-test-require: " << message << '\n';
    finishReceipt();
#ifdef SPOOL_MOBILE_TEST_BUNDLE
    cleanupMobileFixtures();
#endif
    selectorDataHome.reset();
    selectorSettings.reset();
    std::cout.flush();
    std::cerr.flush();
    std::fflush(nullptr);
#if defined(Q_OS_LINUX) && !defined(Q_OS_ANDROID)
    if (__lsan_do_recoverable_leak_check)
        __lsan_do_recoverable_leak_check();
#endif
    // Database and pool threads can still be using Qt during static destruction.
    std::_Exit(EXIT_FAILURE);
}

static int runTests(int argc, char **argv)
{
#if !defined(SPOOL_DEVICE_JOURNEY_ONLY)
    Spool::limitHeapArenas();
    Spool::collectGarbageWhole();
    // As in the app's main(): without it a hash on one thread frees what a
    // certificate parse on another is reading. See OpenSslProviderPin.h.
    if (!Spool::pinOpenSslDefaultProvider())
        std::cerr << "OpenSSL refused to load its default provider\n";
    // Retain the shipped catalogs when the core is linked into a static test bundle.
    Q_INIT_RESOURCE(spool_core_translations);
#endif
#ifdef Q_OS_WIN
    // A crash must become an OS exit result, not an interactive WER dialog
    // that blocks the selector indefinitely on an unattended runner.
    SetErrorMode(SEM_FAILCRITICALERRORS | SEM_NOGPFAULTERRORBOX);
#ifdef _MSC_VER
    _set_abort_behavior(0, _WRITE_ABORT_MSG | _CALL_REPORTFAULT);
#endif
    std::signal(SIGABRT, abortAsOsCrash);
#endif
    // Bundled QML carries reproducible resource timestamps, so the persistent
    // QML cache cannot tell an edited test or component from the last build's
    // and a direct run executes stale code. CTest sets this too; setting it
    // here covers every way the binary is started, selectors included.
    qputenv("QML_DISABLE_DISK_CACHE", "1");
    // No test is meant to be heard. In a session without a sound server, PipeWire's
    // ALSA plugin can hang for good while it gives up, and mpv with it.
    qputenv("ALSA_CONFIG_PATH", "/dev/null");
    if (!initializeDiagnosticLog(argc, argv))
        return 2;
#ifdef SPOOL_MOBILE_TEST_BUNDLE
    nativeStage("runner-entry");
#endif
    if (!initializeReceipt(argc, argv))
        return 2;
#ifdef SPOOL_MOBILE_TEST_BUNDLE
    if (!SpoolTests::prepareMobileFixtures())
        return 2;
    nativeStage("fixtures-ready");
#endif
    for (int index = 1; index + 1 < argc; ++index) {
        if (std::string_view(argv[index]) != "--batch")
            continue;
#ifdef Q_OS_UNIX
        QString directory;
        QString nonce;
        for (int option = 1; option + 1 < argc; ++option) {
            if (std::string_view(argv[option]) == "--batch-dir")
                directory = QString::fromUtf8(argv[option + 1]);
            if (std::string_view(argv[option]) == "--nonce")
                nonce = QString::fromUtf8(argv[option + 1]);
        }
        // As for --child: a batched selector that dies says why in its own
        // log, which runBatch points stderr at while that selector runs.
        SpoolTests::installCrashReport();
        return runBatch(argv[0], QString::fromUtf8(argv[index + 1]), directory, nonce);
#else
        std::cerr << "--batch is only available on Unix test bundles\n";
        return 2;
#endif
    }
    // Construct QCoreApplication ONLY in supervisor/list mode. The isolated
    // selector owns its one Q(Core/Gui)Application and its complete environment.
    int selectorIndex = 1;
    bool fixtures = false;
    bool remoteDevice = false;
    for (int index = 1; index < argc; ++index) {
        if (std::string_view(argv[index]) == "--fixture-suite")
            fixtures = true;
        if (std::string_view(argv[index]) == "--child")
            selectorIndex = index + 1;
        if (std::string_view(argv[index]) == "--device")
            remoteDevice = true;
    }
    bool supervisor = argc == 1;
    bool list = false;
    for (int index = 1; index < argc; ++index) {
        supervisor |= std::string_view(argv[index]) == "--run-all";
        list |= std::string_view(argv[index]) == "--list";
    }
#if defined(SPOOL_E2E_BINARY) && defined(Q_OS_LINUX) && !defined(SPOOL_ANDROID)
    // GUI selectors open real windows and drive input. Never on the person's
    // desktop: inside tools/test-gpu-session.sh, or explicitly offscreen.
    // Mobile host journeys (--device) use QCoreApplication and never open a host window.
    if (!list && !remoteDevice && qEnvironmentVariable("SPOOL_PRIVATE_TEST_SESSION") != QLatin1String("1")
        && qEnvironmentVariable("QT_QPA_PLATFORM").section(QLatin1Char(':'), 0, 0) != QLatin1String("offscreen")) {
        std::cerr << "spool-e2e-tests runs only on a private display: use nix run .#tests, ctest, "
                     "tools/test-gpu-session.sh, or QT_QPA_PLATFORM=offscreen\n";
        return 2;
    }
#endif
    if (supervisor || list) {
        QCoreApplication app(argc, argv);
        if (list) {
            QJsonArray selectors;
            for (const auto& [name, entry] : SpoolTests::registry()) {
                std::cout << name << '\n';
                selectors.append(QString::fromStdString(name));
            }
            receipt.insert(QStringLiteral("selectors"), selectors);
            receipt.insert(QStringLiteral("status"), QStringLiteral("passed"));
            receipt.insert(QStringLiteral("exitCode"), 0);
            finishReceipt();
#ifdef SPOOL_MOBILE_TEST_BUNDLE
            SpoolTests::cleanupMobileFixtures();
#endif
            return 0;
        }
#ifdef SPOOL_MOBILE_TEST_BUNDLE
        std::cerr << "mobile phase selectors require the host APK/UIKit adapter; use --list or --child\n";
        return 2;
#else
        return supervise(app);
#endif
    }
    if (!prepareSelector())
        return 2;
    if (selectorIndex >= argc)
        return 2;
    // A selector that dies names its signal or exception and its stack in
    // its own log; the supervisor otherwise sees only the exit status.
    SpoolTests::installCrashReport();
#if defined(Q_OS_LINUX) && defined(PR_SET_PTRACER)
    // Under Yama ptrace_scope 1, let the supervisor's stack dumper attach
    // to a selector its watchdog is about to kill.
    ::prctl(PR_SET_PTRACER, ::getppid(), 0, 0, 0);
#endif
    if (fixtures) {
#ifdef SPOOL_MOBILE_TEST_BUNDLE
        std::cerr << "host subprocess fixtures are unavailable in a mobile phase bundle\n";
        return 2;
#else
        return fixture(QString::fromUtf8(argv[selectorIndex]), argc, argv);
#endif
    }
    const auto& tests = SpoolTests::registry();
    const auto selected = tests.find(argv[selectorIndex]);
    if (selected == tests.end()) {
        std::cerr << "unknown test selector; use --list\n";
        return 2;
    }
    if (!receiptPath.isEmpty()) {
        receipt.insert(QStringLiteral("selector"), QString::fromStdString(selected->first));
        receipt.insert(QStringLiteral("pid"), QCoreApplication::applicationPid());
        QJsonObject started = receipt;
        started.insert(QStringLiteral("status"), QStringLiteral("running"));
        if (!save(receiptPath, started))
            return 2;
    }
    std::vector<char *> childArguments;
    childArguments.reserve(size_t(argc - selectorIndex + 2));
    childArguments.push_back(argv[0]);
    for (int index = selectorIndex + 1; index < argc; ++index) {
        if (std::string_view(argv[index]) == "--receipt" || std::string_view(argv[index]) == "--nonce"
            || std::string_view(argv[index]) == "--log") {
            ++index;
            continue;
        }
        childArguments.push_back(argv[index]);
    }
    QByteArray credentialNonce;
    if (selected->first == "tvos-credentials" && childArguments.size() == 1) {
        credentialNonce = receipt.value(QStringLiteral("nonce")).toString().toUtf8();
        childArguments.push_back(credentialNonce.data());
    }
    const int childCount = int(childArguments.size());
    childArguments.push_back(nullptr);
#ifdef SPOOL_MOBILE_TEST_BUNDLE
    nativeStage("selector-entry");
#endif
    const int result = selected->second(childCount, childArguments.data());
#ifdef SPOOL_MOBILE_TEST_BUNDLE
    if (diagnosticLogReady) {
        std::fprintf(stderr, "native stage: selector-return exitCode=%d\n", result);
        std::fflush(stderr);
    }
#endif
    if (!receiptPath.isEmpty()) {
        receipt.insert(QStringLiteral("exitCode"), result);
        receipt.insert(QStringLiteral("status"),
            result == 0                  ? QStringLiteral("passed")
                : result == skipExitCode ? QStringLiteral("skipped")
                                         : QStringLiteral("failed"));
#ifdef SPOOL_MOBILE_TEST_BUNDLE
        nativeStage("status-assigned");
#endif
    }
    finishReceipt();
#ifdef SPOOL_MOBILE_TEST_BUNDLE
    SpoolTests::cleanupMobileFixtures();
#endif
    return result;
}

int main(int argc, char **argv)
{
    const int result = runTests(argc, argv);
#if !defined(SPOOL_DEVICE_JOURNEY_ONLY)
    if (!Spool::Async::stopDriveThreads()) {
        // The selector's application is gone, and usually its pool with it.
        if (auto *pool = QThreadPool::globalInstance())
            pool->waitForDone();
        if (!std::ranges::all_of(Spool::Async::driveThreads, [](auto *thread) { return thread->wait(0); })) {
            std::cerr << "shutdown: drive still blocked, skipping static destruction\n";
            std::_Exit(result);
        }
    }
#endif
    return result;
}
