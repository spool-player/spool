#pragma once

#include <chrono>
#include <condition_variable>
#include <csignal>
#include <cstdio>
#include <cstdlib>
#include <mutex>
#include <thread>

#if defined(__unix__) || defined(__APPLE__)
#include <pthread.h>
#endif

namespace SpoolTests {

// A selector that blocks without a deadline is otherwise killed silently by the
// runner's 180 s watchdog. This names the stage it was stuck in, as a failed
// requirement, and then aborts the main thread (Unix) so the crash report's
// backtrace shows the wait it never left.
class StageWatchdog {
public:
    explicit StageWatchdog(const char *selector, std::chrono::seconds limit = std::chrono::seconds(60))
        : m_selector(selector)
        , m_limit(limit)
        , m_since(std::chrono::steady_clock::now())
    {
        m_thread = std::thread([this] { watch(); });
    }
    ~StageWatchdog()
    {
        {
            const std::lock_guard lock(m_mutex);
            m_done = true;
        }
        m_wake.notify_all();
        m_thread.join();
    }
    StageWatchdog(const StageWatchdog&) = delete;
    StageWatchdog& operator=(const StageWatchdog&) = delete;

    void enter(const char *stage)
    {
        {
            const std::lock_guard lock(m_mutex);
            m_stage = stage;
            m_since = std::chrono::steady_clock::now();
        }
        m_wake.notify_all();
    }

private:
    void watch()
    {
        std::unique_lock lock(m_mutex);
        while (!m_done) {
            const auto deadline = m_since + m_limit;
            if (m_wake.wait_until(lock, deadline) != std::cv_status::timeout
                || std::chrono::steady_clock::now() < m_since + m_limit)
                continue;
            std::fprintf(stderr, "spool-test-require: %s stuck for %lld s in stage: %s\n", m_selector,
                static_cast<long long>(m_limit.count()), m_stage);
            std::fflush(stderr);
#if defined(__unix__) || defined(__APPLE__)
            pthread_kill(m_main, SIGABRT);
            // The main thread may not run its handler while blocked in the kernel.
            lock.unlock();
            std::this_thread::sleep_for(std::chrono::seconds(10));
#endif
            std::abort();
        }
    }

    const char *m_selector;
    const std::chrono::seconds m_limit;
    std::mutex m_mutex;
    std::condition_variable m_wake;
    const char *m_stage = "startup";
    std::chrono::steady_clock::time_point m_since;
    bool m_done = false;
#if defined(__unix__) || defined(__APPLE__)
    const pthread_t m_main = pthread_self();
#endif
    std::thread m_thread;
};

} // namespace SpoolTests
