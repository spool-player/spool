#include "AppJourney.h"
#include "TestMain.h"

#include <QColor>
#include <QCoreApplication>
#include <QDateTime>
#include <QDir>
#include <QElapsedTimer>
#include <QEventLoop>
#include <QFile>
#include <QFileInfo>
#include <QHostAddress>
#include <QImage>
#include <QJsonArray>
#include <QJsonDocument>
#include <QLibraryInfo>
#include <QPainter>
#include <QProcess>
#include <QProcessEnvironment>
#include <QRect>
#include <QRegularExpression>
#include <QSaveFile>
#include <QScopeGuard>
#include <QStandardPaths>
#include <QTcpSocket>
#include <QTemporaryDir>
#include <QTimer>
#include <QUrl>
#include <algorithm>
#include <cerrno>
#include <csignal>
#include <cwchar>
#include <exception>
#include <functional>
#include <iostream>
#include <memory>
#include <optional>
#include <stdexcept>
#include <utility>
#if defined(Q_OS_LINUX)
#include <sys/prctl.h>
#endif
#if defined(Q_OS_WIN)
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>
// dbghelp.h and tlhelp32.h need windows.h first.
#include <dbghelp.h>
#include <tlhelp32.h>
#endif

namespace {
void require(bool condition, const char *message)
{
    if (!condition)
        throw std::runtime_error(message);
}
void turn(int milliseconds = 100)
{
    QEventLoop loop;
    QTimer::singleShot(milliseconds, &loop, &QEventLoop::quit);
    loop.exec();
}
bool finish(QProcess& process, int milliseconds, const std::function<void()>& onTimeout = {})
{
    if (process.state() == QProcess::NotRunning)
        return true;
    QEventLoop loop;
    QTimer deadline;
    deadline.setSingleShot(true);
    QObject::connect(&process, qOverload<int, QProcess::ExitStatus>(&QProcess::finished), &loop, &QEventLoop::quit);
    QObject::connect(&process, &QProcess::errorOccurred, &loop, &QEventLoop::quit);
    QObject::connect(&deadline, &QTimer::timeout, &loop, &QEventLoop::quit);
    deadline.start(milliseconds);
    loop.exec(); // The loopback server must keep servicing I/O while spoolet waits.
    if (process.state() != QProcess::NotRunning) {
        if (onTimeout)
            onTimeout();
        process.kill();
        process.waitForFinished(5000);
        return false;
    }
    return true;
}
// A journey subprocess that ran and exited unsuccessfully. what() withholds its
// output; a caller that knows the tool's diagnostics are safe to show reads the
// standard error it asked run() to keep.
struct SubprocessFailed : std::runtime_error {
    SubprocessFailed(int exitCode, QByteArray standardError)
        : std::runtime_error("journey subprocess failed (output deliberately withheld)")
        , exitCode(exitCode)
        , standardError(std::move(standardError))
    {
    }
    int exitCode;
    QByteArray standardError;
};
QByteArray run(const QString& executable, const QStringList& arguments, const QProcessEnvironment& environment,
    const QByteArray& input = {}, int milliseconds = 15000, bool keepStandardError = false)
{
    QProcess process;
    process.setProcessEnvironment(environment);
    if (!keepStandardError)
        process.setStandardErrorFile(QProcess::nullDevice());
    process.start(executable, arguments);
    require(process.waitForStarted(5000), "required journey executable could not start");
    if (!input.isEmpty())
        process.write(input);
    process.closeWriteChannel();
    require(finish(process, milliseconds), "journey subprocess exceeded its deadline");
    if (process.exitStatus() != QProcess::NormalExit || process.exitCode() != 0)
        throw SubprocessFailed(process.exitStatus() == QProcess::NormalExit ? process.exitCode() : -1,
            keepStandardError ? process.readAllStandardError() : QByteArray());
    return process.readAllStandardOutput();
}
QByteArray runOcr(const QString& executable, const QStringList& arguments, QProcessEnvironment environment)
{
    // A constrained simulator host can spend more time scheduling OpenMP
    // workers than reading the frame. Each OCR call owns a single worker.
    environment.insert("OMP_THREAD_LIMIT", "1");
    try {
        return run(executable, arguments, environment, {}, 30000);
    } catch (const std::runtime_error& error) {
        throw std::runtime_error(std::string("frame OCR: ") + error.what());
    }
}
QString executable(const char *variable, const QString& fallback)
{
    const QString requested = qEnvironmentVariable(variable);
    const QString result = requested.isEmpty() ? fallback : requested;
    require(!result.isEmpty() && QFileInfo(result).isExecutable(), "required built app or runtime tool is unavailable");
    return result;
}
#if defined(Q_OS_MACOS) || defined(Q_OS_WIN)
// Reduce one stack frame to a bare function or Objective-C method name:
// no parameters, template arguments, offsets, addresses or library paths.
QString stackSymbol(QString symbol)
{
    symbol = symbol.trimmed();
    if (symbol.isEmpty() || symbol.startsWith(QLatin1String("???")))
        return {};
    symbol.replace(QLatin1String("(anonymous namespace)"), QLatin1String("anon"));
    const qsizetype open = symbol.indexOf(QLatin1Char('['));
    const qsizetype close = symbol.indexOf(QLatin1Char(']'), open + 1);
    if (open > 0 && close > open && (symbol[open - 1] == QLatin1Char('-') || symbol[open - 1] == QLatin1Char('+'))) {
        // -[UIKeyboardImpl setDelegate:force:], including blocks inside one.
        symbol = symbol.mid(open + 1, close - open - 1).replace(QLatin1Char(' '), QLatin1Char('.'));
    } else {
        QString plain;
        int depth = 0;
        for (const QChar c : std::as_const(symbol)) {
            if (c == QLatin1Char('<'))
                ++depth;
            else if (c == QLatin1Char('>'))
                depth = std::max(0, depth - 1);
            else if (depth == 0)
                plain += c;
        }
        symbol = plain.section(QLatin1Char('('), 0, 0).trimmed();
    }
    QString clean;
    for (const QChar c : std::as_const(symbol)) {
        if ((c.unicode() < 128 && c.isLetterOrNumber()) || c == QLatin1Char('_') || c == QLatin1Char(':')
            || c == QLatin1Char('~') || c == QLatin1Char('.'))
            clean += c;
    }
    return clean.left(96);
}
#endif
QString sampleBlockedProcess(qint64 pid, const QString& directory, const QProcessEnvironment& environment)
{
#if defined(Q_OS_MACOS)
    // Each "unavailable" names why: sample(1) cannot examine a process that
    // has already exited, which is otherwise indistinguishable from a stall.
    const auto exited = [pid] { return ::kill(static_cast<pid_t>(pid), 0) != 0 && errno == ESRCH; };
    if (pid <= 0)
        return QStringLiteral("unavailable.no-process");
    if (exited())
        return QStringLiteral("unavailable.process-exited");
    const QString path = directory + "/blocked-process.sample";
    QFile file(path);
    if (!file.open(QIODevice::WriteOnly) || !file.setPermissions(QFileDevice::ReadOwner | QFileDevice::WriteOwner))
        return QStringLiteral("unavailable.no-report-file");
    file.close();
    // The one-second sample is taken at once, while the stall is still in
    // progress; symbolicating it afterwards is the slow part, and a 30 s
    // budget lost the report on a runner at load 500. This runs only after a
    // failure, well inside the controller's 600 s deadline.
    QProcess sampler;
    sampler.setProcessEnvironment(environment);
    sampler.setStandardOutputFile(QProcess::nullDevice());
    sampler.setStandardErrorFile(QProcess::nullDevice());
    sampler.start("/usr/bin/sample", { QString::number(pid), "1", "10", "-file", path });
    QString failure;
    if (!sampler.waitForStarted(5000))
        failure = QStringLiteral("unavailable.sampler-not-started");
    else if (!finish(sampler, 150000))
        failure = QStringLiteral("unavailable.sampler-deadline-150s");
    else if (sampler.exitStatus() != QProcess::NormalExit || sampler.exitCode() != 0)
        failure = exited() ? QStringLiteral("unavailable.process-exited")
                           : QStringLiteral("unavailable.sampler-exit-%1").arg(sampler.exitCode());
    if (!failure.isEmpty()) {
        QFile::remove(path);
        return failure;
    }
    struct Thread {
        QString name;
        int samples = 0;
        int leafSamples = 0;
        int depth = -1;
        bool complete = false;
        QStringList frames;
    };
    QList<Thread> threads;
    if (file.open(QIODevice::ReadOnly)) {
        // sample(1) prints one call tree per thread, root first and heaviest
        // child first. Follow that first chain to the stack the thread spent
        // most samples in. Export symbol names only, never the report header,
        // paths, addresses or arbitrary text.
        static const QRegularExpression header(
            QStringLiteral(R"(^\s*(\d+)\s+Thread_\d+(?:\s+DispatchQueue_\d+)?:?\s*([A-Za-z0-9_. -]{0,64}))"));
        static const QRegularExpression frame(QStringLiteral(R"(^([\s+!:|]*)(\d+)\s+(.+?)\s+\(in\s+[^)]*\))"));
        const QStringList lines = QString::fromUtf8(file.readAll()).split('\n');
        for (const QString& line : lines) {
            if (line.startsWith(QLatin1String("Total number in stack"))
                || line.startsWith(QLatin1String("Sort by top of stack")) || line.startsWith(QLatin1String("Binary")))
                break;
            const auto thread = header.match(line);
            if (thread.hasMatch()) {
                QString name = thread.captured(2).trimmed();
                if (name.contains(QLatin1String("main-thread")))
                    name = QStringLiteral("main");
                name = stackSymbol(name.section(QLatin1Char(' '), 0, 0));
                Thread entry;
                entry.name = name;
                entry.samples = thread.captured(1).toInt();
                threads.append(entry);
                continue;
            }
            const auto match = frame.match(line);
            if (threads.isEmpty() || threads.last().complete || !match.hasMatch())
                continue;
            Thread& current = threads.last();
            const int depth = int(match.capturedLength(1));
            if (depth <= current.depth) {
                current.complete = true;
                continue;
            }
            current.depth = depth;
            current.leafSamples = match.captured(2).toInt();
            const QString symbol = stackSymbol(match.captured(3));
            if (!symbol.isEmpty())
                current.frames.append(symbol);
        }
    }
    file.close();
    QFile::remove(path);
    static const QStringList interesting { "Spool", "mpv_", "mp_", "vo_", "ao_", "render_", "QSG", "QQuick", "QRhi",
        "QOpenGL", "QIOS", "QCocoa", "CA::", "EAGL", "MTL", "AGX", "gl", "UI", "RTI", "Sec", "AudioUnit", "AURemote",
        "AUIOClient", "QNetwork", "QSql", "sqlite3", "QJS", "QV4", "QQml" };
    const auto relevant = [](const Thread& thread) {
        return std::any_of(thread.frames.cbegin(), thread.frames.cend(), [](const QString& symbol) {
            return std::any_of(interesting.cbegin(), interesting.cend(),
                [&symbol](const QString& prefix) { return symbol.startsWith(prefix); });
        });
    };
    // The first thread is the main thread. Keep its leaf-side stack, then the
    // render, player and audio threads, within the exported line budget.
    QStringList symbols;
    qsizetype length = 0;
    for (int pass = 0; pass < 2; ++pass) {
        for (qsizetype index = 0; index < threads.size(); ++index) {
            const Thread& thread = threads[index];
            if ((pass == 0) != (index == 0 || relevant(thread)))
                continue;
            QStringList entries { QStringLiteral("T%1:thread.%2").arg(index + 1).arg(thread.name),
                QStringLiteral("T%1:leaf-share.%2")
                    .arg(index + 1)
                    .arg(thread.samples > 0 ? thread.leafSamples * 100 / thread.samples : 0) };
            const qsizetype kept = index == 0 ? 28 : 10;
            for (const QString& symbol : thread.frames.mid(std::max<qsizetype>(0, thread.frames.size() - kept)))
                entries.append(QStringLiteral("T%1:%2").arg(index + 1).arg(symbol));
            const qsizetype added = entries.join(',').size() + 1;
            if (length + added > 11500)
                continue;
            length += added;
            symbols += entries;
        }
    }
    return symbols.isEmpty() ? QStringLiteral("unavailable.no-frames") : symbols.join(',');
#elif defined(Q_OS_WIN)
    if (pid <= 0)
        return QStringLiteral("unavailable");
    const DWORD targetPid = static_cast<DWORD>(pid);
    HANDLE process = OpenProcess(
        PROCESS_QUERY_INFORMATION | PROCESS_VM_READ | PROCESS_SUSPEND_RESUME | PROCESS_DUP_HANDLE, FALSE, targetPid);
    if (!process)
        process = OpenProcess(PROCESS_QUERY_INFORMATION | PROCESS_VM_READ, FALSE, targetPid);
    if (!process)
        return QStringLiteral("unavailable");
    const auto closeProcess = qScopeGuard([process] { CloseHandle(process); });

    if (!directory.isEmpty()) {
        QDir().mkpath(directory);
        const QString dumpPath = QDir(directory).filePath(QStringLiteral("blocked-%1.dmp").arg(pid));
        const std::wstring wideDumpPath = QDir::toNativeSeparators(dumpPath).toStdWString();
        const HANDLE dumpFile = CreateFileW(
            wideDumpPath.c_str(), GENERIC_WRITE, 0, nullptr, CREATE_ALWAYS, FILE_ATTRIBUTE_NORMAL, nullptr);
        if (dumpFile != INVALID_HANDLE_VALUE) {
            MiniDumpWriteDump(process, targetPid, dumpFile, MiniDumpNormal, nullptr, nullptr, nullptr);
            CloseHandle(dumpFile);
        }
    }

    struct RawThread {
        DWORD tid = 0;
        quint64 createdAt = std::numeric_limits<quint64>::max();
        qsizetype snapshotOrder = 0;
        QList<DWORD64> addresses;
        QString name;
        QStringList frames;
    };
    QList<RawThread> rawThreads;
    const HANDLE snapshot = CreateToolhelp32Snapshot(TH32CS_SNAPTHREAD, 0);
    if (snapshot != INVALID_HANDLE_VALUE) {
        THREADENTRY32 entry {};
        entry.dwSize = sizeof(entry);
        if (Thread32First(snapshot, &entry)) {
            qsizetype order = 0;
            do {
                if (entry.th32OwnerProcessID != targetPid)
                    continue;
                RawThread item;
                item.tid = entry.th32ThreadID;
                item.snapshotOrder = order++;
                const HANDLE thread = OpenThread(THREAD_QUERY_INFORMATION, FALSE, item.tid);
                if (thread) {
                    FILETIME creation {}, exited {}, kernel {}, user {};
                    if (GetThreadTimes(thread, &creation, &exited, &kernel, &user)) {
                        ULARGE_INTEGER value {};
                        value.LowPart = creation.dwLowDateTime;
                        value.HighPart = creation.dwHighDateTime;
                        item.createdAt = value.QuadPart;
                    }
                    CloseHandle(thread);
                }
                rawThreads.append(item);
            } while (Thread32Next(snapshot, &entry));
        }
        CloseHandle(snapshot);
    }
    if (rawThreads.isEmpty())
        return QStringLiteral("unavailable");

    std::sort(rawThreads.begin(), rawThreads.end(), [](const RawThread& a, const RawThread& b) {
        if (a.createdAt != b.createdAt)
            return a.createdAt < b.createdAt;
        return a.snapshotOrder < b.snapshotOrder;
    });
    if (rawThreads.size() > 32)
        rawThreads.resize(32);

    SymSetOptions(
        SYMOPT_UNDNAME | SYMOPT_DEFERRED_LOADS | SYMOPT_LOAD_LINES | SYMOPT_FAIL_CRITICAL_ERRORS | SYMOPT_NO_PROMPTS);
    QStringList symbolPaths;
    const auto appendSymbolPath = [&symbolPaths](const QString& path) {
        const QString native = QDir::toNativeSeparators(path.trimmed());
        if (!native.isEmpty() && !symbolPaths.contains(native, Qt::CaseInsensitive))
            symbolPaths.append(native);
    };
    wchar_t processImage[MAX_PATH * 4] {};
    DWORD processImageLen = static_cast<DWORD>(sizeof(processImage) / sizeof(processImage[0]));
    if (QueryFullProcessImageNameW(process, 0, processImage, &processImageLen) && processImageLen > 0) {
        appendSymbolPath(
            QFileInfo(QString::fromWCharArray(processImage, static_cast<qsizetype>(processImageLen))).absolutePath());
    }
    appendSymbolPath(QCoreApplication::applicationDirPath());
    const QString envSymbolPath = environment.value(QStringLiteral("_NT_SYMBOL_PATH"));
    if (!envSymbolPath.isEmpty()) {
        for (const QString& entry : envSymbolPath.split(QLatin1Char(';'), Qt::SkipEmptyParts))
            appendSymbolPath(entry);
    } else if (environment.value(QStringLiteral("SPOOL_WINDOWS_SYMBOL_SERVER")) != QLatin1String("0")) {
        const QString cacheDir
            = QDir::toNativeSeparators(QDir(QDir::tempPath()).filePath(QStringLiteral("spool-windows-symbols")));
        QDir().mkpath(cacheDir);
        symbolPaths.append(QStringLiteral("srv*%1*https://msdl.microsoft.com/download/symbols").arg(cacheDir));
    }
    // System32's dbghelp reaches a srv* path only through symsrv.dll, which
    // Windows ships solely with the SDK debuggers. dbghelp loads it by bare
    // name, so a copy loaded here first is the one it gets.
    if (symbolPaths.join(QLatin1Char(';')).contains(QLatin1String("srv*"), Qt::CaseInsensitive)
        && !GetModuleHandleW(L"symsrv.dll")) {
#if defined(_M_ARM64)
        const QString debuggerArch = QStringLiteral("arm64");
#else
        const QString debuggerArch = QStringLiteral("x64");
#endif
        const QString symsrv = QDir::toNativeSeparators(qEnvironmentVariable("ProgramFiles(x86)")
            + QStringLiteral("/Windows Kits/10/Debuggers/%1/symsrv.dll").arg(debuggerArch));
        if (QFileInfo::exists(symsrv))
            LoadLibraryW(reinterpret_cast<const wchar_t *>(symsrv.utf16()));
    }
    const std::wstring symbolPath = symbolPaths.join(QLatin1Char(';')).toStdWString();
    const bool symbolsReady = SymInitializeW(process, symbolPath.empty() ? nullptr : symbolPath.c_str(), TRUE) != FALSE;
    const auto cleanupSymbols = qScopeGuard([process, symbolsReady] {
        if (symbolsReady)
            SymCleanup(process);
    });
    if (!symbolsReady)
        return QStringLiteral("unavailable");

    for (qsizetype index = 0; index < rawThreads.size(); ++index) {
        RawThread& item = rawThreads[index];
        item.name = index == 0 ? QStringLiteral("main") : QStringLiteral("tid%1").arg(item.tid);
        const HANDLE thread
            = OpenThread(THREAD_SUSPEND_RESUME | THREAD_GET_CONTEXT | THREAD_QUERY_INFORMATION, FALSE, item.tid);
        if (!thread)
            continue;
        const auto closeThread = qScopeGuard([thread] { CloseHandle(thread); });
        if (SuspendThread(thread) == static_cast<DWORD>(-1))
            continue;
        {
            const auto resumeThread = qScopeGuard([thread] { ResumeThread(thread); });
            CONTEXT context {};
            context.ContextFlags = CONTEXT_FULL;
            if (!GetThreadContext(thread, &context))
                continue;
            STACKFRAME64 frame {};
            DWORD machine = 0;
#if defined(_M_AMD64) || defined(__x86_64__)
            machine = IMAGE_FILE_MACHINE_AMD64;
            frame.AddrPC.Offset = context.Rip;
            frame.AddrFrame.Offset = context.Rbp;
            frame.AddrStack.Offset = context.Rsp;
#elif defined(_M_ARM64) || defined(__aarch64__)
            machine = IMAGE_FILE_MACHINE_ARM64;
            frame.AddrPC.Offset = context.Pc;
            frame.AddrFrame.Offset = context.Fp;
            frame.AddrStack.Offset = context.Sp;
#endif
            if (machine != 0) {
                frame.AddrPC.Mode = AddrModeFlat;
                frame.AddrFrame.Mode = AddrModeFlat;
                frame.AddrStack.Mode = AddrModeFlat;
                for (int depth = 0; depth < 48; ++depth) {
                    if (!StackWalk64(machine, process, thread, &frame, &context, nullptr, SymFunctionTableAccess64,
                            SymGetModuleBase64, nullptr))
                        break;
                    if (frame.AddrPC.Offset == 0)
                        break;
                    item.addresses.append(frame.AddrPC.Offset);
                    if (frame.AddrReturn.Offset == 0)
                        break;
                }
            }
        }
    }

    for (RawThread& item : rawThreads) {
        QStringList leafToRoot;
        constexpr ULONG kMaxSymbolChars = 255;
        alignas(SYMBOL_INFOW) char storage[sizeof(SYMBOL_INFOW) + kMaxSymbolChars * sizeof(wchar_t)] {};
        for (qsizetype depth = 0; depth < item.addresses.size(); ++depth) {
            const DWORD64 address = item.addresses.at(depth);
            const DWORD64 lookup = depth > 0 && address > 0 ? address - 1 : address;
            auto *symbol = reinterpret_cast<SYMBOL_INFOW *>(storage);
            std::memset(storage, 0, sizeof(storage));
            symbol->SizeOfStruct = sizeof(SYMBOL_INFOW);
            symbol->MaxNameLen = kMaxSymbolChars;
            DWORD64 displacement = 0;
            QString formatted;
            if (SymFromAddrW(process, lookup, &displacement, symbol)) {
                // Pass explicit length: SYMBOL_INFOW::Name is WCHAR[1], so
                // array-length overloads would truncate every symbol to 1 char.
                const qsizetype nameLen = symbol->NameLen > 0
                    ? static_cast<qsizetype>(std::min<ULONG>(symbol->NameLen, kMaxSymbolChars))
                    : static_cast<qsizetype>(wcsnlen(symbol->Name, kMaxSymbolChars));
                formatted = stackSymbol(QString::fromWCharArray(symbol->Name, nameLen));
                if (!formatted.isEmpty() && (symbol->Flags & SYMFLAG_EXPORT) && displacement > 0x1000) {
                    formatted = QStringLiteral("%1_0x%2").arg(
                        formatted, QString::number(static_cast<qulonglong>(displacement), 16));
                }
            } else {
                IMAGEHLP_MODULEW64 moduleInfo {};
                moduleInfo.SizeOfStruct = sizeof(moduleInfo);
                if (SymGetModuleInfoW64(process, lookup, &moduleInfo)) {
                    const qsizetype imageLen = static_cast<qsizetype>(
                        wcsnlen(moduleInfo.ImageName, sizeof(moduleInfo.ImageName) / sizeof(moduleInfo.ImageName[0])));
                    const QString mod
                        = stackSymbol(QFileInfo(QString::fromWCharArray(moduleInfo.ImageName, imageLen)).baseName());
                    const DWORD64 rva = address >= moduleInfo.BaseOfImage ? address - moduleInfo.BaseOfImage : 0;
                    formatted = QStringLiteral("%1_0x%2").arg(
                        mod.isEmpty() ? QStringLiteral("mod") : mod, QString::number(static_cast<qulonglong>(rva), 16));
                }
            }
            if (!formatted.isEmpty())
                leafToRoot.append(formatted);
        }
        std::reverse(leafToRoot.begin(), leafToRoot.end());
        item.frames = std::move(leafToRoot);
    }

    static const QStringList interesting { "Spool", "mpv_", "mp_", "vo_", "ao_", "render_", "QSG", "QQuick", "QRhi",
        "QOpenGL", "QWindows", "QFont", "QText", "DWrite", "gl", "wgl", "llvmpipe", "D3D", "DXGI", "winrt", "Windows",
        "NtWait", "WaitFor", "MsgWait", "QNetwork", "QSql", "sqlite3", "QJS", "QV4", "QQml", "QEvent",
        "QCoreApplication", "Sym", "Cert" };
    const auto relevant = [](const RawThread& thread) {
        return std::any_of(thread.frames.cbegin(), thread.frames.cend(), [](const QString& symbol) {
            return std::any_of(interesting.cbegin(), interesting.cend(),
                [&symbol](const QString& prefix) { return symbol.startsWith(prefix); });
        });
    };
    QStringList symbols;
    qsizetype length = 0;
    for (int pass = 0; pass < 2; ++pass) {
        for (qsizetype index = 0; index < rawThreads.size(); ++index) {
            const RawThread& thread = rawThreads[index];
            if (thread.frames.isEmpty() || (pass == 0) != (index == 0 || relevant(thread)))
                continue;
            QStringList entries { QStringLiteral("T%1:thread.%2").arg(index + 1).arg(thread.name),
                QStringLiteral("T%1:leaf-share.100").arg(index + 1) };
            const qsizetype kept = index == 0 ? 28 : 10;
            for (const QString& symbol : thread.frames.mid(std::max<qsizetype>(0, thread.frames.size() - kept)))
                entries.append(QStringLiteral("T%1:%2").arg(index + 1).arg(symbol));
            const qsizetype added = entries.join(',').size() + 1;
            if (length + added > 11500)
                continue;
            length += added;
            symbols += entries;
        }
    }
    return symbols.isEmpty() ? QStringLiteral("unavailable") : symbols.join(',');
#else
    Q_UNUSED(pid);
    Q_UNUSED(directory);
    Q_UNUSED(environment);
    return QStringLiteral("unavailable.no-sampler");
#endif
}
// A device cleanup that failed while a journey failure unwound. It is reported
// after that failure, which is the one that explains the run.
QString unwindingCleanupFailure;
class DeviceSession final {
public:
    DeviceSession(QString kind, const QString& directory, QProcessEnvironment environment)
        : kind(std::move(kind))
        , environment(std::move(environment))
        , hostDescriptor(directory + "/device.json")
    {
    }
    void start(const QString& origin, const QString& instance, const QString& ocr)
    {
        require(qEnvironmentVariable("SPOOL_E2E_ISOLATED_DEVICE") == "1",
            "mobile journey requires a driver-owned isolated emulator, never a user device");
        if (this->kind == "android") {
            device = qEnvironmentVariable("ANDROID_SERIAL");
            require(device.startsWith("emulator-"), "Android journey requires an explicit private emulator serial");
            tool = executable("SPOOL_E2E_ADB", QStandardPaths::findExecutable("adb"));
            bundle = "com.sachk.spool";
            const int reversePort = QUrl(origin).port();
            ownership("prepare", { { "reversePort", reversePort } });
            remoteScreenshot = "/data/user/0/" + bundle + "/cache/journey-frame.png";
        } else {
            require(this->kind == "tvos" || this->kind == "ios", "unknown mobile journey device");
            device = qEnvironmentVariable("SPOOL_TVOS_DEVICE");
            require(!device.isEmpty(), "Apple journey requires an explicit private simulator UUID");
            bundle = qEnvironmentVariable("SPOOL_E2E_TVOS_BUNDLE", "com.sachk.spool");
            container = ownership("prepare").value("container").toString();
            require(QDir::isAbsolutePath(container) && QDir(container).exists(),
                "installed actual Apple app data container is unavailable");
            remoteScreenshot = container + "/Library/Caches/journey-frame.png";
        }
        assertDefaultAutomationOff(instance + "-default", origin, ocr);
        launchProduct({ "--automation-port=0", "--instance=" + instance, "--provider-store=" + origin + '/' });
        QElapsedTimer deadline;
        deadline.start();
        QJsonObject descriptor;
        bool ready = false;
        while (deadline.elapsed() < 60000) {
            if (!productRunning()) {
                propagateObservedCrash();
                throw std::runtime_error(
                    describeProductExit("actual mobile product exited during its automation startup").toStdString());
            }
            QByteArray bytes;
            if (this->kind == "android") {
                try {
                    bytes = runTool(
                        { "shell", "-T", "run-as", bundle, "cat", "cache/spool-control/" + instance + ".json" });
                } catch (const std::runtime_error&) {
                    // The file is published only after the app initialized IPC.
                }
            } else {
                QFile file(container + "/Library/Caches/spool-control/" + instance + ".json");
                if (file.open(QIODevice::ReadOnly))
                    bytes = file.read(4097);
            }
            if (bytes.size() <= 4096)
                descriptor = QJsonDocument::fromJson(bytes).object();
            ready = descriptor["transport"] == "tcp" && descriptor["endpoint"] == "127.0.0.1"
                && descriptor["token"].toString().size() == 64 && descriptor["instance"] == instance
                && descriptor["port"].toInt() > 0 && descriptor["port"].toInt() <= 65535;
            if (ready)
                break;
            turn(200);
        }
        if (!ready) {
            QString reason = "actual mobile app did not publish its private authenticated automation descriptor";
            if (this->kind == "android") {
                try {
                    const auto activities = QString::fromUtf8(run(
                        tool, { "-s", device, "shell", "dumpsys", "activity", "activities" }, environment, {}, 3000));
                    // Relay only the component. The public failure log rejects paths, including slashes.
                    const QRegularExpression resumed(
                        QStringLiteral(R"(topResumedActivity=ActivityRecord\{\S+ u\d+ ([\w.]+)/([\w.$]+)\s)"));
                    const auto match = resumed.match(activities);
                    if (match.hasMatch() && match.captured(1) != bundle)
                        reason += QStringLiteral(", foreground package %1 activity %2")
                                      .arg(match.captured(1), match.captured(2).replace('$', '.'));
                } catch (const std::runtime_error&) {
                    // A failed diagnostic must preserve the original timeout.
                }
            }
            throw std::runtime_error(reason.toStdString());
        }
        require(descriptor["pid"].toInteger() == processPid,
            "actual mobile app capability did not match the launched OS process identity");
        if (this->kind == "android") {
            const int forwardPort = ownership("forward", { { "port", descriptor["port"].toInt() } })["port"].toInt();
            require(forwardPort > 0 && forwardPort <= 65535, "private Android control port could not be forwarded");
            descriptor.insert("port", forwardPort);
        }
        QSaveFile file(hostDescriptor);
        const QByteArray bytes = QJsonDocument(descriptor).toJson(QJsonDocument::Compact);
        require(file.open(QIODevice::WriteOnly) && file.setPermissions(QFileDevice::ReadOwner | QFileDevice::WriteOwner)
                && file.write(bytes) == bytes.size() && file.commit(),
            "pulled descriptor could not be stored privately");
        ownership("ready", { { "descriptor", hostDescriptor } });
    }
    ~DeviceSession()
    {
        const bool failed = std::uncaught_exceptions() > 0;
        try {
            ownership("cleanup", { { "artifacts", QFileInfo(hostDescriptor).absolutePath() }, { "failed", failed } });
        } catch (const std::exception& error) {
            // The adapter remains the authoritative owner after any host exit.
            if (failed)
                unwindingCleanupFailure = QString::fromUtf8(error.what());
            else
                std::cerr << "app-journey: " << error.what() << '\n';
        }
    }
    void propagateObservedCrash()
    {
        if (processPid <= 0 || productRunning())
            return;
        // CrashReporter can publish slightly after the control socket closes.
        // Only an OS signal receipt can classify this as a crash; absent IPC
        // or an absent process alone remains an ordinary journey failure.
        QElapsedTimer deadline;
        deadline.start();
        do {
            const int signal = crashSignal();
            if (signal > 0) {
                QJsonObject evidence { { "platform", kind }, { "pid", processPid }, { "signal", signal } };
                if (kind == "android")
                    addAndroidCrashDetails(evidence);
                QSaveFile file(QFileInfo(hostDescriptor).dir().filePath("mobile-crash-evidence.json"));
                const QByteArray bytes = QJsonDocument(evidence).toJson(QJsonDocument::Compact);
                const bool saved = file.open(QIODevice::WriteOnly)
                    && file.setPermissions(QFileDevice::ReadOwner | QFileDevice::WriteOwner)
                    && file.write(bytes) == bytes.size() && file.commit();
                std::cerr << "app-journey: actual mobile product OS crash, signal=" << signal
                          << "; private artifacts retained at "
                          << QFileInfo(hostDescriptor).absolutePath().toStdString()
                          << (saved ? "" : "; crash metadata could not be saved") << std::endl;
                SpoolTests::propagateCrash(signal);
            }
            turn(200);
        } while (deadline.elapsed() < 5000);
#if defined(Q_OS_MACOS)
        if (kind == "ios" || kind == "tvos") {
            const auto outcome = appleLaunchdOutcome();
            // Do not classify external SIGKILL (jetsam, runningboard, harness)
            // as an OS product crash without an .ips report.
            if (outcome.signal > 0 && outcome.signal != SIGKILL) {
                const QJsonObject evidence { { "platform", kind }, { "pid", processPid },
                    { "signal", outcome.signal } };
                QSaveFile file(QFileInfo(hostDescriptor).dir().filePath("mobile-crash-evidence.json"));
                const QByteArray bytes = QJsonDocument(evidence).toJson(QJsonDocument::Compact);
                const bool saved = file.open(QIODevice::WriteOnly)
                    && file.setPermissions(QFileDevice::ReadOwner | QFileDevice::WriteOwner)
                    && file.write(bytes) == bytes.size() && file.commit();
                std::cerr << "app-journey: actual mobile product OS crash, signal=" << outcome.signal
                          << "; private artifacts retained at "
                          << QFileInfo(hostDescriptor).absolutePath().toStdString()
                          << (saved ? "" : "; crash metadata could not be saved") << std::endl;
                SpoolTests::propagateCrash(outcome.signal);
            }
        }
#endif
    }
    QString descriptorPath() const
    {
        return hostDescriptor;
    }
    bool running()
    {
        return processPid > 0 && productRunning();
    }
    QString blockedProcessSample() const
    {
        // An Android PID names a process on the device; on this host it would
        // be some unrelated process. Simulator PIDs are host-local.
        if (kind == "android")
            return QStringLiteral("unavailable");
        return sampleBlockedProcess(processPid, QFileInfo(hostDescriptor).absolutePath(), environment);
    }
    QString screenshotPath() const
    {
        return remoteScreenshot;
    }
    void androidTvRemoteKey(const QString& key)
    {
        require(kind == "android" && qEnvironmentVariable("SPOOL_E2E_ANDROID_TV") == "1",
            "Android TV remote input requires the isolated TV emulator");
        runTool({ "shell", "input", "keyevent", key });
    }
    // What the display shows. The app's own frames leave out a video plane.
    QImage display()
    {
        return QImage::fromData(runTool({ "exec-out", "screencap", "-p" }));
    }
    void leaveAndReturn()
    {
        runTool({ "shell", "input", "keyevent", "KEYCODE_HOME" });
        // The surfaces go once the launcher covers the app.
        turn(3000);
        runTool({ "shell", "am", "start", "-W", "-n", bundle + "/com.sachk.spool.SpoolActivity" });
    }
    // Both return what went wrong moving the frame through adb, or nothing.
    // adb exits non-zero on transport faults that pass (a restarted server, a
    // closed or faulted stream), so the capture takes a new frame instead.
    QString deleteScreenshot()
    {
        if (kind == "android")
            return transferFrame({ "rm", "-f", "cache/journey-frame.png" }, nullptr);
        require(!QFileInfo::exists(remoteScreenshot) || QFile::remove(remoteScreenshot),
            "previous actual simulator screenshot could not be removed");
        return {};
    }
    QString pullScreenshot(const QString& destination)
    {
        QByteArray bytes;
        if (kind == "android") {
            const QString failure = transferFrame({ "cat", "cache/journey-frame.png" }, &bytes);
            if (!failure.isEmpty())
                return failure;
            // A stream cut short can still end in a clean exit.
            if (!bytes.endsWith(QByteArray::fromHex("49454e44ae426082")))
                return QStringLiteral("adb cat returned %1 bytes without the PNG's end").arg(bytes.size());
        } else {
            QFile input(remoteScreenshot);
            require(input.open(QIODevice::ReadOnly), "actual simulator screenshot is unavailable");
            bytes = input.readAll();
        }
        QSaveFile output(destination);
        require(output.open(QIODevice::WriteOnly) && output.write(bytes) == bytes.size() && output.commit(),
            "actual mobile GPU screenshot could not be pulled");
        return {};
    }

private:
    static qsizetype firstJsonEnd(const QByteArray& bytes)
    {
        int depth = 0;
        bool quoted = false;
        bool escaped = false;
        for (qsizetype index = 0; index < bytes.size(); ++index) {
            const char character = bytes[index];
            if (quoted) {
                if (escaped)
                    escaped = false;
                else if (character == '\\')
                    escaped = true;
                else if (character == '"')
                    quoted = false;
            } else if (character == '"') {
                quoted = true;
            } else if (character == '{') {
                ++depth;
            } else if (character == '}' && --depth == 0) {
                return index + 1;
            }
        }
        return 0;
    }
    void addAndroidCrashDetails(QJsonObject& evidence)
    {
        QJsonArray frames;
        try {
            // Android emits the backtrace from crash_dump, whose logging PID
            // differs from the product PID recorded in the tombstone header.
            const QString logs = QString::fromUtf8(
                runTool({ "logcat", "-d", "-b", "crash", "-t", "600", "-v", "epoch", "DEBUG:I", "*:S" }));
            const QRegularExpression lineFormat(
                QStringLiteral("^\\s*([0-9]+(?:\\.[0-9]+)?)\\s+([0-9]+)\\s+[0-9]+\\s+[A-Z]\\s+DEBUG\\s*:\\s*(.*)$"));
            const QRegularExpression product(
                QStringLiteral("^pid: %1, .* >>> %2 <<<$").arg(processPid).arg(QRegularExpression::escape(bundle)));
            const QRegularExpression frame(QStringLiteral(
                "^#[0-9]+\\s+pc\\s+([0-9a-f]{1,16})\\s+(?:[^\\s]*/)?(lib(?:spool_x86_64|"
                "Qt6(?:Core|Gui|Quick|Qml|OpenGL)|mpv|c|EGL|GLESv2|art|android_runtime)\\.so)(?:\\s|$)"));
            qint64 reporter = 0;
            for (const QString& line : logs.split('\n')) {
                const auto record = lineFormat.match(line.trimmed());
                if (!record.hasMatch() || record.captured(1).toDouble() < deviceLaunchEpoch)
                    continue;
                const auto message = record.captured(3);
                if (message.startsWith(QLatin1String("pid: "))) {
                    reporter = product.match(message).hasMatch() ? record.captured(2).toLongLong() : 0;
                    continue;
                }
                if (reporter == 0 || record.captured(2).toLongLong() != reporter)
                    continue;
                if (message.startsWith(
                        QLatin1String("Abort message: 'FORTIFY: pthread_mutex_lock called on a destroyed mutex")))
                    evidence.insert("abortKind", "destroyed-mutex");
                const auto match = frame.match(message);
                if (match.hasMatch())
                    frames.append(QJsonObject { { "module", match.captured(2) }, { "offset", match.captured(1) } });
                if (frames.size() == 12)
                    break;
            }
        } catch (const std::runtime_error&) {
            // The already confirmed signal remains usable without a stack.
        }
        evidence.insert("frames", frames);
    }
    int crashSignal()
    {
        try {
            if (kind == "android") {
                const QString logs = QString::fromUtf8(runTool({ "logcat", "-d", "-b", "crash", "-b", "main", "--pid",
                    QString::number(processPid), "-v", "epoch" }));
                const QRegularExpression stamp(QStringLiteral("^\\s*([0-9]+(?:\\.[0-9]+)?)\\s+([0-9]+)\\s+"));
                const QRegularExpression fatal(QStringLiteral("\\bFatal signal ([1-9][0-9]?)\\b"));
                for (const QString& line : logs.split('\n')) {
                    const auto time = stamp.match(line);
                    const auto signal = fatal.match(line);
                    if (time.hasMatch() && signal.hasMatch() && time.captured(1).toDouble() >= deviceLaunchEpoch
                        && time.captured(2).toLongLong() == processPid) {
                        const int value = signal.captured(1).toInt();
                        if (value <= 64)
                            return value;
                    }
                }
                return 0;
            }
#if defined(Q_OS_MACOS)
            static constexpr std::pair<const char *, int> signalMappings[] { { "SIGABRT", SIGABRT },
                { "SIGBUS", SIGBUS }, { "SIGFPE", SIGFPE }, { "SIGILL", SIGILL }, { "SIGKILL", SIGKILL },
                { "SIGSEGV", SIGSEGV }, { "SIGSYS", SIGSYS }, { "SIGTRAP", SIGTRAP } };
            const QString simLogs
                = QDir::home().filePath("Library/Developer/CoreSimulator/Devices/" + device + "/data/Library/Logs");
            const QStringList reportRoots {
                QDir::home().filePath("Library/Logs/DiagnosticReports"),
                QDir::home().filePath("Library/Logs/DiagnosticReports/Retired"),
                QStringLiteral("/Library/Logs/DiagnosticReports"),
                QStringLiteral("/Library/Logs/DiagnosticReports/Retired"),
                simLogs + QStringLiteral("/DiagnosticReports"),
                simLogs + QStringLiteral("/DiagnosticReports/Retired"),
                simLogs + QStringLiteral("/CrashReporter"),
                simLogs + QStringLiteral("/CrashReporter/Retired"),
            };
            const QString expectedCoalition = QStringLiteral("com.apple.CoreSimulator.SimDevice.") + device;
            for (const QString& rootPath : reportRoots) {
                const QDir reports(rootPath);
                if (!reports.exists())
                    continue;
                for (const QFileInfo& info : reports.entryInfoList({ "Spool*.ips" }, QDir::Files, QDir::Time)) {
                    if (info.lastModified().toUTC() < launchTime.addSecs(-5) || info.size() > 1024 * 1024)
                        continue;
                    QFile file(info.filePath());
                    if (!file.open(QIODevice::ReadOnly))
                        continue;
                    const QByteArray bytes = file.readAll();
                    const qsizetype boundary = firstJsonEnd(bytes);
                    if (boundary <= 0 || !QJsonDocument::fromJson(bytes.left(boundary)).isObject())
                        continue;
                    // Apple's .ips format is metadata JSON followed by payload JSON,
                    // not a single JSON document.
                    const auto payload = QJsonDocument::fromJson(bytes.mid(boundary)).object();
                    if (payload["pid"].toInteger() != processPid)
                        continue;
                    const bool procMatches = payload["procPath"].toString().contains(device, Qt::CaseInsensitive);
                    const bool coalitionMatches
                        = payload["coalitionName"].toString().compare(expectedCoalition, Qt::CaseInsensitive) == 0
                        && payload["bundleInfo"].toObject()["CFBundleIdentifier"].toString() == bundle;
                    if (!procMatches && !coalitionMatches)
                        continue;
                    const auto termination = payload["termination"].toObject();
                    if (termination["namespace"] == "SIGNAL") {
                        const int value = termination["code"].toInt();
                        if (value > 0 && value < NSIG)
                            return value;
                    }
                    // AMFI/code-signing deaths use namespace CODESIGNING and code
                    // is NOT a signal number. Preserve the actual exception signal.
                    const QString name = payload["exception"].toObject()["signal"].toString().section(' ', 0, 0);
                    for (const auto& signal : signalMappings)
                        if (name == QLatin1String(signal.first))
                            return signal.second;
                }
            }
#endif
        } catch (const std::runtime_error&) {
            // An unavailable OS diagnostic is not invented crash evidence.
        }
        return 0;
    }
#if defined(Q_OS_MACOS)
    struct AppleLaunchdOutcome {
        int signal = 0;
        QString signalName;
        bool hasExitCode = false;
        int exitCode = 0;
    };
    AppleLaunchdOutcome appleLaunchdOutcome()
    {
        AppleLaunchdOutcome outcome;
        if (processPid <= 0)
            return outcome;
        try {
            const QString xcrun = executable("SPOOL_E2E_XCRUN", QStandardPaths::findExecutable("xcrun"));
            const QString logs = QString::fromUtf8(run(xcrun,
                { "simctl", "spawn", device, "log", "show", "--last", "60s", "--style", "compact", "--predicate",
                    QStringLiteral("process == \"launchd_sim\" OR process == \"runningboardd\"") },
                environment, {}, 30000));
            const QRegularExpression pidToken(QStringLiteral("(?<![0-9])%1(?![0-9])").arg(QString::number(processPid)));
            const QRegularExpression sigPattern(QStringLiteral("exited due to (SIG[A-Z0-9]{2,10})"));
            const QRegularExpression exitPattern(
                QStringLiteral("exited (?:due to exit\\(|with exit code: )(-?[0-9]{1,10})"));
            static constexpr std::pair<const char *, int> signalMappings[] { { "SIGABRT", SIGABRT },
                { "SIGBUS", SIGBUS }, { "SIGFPE", SIGFPE }, { "SIGILL", SIGILL }, { "SIGKILL", SIGKILL },
                { "SIGSEGV", SIGSEGV }, { "SIGSYS", SIGSYS }, { "SIGTRAP", SIGTRAP } };
            for (const QString& line : logs.split('\n')) {
                if (!pidToken.match(line).hasMatch())
                    continue;
                const auto sigMatch = sigPattern.match(line);
                if (sigMatch.hasMatch()) {
                    outcome.signalName = sigMatch.captured(1);
                    for (const auto& mapping : signalMappings)
                        if (outcome.signalName == QLatin1String(mapping.first))
                            outcome.signal = mapping.second;
                    return outcome;
                }
                const auto exitMatch = exitPattern.match(line);
                if (exitMatch.hasMatch()) {
                    outcome.hasExitCode = true;
                    outcome.exitCode = exitMatch.captured(1).toInt();
                }
            }
        } catch (const std::runtime_error&) {
            // Unavailable simulator log leaves the base failure intact.
        }
        return outcome;
    }
#endif
    QString describeProductExit(const char *baseMessage)
    {
        QString detail;
#if defined(Q_OS_MACOS)
        if (kind == "ios" || kind == "tvos") {
            const auto outcome = appleLaunchdOutcome();
            if (!outcome.signalName.isEmpty())
                detail = QStringLiteral("crashed (signal %1)").arg(outcome.signalName);
            else if (outcome.hasExitCode)
                detail = QStringLiteral("exited (code %1)").arg(outcome.exitCode);
        }
#endif
        return detail.isEmpty() ? QString::fromLatin1(baseMessage)
                                : QStringLiteral("%1 (%2)").arg(QString::fromLatin1(baseMessage), detail);
    }
    void launchProduct(const QStringList& arguments)
    {
        launchTime = QDateTime::currentDateTimeUtc();
        const auto launched = ownership("launch", { { "arguments", QJsonArray::fromStringList(arguments) } });
        processPid = launched["pid"].toInteger();
        deviceLaunchEpoch = launched["epoch"].toInteger();
        require(processPid > 0, "actual mobile product launch did not expose its OS process identity");
    }
    void stopProduct()
    {
        ownership("stop");
    }
    bool productRunning()
    {
        try {
            if (kind == "android")
                return QString::fromUtf8(runTool({ "shell", "pidof", "-s", bundle })).trimmed().toLongLong()
                    == processPid;
#if defined(Q_OS_MACOS)
            // Simulator applications are host processes. Signal zero observes
            // the launch PID without sending a signal or requiring root.
            return ::kill(static_cast<pid_t>(processPid), 0) == 0 || errno == EPERM;
#else
            throw std::runtime_error("tvOS process observation requires a local macOS simulator");
#endif
        } catch (const std::runtime_error&) {
            return false;
        }
    }
    void assertDefaultAutomationOff(const QString& instance, const QString& origin, const QString& ocr)
    {
        // Without a store of its own this start would update the bundled sources
        // from the public one, and the journey would run with another version.
        launchProduct({ "--instance=" + instance, "--provider-store=" + origin + '/' });
        const QString screenshot = QFileInfo(hostDescriptor).dir().filePath("mobile-default-startup.png");
        QElapsedTimer deadline;
        deadline.start();
        bool rendered = false;
        while (deadline.elapsed() < 60000) {
            if (!productRunning()) {
                propagateObservedCrash();
                throw std::runtime_error(
                    describeProductExit("actual mobile product exited during its normal UI startup").toStdString());
            }
            require(!QFileInfo::exists(screenshot) || QFile::remove(screenshot),
                "previous normal-startup screenshot could not be removed");
            if (kind == "android") {
                const QByteArray bytes = runTool({ "exec-out", "screencap", "-p" });
                QSaveFile file(screenshot);
                require(file.open(QIODevice::WriteOnly)
                        && file.setPermissions(QFileDevice::ReadOwner | QFileDevice::WriteOwner)
                        && file.write(bytes) == bytes.size() && file.commit(),
                    "actual normal Android UI screenshot could not be retained privately");
            } else {
                ownership("startup-screenshot", { { "directory", QFileInfo(hostDescriptor).absolutePath() } });
                require(QFile::setPermissions(screenshot, QFileDevice::ReadOwner | QFileDevice::WriteOwner),
                    "actual normal simulator UI screenshot could not be made private");
            }
            const QImage image(screenshot);
            require(!image.isNull(), "actual mobile normal-startup screenshot was not an image");
            for (const QString& segmentation : { QStringLiteral("11"), QStringLiteral("6") }) {
                const QByteArray text
                    = runOcr(ocr, { screenshot, "stdout", "-l", "eng", "--psm", segmentation }, environment);
                if (QString::fromUtf8(text).simplified().contains("Welcome to Spool", Qt::CaseInsensitive)) {
                    rendered = true;
                    break;
                }
            }
            if (rendered)
                break;
            turn(200);
        }
        require(rendered && productRunning(), "actual mobile normal launch did not render its product UI");
        if (kind == "android") {
            const QByteArray listing = runTool({ "shell", "-T", "run-as", bundle, "sh", "-c",
                "'if [ -d cache/spool-control ]; then find cache/spool-control -maxdepth 1 -name \"*.json\" -type f; "
                "fi'" });
            const auto files = QString::fromUtf8(listing).split('\n', Qt::SkipEmptyParts);
            require(files.size() <= 64, "normal app startup published excessive control discovery entries");
            for (const QString& name : files) {
                require(QFileInfo(name).fileName() != instance + ".json",
                    "actual mobile normal startup published its unrequested control descriptor");
                require(name.startsWith("cache/spool-control/") && name.endsWith(".json"),
                    "normal-startup discovery file escaped the private app cache");
                const auto entry
                    = QJsonDocument::fromJson(runTool({ "shell", "-T", "run-as", bundle, "cat", name })).object();
                require(entry["instance"] != instance && entry["pid"].toInteger() != processPid,
                    "actual mobile normal startup advertised an unrequested automation listener");
            }
        } else {
            const QDir registry(container + "/Library/Caches/spool-control");
            const QStringList files = registry.entryList({ "*.json" }, QDir::Files);
            require(files.size() <= 64, "normal app startup published excessive control discovery entries");
            for (const QString& name : files) {
                require(name != instance + ".json",
                    "actual mobile normal startup published its unrequested control descriptor");
                QFile file(registry.filePath(name));
                require(file.open(QIODevice::ReadOnly), "private normal-startup discovery entry could not be read");
                const auto entry = QJsonDocument::fromJson(file.read(4097)).object();
                require(entry["instance"] != instance && entry["pid"].toInteger() != processPid,
                    "actual mobile normal startup advertised an unrequested automation listener");
            }
        }
        stopProduct();
    }
    QJsonObject ownership(const QString& operation, const QJsonObject& value = {})
    {
        QFile capability(environment.value("SPOOL_E2E_DEVICE_JOURNEY_OWNER"));
        require(capability.open(QIODevice::ReadOnly) && capability.size() <= 4096,
            "mobile journey requires its private adapter ownership capability");
        const auto descriptor = QJsonDocument::fromJson(capability.readAll()).object();
        require(descriptor["format"].toInt() == 1 && descriptor["platform"] == kind
                && descriptor["token"].toString().size() == 64 && descriptor["nonce"].toString().size() == 32
                && descriptor["port"].toInt() > 0 && descriptor["port"].toInt() <= 65535,
            "private adapter ownership capability is invalid");
        QTcpSocket socket;
        socket.connectToHost(QHostAddress::LocalHost, descriptor["port"].toInt());
        require(socket.waitForConnected(5000), "mobile journey adapter ownership service is unavailable");
        const QJsonObject request { { "nonce", descriptor["nonce"] }, { "token", descriptor["token"] },
            { "operation", operation }, { "value", value } };
        const QByteArray bytes = QJsonDocument(request).toJson(QJsonDocument::Compact) + '\n';
        require(socket.write(bytes) == bytes.size(), "adapter ownership request could not be written");
        QElapsedTimer deadline;
        deadline.start();
        QByteArray response;
        while (!response.contains('\n') && deadline.elapsed() < 90000) {
            // Keep the production-provider fixture's event loop alive while
            // OS launch and real-controller readiness requests are in flight.
            turn(25);
            response += socket.readAll();
            require(response.size() <= 65536, "adapter ownership response exceeded its bound");
            if (socket.state() == QAbstractSocket::UnconnectedState)
                break;
        }
        const auto envelope = QJsonDocument::fromJson(response).object();
        if (!envelope["ok"].toBool()) {
            const auto error = envelope["error"].toString();
            require(!error.isEmpty(), "mobile journey adapter returned an invalid ownership response");
            const auto message = envelope["message"].toString();
            const auto detail = message.isEmpty() ? error : QStringLiteral("%1: %2").arg(error, message);
            throw std::runtime_error(
                QStringLiteral("mobile journey ownership %1 failed (%2)").arg(operation, detail).toStdString());
        }
        return envelope["result"].toObject();
    }
    QByteArray runTool(QStringList arguments)
    {
        return run(tool, QStringList { "-s", device } + arguments, environment, {}, 30000);
    }
    QString transferFrame(const QStringList& command, QByteArray *output)
    {
        try {
            const QByteArray bytes = run(tool, QStringList { "-s", device, "shell", "-T", "run-as", bundle } + command,
                environment, {}, 30000, true);
            if (output)
                *output = bytes;
            return {};
        } catch (const SubprocessFailed& failure) {
            // adb and run-as speak of the transport and the package. Drop any
            // path and keep the characters the device runner relays.
            static const QRegularExpression path(QStringLiteral("\\S*/\\S*"));
            static const QRegularExpression unrelayed(QStringLiteral("[^A-Za-z0-9 ,.:;()=_'\"-]+"));
            const QString detail = QString::fromUtf8(failure.standardError.left(400))
                                       .replace(path, QStringLiteral("(path)"))
                                       .replace(unrelayed, QStringLiteral(" "))
                                       .simplified()
                                       .left(160);
            return QStringLiteral("adb %1 %2: %3")
                .arg(command.first(),
                    failure.exitCode < 0 ? QStringLiteral("was killed")
                                         : QStringLiteral("exited %1").arg(failure.exitCode),
                    detail.isEmpty() ? QStringLiteral("no diagnostics") : detail);
        }
    }
    QString kind;
    QProcessEnvironment environment;
    QString hostDescriptor;
    QString device;
    QString tool;
    QString bundle;
    QString container;
    QString remoteScreenshot;
    qint64 processPid = 0;
    QDateTime launchTime;
    qint64 deviceLaunchEpoch = 0;
};
enum class TextPreprocess { Original, Neutral, Inverse, SmoothInverse, NeutralAdaptive, Positive, Adaptive };
struct Words {
    QString text;
    QList<qsizetype> starts;
    QList<QRect> rectangles;

