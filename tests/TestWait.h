#pragma once

#include "TestRequire.h"

#include <QCoreApplication>
#include <QEventLoop>
#include <QTimer>

namespace SpoolTests {

// For predicates changed by Qt events (signals, network replies, queued calls),
// not external state that can change without waking the Qt event dispatcher.
// A single deadline bounds failure; successful waits never sleep or poll.
template <typename Predicate> bool waitForEvent(Predicate predicate, int timeoutMs = 5000)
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
template <typename Predicate> void waitUntil(Predicate predicate, const char *message)
{
    if (predicate())
        return;
    QEventLoop loop;
    QTimer poll;
    QTimer deadline;
    deadline.setSingleShot(true);
    QObject::connect(&poll, &QTimer::timeout, &loop, [&] {
        if (predicate())
            loop.quit();
    });
    QObject::connect(&deadline, &QTimer::timeout, &loop, &QEventLoop::quit);
    poll.start(0);
    deadline.start(5000);
    loop.exec();
    require(predicate(), message);
}

} // namespace SpoolTests
