#pragma once

#include <QString>

#include <array>
#include <chrono>
#include <functional>
#include <optional>

namespace Spool::ProviderUpdateSchedule {

// What asked for an update check.
enum class Trigger {
    Launch,
    // The app came back to the foreground.
    Foreground,
    // The timer armed after the previous check: the periodic check, or a
    // retry while checks keep failing.
    Periodic,
    // The viewer pressed "Check for updates".
    Manual,
    // The policy left "Only when I check": like a return to the foreground,
    // except that a device that never checked checks soon too, and a recent
    // check arms the periodic timer instead of nothing.
    Resume,
};

struct Timings {
    std::chrono::milliseconds launchDelay { std::chrono::seconds(8) };
    std::chrono::milliseconds foregroundDelay { std::chrono::seconds(5) };
    // A return to the foreground only checks when the last check is older.
    std::chrono::milliseconds staleAfter { std::chrono::minutes(60) };
    std::chrono::milliseconds period { std::chrono::hours(6) };
    std::chrono::milliseconds jitter { std::chrono::minutes(30) };
    // After a check in which any catalogue or feed failed, the next comes
    // sooner: one after another, then the last from then on.
    std::array<std::chrono::milliseconds, 4> retries { std::chrono::minutes(1), std::chrono::minutes(5),
        std::chrono::minutes(15), std::chrono::minutes(60) };
};

// The update policy's background half: "manual" ("Only when I check") never
// checks on its own; "auto" and "ask" follow the table in docs/providers.md.
bool checksInBackground(const QString& policy);

// Whether, and how soon, to check. `now` and `lastFinished` are milliseconds
// since the epoch; `lastFinished` is 0 before the first check has finished.
// `failedChecks` counts the checks in a row in which something failed; a
// fully successful check resets it. `random` returns a value in [0, 1) and is
// only read when the periodic check is armed.
std::optional<std::chrono::milliseconds> decide(Trigger trigger, qint64 now, qint64 lastFinished, const QString& policy,
    const std::function<double()>& random, const Timings& timings = {}, int failedChecks = 0);

} // namespace Spool::ProviderUpdateSchedule
