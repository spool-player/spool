#pragma once

#include <QCoroTask>
#include <QElapsedTimer>

#include <cstdlib>
#include <exception>
#include <iostream>
#include <string_view>
#include <utility>

namespace SpoolTests {

// A rejected await rethrows from QCoro::waitFor. Uncaught, that is a bare
// SIGABRT; here it fails the selector naming the call, how long it ran and the
// rejection code (operation_timeout, script_interrupted, network_error...).
template <typename Task> decltype(auto) awaitCall(const char *call, Task&& task)
{
    QElapsedTimer timer;
    timer.start();
    try {
        return QCoro::waitFor(std::forward<Task>(task));
    } catch (const std::exception& error) {
        std::cerr << "spool-test-require: " << call << " rejected after " << timer.elapsed()
                  << " ms: " << std::string_view(error.what()).substr(0, 200) << '\n';
        std::exit(EXIT_FAILURE);
    }
}

} // namespace SpoolTests
