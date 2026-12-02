#include "CrashReport.h"

#include <csignal>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <exception>
#include <iterator>
#include <string>

#if defined(__GLIBCXX__) || defined(_LIBCPP_VERSION)
#include <cxxabi.h>
#include <typeinfo>
#define SPOOL_CRASH_CXXABI 1
#endif
#ifdef _WIN32
#include <windows.h>
// dbghelp.h needs windows.h first.
#include <dbghelp.h>
#else
#include <unistd.h>
#if !defined(SPOOL_MOBILE_TEST_BUNDLE)
#include <dlfcn.h>
#include <execinfo.h>
#include <signal.h>
#endif
#endif

namespace SpoolTests {

const char *crashName(int exitCode)
{
#ifdef _WIN32
    switch (static_cast<unsigned int>(exitCode)) {
    case 0xC0000005u:
        return "EXCEPTION_ACCESS_VIOLATION";
    case 0xC0000025u: // Also what the runner turns abort() into.
        return "EXCEPTION_NONCONTINUABLE_EXCEPTION";
    case 0xC00000FDu:
        return "EXCEPTION_STACK_OVERFLOW";
    case 0xC0000409u:
        return "STATUS_STACK_BUFFER_OVERRUN";
    case 0xC000001Du:
        return "EXCEPTION_ILLEGAL_INSTRUCTION";
    case 0xC0000094u:
        return "EXCEPTION_INT_DIVIDE_BY_ZERO";
    case 0xC0000374u:
        return "STATUS_HEAP_CORRUPTION";
    case 0x80000003u:
        return "EXCEPTION_BREAKPOINT";
    case 0xE06D7363u:
        return "MSVC_CXX_EXCEPTION";
    }
    return nullptr;
#else
    switch (exitCode) {
    case SIGABRT:
        return "SIGABRT";
    case SIGSEGV:
        return "SIGSEGV";
    case SIGBUS:
        return "SIGBUS";
    case SIGILL:
        return "SIGILL";
    case SIGFPE:
        return "SIGFPE";
    case SIGTRAP:
        return "SIGTRAP";
    case SIGSYS:
        return "SIGSYS";
    case SIGKILL:
        return "SIGKILL";
    case SIGTERM:
        return "SIGTERM";
    case SIGINT:
        return "SIGINT";
    case SIGQUIT:
        return "SIGQUIT";
    case SIGHUP:
        return "SIGHUP";
    case SIGPIPE:
        return "SIGPIPE";
    case SIGALRM:
        return "SIGALRM";
    case SIGXCPU:
        return "SIGXCPU";
    case SIGXFSZ:
        return "SIGXFSZ";
    case SIGUSR1:
        return "SIGUSR1";
    case SIGUSR2:
        return "SIGUSR2";
    }
    return nullptr;
#endif
}

namespace {
    std::terminate_handler previousTerminate = nullptr;

    // write(2) on Unix: callable from a signal handler.
    void put(const char *text)
    {
#ifdef _WIN32
        std::fputs(text, stderr);
        std::fflush(stderr);
#else
        std::size_t length = std::strlen(text);
        while (length > 0) {
            const ssize_t written = ::write(STDERR_FILENO, text, length);
            if (written <= 0)
                return;
            text += written;
            length -= std::size_t(written);
        }
#endif
    }

    std::string demangled(const char *name)
    {
#ifdef SPOOL_CRASH_CXXABI
        int status = 0;
        char *readable = abi::__cxa_demangle(name, nullptr, nullptr, &status);
        if (status == 0 && readable) {
            std::string result(readable);
            std::free(readable);
            return result;
        }
#endif
        return name;
    }

#if !defined(SPOOL_MOBILE_TEST_BUNDLE)
    constexpr int kMaxFrames = 64;
    // Set once a backtrace is in the log, so the abort() that follows an
    // uncaught exception adds only its signal line.
    volatile std::sig_atomic_t stackReported = 0;

#ifdef _WIN32
    bool symbolsReady = false;

