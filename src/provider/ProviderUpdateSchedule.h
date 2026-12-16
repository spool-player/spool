#pragma once

#include <QString>

#include <chrono>
#include <functional>
#include <optional>

namespace Spool::ProviderUpdateSchedule {

// What asked for an update check.
enum class Trigger {
    Launch,
    // The app came back to the foreground.
    Foreground,
    // The timer armed after the previous check.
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
};

// The update policy's background half: "manual" ("Only when I check") never
// checks on its own; "auto" and "ask" follow the table in docs/providers.md.
bool checksInBackground(const QString& policy);

// Whether, and how soon, to check. `now` and `lastFinished` are milliseconds
// since the epoch; `lastFinished` is 0 before the first check has finished.
// `random` returns a value in [0, 1) and is only read for Periodic and Resume.
std::optional<std::chrono::milliseconds> decide(Trigger trigger, qint64 now, qint64 lastFinished, const QString& policy,
    const std::function<double()>& random, const Timings& timings = {});

} // namespace Spool::ProviderUpdateSchedule
