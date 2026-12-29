#pragma once

#include <QPromise>
#include <QThread>

namespace Spool::Async {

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
    QObject::connect(thread, &QThread::finished, thread, &QObject::deleteLater);
    thread->start();
    return future;
}

} // namespace Spool::Async