    // Module-relative offsets resolve offline against the matching PDB even
    // when this process could not load symbols.
    void writeBacktrace()
    {
        void *frames[kMaxFrames];
        const USHORT count = CaptureStackBackTrace(1, kMaxFrames, frames, nullptr);
        put("spool-test-crash: backtrace\n");
        alignas(SYMBOL_INFO) char storage[sizeof(SYMBOL_INFO) + 256];
        for (USHORT index = 0; index < count; ++index) {
            const auto address = reinterpret_cast<DWORD64>(frames[index]);
            // A return address can lie past a noreturn call's own function.
            const DWORD64 lookup = index > 0 ? address - 1 : address;
            HMODULE module = nullptr;
            char path[MAX_PATH] = "?";
            if (GetModuleHandleExA(
                    GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS | GET_MODULE_HANDLE_EX_FLAG_UNCHANGED_REFCOUNT,
                    reinterpret_cast<LPCSTR>(frames[index]), &module))
                GetModuleFileNameA(module, path, MAX_PATH);
            const char *slash = std::strrchr(path, '\\');
            char line[640];
            int used = std::snprintf(line, sizeof(line), "  #%u %s+0x%llx", unsigned(index), slash ? slash + 1 : path,
                static_cast<unsigned long long>(address - reinterpret_cast<DWORD64>(module)));
            auto *symbol = reinterpret_cast<SYMBOL_INFO *>(storage);
            symbol->SizeOfStruct = sizeof(SYMBOL_INFO);
            symbol->MaxNameLen = 255;
            DWORD64 displacement = 0;
            if (used > 0 && std::size_t(used) < sizeof(line) && symbolsReady
                && SymFromAddr(GetCurrentProcess(), lookup, &displacement, symbol))
                used += std::snprintf(line + used, sizeof(line) - std::size_t(used), " %s+0x%llx", symbol->Name,
                    static_cast<unsigned long long>(displacement));
            put(line);
            put("\n");
        }
    }

    using SignalHandler = void (*)(int);
    SignalHandler previousAbort = SIG_DFL;
    LPTOP_LEVEL_EXCEPTION_FILTER previousFilter = nullptr;

    void onAbort(int signal)
    {
        put("spool-test-crash: fatal signal SIGABRT\n");
        if (!stackReported) {
            stackReported = 1;
            writeBacktrace();
        }
        // The runner's own handler turns abort() into a failing NTSTATUS.
        std::signal(SIGABRT, previousAbort);
        if (previousAbort != SIG_DFL && previousAbort != SIG_IGN && previousAbort != SIG_ERR)
            previousAbort(signal);
    }

    LONG WINAPI onUnhandledException(EXCEPTION_POINTERS *pointers)
    {
        const DWORD code = pointers->ExceptionRecord->ExceptionCode;
        // The C runtime's filter (previousFilter) sends an uncaught C++
        // exception to std::terminate, which reports it with its what().
        if (code != 0xE06D7363u) {
            const char *name = crashName(static_cast<int>(code));
            char line[160];
            std::snprintf(line, sizeof(line), "spool-test-crash: fatal exception 0x%08lX %s at %p\n",
                static_cast<unsigned long>(code), name ? name : "unknown", pointers->ExceptionRecord->ExceptionAddress);
            put(line);
            if (!stackReported) {
                stackReported = 1;
                writeBacktrace();
            }
        }
        return previousFilter ? previousFilter(pointers) : EXCEPTION_CONTINUE_SEARCH;
    }
#else
    // Not async-signal-safe (dladdr, allocation): only for std::terminate.
    void writeBacktrace()
    {
        void *frames[kMaxFrames];
        const int count = ::backtrace(frames, kMaxFrames);
        put("spool-test-crash: backtrace\n");
        for (int index = 1; index < count; ++index) {
            char text[96];
            std::snprintf(text, sizeof(text), "  #%d %p", index, frames[index]);
            std::string line(text);
            Dl_info info {};
            // A return address can lie past a noreturn call's own function.
            if (dladdr(static_cast<char *>(frames[index]) - 1, &info) && info.dli_fname) {
                // Module-relative offsets resolve offline with addr2line/atos.
                const char *slash = std::strrchr(info.dli_fname, '/');
                std::snprintf(text, sizeof(text), "+0x%zx",
                    std::size_t(reinterpret_cast<std::uintptr_t>(frames[index])
                        - reinterpret_cast<std::uintptr_t>(info.dli_fbase)));
                line += ' ';
                line += slash ? slash + 1 : info.dli_fname;
                line += text;
                if (info.dli_sname) {
                    std::snprintf(text, sizeof(text), "+0x%zx",
                        std::size_t(reinterpret_cast<std::uintptr_t>(frames[index])
                            - reinterpret_cast<std::uintptr_t>(info.dli_saddr)));
                    line += ' ';
                    line += demangled(info.dli_sname);
                    line += text;
                }
            }
            line += '\n';
            put(line.c_str());
        }
    }

