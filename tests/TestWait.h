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

// Pump asynchronous completions until their observable result arrives. The
// deadline only fails a stuck test; no assertion depends on elapsed real time.
// The loop still delivers timers that were due when it was told to quit, so a
// result seen once counts even if the next step has already begun.
template <typename Predicate> void waitUntil(Predicate predicate, const char *message)
{
    if (predicate())
        return;
    QEventLoop loop;
    QTimer poll;
    QTimer deadline;
    bool seen = false;
    deadline.setSingleShot(true);
    QObject::connect(&poll, &QTimer::timeout, &loop, [&] {
        if (!seen && predicate()) {
            seen = true;
            loop.quit();
        }
    });
    QObject::connect(&deadline, &QTimer::timeout, &loop, &QEventLoop::quit);
    poll.start(0);
    deadline.start(kHangGuardMs);
    loop.exec();
    require(seen || predicate(), message);
}

} // namespace SpoolTests
