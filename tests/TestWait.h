#pragma once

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

} // namespace SpoolTests
