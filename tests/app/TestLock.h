#pragma once

#include "TestRequire.h"
#include "common/FileLock.h"

#include <QThread>

#include <memory>
#include <thread>

namespace SpoolTests {

// Another window has the file as `work` begins, and lets go a moment later.
template <typename Work> void whileBusy(const QString& path, Work work)
{
    auto other = std::make_unique<Spool::FileLock>(path + QStringLiteral(".lock"));
    require(other->take() == Spool::FileLock::State::Mine, "another window has the file");
    std::thread window([&other] {
        QThread::msleep(400);
        other.reset();
    });
    // So that a slow computer does not end the wait first.
    Spool::FileLock::closingLeftMs = 60000;
    work();
    window.join();
    Spool::FileLock::closingLeftMs = 1000;
}

} // namespace SpoolTests