    constexpr int kFatalSignals[] = { SIGABRT, SIGSEGV, SIGBUS, SIGILL, SIGFPE, SIGTRAP, SIGSYS };
    struct sigaction previousActions[std::size(kFatalSignals)];
    // Large enough for backtrace_symbols_fd after a stack overflow.
    alignas(16) char alternateStack[256 * 1024];

    bool cpuFault(int signal)
    {
        return signal == SIGSEGV || signal == SIGBUS || signal == SIGILL || signal == SIGFPE;
    }

    bool sentByProcess(const siginfo_t *info)
    {
        if (!info || info->si_code == SI_USER || info->si_code == SI_QUEUE)
            return true;
#ifdef SI_TKILL
        if (info->si_code == SI_TKILL)
            return true;
#endif
        return info->si_code <= 0;
    }

    void onSignal(int signal, siginfo_t *info, void *)
    {
        const char *name = crashName(signal);
        put("spool-test-crash: fatal signal ");
        put(name ? name : "unknown");
        put("\n");
        if (!stackReported) {
            stackReported = 1;
            void *frames[kMaxFrames];
            const int count = ::backtrace(frames, kMaxFrames);
            put("spool-test-crash: backtrace\n");
            ::backtrace_symbols_fd(frames, count, STDERR_FILENO);
        }
        // Give the signal back to whatever handled it before, normally the
        // default action, so the process dies with this signal and platform
        // crash reporters still see it. A CPU fault recurs when the faulting
        // instruction is retried; a raised or sent signal is raised again.
        for (std::size_t index = 0; index < std::size(kFatalSignals); ++index) {
            if (kFatalSignals[index] == signal)
                sigaction(signal, &previousActions[index], nullptr);
        }
        if (!cpuFault(signal) || sentByProcess(info))
            raise(signal);
    }
#endif
#endif

    [[noreturn]] void onTerminate()
    {
        std::string line = "spool-test-crash: std::terminate";
        if (const std::exception_ptr error = std::current_exception()) {
            line = "spool-test-crash: uncaught exception";
#ifdef SPOOL_CRASH_CXXABI
            if (const std::type_info *type = abi::__cxa_current_exception_type()) {
                line += " of type ";
                line += demangled(type->name());
            }
#endif
            try {
                std::rethrow_exception(error);
            } catch (const std::exception& exception) {
                line += ": ";
                line += std::string(exception.what()).substr(0, 512);
            } catch (...) {
            }
        } else {
            line += " without an active exception";
        }
        line += '\n';
        put(line.c_str());
#if !defined(SPOOL_MOBILE_TEST_BUNDLE)
        if (!stackReported) {
            stackReported = 1;
            writeBacktrace();
        }
#endif
        // The platform's own handler still runs: Android and Apple put its
        // message in the crash report they file for the abort it raises.
        if (previousTerminate)
            previousTerminate();
        std::abort();
    }
} // namespace

void installCrashReport()
{
    previousTerminate = std::set_terminate(onTerminate);
#if defined(SPOOL_MOBILE_TEST_BUNDLE)
    // The OS crash reporter owns signals and stacks on a phone or TV. The
    // uncaught exception still lands in the selector's own log, which the
    // device runner reads back when the selector dies.
#elif defined(_WIN32)
    SymSetOptions(SYMOPT_UNDNAME | SYMOPT_DEFERRED_LOADS);
    symbolsReady = SymInitialize(GetCurrentProcess(), nullptr, TRUE);
    previousAbort = std::signal(SIGABRT, onAbort);
    previousFilter = SetUnhandledExceptionFilter(onUnhandledException);
#else
    // backtrace() loads its unwinder on first use; do that outside a handler.
    void *warm[1];
    ::backtrace(warm, 1);
    stack_t stack {};
    stack.ss_sp = alternateStack;
    stack.ss_size = sizeof(alternateStack);
    sigaltstack(&stack, nullptr);
    for (std::size_t index = 0; index < std::size(kFatalSignals); ++index) {
        struct sigaction action {};
        action.sa_sigaction = onSignal;
        action.sa_flags = SA_SIGINFO | SA_ONSTACK;
        sigemptyset(&action.sa_mask);
        sigaction(kFatalSignals[index], &action, &previousActions[index]);
    }
#endif
}

} // namespace SpoolTests
