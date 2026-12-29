#pragma once

#include <QDeadlineTimer>
#include <QPromise>
#include <QSet>
#include <QThread>

namespace Spool::Async {

// Only the application thread starts and retires drive threads. Keep them
// registered through thread-local cleanup, even after the promise is ready.
inline QSet<QThread *> driveThreads;

inline void startDriveThread(QThread *thread)
{
    driveThreads.insert(thread);
    QObject::connect(thread, &QObject::destroyed, [thread] { driveThreads.remove(thread); });
    QObject::connect(thread, &QThread::finished, thread, &QObject::deleteLater);
    thread->start();
}

inline bool stopDriveThreads()
{
    const QDeadlineTimer deadline(1000, Qt::PreciseTimer);
    for (auto *thread : std::as_const(driveThreads))
        thread->requestInterruption();
    for (auto *thread : std::as_const(driveThreads)) {
        if (!thread->wait(deadline))
            return false;
    }
    return true;
}

inline bool driveStopping()
{
    return QThread::currentThread()->isInterruptionRequested();
}

// A dead mount can block a system call indefinitely. Qt waits for the global
// pool at exit, so run these probes on independent threads with owned inputs.
template <typename Work> auto driveTask(Work work)
{
    using Result = std::invoke_result_t<Work>;
    QPromise<Result> promise;
    promise.start();
    auto future = promise.future();
    auto *thread = QThread::create([promise = std::move(promise), work = std::move(work)]() mutable {
        try {
            promise.addResult(work());
        } catch (...) {
            promise.setException(std::current_exception());
        }
        promise.finish();
    });
    startDriveThread(thread);
    return future;
}

} // namespace Spool::Async