    QRect phraseBounds(const QString& phrase) const
    {
        const qsizetype first = text.indexOf(phrase, 0, Qt::CaseInsensitive);
        if (first < 0)
            return {};
        const qsizetype last = first + phrase.size();
        QRect result;
        for (qsizetype index = 0; index < starts.size(); ++index) {
            const qsizetype end = index + 1 < starts.size() ? starts[index + 1] - 1 : text.size();
            if (starts[index] < last && end > first)
                result = result.united(rectangles[index]);
        }
        return result;
    }
};
// A control named by identity rather than by pixels: its objectName, the
// scoped model ID its card shows, or its exact label (accessible name, or a
// control's text/label), optionally inside a named subtree.
struct Target {
    QString objectName;
    QString itemId;
    QString label;
    QString within;
    bool contains = false;

    QStringList args() const
    {
        QStringList result;
        for (const auto& [option, value] : { std::pair { "--object", objectName }, std::pair { "--item", itemId },
                 std::pair { "--label", label }, std::pair { "--within", within } }) {
            if (!value.isEmpty())
                result << QString::fromLatin1(option) << value;
        }
        if (contains)
            result << "--contains";
        return result;
    }
    // Names only what the test chose; never a scoped ID or server value.
    QString describe() const
    {
        QString text = !label.isEmpty() ? '"' + label + '"' : !objectName.isEmpty() ? objectName : "card";
        if (!itemId.isEmpty() && !label.isEmpty())
            text += " card";
        return within.isEmpty() ? text : text + " in " + within;
    }
};
Target byLabel(const QString& label, const QString& within = {})
{
    return { {}, {}, label, within };
}
Target byObject(const QString& objectName, const QString& label = {})
{
    return { objectName, {}, label };
}
Target byItem(const QString& itemId, const QString& within = {})
{
    return { {}, itemId, {}, within };
}
// Slow simulators and emulated GPUs stall for seconds at a time. These are
// deadlines for conditions that are polled, never sleeps: a fast runner
// moves on as soon as the condition holds, and a hang still fails.
constexpr int AwaitTimeoutMs = 60000;
constexpr int SettleTimeoutMs = 120000;

class Journey final {
public:
    Journey(QString control, QProcessEnvironment environment, const QString& directory)
        : control(std::move(control))
        , environment(std::move(environment))
        , screenshotPath(directory + "/frame.png")
        , ocr(executable("SPOOL_E2E_TESSERACT", QStandardPaths::findExecutable("tesseract")))
    {
    }
    ~Journey()
    {
        if (app.state() != QProcess::NotRunning) {
            app.terminate();
            if (!finish(app, AwaitTimeoutMs))
                return;
        }
        if (killedOnTimeout || app.exitStatus() != QProcess::CrashExit)
            return;
        // A journey that already failed keeps its own reason.
        if (std::uncaught_exceptions() > 0)
            unwindingCleanupFailure = QStringLiteral("built Spool crashed (code=%1)").arg(app.exitCode());
        else
            propagateAppCrash();
    }
    // Ends the app in the middle of a film, when the most is still running.
    void quitDuringPlayback(const QString& itemId)
    {
        command({ "play", itemId, "--from-start" });
        await(
            [&] {
                const auto playback = state(true)["playback"].toObject();
                return playback["loaded"].toBool() && playback["ready"].toBool();
            },
            "the film to quit from did not play");
        const QString logPath = QFileInfo(screenshotPath).dir().filePath("app.stderr.log");
        const auto offset = QFileInfo(logPath).size();
        app.terminate();
        if (!finish(app, AwaitTimeoutMs,
                [this] { std::cerr << "app-journey-stack: " << blockedProcessSample().toStdString() << '\n'; })) {
            killedOnTimeout = true;
            // Print only known milestones, never a line of the application log.
            QFile log(logPath);
            const char *last = "no close request seen";
            if (log.open(QIODevice::ReadOnly) && log.seek(offset)) {
                while (!log.atEnd()) {
                    const auto line = log.readLine();
                    for (const char *step :
                        { "window close requested", "app: shutdown requested", "player: unloaded an mpv core",
                            "player: calling mpv_terminate_destroy", "player: mpv_terminate_destroy returned",
                            "aboutToQuit: stopping controllers", "aboutToQuit: clearing QML source",
                            "aboutToQuit: QML source cleared", "app.exec returned" })
                        if (line.contains(step))
                            last = step;
                }
            }
            throw std::runtime_error(std::string("built Spool did not quit during playback, last step: ") + last);
        }
        if (app.exitStatus() == QProcess::CrashExit)
            propagateAppCrash();
        // Also not zero when an mpv core hung and was left behind.
        require(app.exitCode() == 0, "built Spool did not quit cleanly during playback");
    }
    QImage display()
    {
        return device->display();
    }
    void leaveAndReturn()
    {
        device->leaveAndReturn();
    }
    void launch(
        const QString& executable, const QString& origin, const QString& deviceKind, const QStringList& media = {})
    {
        if (deviceKind.isEmpty()) {
            environment.insert("QT_FORCE_STDERR_LOGGING", "1");
            app.setProcessEnvironment(environment);
            const auto privateLog = [&](const char *name) {
                const QString path = QFileInfo(screenshotPath).dir().filePath(QString::fromLatin1(name));
                QFile file(path);
                require(file.open(QIODevice::WriteOnly)
                        && file.setPermissions(QFileDevice::ReadOwner | QFileDevice::WriteOwner),
                    "private app process log could not be created");
                return path;
            };
            app.setStandardOutputFile(privateLog("app.stdout.log"));
            app.setStandardErrorFile(privateLog("app.stderr.log"));
            app.setWorkingDirectory(QFileInfo(screenshotPath).absolutePath());
            app.start(executable,
                QStringList { "--instance", instance, "--data-dir", environment.value("SPOOL_DATA_HOME"),
                    "--provider-store", origin + '/' }
                    + media);
            require(app.waitForStarted(10000), "built Spool could not start");
        } else {
            device = std::make_unique<DeviceSession>(deviceKind, QFileInfo(screenshotPath).absolutePath(), environment);
            device->start(origin, instance, ocr);
        }
        QElapsedTimer waitingForWindow;
        await(
            [&] {
                const auto reply = command({ "status" }, {}, false);
                if (!reply["initialized"].toBool())
                    return false;
                if (reply["window"].toObject()["exposed"].toBool())
                    return true;
                if (!waitingForWindow.isValid())
                    waitingForWindow.start();
                require(waitingForWindow.elapsed() < 15000, "the window was never shown");
                return false;
            },
            "Spool did not initialize an exposed GPU window", 60000);
    }
    QJsonObject command(const QStringList& args, const QByteArray& input = {}, bool required = true,
        const QString& descriptorOverride = {}, QJsonObject *envelope = nullptr, bool observeAfterTimeout = false)
    {
        ensureRunning();
        QProcess process;
        process.setProcessEnvironment(environment);
        process.setStandardErrorFile(QProcess::nullDevice());
        const QStringList destination = !descriptorOverride.isEmpty()
            ? QStringList { "--descriptor", descriptorOverride }
            : device ? QStringList { "--descriptor", device->descriptorPath() }
                     : QStringList { "--instance", instance };
        QElapsedTimer requestClock;
        requestClock.start();
        // Match LocalControl::RequestTimeoutMs (10s) across both desktop and
        // mobile targets: CI runners using software OpenGL renderers (such as
        // Apple Software Renderer on macOS or emulated OpenGL ES on mobile)
        // share the main thread with playback setup/frames and can transiently
        // push a single control round-trip slightly past 5s.
        constexpr int commandTimeoutMs = 10000;
        process.start(control, destination + QStringList { "--timeout", QString::number(commandTimeoutMs) } + args);
        require(process.waitForStarted(5000), "built spoolet could not start");
        if (!input.isEmpty())
            process.write(input);
        process.closeWriteChannel();
        require(finish(process, commandTimeoutMs + 5000), "spoolet exceeded its deadline");
        const qint64 requestElapsedMs = requestClock.elapsed();
        ensureRunning();
        const auto response = QJsonDocument::fromJson(process.readAllStandardOutput()).object();
        const QString transportCode = response["error"].toObject()["code"].toString();
        const bool transportFailure = transportCode == "unavailable" || transportCode == "timeout"
            || transportCode == "closed" || transportCode == "invalid_response";
        if (device && transportFailure)
            device->propagateObservedCrash();
        // A device product can die without a crash report the journey can
        // read (SIGKILL, jetsam). Its sockets then close without a reply, so
        // record whether the process outlived the failed command.
        const bool productExited = device && transportFailure && !device->running();
        if (envelope)
            *envelope = response;
        if (!productExited && observeAfterTimeout && transportCode == "timeout"
            && response["error"].toObject()["message"] == "Instance did not complete command in time")
            return {};
        if ((required || productExited)
            && (process.exitStatus() != QProcess::NormalExit || process.exitCode() != 0 || !response["ok"].toBool())) {
            const QString code = response["error"].toObject()["code"].toString();
            const bool safeCode = code.size() <= 64 && std::all_of(code.cbegin(), code.cend(), [](QChar character) {
                return character == '_' || (character >= 'a' && character <= 'z');
            });
            // Client and server deadlines share the "timeout" code. Classify
            // only known protocol messages; never print an arbitrary payload.
            QString timeoutOrigin = QStringLiteral("unknown");
            if (code == "timeout") {
                const QString message = response["error"].toObject()["message"].toString();
                if (message == "Request did not complete before the server deadline")
                    timeoutOrigin = QStringLiteral("server");
                else if (message == "Command write timed out")
                    timeoutOrigin = QStringLiteral("client_write");
                else if (message == "Instance did not complete command in time")
                    timeoutOrigin = QStringLiteral("client_response");
            }
            if (code == "timeout" || code == "closed") {
                // A missed deadline is a stalled product thread, and a live
                // product that hung up has a main thread worth seeing. Record
                // it while the state is still current.
                std::cerr << "app-journey-stack: " << blockedProcessSample().toStdString() << '\n';
                if (keyboard.inputs)
                    std::cerr << "app-journey: " << keyboardTimings() << " before this " << args.value(0).toStdString()
                              << '\n';
            }
            QString detail;
            // A refused activation names what covers the control: component
            // types and object names, nothing from the provider.
            if (code == "blocked")
                detail = " " + response["error"].toObject()["message"].toString();
            if (args.value(0) == "screenshot" && code == "not_exposed") {
                const auto window = command({ "status" }, {}, false)["window"].toObject();
                detail = QString(" exposed=%1 width=%2 height=%3")
                             .arg(window["exposed"].toBool())
                             .arg(window["width"].toInt())
                             .arg(window["height"].toInt());
            }
            throw std::runtime_error(QString("production spoolet rejected %1 (exit=%2, code=%3, elapsed_ms=%4, "
                                             "timeout_origin=%5, product=%6)%7")
                    .arg(args.value(0))
                    .arg(process.exitCode())
                    .arg(safeCode ? code : QStringLiteral("invalid_response"))
                    .arg(requestElapsedMs)
                    .arg(timeoutOrigin)
                    .arg(productExited ? QStringLiteral("exited") : QStringLiteral("alive"))
                    .arg(detail)
                    .toStdString());
        }
        const QJsonObject result = response["ok"].toBool() ? response["result"].toObject() : QJsonObject {};
        if (result.contains("keyboardMs")) {
            ++keyboard.inputs;
            const auto typeMs = qint64(result["keyboardMs"].toDouble());
            if (typeMs > keyboard.slowestMs) {
                keyboard.slowestMs = typeMs;
                keyboard.slowestCommand = args.value(0);
            }
            keyboard.slowestAttachMs
                = std::max(keyboard.slowestAttachMs, qint64(result["keyboardAttachMs"].toDouble()));
        }
        return result;
    }
    // iOS measures each input it types through UIKit's keyboard: how long the
    // field waited for the keyboard, and how long insertText: held the GUI
    // thread, a Return's first-responder change included.
    std::string keyboardTimings() const
    {
        return QStringLiteral("ios keyboard inputs=%1 slowest_ms=%2 (%3) slowest_attach_ms=%4")
            .arg(keyboard.inputs)
            .arg(keyboard.slowestMs)
            .arg(keyboard.slowestCommand)
            .arg(keyboard.slowestAttachMs)
            .toStdString();
    }
    void assertControlBoundaries()
    {
        const QString genuine = device
            ? device->descriptorPath()
            : environment.value("SPOOL_DATA_HOME") + "/runtime/spool-control/" + instance + ".json";
        QFile input(genuine);
        require(input.open(QIODevice::ReadOnly), "actual app descriptor could not be read for the security control");
        QJsonObject forged = QJsonDocument::fromJson(input.read(4097)).object();
        require(forged["token"].toString().size() == 64, "actual app descriptor has no capability");
        forged.insert("token", QString(64, QLatin1Char('0')));
        const QString deniedPath = QFileInfo(genuine).dir().filePath("denied-capability.json");
        QSaveFile output(deniedPath);
        const QByteArray bytes = QJsonDocument(forged).toJson(QJsonDocument::Compact);
        require(output.open(QIODevice::WriteOnly)
                && output.setPermissions(QFileDevice::ReadOwner | QFileDevice::WriteOwner)
                && output.write(bytes) == bytes.size() && output.commit(),
            "negative capability could not be stored privately");
        QJsonObject envelope;
        command({ "text", "--stdin" }, "unauthorized-input", false, deniedPath, &envelope);
        require(!envelope["ok"].toBool() && envelope["error"].toObject()["code"] == "unauthorized",
            "actual app did not reject the wrong capability before text dispatch");
        command({ "text", "--stdin" }, "noneditable-input", false, {}, &envelope);
        require(!envelope["ok"].toBool() && envelope["error"].toObject()["code"] == "no_text_focus",
            "actual app accepted IME input without an editable focus");
        require(state()["initialized"].toBool(), "genuine control capability stopped working after denial");
    }
    void text(const QString& value, bool activateTvField = false)
    {
        const auto input = value.toUtf8();
        await(
            [&] {
                QJsonObject response;
                try {
                    const auto result = command({ "text", "--stdin" }, input, true, {}, &response);
                    require(result["accepted"].toBool(), "focused editable field did not accept production IME input");
                    // iOS says whether UIKit's keyboard path typed it.
                    if (result.contains("keyboard") && !result["keyboard"].toBool())
                        std::cerr << "app-journey: iOS text bypassed UIKit's keyboard: the window never became key\n";
                } catch (const std::exception&) {
                    if (!activateTvField || response["error"].toObject()["code"] != "no_text_focus")
                        throw;
                    // The TV focus ring can belong to the row while its editor is inactive.
                    // The rejection precedes dispatch, so pressing Select and retrying cannot duplicate text.
                    command({ "key", "ok" });
                    return false;
                }
                return true;
            },
            "could not enter text in the intended form field", 5000);
    }
    QJsonObject state(bool observeAfterTimeout = false)
    {
        return command({ "state" }, {}, true, {}, nullptr, observeAfterTimeout);
    }
    QImage capture(bool video = false)
    {
        QJsonObject result;
        // A frame that could not be moved off the device is captured again
        // within this deadline; only a failure that outlasts it fails.
        QString transferFailure;
        int transferFailures = 0;
        const auto transferred = [&](const QString& failure) {
            transferFailure = failure;
            if (failure.isEmpty())
                return true;
            if (++transferFailures <= 3)
                std::cerr << "app-journey: frame transfer failed, capturing again: " << failure.toStdString() << '\n';
            return false;
        };
        try {
            await(
                [&] {
                    const auto window = state(true)["window"].toObject();
                    if (!window["exposed"].toBool() || window["width"].toInt() <= 0 || window["height"].toInt() <= 0)
                        return false;
                    for (const QString& previous : { screenshotPath })
                        require(!QFileInfo::exists(previous) || QFile::remove(previous),
                            "previous host screenshot could not be removed");
                    if (device && !transferred(device->deleteScreenshot()))
                        return false;
                    QJsonObject response;
                    try {
                        result = command({ "screenshot", device ? device->screenshotPath() : screenshotPath }, {}, true,
                            {}, &response);
                    } catch (const std::exception&) {
                        // Exposure can change between separate IPC requests while
                        // the real platform replaces a startup/fullscreen surface.
                        // All other failures keep the command's safe deadline/code
                        // diagnostics rather than losing the failing capture stage.
                        if (response["error"].toObject()["code"] != "not_exposed")
                            throw;
                        return false;
                    }
                    return !device || transferred(device->pullScreenshot(screenshotPath));
                },
                "actual product window did not expose and capture a rendered framebuffer");
        } catch (const std::runtime_error& error) {
            if (transferFailure.isEmpty())
                throw;
            throw std::runtime_error(std::string(error.what()) + " (frame transfer failed "
                + std::to_string(transferFailures) + " times; last: " + transferFailure.toStdString() + ")");
        }
        require(result["frameAwaited"].toBool(), "capture did not await a rendered frame");
        if (video)
            require(result["videoIncluded"].toBool(), "capture excludes native video; cannot claim GPU frame proof");
        capturedState = result["state"].toObject();
        QImage image(screenshotPath);
        require(!image.isNull(), "rendered screenshot is missing");
        if (device) {
            const auto window = capturedState["window"].toObject();
            const double ratio = window["devicePixelRatio"].toDouble();
            require(ratio > 0.0 && window["width"].toInt() > 0 && window["height"].toInt() > 0
                    && image.width() == qRound(window["width"].toInt() * ratio)
                    && image.height() == qRound(window["height"].toInt() * ratio)
                    && image.width() == result["width"].toInt() && image.height() == result["height"].toInt(),
                "mobile capture must match the actual exposed window's physical framebuffer dimensions");
        } else {
            require(image.width() >= 640 && image.height() >= 360, "desktop rendered screenshot is too small");
        }
        return image;
    }
    QList<Words> words(const QString& imagePath, int mode, const QPoint& origin = {},
        TextPreprocess preprocess = TextPreprocess::Original)
    {
        QString inputPath = imagePath;
        const bool neutralText = preprocess == TextPreprocess::Neutral;
        const bool highContrast = preprocess == TextPreprocess::Inverse;
        const bool smoothInverse = preprocess == TextPreprocess::SmoothInverse;
        const bool neutralAdaptive = preprocess == TextPreprocess::NeutralAdaptive;
        const bool positiveContrast = preprocess == TextPreprocess::Positive;
        const bool adaptiveContrast = preprocess == TextPreprocess::Adaptive;
        const bool needsPreprocess
            = neutralText || highContrast || smoothInverse || neutralAdaptive || positiveContrast || adaptiveContrast;
        const int linePadding = mode == 7 && smoothInverse ? 16 : 0;
        int scale = mode == 7                                                                       ? 4
            : mode == 6 || smoothInverse || neutralAdaptive || positiveContrast || adaptiveContrast ? 2
                                                                                                    : 1;
        QImage image(imagePath);
        require(!image.isNull(), "captured OCR image could not be read");
        qreal sourceScale = 1.0;
        if (device && std::max(image.width(), image.height()) >= 2000) {
            // DPR-3 simulator captures contain far more pixels than OCR needs.
            // Keep the full-resolution visual evidence and map recognized
            // bounds back to it after a single 2x downsample.
            image
                = image.scaled(image.width() / 2, image.height() / 2, Qt::IgnoreAspectRatio, Qt::SmoothTransformation);
            sourceScale = 0.5;
            scale = 1;
            inputPath = imagePath + QStringLiteral(".ocr-base.png");
            QSaveFile base(inputPath);
            require(base.open(QIODevice::WriteOnly)
                    && base.setPermissions(QFileDevice::ReadOwner | QFileDevice::WriteOwner) && image.save(&base, "PNG")
                    && base.commit(),
                "captured OCR image could not be downsampled");
        } else if (std::max(image.width(), image.height()) >= 2000) {
            scale = 1;
        }
        if (scale > 1 || needsPreprocess) {
            // Small captions beside a focus outline can be omitted even by
            // text-block segmentation. Resample only the actual framebuffer;
            // recognized bounds below return to its physical pixel space.
            if (neutralText) {
                // Chromatic artwork and focus outlines can merge with neutral
                // glyphs. Remove only that noise; never synthesize label pixels.
                image = image.convertToFormat(QImage::Format_RGB32);
                for (int y = 0; y < image.height(); ++y) {
                    auto *pixels = reinterpret_cast<QRgb *>(image.scanLine(y));
                    for (int x = 0; x < image.width(); ++x) {
                        const QRgb pixel = pixels[x];
                        if (std::max({ qRed(pixel), qGreen(pixel), qBlue(pixel) })
                                - std::min({ qRed(pixel), qGreen(pixel), qBlue(pixel) })
                            > 32)
                            pixels[x] = qRgb(0, 0, 0);
                    }
                }
            }
            if (positiveContrast || adaptiveContrast) {
                // Preserve standard BT.601 luma for adaptive thresholding, or
                // isolate dark captions inside bright/coloured controls onto a
                // clean white canvas so dark-theme backgrounds cannot invert OCR.
                const QImage source = image.convertToFormat(QImage::Format_RGB32);
                const int width = source.width();
                const int height = source.height();
                image = QImage(width, height, QImage::Format_Grayscale8);
                if (adaptiveContrast) {
                    for (int y = 0; y < height; ++y) {
                        const auto *sourcePixels = reinterpret_cast<const QRgb *>(source.constScanLine(y));
                        auto *pixels = image.scanLine(y);
                        for (int x = 0; x < width; ++x) {
                            const QRgb pixel = sourcePixels[x];
                            pixels[x] = (77 * qRed(pixel) + 150 * qGreen(pixel) + 29 * qBlue(pixel) + 128) >> 8;
                        }
                    }
                } else {
                    std::vector<uint8_t> lumas(size_t(width) * size_t(height));
                    std::vector<uint8_t> insideH(size_t(width) * size_t(height), 0);
                    constexpr int kBrightLuma = 96;
                    constexpr int kMaxStrokeH = 24;
                    constexpr int kMaxStrokeV = 18;
                    for (int y = 0; y < height; ++y) {
                        const auto *sourcePixels = reinterpret_cast<const QRgb *>(source.constScanLine(y));
                        const size_t row = size_t(y) * size_t(width);
                        int lastBright = -kMaxStrokeH - 1;
                        for (int x = 0; x < width; ++x) {
                            const QRgb pixel = sourcePixels[x];
                            const uint8_t luma
                                = uint8_t((77 * qRed(pixel) + 150 * qGreen(pixel) + 29 * qBlue(pixel) + 128) >> 8);
                            lumas[row + size_t(x)] = luma;
                            if (luma >= kBrightLuma)
                                lastBright = x;
                            if (x - lastBright <= kMaxStrokeH)
                                insideH[row + size_t(x)] = 1;
                        }
                        int nextBright = width + kMaxStrokeH + 1;
                        for (int x = width - 1; x >= 0; --x) {
                            if (lumas[row + size_t(x)] >= kBrightLuma)
                                nextBright = x;
                            if (nextBright - x > kMaxStrokeH)
                                insideH[row + size_t(x)] = 0;
                        }
                    }
                    std::vector<uint8_t> insideV(size_t(width) * size_t(height), 0);
                    for (int x = 0; x < width; ++x) {
                        int lastBright = -kMaxStrokeV - 1;
                        for (int y = 0; y < height; ++y) {
                            const size_t idx = size_t(y) * size_t(width) + size_t(x);
                            if (lumas[idx] >= kBrightLuma)
                                lastBright = y;
                            if (y - lastBright <= kMaxStrokeV)
                                insideV[idx] = 1;
                        }
                        int nextBright = height + kMaxStrokeV + 1;
                        for (int y = height - 1; y >= 0; --y) {
                            const size_t idx = size_t(y) * size_t(width) + size_t(x);
                            if (lumas[idx] >= kBrightLuma)
                                nextBright = y;
                            if (nextBright - y > kMaxStrokeV)
                                insideV[idx] = 0;
                        }
                    }
                    for (int y = 0; y < height; ++y) {
                        const size_t row = size_t(y) * size_t(width);
                        auto *pixels = image.scanLine(y);
                        for (int x = 0; x < width; ++x) {
                            const size_t idx = row + size_t(x);
                            if (insideH[idx] || insideV[idx]) {
                                const int luma = lumas[idx];
                                // Keep anti-aliased glyph edges on mid-bright accent buttons
                                // (luma ~120) intact instead of clipping them to pure white.
                                const int scaled = (luma - 20) * 255 / (180 - 20);
                                pixels[x] = uint8_t(std::clamp(scaled, 0, 255));
                            } else {
                                pixels[x] = 255;
                            }
                        }
                    }
                }
            } else if (smoothInverse) {
                // Preserve anti-aliased light glyphs on dark controls (e.g.
                // flat buttons on compact mobile viewports) by smoothly mapping
                // dark theme surfaces to white ink background.
                const QImage source = image.convertToFormat(QImage::Format_RGB32);
                const int w = source.width();
                const int h = source.height();
                image = QImage(w, h, QImage::Format_Grayscale8);
                int minimumLuma = 255;
                int maximumLuma = 0;
                for (int y = 0; y < h; ++y) {
                    const auto *sourcePixels = reinterpret_cast<const QRgb *>(source.constScanLine(y));
                    auto *pixels = image.scanLine(y);
                    for (int x = 0; x < w; ++x) {
                        const QRgb pixel = sourcePixels[x];
                        const int luma = (77 * qRed(pixel) + 150 * qGreen(pixel) + 29 * qBlue(pixel) + 128) >> 8;
                        if (linePadding) {
                            minimumLuma = std::min(minimumLuma, luma);
                            maximumLuma = std::max(maximumLuma, luma);
                            pixels[x] = uint8_t(luma);
                        } else {
                            const int scaled = (180 - luma) * 255 / (180 - 40);
                            pixels[x] = uint8_t(std::clamp(scaled, 0, 255));
                        }
                    }
                }
                if (linePadding) {
                    const int range = std::max(1, maximumLuma - minimumLuma);
                    for (int y = 0; y < h; ++y) {
                        auto *pixels = image.scanLine(y);
                        for (int x = 0; x < w; ++x)
                            pixels[x] = uint8_t((maximumLuma - pixels[x]) * 255 / range);
                    }
                }
            } else if (neutralAdaptive) {
                // Erase chromatic video bands and accent focus outlines to pure
                // white, invert neutral text (including dim muted detail rows)
                // onto a clean white canvas, and pair with Sauvola local
                // thresholding so both unfocused and focused rows read cleanly.
                const QImage source = image.convertToFormat(QImage::Format_RGB32);
                const int w = source.width();
                const int h = source.height();
                const int maxDim = std::max(w, h);
                scale = maxDim < 960 ? 4 : (maxDim < 2000 ? 2 : 1);
                image = QImage(w, h, QImage::Format_Grayscale8);
                for (int y = 0; y < h; ++y) {
                    const auto *sourcePixels = reinterpret_cast<const QRgb *>(source.constScanLine(y));
                    auto *pixels = image.scanLine(y);
                    for (int x = 0; x < w; ++x) {
                        const QRgb pixel = sourcePixels[x];
                        const int r = qRed(pixel);
                        const int g = qGreen(pixel);
                        const int b = qBlue(pixel);
                        if (std::max({ r, g, b }) - std::min({ r, g, b }) > 48) {
                            pixels[x] = 255;
                        } else {
                            const int luma = (77 * r + 150 * g + 29 * b + 128) >> 8;
                            const int scaled = (160 - luma) * 255 / (160 - 32);
                            pixels[x] = uint8_t(std::clamp(scaled, 0, 255));
                        }
                    }
                }
                // Strip long straight axis-aligned rules (e.g. TV-mode neutral
                // white focus frames around buttons like Close) that invert to
                // solid closed black boxes and cause Tesseract to drop short
                // enclosed captions on both sparse and block segmentation.
                const int minRuleLength = std::max(44, maxDim / 50);
                std::vector<uint8_t> eraseRule(size_t(w) * size_t(h), 0);
                for (int y = 0; y < h; ++y) {
                    const auto *row = image.constScanLine(y);
                    const size_t rowOffset = size_t(y) * size_t(w);
                    int x = 0;
                    while (x < w) {
                        while (x < w && row[x] >= 160)
                            ++x;
                        const int start = x;
                        while (x < w && row[x] < 160)
                            ++x;
                        if (x - start >= minRuleLength) {
                            for (int k = start; k < x; ++k)
                                eraseRule[rowOffset + size_t(k)] = 1;
                        }
                    }
                }
                for (int x = 0; x < w; ++x) {
                    int y = 0;
                    while (y < h) {
                        while (y < h && image.constScanLine(y)[x] >= 160)
                            ++y;
                        const int start = y;
                        while (y < h && image.constScanLine(y)[x] < 160)
                            ++y;
                        if (y - start >= minRuleLength) {
                            for (int k = start; k < y; ++k)
                                eraseRule[size_t(k) * size_t(w) + size_t(x)] = 1;
                        }
                    }
                }
                for (int y = 0; y < h; ++y) {
                    auto *row = image.scanLine(y);
                    const size_t rowOffset = size_t(y) * size_t(w);
                    for (int x = 0; x < w; ++x) {
                        if (!eraseRule[rowOffset + size_t(x)])
                            continue;
                        row[x] = 255;
                        if (y > 0)
                            image.scanLine(y - 1)[x] = 255;
                        if (y + 1 < h)
                            image.scanLine(y + 1)[x] = 255;
                        if (x > 0)
                            row[x - 1] = 255;
                        if (x + 1 < w)
                            row[x + 1] = 255;
                    }
                }
            } else if (highContrast) {
                // Focused rows can defeat page segmentation even after scaling.
                // Preserve their actual light glyphs against a binary background.
                image = image.convertToFormat(QImage::Format_Grayscale8);
                for (int y = 0; y < image.height(); ++y) {
                    auto *pixels = image.scanLine(y);
                    for (int x = 0; x < image.width(); ++x)
                        pixels[x] = pixels[x] > 64 ? 0 : 255;
                }
            }
            inputPath += adaptiveContrast ? QStringLiteral(".ocr-adaptive.png")
                : positiveContrast        ? QStringLiteral(".ocr-positive.png")
                : neutralAdaptive         ? QStringLiteral(".ocr-neutral-adaptive.png")
                : smoothInverse           ? QStringLiteral(".ocr-smooth-inverse.png")
                : highContrast            ? QStringLiteral(".ocr-contrast.png")
                : neutralText             ? QStringLiteral(".ocr-neutral.png")
                                          : QStringLiteral(".ocr.png");
            // Upscale smooth grayscale passes 2x with a separable Catmull-Rom
            // kernel instead of Qt's bilinear filter, which smears 1px strokes
            // at 8-9px glyph heights on compact mobile viewports.
            const auto catmullUpscale2x = [](const QImage& mapped) {
                const int w = mapped.width();
                const int h = mapped.height();
                // Pixel-center-aligned 2x Catmull-Rom (t = +-0.25 => [-3, 29, 111, -9] / 128).
                const auto catmullQuarter = [](int far, int near, int center, int opposite) -> uint8_t {
                    return uint8_t(std::clamp((-3 * far + 29 * near + 111 * center - 9 * opposite + 64) >> 7, 0, 255));
                };
                QImage horiz(w * 2, h, QImage::Format_Grayscale8);
                for (int y = 0; y < h; ++y) {
                    const auto *src = mapped.constScanLine(y);
                    auto *dst = horiz.scanLine(y);
                    for (int x = 0; x < w; ++x) {
                        const int xm2 = std::max(0, x - 2);
                        const int xm1 = std::max(0, x - 1);
                        const int xp1 = std::min(w - 1, x + 1);
                        const int xp2 = std::min(w - 1, x + 2);
                        dst[2 * x] = catmullQuarter(src[xm2], src[xm1], src[x], src[xp1]);
                        dst[2 * x + 1] = catmullQuarter(src[xp2], src[xp1], src[x], src[xm1]);
                    }
                }
                QImage upscaled(w * 2, h * 2, QImage::Format_Grayscale8);
                for (int y = 0; y < h; ++y) {
                    const auto *rm2 = horiz.constScanLine(std::max(0, y - 2));
                    const auto *rm1 = horiz.constScanLine(std::max(0, y - 1));
                    const auto *rc = horiz.constScanLine(y);
                    const auto *rp1 = horiz.constScanLine(std::min(h - 1, y + 1));
                    const auto *rp2 = horiz.constScanLine(std::min(h - 1, y + 2));
                    auto *even = upscaled.scanLine(2 * y);
                    auto *odd = upscaled.scanLine(2 * y + 1);
                    for (int x = 0; x < w * 2; ++x) {
                        even[x] = catmullQuarter(rm2[x], rm1[x], rc[x], rp1[x]);
                        odd[x] = catmullQuarter(rp2[x], rp1[x], rc[x], rm1[x]);
                    }
                }
                return upscaled;
            };
            const auto catmullUpscale4x = [](const QImage& mapped) {
                const int w = mapped.width();
                const int h = mapped.height();
                // Pixel-center-aligned 4x Catmull-Rom:
                // t = 3/8 => [-45, 399, 745, -75] / 1024; t = 1/8 => [-7, 93, 987, -49] / 1024.
                const auto catmullThreeEighths = [](int far, int near, int center, int opposite) -> uint8_t {
                    return uint8_t(
                        std::clamp((-45 * far + 399 * near + 745 * center - 75 * opposite + 512) >> 10, 0, 255));
                };
                const auto catmullOneEighth = [](int far, int near, int center, int opposite) -> uint8_t {
                    return uint8_t(
                        std::clamp((-7 * far + 93 * near + 987 * center - 49 * opposite + 512) >> 10, 0, 255));
                };
                QImage horiz(w * 4, h, QImage::Format_Grayscale8);
                for (int y = 0; y < h; ++y) {
                    const auto *src = mapped.constScanLine(y);
                    auto *dst = horiz.scanLine(y);
                    for (int x = 0; x < w; ++x) {
                        const int xm2 = std::max(0, x - 2);
                        const int xm1 = std::max(0, x - 1);
                        const int xp1 = std::min(w - 1, x + 1);
                        const int xp2 = std::min(w - 1, x + 2);
                        dst[4 * x] = catmullThreeEighths(src[xm2], src[xm1], src[x], src[xp1]);
                        dst[4 * x + 1] = catmullOneEighth(src[xm2], src[xm1], src[x], src[xp1]);
                        dst[4 * x + 2] = catmullOneEighth(src[xp2], src[xp1], src[x], src[xm1]);
                        dst[4 * x + 3] = catmullThreeEighths(src[xp2], src[xp1], src[x], src[xm1]);
                    }
                }
                QImage upscaled(w * 4, h * 4, QImage::Format_Grayscale8);
                for (int y = 0; y < h; ++y) {
                    const auto *rm2 = horiz.constScanLine(std::max(0, y - 2));
                    const auto *rm1 = horiz.constScanLine(std::max(0, y - 1));
                    const auto *rc = horiz.constScanLine(y);
                    const auto *rp1 = horiz.constScanLine(std::min(h - 1, y + 1));
                    const auto *rp2 = horiz.constScanLine(std::min(h - 1, y + 2));
                    auto *row0 = upscaled.scanLine(4 * y);
                    auto *row1 = upscaled.scanLine(4 * y + 1);
                    auto *row2 = upscaled.scanLine(4 * y + 2);
                    auto *row3 = upscaled.scanLine(4 * y + 3);
                    for (int x = 0; x < w * 4; ++x) {
                        row0[x] = catmullThreeEighths(rm2[x], rm1[x], rc[x], rp1[x]);
                        row1[x] = catmullOneEighth(rm2[x], rm1[x], rc[x], rp1[x]);
                        row2[x] = catmullOneEighth(rp2[x], rp1[x], rc[x], rm1[x]);
                        row3[x] = catmullThreeEighths(rp2[x], rp1[x], rc[x], rm1[x]);
                    }
                }
                return upscaled;
            };
            QSaveFile file(inputPath);
            QImage output = (smoothInverse || neutralAdaptive || positiveContrast)
                ? (scale == 4          ? catmullUpscale4x(image)
                          : scale == 2 ? catmullUpscale2x(image)
                                       : image)
                : (scale == 1 ? image
                              : image.scaled(image.width() * scale, image.height() * scale, Qt::IgnoreAspectRatio,
                                    Qt::SmoothTransformation));
            if (linePadding) {
                QImage padded(
                    output.width() + 2 * linePadding, output.height() + 2 * linePadding, QImage::Format_RGB32);
                padded.fill(Qt::white);
                QPainter painter(&padded);
                painter.drawImage(linePadding, linePadding, output);
                painter.end();
                output = std::move(padded);
            }
            require(file.open(QIODevice::WriteOnly)
                    && file.setPermissions(QFileDevice::ReadOwner | QFileDevice::WriteOwner)
                    && output.save(&file, "PNG") && file.commit(),
                "captured OCR image could not be normalized");
        }
        QStringList arguments { inputPath, "stdout", "-l", "eng", "--psm", QString::number(mode) };
        if (adaptiveContrast || neutralAdaptive)
            arguments << "-c" << "thresholding_method=2";
        arguments << "tsv";
        const QByteArray tsv = runOcr(ocr, arguments, environment);
        QList<Words> lines;
        QString previous;
        for (const QByteArray& row : tsv.split('\n')) {
            const auto fields = row.split('\t');
            if (fields.size() < 12 || fields[0] != "5" || fields[11].trimmed().isEmpty())
                continue;
            const QString key = QString::fromLatin1(fields[1] + ':' + fields[2] + ':' + fields[3] + ':' + fields[4]);
            const qreal combinedScale = scale * sourceScale;
            const QRect bounds = QRectF((fields[6].toDouble() - linePadding) / combinedScale + origin.x(),
                (fields[7].toDouble() - linePadding) / combinedScale + origin.y(), fields[8].toDouble() / combinedScale,
                fields[9].toDouble() / combinedScale)
                                     .toAlignedRect();
            if (key != previous) {
                lines.append(Words {});
                previous = key;
            }
            auto& line = lines.last();
            if (!line.text.isEmpty())
                line.text += ' ';
            line.starts.append(line.text.size());
            line.rectangles.append(bounds);
            line.text += QString::fromUtf8(fields[11]).trimmed();
        }
        return lines;
    }
    // OCR of the whole rendered frame. Navigation never depends on it: it is
    // kept only where the point is that text actually reaches the screen.
    void label(const QString& text)
    {
        QString lastObserved;
        const std::string failure = "expected user-visible label was not rendered: " + text.toStdString();
        const auto summarize = [](const QList<Words>& lines) {
            QString summary;
            for (const auto& line : lines) {
                if (line.text.isEmpty() || line.text.contains(QStringLiteral("://")))
                    continue;
                QString clean;
                for (const QChar ch : line.text) {
                    if (ch.isLetterOrNumber() || ch == QLatin1Char(' ') || ch == QLatin1Char('-')
                        || ch == QLatin1Char(':'))
                        clean += ch;
                }
                clean = clean.simplified();
                if (clean.isEmpty())
                    continue;
                if (!summary.isEmpty())
                    summary += QStringLiteral("; ");
                summary += clean;
                if (summary.size() >= 150) {
                    summary.truncate(150);
                    break;
                }
            }
            return summary;
        };
        const auto locate = [&](const QList<Words>& lines) {
            for (const auto& line : lines) {
                if (line.text.compare(text, Qt::CaseInsensitive) == 0)
                    return line.phraseBounds(text);
            }
            for (const auto& line : lines) {
                const QRect bounds = line.phraseBounds(text);
                if (!bounds.isEmpty())
                    return bounds;
            }
            for (qsizetype index = 0; index + 1 < lines.size(); ++index) {
                const auto& first = lines[index];
                const auto& second = lines[index + 1];
                if (first.rectangles.isEmpty() || second.rectangles.isEmpty())
                    continue;
                QRect firstBox;
                for (const QRect& rect : first.rectangles)
                    firstBox = firstBox.united(rect);
                QRect secondBox;
                for (const QRect& rect : second.rectangles)
                    secondBox = secondBox.united(rect);
                const int maxHeight = std::max(firstBox.height(), secondBox.height());
                if (secondBox.top() < firstBox.top() || secondBox.top() - firstBox.bottom() > maxHeight * 2)
                    continue;
                Words combined = first;
                const qsizetype offset = combined.text.size() + 1;
                combined.text += QLatin1Char(' ') + second.text;
                for (qsizetype w = 0; w < second.starts.size(); ++w) {
                    combined.starts.append(offset + second.starts[w]);
                    combined.rectangles.append(second.rectangles[w]);
                }
                const QRect bounds = combined.phraseBounds(text);
                if (!bounds.isEmpty())
                    return bounds;
            }
            return QRect {};
        };
        try {
            await(
                [&] {
                    capture();
                    const QString imagePath = screenshotPath;
                    const QPoint origin;
                    const QList<Words> primaryLines = words(imagePath, 11, origin);
                    lastObserved = summarize(primaryLines);
                    QRect candidate = locate(primaryLines);
                    // Sparse-page segmentation can omit text touching a focus outline.
                    // Read the same real frame as a text block rather than accepting a
                    // larger heading's unrelated hit region or manufacturing a label.
                    if (candidate.isEmpty())
                        candidate = locate(words(imagePath, 6));
                    if (candidate.isEmpty())
                        candidate = locate(words(imagePath, 6, origin, TextPreprocess::Neutral));
                    if (candidate.isEmpty())
                        candidate = locate(words(imagePath, 6, origin, TextPreprocess::Inverse));
                    if (candidate.isEmpty())
                        candidate = locate(words(imagePath, 11, origin, TextPreprocess::SmoothInverse));
                    if (candidate.isEmpty())
                        candidate = locate(words(imagePath, 6, origin, TextPreprocess::SmoothInverse));
                    if (candidate.isEmpty())
                        candidate = locate(words(imagePath, 11, origin, TextPreprocess::NeutralAdaptive));
                    if (candidate.isEmpty())
                        candidate = locate(words(imagePath, 6, origin, TextPreprocess::NeutralAdaptive));
                    if (candidate.isEmpty()) {
                        const QList<Words> positiveLines = words(imagePath, 11, origin, TextPreprocess::Positive);
                        candidate = locate(positiveLines);
                        if (candidate.isEmpty())
                            candidate = locate(words(imagePath, 6, origin, TextPreprocess::Positive));
                        if (candidate.isEmpty() && lastObserved.isEmpty())
                            // Dark-on-light isolation turns a dark theme's
                            // light glyphs into noise. Report it only when the
                            // unprocessed frame read as nothing at all.
                            lastObserved = QStringLiteral("pos: ") + summarize(positiveLines);
                    }
                    if (candidate.isEmpty())
                        candidate = locate(words(imagePath, 11, origin, TextPreprocess::Adaptive));
                    if (candidate.isEmpty())
                        candidate = locate(words(imagePath, 3, origin, TextPreprocess::Adaptive));
                    return !candidate.isEmpty();
                },
                failure.c_str());
        } catch (const std::runtime_error& error) {
            if (!lastObserved.isEmpty())
                throw std::runtime_error(std::string(error.what()) + " (observed: " + lastObserved.toStdString() + ")");
            throw;
        }
    }
    void openLibrary(const QString& title)
    {
        try {
            activate(byLabel(title, "libraryMediaRow"));
        } catch (const std::exception& error) {
            throw std::runtime_error(std::string(error.what()) + ' ' + sourceState().toStdString());
        }
        awaitRoute("libraryGrid", "actual library-card activation did not navigate to its browse page");
        await([&] { return !state()["browseLoading"].toBool(); }, "the opened library did not finish browsing");
    }
    // What Home is built from: the libraries the app published, consecutive
    // listings that missed an account, and each account's module and state.
    QString sourceState()
    {
        QJsonObject current;
        try {
            current = state(true);
        } catch (const std::exception&) {
            return QStringLiteral("(source state unavailable)");
        }
        QStringList accounts;
        for (const auto& value : current["accounts"].toArray()) {
            const auto account = value.toObject();
            accounts << QStringLiteral("%1:%2%3%4")
                            .arg(account["moduleId"].toString(), account["connectionState"].toString(),
                                account["enabled"].toBool() ? QString() : QStringLiteral(",disabled"),
                                account["browsed"].toBool() ? QString() : QStringLiteral(",not-browsed"));
        }
        return QStringLiteral("(libraries=%1, library_retries=%2, home_loading=%3, app_error=%4, accounts=[%5])")
            .arg(current["libraries"].toInt(-1))
            .arg(current["libraryRetries"].toInt(-1))
            .arg(current["homeLoading"].toBool())
            .arg(current["appError"].toBool())
            .arg(accounts.join(QStringLiteral(", ")));
    }
    QString openLibraryFilters()
    {
        // Compact libraries render this control as an icon without a text label.
        activate(byObject("libraryFilterButton"));
        settle("after opening library filters");
        // A sheet leaves the menu loader. A popup stays inside it, next to
        // a toolbar button with the same "Clear all filters" label.
        return find(byObject("menuSheetScrim"))["inView"].toInt() ? QString() : QStringLiteral("libraryFilterMenu");
    }
    void openPlaybackSettings()
    {
        if (qEnvironmentVariable("SPOOL_E2E_ANDROID_TV") == "1") {
            // Use the real on-screen gear after revealing the controls.
            await(
                [&] {
                    command({ "key", "up" });
                    return find(byObject("playerSettingsButton"))["inView"].toInt() == 1;
                },
                "Android TV transport controls did not reveal the Playback settings button");
            activate(byObject("playerSettingsButton"));
            return;
        }
        // Up saturates at Back, Down reaches the timeline and the actions,
        // and Right saturates at Playback settings.
        for (int step = 0; step < 3; ++step)
            command({ "key", "up" });
        command({ "key", "down" });
        command({ "key", "down" });
        for (int step = 0; step < 12; ++step)
            command({ "key", "right" });
        command({ "key", "ok" });
    }
    void selectAndroidTvRepeatCurrent()
    {
        command({ "pointer", "move", "8", "8" });
        // Exercise the same focus sequence on native builds. Device runs must
        // still deliver real Android key events through the emulator.
        const auto remoteKey = [this](const QString& androidKey, const QString& nativeKey) {
            if (device)
                device->androidTvRemoteKey(androidKey);
            else
                command({ "key", nativeKey });
        };
        const auto waitForFocus = [this](int expected, const char *message) {
            int focused = -1;
            try {
                await(
                    [&] {
                        const auto menu = state()["visual"].toObject()["playerOptions"].toObject();
                        focused = menu["repeatFocusIndex"].toInt(-1);
                        return focused == expected;
                    },
                    message);
            } catch (const std::exception& error) {
                throw std::runtime_error(QStringLiteral("%1 (focused index=%2, expected=%3)")
                        .arg(QString::fromUtf8(error.what()))
                        .arg(focused)
                        .arg(expected)
                        .toStdString());
            }
        };
        waitForFocus(0, "Android TV Repeat menu did not focus Off");
        remoteKey("KEYCODE_DPAD_DOWN", "down");
        waitForFocus(1, "Android TV remote did not focus Repeat queue");
        remoteKey("KEYCODE_DPAD_DOWN", "down");
        waitForFocus(2, "Android TV remote did not focus Repeat current item");
        expect(byLabel("Repeat current item", "playerOptionMenu"));
        remoteKey("KEYCODE_DPAD_CENTER", "ok");
        await([&] { return !state()["visual"].toObject().contains("playerOptions"); },
            "Android TV remote did not accept the focused repeat option");
        openPlaybackSettings();
        expect(byObject("playerRepeatDetail", "Current item"), true);
        remoteKey("KEYCODE_BACK", "back");
        await([&] { return !state()["visual"].toObject().contains("playerOptions"); },
            "Android TV remote did not dismiss playback settings");
    }
    void pauseForObservation(const char *message)
    {
        QJsonObject playback;
        int observations = 0;
        int timeouts = 0;
        QElapsedTimer lastObservation;
        lastObservation.start();
        try {
            await(
                [&] {
                    playback = state(true)["playback"].toObject();
                    require(!playback["failed"].toBool(), "playback failed before it could be paused");
                    if (!playback["active"].toBool() || !playback["ready"].toBool())
                        return false;
                    QJsonObject response;
                    const auto paused = command({ "pause" }, {}, false, {}, &response);
                    // Ready is a snapshot, not a lease on a session. A repeat
                    // or renderer replacement can leave a gap between status
                    // and pause; wait for a real ready session again.
                    if (response["error"].toObject()["code"] == "no_playback")
                        return false;
                    require(response["ok"].toBool(), "pause control request was rejected");
                    playback = paused["playback"].toObject();
                    require(!playback["failed"].toBool(), "playback had already failed before pause could settle");
                    return true;
                },
                message);
            await(
                [&] {
                    const auto observed = state(true)["playback"].toObject();
                    if (observed.isEmpty()) {
                        ++timeouts;
                        return false;
                    }
                    ++observations;
                    lastObservation.restart();
                    playback = observed;
                    require(!playback["failed"].toBool(), "playback failed while waiting for pause");
                    return playback["paused"].toBool();
                },
                message);
        } catch (const std::exception& error) {
            const QString sample = blockedProcessSample();
            std::cerr << "app-journey-stack: " << sample.toStdString() << '\n';
            std::cerr << "app-journey-pause: observations=" << observations << ", timeouts=" << timeouts
                      << ", position_sample_age_ms=" << playback["positionSampleAgeMs"].toInteger(-1)
                      << ", mpv_event_age_ms=" << playback["mpvEventAgeMs"].toInteger(-1)
                      << ", pause_request_age_ms=" << playback["pauseRequestAgeMs"].toInteger(-1)
                      << ", mpv_end_reason=" << playback["mpvEndReason"].toInt(-1)
                      << ", mpv_end_error=" << playback["mpvEndError"].toInt() << '\n';
            throw std::runtime_error(QStringLiteral(
                "%1 (active=%2, loaded=%3, ready=%4, paused=%5, failed=%6, position=%7, duration=%8, pause=%9, "
                "observations=%10, timeouts=%11, last_observation_ms=%12, stack_symbols=%13, "
                "position_sample_age_ms=%14, mpv_event_age_ms=%15, pause_request_age_ms=%16)")
                    .arg(QString::fromUtf8(error.what()))
                    .arg(playback["active"].toBool())
                    .arg(playback["loaded"].toBool())
                    .arg(playback["ready"].toBool())
                    .arg(playback["paused"].toBool())
                    .arg(playback["failed"].toBool())
                    .arg(playback["position"].toDouble(), 0, 'f', 2)
                    .arg(playback["duration"].toDouble(), 0, 'f', 2)
                    .arg(playback["pauseCommand"].toString())
                    .arg(observations)
                    .arg(timeouts)
                    .arg(lastObservation.elapsed())
                    .arg(sample)
                    .arg(playback["positionSampleAgeMs"].toInteger(-1))
                    .arg(playback["mpvEventAgeMs"].toInteger(-1))
                    .arg(playback["pauseRequestAgeMs"].toInteger(-1))
                    .toStdString());
        }
    }
    // The app is idle when no route is loading or transitioning, its page
    // reports its content ready, and no component is still incubating. Two
    // idle reads in a row, so a transition about to start is not missed.
    void settle(const QString& context, int timeout = SettleTimeoutMs)
    {
        QString pending;
        int idleReads = 0;
        QElapsedTimer clock;
        clock.start();
        do {
            ensureRunning();
            const auto idle = command({ "idle" }, {}, true, {}, nullptr, true);
            if (idle.isEmpty()) {
                idleReads = 0;
                pending = QStringLiteral("control-timeout");
            } else if (idle["idle"].toBool()) {
                if (++idleReads >= 2)
                    return;
            } else {
                idleReads = 0;
                QStringList names;
                for (const auto& value : idle["pending"].toArray())
                    names << value.toString();
                pending = names.join(',') + " on " + idle["route"].toString();
            }
            turn(idleReads > 0 ? 50 : 100);
        } while (clock.elapsed() < timeout);
        throw std::runtime_error(QStringLiteral("app did not settle %1 within %2 s; still pending: %3")
                .arg(context)
                .arg(timeout / 1000)
                .arg(pending)
                .toStdString());
    }
    QJsonObject find(const Target& target)
    {
        return command(QStringList { "find" } + target.args());
    }
    // Waits until the control is shown and unclipped. With scroll, moves
    // down the page the way a remote does until it is.
    QJsonObject expect(const Target& target, bool scroll = false, int needed = 0)
    {
        QJsonObject found;
        int count = 0;
        int inView = 0;
        settle("before looking for " + target.describe());
        try {
            await(
                [&] {
                    found = find(target);
                    count = found["count"].toInt();
                    inView = found["inView"].toInt();
                    if (needed > 0 ? inView == needed : inView > 0)
                        return true;
                    if (scroll && inView == 0)
                        command({ "key", "down" });
                    return false;
                },
                "expected control was not shown", scroll ? SettleTimeoutMs : AwaitTimeoutMs);
        } catch (const std::exception& error) {
            throw std::runtime_error(QStringLiteral("%1: %2 (matches=%3, in_view=%4, route=%5)")
                    .arg(QString::fromUtf8(error.what()))
                    .arg(target.describe())
                    .arg(count)
                    .arg(inView)
                    .arg(found["idle"].toObject()["route"].toString())
                    .toStdString());
        }
        return found;
    }
    // Clicks the one matching control through the window's real pointer path
    // and returns the state the click produced. Press and release arrive in
    // one event-loop turn, so a stalled UI thread cannot turn it into a hold.
    QJsonObject activate(const Target& target, bool scroll = false, bool right = false)
    {
        expect(target, scroll, 1);
        QStringList args = QStringList { "activate" } + target.args();
        if (right)
            args << "--right";
        return command(args)["state"].toObject();
    }
    QJsonObject awaitRoute(const QString& route, const char *message, const QString& itemId = {})
    {
        QJsonObject current;
        try {
            await(
                [&] {
                    current = state();
                    return current["route"] == route && (itemId.isEmpty() || current["routeItemId"] == itemId);
                },
                message);
            settle("on " + route);
        } catch (const std::exception& error) {
            throw std::runtime_error(QStringLiteral("%1 (route=%2, expected=%3, item_matches=%4)")
                    .arg(QString::fromUtf8(error.what()))
                    .arg(current["route"].toString())
                    .arg(route)
                    .arg(itemId.isEmpty() || current["routeItemId"] == itemId)
                    .toStdString());
        }
        return current;
    }
    void await(const std::function<bool()>& predicate, const char *message, int timeout = AwaitTimeoutMs)
    {
        QElapsedTimer clock;
        clock.start();
        do {
            ensureRunning();
            try {
                if (predicate())
                    return;
            } catch (const std::exception& error) {
                throw std::runtime_error(std::string(message) + ": " + error.what());
            }
            turn();
        } while (clock.elapsed() < timeout);
        throw std::runtime_error(message);
    }
    // run()'s current phase, for a product crash that never reaches its handler.
    void trackPhase(const QString& current)
    {
        phase = &current;
    }
    QProcess app;

private:
    QString blockedProcessSample() const
    {
        return device ? device->blockedProcessSample()
                      : sampleBlockedProcess(app.processId(), QFileInfo(screenshotPath).absolutePath(), environment);
    }
    [[noreturn]] void propagateAppCrash() const
    {
        // The signal skips run()'s handler, which names the phase of every other failure.
        if (phase)
            std::cerr << "app-journey: failure phase " << phase->toStdString() << '\n';
        std::cerr << "app-journey: actual product crashed; private artifacts retained at "
                  << QFileInfo(screenshotPath).absolutePath().toStdString() << std::endl;
        SpoolTests::propagateCrash(app.exitCode());
    }
    void ensureRunning() const
    {
        if (!device && app.state() == QProcess::NotRunning) {
            if (app.exitStatus() == QProcess::CrashExit)
                propagateAppCrash();
            throw std::runtime_error(QStringLiteral("built Spool exited during the journey (code=%1, status=normal)")
                    .arg(app.exitCode())
                    .toStdString());
        }
    }
    QString control;
    QProcessEnvironment environment;
    QString screenshotPath;
    QString ocr;
    const QString *phase = nullptr;
    bool killedOnTimeout = false;
    QJsonObject capturedState;
    struct {
        int inputs = 0;
        qint64 slowestMs = -1;
        QString slowestCommand;
        qint64 slowestAttachMs = -1;
    } keyboard;
    std::unique_ptr<DeviceSession> device;
    const QString instance = QStringLiteral("app-journey-%1").arg(QCoreApplication::applicationPid());
};

bool dominant(const QColor& color, int channel)
{
    const int values[] { color.red(), color.green(), color.blue() };
    return values[channel] > 70 && values[channel] > values[(channel + 1) % 3] * 1.6
        && values[channel] > values[(channel + 2) % 3] * 1.6;
}
bool frameHasBands(const QImage& image, int upperChannel)
{
    // Interior regions avoid letterboxing, chrome, captions and antialiasing.
    // Absolute RGB equality is intentionally not a renderer contract.
    const int videoWidth = std::min(image.width(), image.height() * 16 / 9);
    const int videoHeight = videoWidth * 9 / 16;
    const int upperY = image.height() / 2 - videoHeight / 4;
    int upper = 0, lower = 0, samples = 0;
    for (int y = upperY - videoHeight / 16; y < upperY + videoHeight / 16; y += 4) {
        for (int x = image.width() / 2 - videoWidth / 8; x < image.width() / 2 + videoWidth / 8; x += 4) {
            upper += dominant(image.pixelColor(x, y), upperChannel);
            lower += dominant(image.pixelColor(x, y + videoHeight / 2), 2);
            ++samples;
        }
    }
    return samples > 0 && upper > samples * 0.7 && lower > samples * 0.7;
}
bool posterVisible(const QImage& image)
{
    int orange = 0, magenta = 0;
    for (int y = 0; y < image.height(); y += 4)
        for (int x = 0; x < image.width(); x += 4) {
            const QColor c = image.pixelColor(x, y);
            orange += c.red() > 150 && c.green() > 60 && c.green() < c.red() * 0.85 && c.blue() < 70;
            magenta += c.red() > 100 && c.blue() > 100 && c.green() < std::min(c.red(), c.blue()) * 0.5;
        }
    return orange > 100 && magenta > 100;
}
// FFV1 is exact, but no hardware decodes it, which direct output needs. That
// film has sound too: mpv ends one that has nothing left, but plays on without
// a picture as long as there is something to hear.
QByteArray media(const QString& directory, const QProcessEnvironment& environment, bool hardware = false)
{
    const QString path = directory + (hardware ? "/journey-h264.mkv" : "/journey.mkv");
    const QStringList encoder = hardware
        ? QStringList { "-c:v", "libx264", "-profile:v", "main", "-pix_fmt", "yuv420p", "-g", "50", "-c:a", "aac" }
        : QStringList { "-c:v", "ffv1", "-level", "3", "-g", "1", "-an" };
    const QString ffmpeg = executable("SPOOL_E2E_FFMPEG", QStandardPaths::findExecutable("ffmpeg"));
    run(ffmpeg,
        QStringList { "-nostdin", "-hide_banner", "-loglevel", "error", "-y", "-f", "lavfi", "-i",
            "color=c=blue:s=640x360:r=10:d=90", "-f", "lavfi", "-i", "sine=frequency=440:duration=90", "-vf",
            "drawbox=x=0:y=0:w=640:h=180:color=red:t=fill:enable='lt(t,12)',"
            "drawbox=x=0:y=0:w=640:h=180:color=lime:t=fill:enable='gte(t,12)'" }
            + encoder + QStringList { "-threads", "1", path },
        environment, {}, 60000);
    QFile file(path);
    require(file.open(QIODevice::ReadOnly), "finite media fixture was not generated");
    const QByteArray bytes = file.readAll();
    require(bytes.size() > 1024, "finite media fixture is empty");
    return bytes;
}
QString redactOfflineLogLine(QString line, const QString& origin)
{
    static const QRegularExpression urlPattern(
        QStringLiteral(R"(\b[a-z][a-z0-9+.-]*://[^\s"'<>]+)"), QRegularExpression::CaseInsensitiveOption);
    line.replace(urlPattern, QStringLiteral("[redacted-url]"));
    if (!origin.isEmpty())
        line.replace(origin, QStringLiteral("[redacted-url]"), Qt::CaseInsensitive);
    static const QRegularExpression bearerPattern(
        QStringLiteral(R"(\bBearer\s+[^\s"',;]+)"), QRegularExpression::CaseInsensitiveOption);
    line.replace(bearerPattern, QStringLiteral("Bearer <redacted>"));
    static const QRegularExpression secretPattern(
        QStringLiteral(
            R"(((?:api[_-]?key|access[_-]?token|refresh[_-]?token|x-emby-token|x-plex-token|authorization|token|password|secret|cookie|user[_-]?id|device[_-]?id)\s*[=:]\s*)(?:"[^"]*"|'[^']*'|[^\s,&;]+))"),
        QRegularExpression::CaseInsensitiveOption);
    line.replace(secretPattern, QStringLiteral("\\1<redacted>"));
    line.replace(QStringLiteral("journey-loopback-token"), QStringLiteral("<redacted>"));
    return line.left(512);
}
void retainOfflineWindowLog(const QString& rootPath, qint64 offlineOffset, const QString& origin)
{
    const QDir dir(rootPath);
    QFile source(dir.filePath(QStringLiteral("app.stderr.log")));
    if (!source.exists() || !source.open(QIODevice::ReadOnly))
        return;
    const qint64 totalSize = source.size();
    const qint64 safeOffset = std::clamp<qint64>(offlineOffset, 0, totalSize);
    constexpr qint64 kPreWindowBytes = 4096;
    constexpr qint64 kMaxWindowBytes = 64 * 1024;
    QStringList lines;
    if (safeOffset > 0) {
        const qint64 preStart = std::max<qint64>(0, safeOffset - kPreWindowBytes);
        source.seek(preStart);
        QByteArray preBytes = source.read(safeOffset - preStart);
        if (preStart > 0) {
            const qsizetype firstNewline = preBytes.indexOf('\n');
            if (firstNewline >= 0)
                preBytes.remove(0, firstNewline + 1);
        }
        const QStringList preLines = QString::fromUtf8(preBytes).split(QLatin1Char('\n'), Qt::SkipEmptyParts);
        const qsizetype keepPre = std::min<qsizetype>(20, preLines.size());
        for (qsizetype i = preLines.size() - keepPre; i < preLines.size(); ++i)
            lines.append(redactOfflineLogLine(preLines[i].trimmed(), origin));
    }
    lines.append(QStringLiteral("--- offline cutoff ---"));
    const qint64 postStart = std::max(safeOffset, totalSize - kMaxWindowBytes);
    source.seek(postStart);
    QByteArray postBytes = source.read(totalSize - postStart);
    if (postStart > safeOffset) {
        const qsizetype firstNewline = postBytes.indexOf('\n');
        if (firstNewline >= 0)
            postBytes.remove(0, firstNewline + 1);
    }
    for (const QString& raw : QString::fromUtf8(postBytes).split(QLatin1Char('\n'), Qt::SkipEmptyParts))
        lines.append(redactOfflineLogLine(raw.trimmed(), origin));
    const QByteArray payload = (lines.join(QLatin1Char('\n')) + QLatin1Char('\n')).toUtf8();
    QSaveFile output(dir.filePath(QStringLiteral("offline-window-app.log")));
    const bool saved = output.open(QIODevice::WriteOnly)
        && output.setPermissions(QFileDevice::ReadOwner | QFileDevice::WriteOwner)
        && output.write(payload) == payload.size() && output.commit();
    if (!saved)
        std::cerr << "app-journey: offline window app log could not be retained\n";
    const qsizetype echoStart = std::max<qsizetype>(0, lines.size() - 100);
    for (qsizetype i = echoStart; i < lines.size(); ++i)
        std::cerr << "app-journey-offline-log: " << lines[i].toStdString() << '\n';
}
QProcessEnvironment isolatedEnvironment(const QString& directory)
{
    auto environment = QProcessEnvironment::systemEnvironment();
    for (const QString& key : environment.keys()) {
        if (key.startsWith("SPOOL_") && key != "SPOOL_E2E_ISOLATED_DISPLAY" && !key.startsWith("SPOOL_E2E_")
            && key != "SPOOL_GL_BACKEND" && key != "SPOOL_RENDER_API")
            environment.remove(key);
    }
    for (const auto& pair :
        { std::pair { "SPOOL_DATA_HOME", "app-data" }, { "SPOOL_CREDENTIAL_STORE_DIR", "credentials" } }) {
        const QString path = directory + '/' + pair.second;
        require(QDir().mkpath(path), "isolated app directory could not be created");
        environment.insert(pair.first, path);
    }
    // Reuse the version-isolated native launcher convention. QMAKEPATH
    // supplies split Qt module roots in Nix shells, but QQmlEngine does not
    // turn those development roots into runtime import paths on its own.
    if (!environment.value("QMAKEPATH").isEmpty()) {
        const QString version = QString::fromLatin1(qVersion());
        const QChar separator = QDir::listSeparator();
        QStringList qmlPaths;
        QStringList pluginPaths;
        const auto append = [](QStringList& paths, const QString& path) {
            if (!path.isEmpty() && QDir(path).exists() && !paths.contains(path))
                paths.append(path);
        };
        const auto sameVersion
            = [&](const QString& path) { return path.contains('-' + version + '/') || path.endsWith('-' + version); };
        append(qmlPaths, QLibraryInfo::path(QLibraryInfo::QmlImportsPath));
        append(pluginPaths, QLibraryInfo::path(QLibraryInfo::PluginsPath));
        for (const QString& root : environment.value("QMAKEPATH").split(separator, Qt::SkipEmptyParts)) {
            if (sameVersion(root)) {
                append(qmlPaths, QDir(root).filePath("lib/qt-6/qml"));
                append(pluginPaths, QDir(root).filePath("lib/qt-6/plugins"));
            }
        }
        for (const QString& path :
            environment.value("NIXPKGS_QT6_QML_IMPORT_PATH").split(separator, Qt::SkipEmptyParts))
            if (sameVersion(path))
                append(qmlPaths, path);
        for (const QString& path : environment.value("QT_PLUGIN_PATH").split(separator, Qt::SkipEmptyParts))
            if (sameVersion(path))
                append(pluginPaths, path);
        if (!qmlPaths.isEmpty()) {
            environment.insert("QML2_IMPORT_PATH", qmlPaths.join(separator));
            environment.insert("QML_IMPORT_PATH", qmlPaths.join(separator));
            environment.insert("NIXPKGS_QT6_QML_IMPORT_PATH", qmlPaths.join(separator));
        }
        if (!pluginPaths.isEmpty())
            environment.insert("QT_PLUGIN_PATH", pluginPaths.join(separator));
    }
    environment.insert("QT_LOGGING_RULES", "*.debug=false");
    environment.insert("LC_ALL", "C.UTF-8");
    environment.insert("LANG", "C.UTF-8");
#if defined(Q_OS_LINUX) && !defined(Q_OS_ANDROID)
    // glibc overwrites freed memory, so an app that still uses it fails here
    // every time and not only when something else has moved in.
    environment.insert("MALLOC_PERTURB_", "171");
#endif
    return environment;
}
}

namespace AppJourney {
// A fresh install started with files plays them, and a second start with
// another file plays that one in the app that is already open. After "--" a
// name is a file even when it reads like an option of Spool or of Qt.
void playsFilesFromTheCommandLine(const QString& app, const QString& control, const QString& origin,
    const QString& film, const QString& artifactDirectory)
{
    const QString directory = artifactDirectory + "/command-line";
    require(QDir().mkpath(directory), "command-line journey directory could not be created");
    const auto environment = isolatedEnvironment(directory);
    const QString second = directory + "/second film.mkv";
    for (const QString& name : { second, directory + "/--platform", directory + "/--version" })
        require(QFile::copy(film, name), "media fixture could not be copied");
    Journey journey(control, environment, directory);
    journey.launch(app, origin, {}, { "--", "--platform", film });
    const auto plays = [&](const QString& name) {
        journey.await(
            [&] {
                const auto playback = journey.state(true)["playback"].toObject();
                return playback["loaded"].toBool() && playback["ready"].toBool()
                    && playback["title"].toString().contains(name);
            },
            "a file named on the command line did not play");
    };
    plays("--platform");
    const auto launchAgain = [&](const QStringList& arguments) {
        QProcess later;
        auto child = environment;
        child.insert("QT_FORCE_STDERR_LOGGING", "1");
        later.setProcessEnvironment(child);
        later.setWorkingDirectory(directory);
        QElapsedTimer timer;
        timer.start();
        later.start(app, QStringList { "--data-dir", environment.value("SPOOL_DATA_HOME") } + arguments);
        const bool started = later.waitForStarted(5000);
        const auto startMs = timer.elapsed();
        // plays() already found the running app. Give its 30 s receipt
        // deadline time to report an error before killing the sender.
        qint64 timedOutAt = 0;
        const bool ended = started && finish(later, 35'000, [&] { timedOutAt = timer.elapsed(); });
        const auto elapsed = timedOutAt ? timedOutAt : timer.elapsed();
        if (ended && later.exitStatus() == QProcess::NormalExit && later.exitCode() == 0)
            return;

        // Only these complete, fixed diagnostics are safe. Loader and Qt
        // messages can contain paths, account names or command arguments.
        const auto output = later.readAllStandardError().trimmed();
        if (output.isEmpty())
            std::cerr << "app-journey: second launch stderr was empty\n";
        const auto lines = output.split('\n');
        for (const auto& raw : lines.last(qMin<qsizetype>(6, lines.size()))) {
            const auto line = raw.trimmed();
            if (line.isEmpty())
                continue;
            const bool safe = line == "Spool is already running and did not confirm opening the files."
                || line == "Nothing was opened: the data directory cannot be locked, so Spool may be using it."
                || line == "could not create the requested data directory"
                || line == "could not resolve the requested data directory";
            std::cerr << "app-journey: second launch stderr: " << (safe ? line.constData() : "[withheld]") << '\n';
        }
        QString reason;
        if (!started)
            reason = QStringLiteral("did not start (process error %1)").arg(int(later.error()));
        else if (!ended)
            reason = QStringLiteral("did not finish");
        else
            reason = QStringLiteral("%1 with code %2")
                         .arg(later.exitStatus() == QProcess::CrashExit ? "crashed" : "exited")
                         .arg(later.exitCode());
        throw std::runtime_error(QStringLiteral("second launch %1 after %2 ms (start wait %3 ms)")
                .arg(reason)
                .arg(elapsed)
                .arg(startMs)
                .toStdString());
    };
    launchAgain({ second });
    plays("second film");
    launchAgain({ "--", "--version" });
    plays("--version");
}

int run(int argc, char **argv, MediaBrowserFixture::Flavour flavour)
{
    QCoreApplication application(argc, argv);
    const bool emby = flavour == MediaBrowserFixture::Flavour::Emby;
    const QString artifactBase
        = qEnvironmentVariable("SPOOL_E2E_ARTIFACT_DIR", QDir::current().absoluteFilePath("test-artifacts"));
    QDir().mkpath(artifactBase);
    QTemporaryDir root(QDir(artifactBase).filePath(emby ? "app-journey-emby-XXXXXX" : "app-journey-XXXXXX"));
#if defined(Q_OS_MACOS)
    std::optional<QTemporaryDir> runtime;
#endif
    QString fixturePhase = QStringLiteral("login");
    try {
        QString deviceKind;
        const QStringList arguments = application.arguments().mid(1);
        for (qsizetype index = 0; index < arguments.size(); ++index) {
            if (arguments[index] == "--device") {
                require(index + 1 < arguments.size(), "--device requires android or tvos");
                deviceKind = arguments[++index];
                require(deviceKind == "android" || deviceKind == "tvos" || deviceKind == "ios",
                    "--device requires android, tvos or ios");
            }
        }
#ifdef SPOOL_DEVICE_JOURNEY_ONLY
        require(!deviceKind.isEmpty(), "device journey controller requires an isolated device");
#endif
        // Apple simulators run a short smoke journey: launch, sign-in, details,
        // playback and Back exercise their input and rendering without the long
        // flows, which the fast Linux and macOS runners cover in full.
        const QString journeyKind = qEnvironmentVariable("SPOOL_E2E_JOURNEY");
        require(journeyKind.isEmpty() || journeyKind == "smoke" || journeyKind == "full",
            "SPOOL_E2E_JOURNEY must be smoke or full");
        const bool smoke = journeyKind.isEmpty() ? deviceKind == "ios" || deviceKind == "tvos" : journeyKind == "smoke";
        if (deviceKind.isEmpty()) {
            require(qEnvironmentVariable("SPOOL_E2E_ISOLATED_DISPLAY") == "1",
                "app-journey refuses a user desktop: driver must supply an isolated GPU display");
            const QString platform = qEnvironmentVariable("QT_QPA_PLATFORM").section(':', 0, 0);
            require(platform != "offscreen" && platform != "minimal"
                    && qEnvironmentVariable("QT_QUICK_BACKEND") != "software"
                    && qEnvironmentVariable("QSG_RHI_BACKEND") != "software",
                "app-journey requires a real GPU backend, not Qt offscreen/software");
        }
        require(root.isValid(), "journey temporary directory could not be created");
        auto environment = isolatedEnvironment(root.path());
#if defined(Q_OS_MACOS)
        if (deviceKind.isEmpty()) {
            runtime.emplace(QStringLiteral("/tmp/spool-runtime-XXXXXX"));
            require(runtime->isValid(), "private macOS runtime directory could not be created");
            environment.insert("XDG_RUNTIME_DIR", runtime->path());
        }
#endif
#ifdef SPOOL_E2E_APP
        const QString appDefault = QStringLiteral(SPOOL_E2E_APP);
#else
        const QString appDefault;
#endif
#ifdef SPOOL_E2E_SPOOLET
        const QString controlDefault = QStringLiteral(SPOOL_E2E_SPOOLET);
#else
        const QString controlDefault;
#endif
        const QString app = deviceKind.isEmpty() ? executable("SPOOL_E2E_APP", appDefault) : QString();
        const QString control = executable("SPOOL_E2E_SPOOLET", controlDefault);
        if (deviceKind.isEmpty() && !emby) {
            // A first launch has no running window to refuse an oversized hand-off.
            QProcess oversized;
            auto launchEnvironment = environment;
            launchEnvironment.insert("QT_FORCE_STDERR_LOGGING", "1");
            oversized.setProcessEnvironment(launchEnvironment);
            oversized.start(app, QStringList { "--launch-test", "--" } + QStringList(4097, QStringLiteral("a")));
            require(oversized.waitForStarted() && finish(oversized, 15000)
                    && oversized.exitStatus() == QProcess::NormalExit && oversized.exitCode() == 1
                    && oversized.readAllStandardError().contains("Open up to 256 files at a time."),
                "too many files at launch give the same advice as an open window");
        }
        MediaBrowserFixture fixture(media(root.path(), environment), flavour);
        const auto retainFixtureCounters = qScopeGuard([&] {
            const QJsonObject counters { { "format", 1 }, { "phase", fixturePhase },
                { "successfulLogins", fixture.successfulLogins }, { "rejectedLogins", fixture.rejectedLogins },
                { "authenticatedViews", fixture.authenticatedViews },
                { "authenticatedBrowse", fixture.authenticatedBrowse },
                { "playedFilterRequests", fixture.playedFilterRequests },
                { "authenticatedRequests", fixture.authenticatedRequests },
                { "connectionsAhead", fixture.connectionsAhead },
                { "playbackNegotiations", fixture.playbackNegotiations }, { "mediaRequests", fixture.mediaRequests },
                { "mediaBytes", fixture.mediaBytes }, { "detailRequests", fixture.detailRequests },
                { "detailResponses", fixture.detailResponses }, { "episodeRequests", fixture.episodeRequests },
                { "episodeDetailRequests", fixture.episodeDetailRequests },
                { "episodeDetailResponses", fixture.episodeDetailResponses },
                { "releasedEpisodeDetails", fixture.releasedEpisodeDetails },
                { "abandonedEpisodeDetails", fixture.abandonedEpisodeDetails },
                { "playedMutations", fixture.playedItems.size() }, { "playbackReports", fixture.reports.size() },
                { "unboundSockets", fixture.unboundSockets }, { "unexpectedRequests", fixture.unexpected.size() } };
            QSaveFile diagnostics(root.filePath("fixture-counters.json"));
            const QByteArray bytes = QJsonDocument(counters).toJson();
            const bool saved = diagnostics.open(QIODevice::WriteOnly)
                && diagnostics.setPermissions(QFileDevice::ReadOwner | QFileDevice::WriteOwner)
                && diagnostics.write(bytes) == bytes.size() && diagnostics.commit();
            if (!saved)
                std::cerr << "app-journey: private fixture counter receipt could not be retained\n";
        });
        const auto retainFixtureRejections = qScopeGuard([&] {
            if (fixture.unexpected.isEmpty())
                return;
            // Retain rejection categories/paths even on an earlier exception,
            // never request headers, bodies, credentials, or query parameters.
            QSaveFile diagnostics(root.filePath("fixture-rejections.json"));
            const auto bytes = QJsonDocument(QJsonArray::fromStringList(fixture.unexpected)).toJson();
            const bool saved = diagnostics.open(QIODevice::WriteOnly)
                && diagnostics.setPermissions(QFileDevice::ReadOwner | QFileDevice::WriteOwner)
                && diagnostics.write(bytes) == bytes.size() && diagnostics.commit();
            if (!saved)
                std::cerr << "app-journey: private fixture rejection receipt could not be retained\n";
        });
        require(fixture.listening(), "isolated loopback fixture could not listen");
        // Verify offline diagnostic redaction never leaks tokens, URLs, or user/device IDs.
        {
            const QString redactedTarget = MediaBrowserFixture::redactedOfflineTarget(QUrl(
                QStringLiteral("/Users/journey-user/Items?ParentId=journey-library&StartIndex=0&Limit=100"
                               "&api_key=secret-key&X-Emby-Token=secret-tok&UserId=journey-user&DeviceId=dev-123")));
            require(redactedTarget.startsWith(QLatin1String("/Users/<redacted>/Items?"))
                    && redactedTarget.contains(QLatin1String("ParentId=journey-library"))
                    && redactedTarget.contains(QLatin1String("StartIndex=0"))
                    && redactedTarget.contains(QLatin1String("Limit=100"))
                    && redactedTarget.contains(QLatin1String("api_key=<redacted>"))
                    && redactedTarget.contains(QLatin1String("X-Emby-Token=<redacted>"))
                    && redactedTarget.contains(QLatin1String("UserId=<redacted>"))
                    && redactedTarget.contains(QLatin1String("DeviceId=<redacted>"))
                    && !redactedTarget.contains(QLatin1String("secret-"))
                    && !redactedTarget.contains(QLatin1String("journey-user"))
                    && !redactedTarget.contains(QLatin1String("dev-123")),
                "fixture offline request redaction leaked credentials or dropped browse query");
            const QString redactedLog = redactOfflineLogLine(
                QStringLiteral("GET http://127.0.0.1:8096/Items?api_key=leak1 Authorization: Bearer leak2 "
                               "token=journey-loopback-token"),
                QStringLiteral("http://127.0.0.1:8096"));
            require(!redactedLog.contains(QLatin1String("://")) && !redactedLog.contains(QLatin1String("leak1"))
                    && !redactedLog.contains(QLatin1String("leak2"))
                    && !redactedLog.contains(QLatin1String("journey-loopback-token")),
                "offline app log redaction leaked server URL or token");
        }
        if (deviceKind.isEmpty() && !emby) {
            fixturePhase = QStringLiteral("command-line");
            playsFilesFromTheCommandLine(app, control, fixture.origin(), root.filePath("journey.mkv"), root.path());
            fixturePhase = QStringLiteral("login");
        }
        Journey journey(control, environment, root.path());
        journey.trackPhase(fixturePhase);
        journey.launch(app, fixture.origin(), deviceKind);
        journey.label("Welcome to Spool");
        journey.assertControlBoundaries();
        // Keep renderer load low for every playback start in this isolated
        // profile. A quality step-down during a controlled pause can replace
        // the playback session. Set this before sign-in to avoid settings sync.
        require(journey.command({ "settings", "set", "playback/renderQuality", "\"fast\"" })["value"] == "fast",
            "journey renderer profile was not applied");
        // The journey sends real remote commands; phones refuse them until allowed.
        require(journey.command({ "settings", "set", "remote/acceptCommands", "true" })["value"].toBool(),
            "remote control could not be allowed");
        const bool television
            = deviceKind == "tvos" || (deviceKind == "android" && qEnvironmentVariable("SPOOL_E2E_ANDROID_TV") == "1");
        journey.activate(byLabel(emby ? "Emby" : "Jellyfin"), true);
        journey.expect(byLabel("Choose a server"));
        journey.text(fixture.origin(), television);
        journey.command({ "key", "ok" });
        journey.expect(byLabel("Username"));
        journey.text("journey", television);
        journey.command({ "key", "ok" });
        // Desktops select the failed attempt. A remote or touchscreen
        // leaves the caret at the end so the viewer can finish typing.
        journey.text("journey-", television);
        journey.command({ "key", "ok" });
        try {
            journey.await(
                [&] { return fixture.rejectedLogins == 1; }, "wrong password was not rejected by the real login path");
        } catch (const std::exception&) {
            try {
                journey.capture();
            } catch (const std::exception&) {
            }
            throw std::runtime_error(QStringLiteral("wrong password was not rejected by the real login path "
                                                    "(rejected=%1, successful=%2, unexpected=%3)")
                    .arg(fixture.rejectedLogins)
                    .arg(fixture.successfulLogins)
                    .arg(fixture.unexpected.size())
                    .toStdString());
        }
        journey.expect(byLabel("Wrong username or password."));
        // Go on iOS's keyboard dismisses it, and Qt's plugin drops the field's
        // focus with it. A person taps the field to type again.
        if (deviceKind == "ios")
            journey.activate(byObject("signInPassword"));
        journey.text(deviceKind.isEmpty() ? "journey-password" : "password", television);
        // The first library listings fail, as they do when a stalled simulator
        // runs out the provider's request deadline. Home must keep asking and
        // show the library once the server answers, without another visit.
        fixture.setLibraryListingAvailable(false);
        journey.command({ "key", "ok" });
        journey.await([&] { return fixture.successfulLogins == 1 && fixture.authenticatedViews > 0; },
            "login did not activate an authenticated provider library");
        // A sign-in opens straight into Home: no profile or startup question.
        journey.awaitRoute("home", "a finished sign-in did not open the actual Home route by itself");
        if (deviceKind == "ios")
            std::cout << "app-journey: login " << journey.keyboardTimings() << std::endl;
        journey.await([&] { return journey.state()["libraryRetries"].toInt() > 0; },
            "Home did not retry a library listing the server failed");
        fixture.setLibraryListingAvailable(true);
        journey.openLibrary("Journey Library");
        journey.await([&] { return fixture.authenticatedBrowse > 0 && !journey.state()["browseLoading"].toBool(); },
            "browse did not request the selected library");
        QJsonArray rows;
        journey.await(
            [&] {
                rows = journey.command({ "items", "browse" })["items"].toArray();
                return rows.size() == 2;
            },
            "initial cached library must contain the immutable Movie and Episode");
        require(rows.size() == 2, "initial cached library must contain the immutable Movie and Episode");
        const auto movieRow = std::find_if(rows.cbegin(), rows.cend(),
            [](const QJsonValue& row) { return row.toObject()["id"].toString().endsWith(":journey-movie"); });
        const auto episodeRow = std::find_if(rows.cbegin(), rows.cend(),
            [](const QJsonValue& row) { return row.toObject()["id"].toString().endsWith(":journey-episode"); });
        require(movieRow != rows.cend() && (*movieRow).toObject()["title"] == "Journey Film"
                && (*movieRow).toObject()["type"] == "Movie" && (*movieRow).toObject()["playable"].toBool(),
            "visible browse did not expose the original playable Movie");
        require(episodeRow != rows.cend() && (*episodeRow).toObject()["title"] == "Journey Episode"
                && (*episodeRow).toObject()["type"] == "Episode" && (*episodeRow).toObject()["playable"].toBool(),
            "initial browse cache did not expose the distinct playable Episode");
        const QString itemId = (*movieRow).toObject()["id"].toString();
        const QString episodeId = (*episodeRow).toObject()["id"].toString();
        require(itemId != "journey-movie" && episodeId != "journey-episode", "provider items lost account scoping");
        // Rendering proof: the card is laid out in view and its artwork reaches the framebuffer.
        journey.expect(byItem(itemId, "libraryResultsGrid"));
        journey.await([&] { return posterVisible(journey.capture()); },
            "browse card is shown but independent fixture artwork is not rendered");
        // The last step of both desktop journeys. The server still has to hear
        // where the film stopped, and nothing it does not expect.
        const auto quitDuringPlayback = [&] {
            if (!deviceKind.isEmpty())
                return;
            fixturePhase = QStringLiteral("quit");
            // A late report from an earlier play must not pass for this one's.
            fixture.playSessionId = QStringLiteral("journey-quit-session");
            journey.quitDuringPlayback(itemId);
            const auto stopReported = [&] {
                return std::any_of(
                    fixture.reports.cbegin(), fixture.reports.cend(), [&fixture](const QJsonObject& report) {
                        return report["endpoint"] == "/Sessions/Playing/Stopped" && report["ItemId"] == "journey-movie"
                            && report["PlaySessionId"] == fixture.playSessionId;
                    });
            };
            // The app is gone, but what it sent last may still wait to be read.
            QElapsedTimer clock;
            clock.start();
            while (!stopReported() && clock.elapsed() < AwaitTimeoutMs)
                turn();
            require(stopReported(), "quitting during playback did not report the stop");
            require(fixture.unexpected.isEmpty(), "quitting sent unexpected or unauthorized traffic");
        };
        // Android takes the video surface away when the app leaves the screen,
        // and gives it another when it is back. Only the display shows that.
        const auto leaveDuringDirectOutput = [&] {
            if (deviceKind != "android")
                return;
            fixturePhase = QStringLiteral("direct-output");
            fixture.setMedia(media(root.path(), environment, true),
                { { "Codec", "h264" }, { "Profile", "Main" }, { "BitDepth", 8 } });
            require(journey.command({ "settings", "set", "playback/videoOutput", "\"direct\"" })["value"] == "direct",
                "direct video output was not applied");
            journey.command({ "play", itemId, "--from-start" });
            journey.await(
                [&] {
                    const auto playback = journey.state(true)["playback"].toObject();
                    return playback["loaded"].toBool() && playback["ready"].toBool();
                },
                "the film did not play in direct output");
            journey.pauseForObservation("the film did not pause in direct output");
            journey.await([&] { return frameHasBands(journey.display(), 0); }, "direct output did not show the film");
            require(!frameHasBands(journey.capture(), 0), "the film did not go to a video plane of its own");
            fixturePhase = QStringLiteral("direct-output-return");
            const int negotiations = fixture.playbackNegotiations;
            const int requests = fixture.mediaRequests;
            journey.leaveAndReturn();
            journey.await([&] { return frameHasBands(journey.display(), 0); },
                "the paused picture was gone after the app had left the screen");
            require(fixture.mediaRequests == requests, "coming back fetched the film again");
            journey.command({ "seek", "20" });
            journey.command({ "resume" });
            journey.await([&] { return frameHasBands(journey.display(), 1); },
                "the film played on without a picture after the app had left the screen");
            require(fixture.playbackNegotiations == negotiations, "coming back started the film anew");
            journey.command({ "stop" });
            journey.await([&] { return !journey.state()["playback"].toObject()["active"].toBool(); },
                "direct output did not stop");
        };
        if (smoke) {
            fixturePhase = QStringLiteral("smoke-details");
            journey.activate(byItem(itemId, "libraryResultsGrid"));
            journey.awaitRoute("itemDetails", "activating the movie card did not open its details", itemId);
            fixturePhase = QStringLiteral("smoke-playback");
            const int negotiationsBeforeSmoke = fixture.playbackNegotiations;
            journey.activate(byObject("detailPrimaryCaption", "Play"));
            journey.await(
                [&] {
                    const auto playback = journey.state(true)["playback"].toObject();
                    require(!playback["failed"].toBool(), "smoke playback failed");
                    return fixture.playbackNegotiations > negotiationsBeforeSmoke && playback["loaded"].toBool()
                        && playback["ready"].toBool();
                },
                "Play on the details page did not negotiate and load real provider media");
            journey.await(
                [&] {
                    const auto frame = journey.capture(true);
                    return frameHasBands(frame, 0) || frameHasBands(frame, 1);
                },
                "smoke playback did not render decoded video");
            fixturePhase = QStringLiteral("smoke-back");
            journey.command({ "key", "back" });
            journey.awaitRoute("itemDetails", "Back from playback did not return to the movie details", itemId);
            journey.command({ "stop" });
            journey.await([&] { return !journey.state()["playback"].toObject()["active"].toBool(); },
                "smoke playback did not stop");
            journey.command({ "key", "back" });
            journey.awaitRoute("libraryGrid", "Back from details did not return to the library");
            require(fixture.unexpected.isEmpty(), "fixture observed unexpected or unauthorized production traffic");
            require(fixture.connectionsAhead <= fixture.playbackNegotiations,
                "the player connected to the server ahead of a play that was never resolved");
            quitDuringPlayback();
            fixturePhase = QStringLiteral("complete");
            std::cout << "app-journey: smoke launch/sign-in/details/playback/back journey completed on "
                      << (deviceKind.isEmpty() ? std::string("desktop") : deviceKind.toStdString()) << '\n';
            return 0;
        }

        const auto libraryRows = journey.command({ "items", "libraries" })["items"].toArray();
        const auto selectedLibrary = std::find_if(libraryRows.cbegin(), libraryRows.cend(),
            [](const QJsonValue& row) { return row.toObject()["title"] == "Journey Library"; });
        require(selectedLibrary != libraryRows.cend(), "selected library missing from the catalog inventory");
        const auto catalogPage = journey.command({ "catalog", selectedLibrary->toObject()["id"].toString(), "0", "1" });
        require(catalogPage["items"].toArray().size() == 1
                && catalogPage["items"].toArray().first().toObject()["id"].toString() == itemId,
            "direct catalog page did not preserve scoped provider identity or its row limit");
        require(journey.command({ "items", "browse" })["count"].toInt(-1) == 2,
            "catalog inspection changed the visible browse model");

        fixturePhase = QStringLiteral("library-background-refresh");
        const int browseBeforeRefresh = fixture.authenticatedBrowse;
        fixture.setLibraryBrowseHeld(true);
        journey.await([&] { return fixture.sendLibraryChanged(); }, "library event socket did not connect");
        journey.await([&] { return fixture.authenticatedBrowse > browseBeforeRefresh; },
            "library change did not request a refreshed listing");
        require(journey.command({ "items", "browse" })["count"].toInt(-1) == 2,
            "background refresh cleared the visible catalogue while awaiting the server");
        require(posterVisible(journey.capture()), "background refresh blanked the existing library posters");
        fixture.setLibraryBrowseHeld(false);
        journey.await(
            [&] { return !journey.state()["browseLoading"].toBool(); }, "background library refresh did not finish");

        fixturePhase = QStringLiteral("filter-empty-recovery");
        const int filtersBefore = fixture.playedFilterRequests;
        const QString filterMenu = journey.openLibraryFilters();
        journey.activate(byLabel("Watched state", filterMenu));
        journey.activate(byLabel("Watched", filterMenu));
        journey.await(
            [&] {
                return fixture.playedFilterRequests > filtersBefore && !journey.state()["browseLoading"].toBool()
                    && journey.command({ "items", "browse" })["count"].toInt(-1) == 0;
            },
            "Watched filter did not reach the provider and replace the library with its empty result");
        require(journey.state()["route"] == "libraryGrid", "empty filtering abandoned the library route");
        journey.activate(byLabel("Clear all filters", filterMenu));
        journey.await(
            [&] {
                return !journey.state()["browseLoading"].toBool()
                    && journey.command({ "items", "browse" })["count"].toInt(-1) == 2;
            },
            "filter reset did not restore the server catalogue");
        journey.command({ "key", "back" });
        require(journey.state()["route"] == "libraryGrid", "Back from filters popped the library");
        // No pointer refocus or explicit `open`: a remote must be able to use
        // the grid immediately after its empty model was replaced.
        journey.command({ "key", "ok" });
        journey.awaitRoute(
            "itemDetails", "remote activation after filter reset remained stranded in the dismissed menu", itemId);
        // One rendering check of a details heading: the title reaches the framebuffer.
        journey.label("Journey Film");

        fixturePhase = QStringLiteral("nested-details-return");
        const int nestedDetailsBefore = fixture.episodeDetailResponses;
        journey.activate(byItem(episodeId, "detailSimilarRow"), true);
        journey.awaitRoute("itemDetails", "related-item activation did not open the selected episode", episodeId);
        journey.await([&] { return fixture.episodeDetailResponses > nestedDetailsBefore; },
            "related-item activation did not fetch the selected episode through the real provider");
        journey.command({ "key", "back" });
        journey.awaitRoute("itemDetails", "Back from related details skipped the parent details", itemId);
        // Return to the parent heading through ordinary remote navigation;
        // its identity must not still be bound to the child details/model.
        for (int step = 0; step < 6; ++step)
            journey.command({ "key", "up" });
        journey.expect(byLabel("Journey Film", "shellRouteStack"));
        journey.command({ "key", "back" });
        journey.awaitRoute(
            "libraryGrid", "second Back did not return from retained parent details to the originating library");
        journey.command({ "key", "ok" });
        journey.awaitRoute("itemDetails", "returning from nested details lost the library's remote selection", itemId);
        journey.command({ "key", "back" });
        journey.awaitRoute("libraryGrid", "reopened movie did not return to the library before downloading");

        // A genre chip opens its titles over the details; Back retraces the
        // way there, chip and library included.
        fixturePhase = QStringLiteral("genre-chip-return");
        const auto browseShows = [&](int count) {
            return !journey.state()["browseLoading"].toBool()
                && journey.command({ "items", "browse" })["count"].toInt(-1) == count;
        };
        journey.activate(byItem(itemId, "libraryResultsGrid"));
        journey.awaitRoute("itemDetails", "the movie did not reopen for its genre", itemId);
        journey.activate(byLabel("Journey Genre", "shellRouteStack"), true);
        journey.awaitRoute("libraryGrid", "the genre chip did not open its titles");
        journey.await([&] { return browseShows(1); }, "the genre grid did not list its one movie");
        journey.command({ "key", "back" });
        journey.awaitRoute("itemDetails", "Back from a genre did not return to the movie it was opened from", itemId);
        journey.command({ "key", "ok" });
        journey.awaitRoute("libraryGrid", "Back from a genre did not leave the focus on its chip");
        journey.command({ "key", "back" });
        journey.awaitRoute("itemDetails", "a second Back from the genre did not return to the movie", itemId);
        journey.command({ "key", "back" });
        journey.awaitRoute("libraryGrid", "Back from the movie did not return to its library");
        journey.await([&] { return browseShows(2); }, "Back to the library still showed the genre's titles");

        // Open and operate the real item-menu/download dialog; list is only an observer.
        fixturePhase = QStringLiteral("movie-download");
        const bool phone = deviceKind == "ios" || (deviceKind == "android" && !television);
        if (television) {
            journey.activate(byItem(itemId, "libraryResultsGrid"), false, true);
            journey.expect(byLabel("Play next", "contextMenuList"));
            require(journey.find(byLabel("Download…"))["count"].toInt(-1) == 0,
                "a television without a drive offered a download");
            journey.command({ "key", "back" });
        }
        // Empty the list on a phone: the answer must outlive the last file.
        const int downloads = television ? 0 : (phone ? 2 : 1);
        for (int attempt = 0; attempt < downloads; ++attempt) {
            const auto beforeDownload = fixture.mediaBytes;
            journey.activate(byItem(itemId, "libraryResultsGrid"), false, true);
            journey.activate(byLabel("Download…"));
            // Pointer hover can move the chooser's selection as it opens. Activate
            // the actual Original row, never an assumed initial focus.
            journey.activate(byLabel("Original", "downloadsList"));
            if (phone && attempt == 0)
                journey.activate(byLabel("Keep in Spool", "downloadsQuestion"));
            QString jobId;
            journey.await(
                [&] {
                    const auto jobs = journey.command({ "downloads", "list" })["jobs"].toArray();
                    if (jobs.size() != 1) {
                        if (attempt)
                            require(journey.find(byLabel("Keep in Spool", "downloadsQuestion"))["count"].toInt(-1) == 0,
                                "the second download asked for a folder again");
                        return false;
                    }
                    const auto job = jobs[0].toObject();
                    require(job["quality"] == "Original", "actual download chooser did not start the Original file");
                    if (job["failed"].toBool()) {
                        bool captured = false;
                        try {
                            const QImage frame = journey.capture();
                            QSaveFile file(root.filePath("download-failure.png"));
                            captured = file.open(QIODevice::WriteOnly)
                                && file.setPermissions(QFileDevice::ReadOwner | QFileDevice::WriteOwner)
                                && frame.save(&file, "PNG") && file.commit();
                        } catch (const std::exception&) {
                            // A missing diagnostic must not replace the observed failed job.
                        }
                        throw std::runtime_error(
                            QStringLiteral("real provider download failed (received=%1, total=%2, fixture_size=%3, "
                                           "server_media_bytes=%4, failure_frame=%5)")
                                .arg(job["received"].toInteger())
                                .arg(job["total"].toInteger())
                                .arg(fixture.mediaSize())
                                .arg(fixture.mediaBytes)
                                .arg(captured)
                                .toStdString());
                    }
                    jobId = job["id"].toString();
                    return job["state"] == "complete" && job["received"].toInteger() == fixture.mediaSize();
                },
                "download did not finish with the exact independent server byte count", 60000);
            require(!jobId.isEmpty() && fixture.mediaBytes - beforeDownload >= fixture.mediaSize(),
                "download never fetched the fixture media");
            journey.expect({ {}, {}, "Downloaded", "downloadsList", true });
            if (phone && attempt == 0) {
                if (journey.find(byObject("downloadRowMenuButton"))["inView"].toInt()) {
                    journey.activate(byObject("downloadRowMenuButton"));
                    journey.activate(byLabel("Delete downloaded file", "downloadActions"));
                } else {
                    journey.activate(byObject("removeDownloadButton"));
                }
                journey.activate(byLabel("Delete file", "downloadsQuestion"));
                journey.await([&] { return journey.command({ "downloads", "list" })["jobs"].toArray().isEmpty(); },
                    "deleting the saved movie did not empty the list");
            }
            journey.command({ "key", "back" });
        }

        journey.command({ "navigate", "settings" });
        journey.awaitRoute("settings", "settings did not open");
        journey.activate(byLabel("Search settings"), true);
        journey.text("playback/seekPreviews");
        journey.command({ "key", "ok" });
        journey.activate(byLabel("Seek previews", "shellRouteStack"), true);
        const bool originalPreview = journey.command({ "settings", "get", "playback/seekPreviews" })["values"]
                                         .toObject()["playback/seekPreviews"]
                                         .toBool();
        journey.activate(byLabel("Seek previews", "shellRouteStack"), true);
        journey.await(
            [&] {
                return journey.command({ "settings", "get", "playback/seekPreviews" })["values"]
                           .toObject()["playback/seekPreviews"]
                           .toBool()
                    != originalPreview;
            },
            "settings UI toggle did not commit its public value");
        journey.command({ "key", "back" });
        journey.command({ "key", "back" });
        journey.expect(byLabel("Appearance", "shellRouteStack"));
        // Disable settings sync before checking that offline playback sends
        // no authenticated traffic.
        journey.command({ "settings", "set", "settingsSync/enabled", "false" });
        journey.await(
            [&] {
                return journey.command({ "settings", "get", "settingsSync/status" })["values"]
                           .toObject()["settingsSync/status"]
                    == "off";
            },
            "settings sync did not turn off");
        journey.command({ "navigate", "settingsSync" });
        journey.awaitRoute("settingsSync", "settings sync did not open");
        journey.expect(byLabel("Turn on sync"));
        journey.command({ "key", "back" });
        journey.awaitRoute("settings", "Back from settings sync did not return to settings");
        double stoppedPosition = 0;
        if (!television) {
            journey.activate(byLabel("Downloads", "shellRouteStack"), true);
            // The Downloads action row: its summary says what it opens.
            journey.activate({ {}, {}, "· Play downloads offline", "shellRouteStack", true }, true);
            journey.expect(byLabel("Journey Film (2026)", "downloadsList"));
            journey.expect({ {}, {}, "Downloaded", "downloadsList", true });
            QString savedItemId;
            journey.await(
                [&] {
                    const auto libraries = journey.command({ "items", "libraries" })["items"].toArray();
                    for (const auto& value : libraries) {
                        const auto library = value.toObject();
                        if (library["title"] != "Downloads")
                            continue;
                        const auto files
                            = journey.command({ "catalog", library["id"].toString(), "0", "1" })["items"].toArray();
                        if (files.isEmpty())
                            return false;
                        const auto file = files[0].toObject();
                        require(file["title"] == "Journey Film" && file["playable"].toBool(),
                            "completed download was not published as the playable saved movie");
                        savedItemId = file["id"].toString();
                        return !savedItemId.isEmpty();
                    }
                    return false;
                },
                "download never appeared in the local catalogue");
            // The app measures each account's connection speed once, in the
            // background, after 5 s without playback or foreground loading. The
            // journey is never that quiet, so that probe is still owed here, and a
            // slow host reaches its 5 s inside the offline window: an
            // authenticated /Playback/BitrateTest that saved-media playback never
            // asked for. Run it now, while the server answers.
            journey.command({ "speed-test" });
            journey.await(
                [&] {
                    const auto accounts = journey.command({ "speed-test", "status" })["accounts"].toArray();
                    return !accounts.isEmpty()
                        && std::all_of(accounts.cbegin(), accounts.cend(), [](const QJsonValue& account) {
                               return !account["pending"].toBool() && !account["running"].toBool();
                           });
                },
                "the owed connection-speed probe did not finish before the server went offline");
            // A library listing the provider turned away (its operation limit, a
            // deadline) is retried in the background, and a download's source
            // update also triggers a background browse refresh. Wait for Home,
            // browse and every in-flight provider operation to settle before
            // cutting off the server.
            journey.await(
                [&] {
                    const auto current = journey.state();
                    return current["libraryRetries"].toInt() == 0 && !current["homeLoading"].toBool()
                        && !current["browseLoading"].toBool() && current["inFlightRequests"].toInt() == 0;
                },
                "background provider requests did not settle before the server went offline");
            fixturePhase = QStringLiteral("movie-offline");
            const qint64 offlineLogOffset = QFileInfo(root.filePath("app.stderr.log")).size();
            bool movieOfflinePassed = false;
            const auto retainOfflineLogOnFailure = qScopeGuard([&] {
                if (!movieOfflinePassed && fixturePhase == QLatin1String("movie-offline"))
                    retainOfflineWindowLog(root.path(), offlineLogOffset, fixture.origin());
            });
            // Every new authenticated request is unavailable, including playback
            // negotiation, metadata and media. The pre-existing idle event socket
            // cannot supply a playback plan or a stream.
            fixture.setNewRequestsAvailable(false);
            const int authenticatedBeforeOffline = fixture.authenticatedRequests;
            const int negotiationsBeforeOffline = fixture.playbackNegotiations;
            const int remoteRequests = fixture.mediaRequests;
            // OK on the finished download's row plays it.
            journey.await([&] { return journey.state()["focus"].toObject()["named"] == "downloadsList"; },
                "the downloads list did not take the focus");
            const auto offlineInput = journey.command({ "key", "ok" });
            require(offlineInput["busy"].toBool() && !offlineInput["playback"].toObject()["active"].toBool(),
                "offline activation must acknowledge the key before starting playback");
            const auto savedPlayback = [&] {
                const auto playback = journey.state(true)["playback"].toObject();
                const int endReason = playback["mpvEndReason"].toInt(-1);
                if (playback["failed"].toBool() || endReason >= 0) {
                    throw std::runtime_error(QStringLiteral("saved movie ended early (failed=%1, reason=%2, error=%3)")
                            .arg(playback["failed"].toBool())
                            .arg(endReason)
                            .arg(playback["mpvEndError"].toInt())
                            .toStdString());
                }
                return playback;
            };
            const auto savedPlaybackCommand = [&](const QStringList& args) {
                QJsonObject response;
                try {
                    journey.command(args, {}, true, {}, &response);
                } catch (const std::exception&) {
                    if (response["error"].toObject()["code"] == "no_playback")
                        savedPlayback();
                    throw;
                }
            };
            journey.await(
                [&] {
                    const auto playback = savedPlayback();
                    return playback["active"].toBool() && playback["title"] == "Journey Film";
                },
                "the Play offline action did not start the saved movie");
            // Request pause during startup. The player carries the intent into
            // loadfile if the renderer is still being prepared.
            savedPlaybackCommand({ "pause" });
            journey.await(
                [&] {
                    const auto playback = savedPlayback();
                    return playback["active"].toBool() && playback["loaded"].toBool() && playback["ready"].toBool()
                        && playback["paused"].toBool() && playback["embeddedVideo"].toBool()
                        && playback["duration"].toDouble() > 29;
                },
                "saved movie did not become ready for exact paused-frame seeking");
            savedPlaybackCommand({ "seek", "2" });
            journey.await(
                [&] {
                    const auto playback = savedPlayback();
                    const double position = playback["position"].toDouble();
                    return playback["paused"].toBool() && position > 1.5 && position < 2.5
                        && frameHasBands(journey.capture(true), 0);
                },
                "exact seek to 2 seconds did not render upright red-over-blue bands");
            savedPlaybackCommand({ "seek", "14" });
            journey.await(
                [&] {
                    const auto playback = savedPlayback();
                    const double position = playback["position"].toDouble();
                    return playback["paused"].toBool() && position > 13.5 && position < 14.5
                        && frameHasBands(journey.capture(true), 1);
                },
                "exact seek to 14 seconds did not render upright green-over-blue bands");
            savedPlaybackCommand({ "resume" });
            journey.await(
                [&] {
                    const auto playback = savedPlayback();
                    // The playing UI extrapolates beyond mpv's most recent
                    // sample. Pause freezes that estimate back at the sample.
                    return !playback["paused"].toBool() && playback["sampledPosition"].toDouble() > 14.5;
                },
                "real media clock did not progress after resume");
            journey.pauseForObservation("saved movie did not pause after its clock advanced");
            journey.await(
                [&] {
                    const auto playback = savedPlayback();
                    const auto sampleAge = playback["positionSampleAgeMs"].toInteger(-1);
                    stoppedPosition = playback["sampledPosition"].toDouble();
                    return playback["paused"].toBool() && sampleAge >= 0
                        && sampleAge <= playback["pauseRequestAgeMs"].toInteger(-1) && stoppedPosition > 14.5;
                },
                "saved movie did not report its advanced position after pause");
            // As a download opens, Spool asks its server once what it holds of the
            // title: without that, a play told later could undo a mark made on
            // another device. The play itself needs no answer.
            const int offlineRequests = fixture.authenticatedRequests - authenticatedBeforeOffline;
            if (offlineRequests != 1 || !fixture.offlineRequests.value(0).contains(QLatin1String("/Items?"))) {
                throw std::runtime_error(
                    QStringLiteral("saved-media playback asked its unavailable provider for more than the item's state "
                                   "(total=%1, eventReconnect=%2, progress=%3, preferences=%4): %5")
                        .arg(offlineRequests)
                        .arg(fixture.offlineSocketRequests)
                        .arg(fixture.offlineProgressRequests)
                        .arg(fixture.offlinePreferenceRequests)
                        .arg(fixture.offlineRequests.join(QStringLiteral("; ")))
                        .toStdString());
            }
            // From here on the play is over, and Spool may try to tell the server.
            journey.command({ "stop" });
            journey.await(
                [&] { return !journey.state()["playback"].toObject()["active"].toBool(); }, "player did not stop");
            journey.await(
                [&] {
                    const auto savedItem = journey.command({ "item-state", savedItemId });
                    return !savedItem["played"].toBool()
                        && std::abs(savedItem["positionSeconds"].toDouble() - stoppedPosition) < 0.5;
                },
                "stopping the movie did not save its paused position in the offline library");
            require(fixture.playbackNegotiations == negotiationsBeforeOffline,
                "saved-media playback renegotiated against the unavailable provider");
            require(fixture.mediaRequests == remoteRequests,
                "saved-media playback unexpectedly fetched the unavailable server");
            movieOfflinePassed = true;

            fixture.setNewRequestsAvailable(true);
        }
        // Release pre-stop details only after the server accepts the stop.
        // The stale snapshot must not roll back the app's newer position.
        fixturePhase = QStringLiteral("episode-initial");
        fixture.holdEpisodeDetails();
        const int detailsBeforePlayback = fixture.episodeDetailRequests;
        const int episodesBeforePlayback = fixture.episodeRequests;
        const int negotiationsBeforeOnline = fixture.playbackNegotiations;
        const qsizetype reportsBeforeOnline = fixture.reports.size();
        journey.command({ "home" });
        journey.openLibrary("Journey Library");
        journey.activate(byItem(episodeId, "libraryResultsGrid"));
        journey.awaitRoute("itemDetails", "activating the episode card did not open its details", episodeId);
        journey.command({ "key", "ok" });
        journey.await(
            [&] {
                if (fixture.playbackNegotiations <= negotiationsBeforeOnline)
                    return false;
                // A single read-only observation can miss its client deadline
                // while the new renderer surface starts. Keep the enclosing
                // deadline and require real playback.
                const auto playback = journey.state(true)["playback"].toObject();
                if (playback["failed"].toBool()) {
                    throw std::runtime_error(
                        QStringLiteral("episode playback failed (mpv_end_reason=%1, mpv_end_error=%2)")
                            .arg(playback["mpvEndReason"].toInt(-1))
                            .arg(playback["mpvEndError"].toInt())
                            .toStdString());
                }
                return playback["loaded"].toBool();
            },
            "online UI play did not negotiate and load real provider media");
        journey.pauseForObservation("episode did not pause before the controlled stop position");
        journey.await(
            [&] {
                return fixture.episodeDetailRequests > detailsBeforePlayback
                    && fixture.episodeRequests > episodesBeforePlayback;
            },
            "episode playback did not use real delayed details and series catalogue requests");
        journey.await(
            [&] {
                return std::any_of(fixture.reports.cbegin() + reportsBeforeOnline, fixture.reports.cend(),
                    [](const QJsonObject& report) {
                        return report["endpoint"] == "/Sessions/Playing" && report["ItemId"] == "journey-episode";
                    });
            },
            "real provider playback start for the online item was not reported");
        journey.command({ "seek", "14" });
        journey.await(
            [&] {
                const double position = journey.state()["playback"].toObject()["position"].toDouble();
                return position > 13.5 && position < 14.5 && frameHasBands(journey.capture(true), 1);
            },
            "online GPU playback did not deliver negotiated media");
        journey.command({ "stop" });
        fixturePhase = QStringLiteral("episode-first-stop");
        qint64 firstStopTicks = -1;
        journey.await(
            [&] {
                return std::any_of(fixture.reports.cbegin() + reportsBeforeOnline, fixture.reports.cend(),
                    [&firstStopTicks](const QJsonObject& report) {
                        const qint64 ticks = report["PositionTicks"].toVariant().toLongLong();
                        if (report["endpoint"] != "/Sessions/Playing/Stopped" || report["ItemId"] != "journey-episode"
                            || ticks <= 135000000 || ticks >= 145000000)
                            return false;
                        firstStopTicks = ticks;
                        return true;
                    });
            },
            "provider stop receipt did not independently observe the played media position");
        journey.await([&] { return !journey.state()["playback"].toObject()["active"].toBool(); },
            "episode playback remained active after the provider stop report");
        if (fixture.releasedEpisodeDetails == 0 && fixture.abandonedEpisodeDetails == 0) {
            throw std::runtime_error(
                QStringLiteral("no held episode detail request was released at stop or abandoned by the app "
                               "(held_ms=%1)")
                    .arg(fixture.releasedDetailsHeldMs)
                    .toStdString());
        }
        // An immediate refresh can still return pre-stop UserData. Verify the
        // saved position and the visible action even if the held read was cancelled.
        const auto stoppedEpisode = journey.command({ "item-state", episodeId });
        const auto actualStopTicks = qRound64(stoppedEpisode["positionSeconds"].toDouble(-1) * 10'000'000.0);
        if (actualStopTicks != firstStopTicks || stoppedEpisode["played"] != false) {
            throw std::runtime_error(QStringLiteral("episode details did not preserve the stopped state "
                                                    "(expected_ticks=%1, actual_ticks=%2, played=%3)")
                    .arg(firstStopTicks)
                    .arg(actualStopTicks)
                    .arg(stoppedEpisode["played"].toBool())
                    .toStdString());
        }
        journey.expect(byObject("detailPrimaryCaption", "Resume"));

        const auto resumeEpisode = [&](qint64 expectedTicks) {
            fixturePhase = QStringLiteral("episode-resume");
            journey.command({ "home" });
            journey.openLibrary("Journey Library");
            const int responsesBeforeReopen = fixture.episodeDetailResponses;
            journey.activate(byItem(episodeId, "libraryResultsGrid"));
            journey.awaitRoute("itemDetails", "reopening the episode card did not open its details", episodeId);
            journey.await([&] { return fixture.episodeDetailResponses > responsesBeforeReopen; },
                "reopened episode details did not fetch provider UserData");
            const int episodesBeforeResume = fixture.episodeRequests;
            const int negotiationsBeforeResume = fixture.playbackNegotiations;
            const qsizetype reportsBeforeResume = fixture.reports.size();
            journey.activate(byObject("detailPrimaryCaption", "Resume"));
            bool loaded = false;
            try {
                journey.await(
                    [&] {
                        loaded = journey.state()["playback"].toObject()["loaded"].toBool();
                        return fixture.episodeRequests > episodesBeforeResume && loaded;
                    },
                    "Resume did not hydrate the selected episode queue and load real media");
            } catch (const std::runtime_error& error) {
                throw std::runtime_error(QStringLiteral("%1 (episode requests=%2, playback negotiations=%3, loaded=%4)")
                        .arg(QString::fromUtf8(error.what()))
                        .arg(fixture.episodeRequests - episodesBeforeResume)
                        .arg(fixture.playbackNegotiations - negotiationsBeforeResume)
                        .arg(loaded)
                        .toStdString());
            }
            journey.pauseForObservation("resumed episode did not pause before observing its saved position");
            journey.await(
                [&] {
                    return std::any_of(fixture.reports.cbegin() + reportsBeforeResume, fixture.reports.cend(),
                        [expectedTicks](const QJsonObject& report) {
                            return report["endpoint"] == "/Sessions/Playing" && report["ItemId"] == "journey-episode"
                                && report["PositionTicks"].toVariant().toLongLong() == expectedTicks;
                        });
                },
                "selected episode Resume lost the stopped position during series hydration");
            const double expectedSeconds = double(expectedTicks) / 10000000.0;
            double resumePosition = -1;
            bool resumePaused = false;
            bool resumeGreen = false;
            try {
                journey.await(
                    [&] {
                        const auto playback = journey.state()["playback"].toObject();
                        resumePosition = playback["position"].toDouble();
                        resumePaused = playback["paused"].toBool();
                        // Allow generous pause-settlement headroom on slow simulator
                        // runners while still proving Resume started near expectedTicks.
                        if (resumePosition < expectedSeconds - 0.5 || resumePosition >= expectedSeconds + 15.0)
                            return false;
                        resumeGreen = frameHasBands(journey.capture(true), 1);
                        return resumeGreen;
                    },
                    "episode Resume did not decode the saved media position");
            } catch (const std::exception&) {
                throw std::runtime_error(QStringLiteral("episode Resume did not decode the saved media position "
                                                        "(expected=%1, position=%2, paused=%3, green=%4)")
                        .arg(expectedSeconds)
                        .arg(resumePosition)
                        .arg(resumePaused)
                        .arg(resumeGreen)
                        .toStdString());
            }
        };
        resumeEpisode(firstStopTicks);
        journey.command({ "seek", "20" });
        journey.await(
            [&] {
                const double position = journey.state()["playback"].toObject()["position"].toDouble();
                return position > 19.5 && position < 20.5 && frameHasBands(journey.capture(true), 1);
            },
            "second episode stop position was not reached");
        const qsizetype reportsBeforeSecondStop = fixture.reports.size();
        qint64 secondStopTicks = -1;
        fixturePhase = QStringLiteral("episode-second-stop");
        journey.command({ "stop" });
        journey.await([&] { return !journey.state()["playback"].toObject()["active"].toBool(); },
            "second episode stop did not settle");
        journey.await(
            [&] {
                return std::any_of(fixture.reports.cbegin() + reportsBeforeSecondStop, fixture.reports.cend(),
                    [&secondStopTicks](const QJsonObject& report) {
                        const qint64 ticks = report["PositionTicks"].toVariant().toLongLong();
                        if (report["endpoint"] != "/Sessions/Playing/Stopped" || report["ItemId"] != "journey-episode"
                            || ticks <= 195000000 || ticks >= 205000000)
                            return false;
                        secondStopTicks = ticks;
                        return true;
                    });
            },
            "second episode stop did not report its independently observed position");
        resumeEpisode(secondStopTicks);
        journey.command({ "stop" });
        journey.await([&] { return !journey.state()["playback"].toObject()["active"].toBool(); },
            "resumed episode did not stop before explicit restart");
        const qsizetype reportsBeforeRemote = fixture.reports.size();
        fixturePhase = QStringLiteral("episode-remote");
        // Use 5.5s so stopping preserves resume progress (>= 5s threshold in
        // isMeaningfulResumePosition, keeping "Start from beginning" visible
        // on fast runners) while still leaving 6.5s of pause-settlement
        // headroom before the 12s red-to-lime band boundary.
        // Name what a start that never loads did instead: negotiation, the
        // route it left behind, or a numeric mpv end receipt.
        const auto awaitLoaded = [&](const char *message, int negotiationsBefore) {
            QJsonObject observed;
            try {
                journey.await(
                    [&] {
                        observed = journey.state();
                        if (observed["playback"].toObject()["failed"].toBool())
                            throw std::runtime_error("playback failed before it loaded");
                        return observed["playback"].toObject()["loaded"].toBool();
                    },
                    message);
            } catch (const std::exception& error) {
                const auto playback = observed["playback"].toObject();
                throw std::runtime_error(QStringLiteral("%1 (negotiations=%2, route=%3, busy=%4, active=%5, loaded=%6, "
                                                        "failed=%7, mpv_end_reason=%8, mpv_end_error=%9)")
                        .arg(QString::fromUtf8(error.what()))
                        .arg(fixture.playbackNegotiations - negotiationsBefore)
                        .arg(observed["route"].toString())
                        .arg(observed["busy"].toBool())
                        .arg(playback["active"].toBool())
                        .arg(playback["loaded"].toBool())
                        .arg(playback["failed"].toBool())
                        .arg(playback["mpvEndReason"].toInt(-1))
                        .arg(playback["mpvEndError"].toInt())
                        .toStdString());
            }
        };
        const int negotiationsBeforeRemote = fixture.playbackNegotiations;
        require(fixture.sendRemotePlay(55000000), "real remote event socket was not connected");
        awaitLoaded("real inbound remote Play did not load the selected episode", negotiationsBeforeRemote);
        journey.pauseForObservation("inbound remote episode did not pause before observing its requested position");
        journey.await(
            [&] {
                return std::any_of(fixture.reports.cbegin() + reportsBeforeRemote, fixture.reports.cend(),
                    [](const QJsonObject& report) {
                        return report["endpoint"] == "/Sessions/Playing" && report["ItemId"] == "journey-episode"
                            && report["PositionTicks"].toVariant().toLongLong() == 55000000;
                    });
            },
            "cached local resume progress overrode the explicit inbound remote start position");
        double remotePosition = -1;
        bool remotePaused = false;
        bool remoteRed = false;
        bool remoteGreen = false;
        try {
            journey.await(
                [&] {
                    const auto playback = journey.state()["playback"].toObject();
                    remotePosition = playback["position"].toDouble();
                    remotePaused = playback["paused"].toBool();
                    const auto frame = journey.capture(true);
                    remoteRed = frameHasBands(frame, 0);
                    remoteGreen = frameHasBands(frame, 1);
                    // On slow software simulators playback can advance past the 12s
                    // red-to-lime boundary before pause settles; verify the decoded
                    // band matches the paused position while staying strictly below
                    // the ~20s cached resume position.
                    const bool expectedBand = remotePosition < 11.8
                        ? remoteRed
                        : (remotePosition > 12.2 ? remoteGreen : (remoteRed || remoteGreen));
                    return remotePosition > 5.0 && remotePosition < 18.5 && expectedBand;
                },
                "inbound remote start did not decode the explicitly requested position");
        } catch (const std::exception&) {
            throw std::runtime_error(
                QStringLiteral("inbound remote start did not decode the explicitly requested position "
                               "(position=%1, paused=%2, red=%3, green=%4)")
                    .arg(remotePosition)
                    .arg(remotePaused)
                    .arg(remoteRed)
                    .arg(remoteGreen)
                    .toStdString());
        }
        journey.command({ "stop" });
        journey.await(
            [&] {
                // A dropped read during handoff is not a stopped player.
                // Keep polling for an explicit inactive state within await's deadline.
                const auto playback = journey.state(true)["playback"].toObject();
                return playback["active"].isBool() && !playback["active"].toBool();
            },
            "remote episode did not stop before explicit restart");
        journey.expect(byLabel("Start from beginning"), true);
        const qsizetype reportsBeforeRestart = fixture.reports.size();
        fixturePhase = QStringLiteral("episode-restart");
        const int negotiationsBeforeRestart = fixture.playbackNegotiations;
        journey.activate(byLabel("Start from beginning"), true);
        awaitLoaded("explicit episode restart did not load", negotiationsBeforeRestart);
        journey.pauseForObservation("explicit episode restart did not pause before observing the beginning");
        journey.await(
            [&] {
                return std::any_of(fixture.reports.cbegin() + reportsBeforeRestart, fixture.reports.cend(),
                    [](const QJsonObject& report) {
                        return report["endpoint"] == "/Sessions/Playing" && report["ItemId"] == "journey-episode"
                            && report["PositionTicks"].toVariant().toLongLong() == 0;
                    });
            },
            "local resume precedence overrode explicit Play from start");
        double restartPosition = -1;
        bool restartRed = false;
        try {
            journey.await(
                [&] {
                    restartPosition = journey.state()["playback"].toObject()["position"].toDouble();
                    restartRed = frameHasBands(journey.capture(true), 0);
                    // The fixture stays red until 12s. Allow the same 0.2s
                    // timestamp/frame tolerance used at the remote-play boundary.
                    return restartPosition < 12.2 && restartRed;
                },
                "explicit episode restart did not decode the beginning");
        } catch (const std::exception&) {
            throw std::runtime_error(
                QStringLiteral("explicit episode restart did not decode the beginning (position=%1, red=%2)")
                    .arg(restartPosition)
                    .arg(restartRed)
                    .toStdString());
        }

        // EOF is driven by the real finite media, not a synthetic controller
        // signal. The decoded restart and server receipt prove repeat crossed
        // QML -> application queue -> mpv -> production provider reporting.
        fixturePhase = QStringLiteral("repeat-current-eof");
        journey.openPlaybackSettings();
        journey.activate(byLabel("Repeat", "playerOptionMenu"), true);
        if (qEnvironmentVariable("SPOOL_E2E_ANDROID_TV") == "1")
            journey.selectAndroidTvRepeatCurrent();
        else
            journey.activate(byLabel("Repeat current item", "playerOptionMenu"), true);
        const qsizetype reportsBeforeRepeat = fixture.reports.size();
        const int negotiationsBeforeRepeat = fixture.playbackNegotiations;
        journey.command({ "seek", "88" });
        journey.await([&] { return journey.state()["playback"].toObject()["position"].toDouble() > 87.5; },
            "repeat journey did not reach the end of the paused item");
        journey.command({ "resume" });
        QJsonObject repeatPlayback;
        bool repeatStartedAtZero = false;
        try {
            journey.await(
                [&] {
                    repeatPlayback = journey.state()["playback"].toObject();
                    repeatStartedAtZero = std::any_of(fixture.reports.cbegin() + reportsBeforeRepeat,
                        fixture.reports.cend(), [](const QJsonObject& report) {
                            return report["endpoint"] == "/Sessions/Playing" && report["ItemId"] == "journey-episode"
                                && report["RepeatMode"] == "RepeatOne"
                                && report["PositionTicks"].toVariant().toLongLong() == 0;
                        });
                    return fixture.playbackNegotiations > negotiationsBeforeRepeat && repeatPlayback["loaded"].toBool()
                        && repeatStartedAtZero;
                },
                "Repeat current item did not renegotiate and report an actual restart from zero");
        } catch (const std::exception& error) {
            throw std::runtime_error(
                QStringLiteral("%1 (negotiations=%2, reportedRestart=%3, active=%4, loaded=%5, paused=%6, position=%7)")
                    .arg(QString::fromUtf8(error.what()))
                    .arg(fixture.playbackNegotiations - negotiationsBeforeRepeat)
                    .arg(repeatStartedAtZero)
                    .arg(repeatPlayback["active"].toBool())
                    .arg(repeatPlayback["loaded"].toBool())
                    .arg(repeatPlayback["paused"].toBool())
                    .arg(repeatPlayback["position"].toDouble(), 0, 'f', 2)
                    .toStdString());
        }
        journey.pauseForObservation("repeated item did not pause after its first renderer restart");
        journey.await(
            [&] {
                const auto playback = journey.state()["playback"].toObject();
                return playback["loaded"].toBool() && playback["paused"].toBool()
                    && playback["position"].toDouble() < 11.5 && frameHasBands(journey.capture(true), 0);
            },
            "repeated item did not decode its beginning");

        // After-current has precedence over repeat-one. Leave repeat enabled:
        // merely clearing the repeat setting would make this a false positive.
        fixturePhase = QStringLiteral("sleep-after-current-eof");
        journey.openPlaybackSettings();
        journey.expect(byObject("playerRepeatDetail", "Current item"), true);
        journey.activate(byLabel("Sleep timer", "playerOptionMenu"), true);
        journey.activate(byLabel("15 minutes", "playerOptionMenu"), true);
        journey.openPlaybackSettings();
        journey.expect({ "playerSleepDetail", {}, "remaining", {}, true }, true);
        journey.activate(byLabel("Sleep timer", "playerOptionMenu"), true);
        journey.activate(byLabel("Add 15 minutes", "playerOptionMenu"), true);
        journey.openPlaybackSettings();
        journey.activate(byLabel("Sleep timer", "playerOptionMenu"), true);
        journey.activate(byLabel("Turn off", "playerOptionMenu"), true);
        journey.openPlaybackSettings();
        journey.expect(byObject("playerSleepDetail", "Off"), true);
        journey.activate(byLabel("Sleep timer", "playerOptionMenu"), true);
        journey.activate(byLabel("End of this item", "playerOptionMenu"), true);
        journey.openPlaybackSettings();
        journey.expect(byObject("playerRepeatDetail", "Current item"), true);
        journey.expect(byObject("playerSleepDetail", "End of this item"), true);
        journey.command({ "key", "back" });
        journey.command({ "seek", "88" });
        journey.await([&] { return journey.state()["playback"].toObject()["position"].toDouble() > 87.5; },
            "sleep journey did not reach the end of the paused item");
        const qsizetype reportsBeforeSleep = fixture.reports.size();
        const int negotiationsBeforeSleep = fixture.playbackNegotiations;
        journey.command({ "resume" });
        journey.await(
            [&] {
                return !journey.state()["playback"].toObject()["active"].toBool()
                    && std::any_of(fixture.reports.cbegin() + reportsBeforeSleep, fixture.reports.cend(),
                        [](const QJsonObject& report) {
                            return report["endpoint"] == "/Sessions/Playing/Stopped"
                                && report["ItemId"] == "journey-episode"
                                && report["PositionTicks"].toVariant().toLongLong() >= 880000000;
                        });
            },
            "After current item did not stop real playback and report the completed item's position");
        QElapsedTimer stoppedWindow;
        stoppedWindow.start();
        do {
            require(!journey.state()["playback"].toObject()["active"].toBool(),
                "sleep completion briefly stopped but repeat restarted playback");
            require(fixture.playbackNegotiations == negotiationsBeforeSleep,
                "sleep completion negotiated another item despite After current item");
            turn();
        } while (stoppedWindow.elapsed() < 1500);
        require(fixture.playedItems.contains("journey-episode"),
            "completed episode never persisted its watched state to the real provider");
        // A film that moved less than two seconds since counts as where it was.
        if (!television
            && (fixture.savedPositions.size() != 1
                || std::abs(double(fixture.savedPositions.front()) / 10'000'000 - stoppedPosition) > 2)) {
            throw std::runtime_error(
                QStringLiteral("the server that is back was not told once where the saved movie stopped "
                               "(times=%1, last_ticks=%2, stopped=%3)")
                    .arg(fixture.savedPositions.size())
                    .arg(fixture.savedPositions.value(fixture.savedPositions.size() - 1, -1))
                    .arg(stoppedPosition)
                    .toStdString());
        }
        require(fixture.unexpected.isEmpty(), "fixture observed unexpected or unauthorized production traffic");
        // Emby pairs a socket with its session only by api_key; one without it
        // would open and never carry an event.
        require(fixture.unboundSockets == 0, "the provider opened an event socket Emby could not pair with a session");
        require(fixture.connectionsAhead <= fixture.playbackNegotiations,
            "the player connected to the server ahead of a play that was never resolved");
        leaveDuringDirectOutput();
        quitDuringPlayback();
        fixturePhase = QStringLiteral("complete");
        std::cout << (emby ? "app-journey-emby" : "app-journey") << ": real login/filter/retained-details/settings/"
                  << (television ? "no-drive/" : "download/offline/") << "online/repeat/sleep GPU journey completed\n";
        return 0;
    } catch (const std::exception& error) {
        if (root.isValid()) {
            root.setAutoRemove(false);
            std::cerr << "app-journey: private failure artifacts retained at " << root.path().toStdString() << '\n';
        }
        std::cerr << "app-journey: failure phase " << fixturePhase.toStdString() << '\n';
        std::cerr << "app-journey: " << error.what() << '\n';
        if (!unwindingCleanupFailure.isEmpty())
            std::cerr << "app-journey: after that failure, " << unwindingCleanupFailure.toStdString() << '\n';
        return 1;
    }
}

#if defined(Q_OS_LINUX) && !defined(Q_OS_ANDROID)
int quitCrash(int argc, char **argv)
{
    QCoreApplication application(argc, argv);
    const QString program = application.applicationFilePath();
    const QStringList child { "--child", "app-journey-quit-crash" };
    if (application.arguments().contains("--app")) {
        ::prctl(PR_SET_DUMPABLE, 0); // A crash on purpose, not one to report.
        std::signal(SIGTERM, [](int) { SpoolTests::propagateCrash(SIGSEGV); });
        std::cout << "ready" << std::endl;
        return application.exec();
    }
    if (application.arguments().contains("--journey")) {
        ::prctl(PR_SET_DUMPABLE, 0);
        Journey journey({}, QProcessEnvironment::systemEnvironment(), QDir::tempPath());
        journey.app.start(program, child + QStringList { "--app" });
        return journey.app.waitForReadyRead(10000) ? 0 : 2;
    }
    QProcess journey;
    journey.setProcessChannelMode(QProcess::ForwardedChannels);
    journey.start(program, child + QStringList { "--journey" });
    if (journey.waitForFinished(30000) && journey.exitStatus() == QProcess::CrashExit && journey.exitCode() == SIGSEGV)
        return 0;
    std::cerr << "app-journey: an app that crashed while it quit did not fail its journey\n";
    return 1;
}
#endif
} // namespace AppJourney

SPOOL_TEST_MAIN("app-journey")
{
    return AppJourney::run(argc, argv, AppJourney::MediaBrowserFixture::Flavour::Jellyfin);
}
