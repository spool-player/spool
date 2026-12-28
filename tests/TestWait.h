#pragma once

#include "TestRequire.h"

#include <QCoreApplication>
#include <QEventLoop>
#include <QTimer>

namespace SpoolTests {

// The default bound on an asynchronous wait. It only fails a stuck test, so it
// is sized for the slowest CI runner, not for how long the work usually takes.
inline constexpr int kHangGuardMs = 30000;

// For predicates changed by Qt events (signals, network replies, queued calls),
// not external state that can change without waking the Qt event dispatcher.
// A single deadline bounds failure; successful waits never sleep or poll.
template <typename Predicate> bool waitForEvent(Predicate predicate, int timeoutMs = kHangGuardMs)
{
    QEventLoop events;
    QTimer deadline;
    deadline.setSingleShot(true);
    deadline.setTimerType(Qt::PreciseTimer);
    deadline.start(timeoutMs);
    while (true) {
        QCoreApplication::sendPostedEvents(nullptr, QEvent::DeferredDelete);
        if (predicate())
            return true;
        if (!deadline.isActive())
            return false;
        events.processEvents(QEventLoop::AllEvents | QEventLoop::WaitForMoreEvents);
    }
}

// File writes, worker state and playback progress can change without a
// notification on this thread. Check on events and wake periodically if idle.
template <typename Predicate> bool waitForCondition(Predicate predicate, int timeoutMs = kHangGuardMs)
{
    QTimer poll;
    poll.start(2);
    return waitForEvent(predicate, timeoutMs);
}

// A result seen once counts, even if the program has gone on by the time its
// events are done, or shows it only inside a nested event loop.
template <typename Predicate> void waitUntil(Predicate predicate, const char *message)
{
    bool seen = false;
    bool checking = false; // The predicate can itself wait for an answer.
    const auto check = [&] {
        if (!seen && !checking) {
            checking = true;
            seen = predicate();
            checking = false;
        }
        return seen;
    };
    QTimer poll;
    QObject::connect(&poll, &QTimer::timeout, check);
    poll.start(2);
    require(waitForEvent(check), message);
}

inline void turn(int milliseconds)
{
    waitForEvent([] { return false; }, milliseconds);
}

} // namespace SpoolTests
