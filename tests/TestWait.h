#pragma once

#include "TestRequire.h"

#include <QEventLoop>
#include <QTimer>

namespace SpoolTests {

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
