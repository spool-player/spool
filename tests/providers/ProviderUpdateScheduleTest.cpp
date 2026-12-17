#include "provider/ProviderUpdateSchedule.h"
#include "TestMain.h"

#include <cstdlib>
#include <iostream>

using namespace Spool;
using namespace std::chrono;
using ProviderUpdateSchedule::decide;
using Trigger = ProviderUpdateSchedule::Trigger;

namespace {

void require(bool condition, const char *message)
{
    if (!condition) {
        std::cerr << "spool-test-require: provider-update-schedule: " << message << '\n';
        std::exit(1);
    }
}

constexpr qint64 kNow = 1'800'000'000'000;
constexpr qint64 kMinute = 60'000;

} // namespace

SPOOL_TEST_MAIN("provider-update-schedule")
{
    (void)argc;
    (void)argv;
    const auto middle = [] { return 0.5; };
    const auto untouched = [] {
        require(false, "only a check armed for later draws jitter");
        return 0.0;
    };

    for (const char *policy : { "auto", "ask" }) {
        const QString name = QLatin1String(policy);
        require(
            decide(Trigger::Launch, kNow, 0, name, untouched) == milliseconds(8000), "launch checks 8 s after startup");
        require(decide(Trigger::Foreground, kNow, kNow - 61 * kMinute, name, untouched) == milliseconds(5000),
            "a return more than an hour after the last check checks 5 s later");
        require(!decide(Trigger::Foreground, kNow, kNow - 60 * kMinute, name, untouched),
            "a return exactly an hour after the last check does not check");
        require(!decide(Trigger::Foreground, kNow, kNow - 5 * kMinute, name, untouched),
            "a return soon after a check does not check");
        require(!decide(Trigger::Foreground, kNow, 0, name, untouched),
            "a return before the launch check has finished leaves it to the launch check");
        require(decide(Trigger::Periodic, kNow, kNow, name, middle) == hours(6), "the periodic check is 6 h away");
        require(decide(Trigger::Manual, kNow, kNow, name, untouched) == milliseconds(0), "the button checks now");
        // Leaving "Only when I check" is a return to the foreground that
        // also covers a device that never checked.
        require(decide(Trigger::Resume, kNow, 0, name, untouched) == milliseconds(5000),
            "leaving manual on a device that never checked checks 5 s later");
        require(decide(Trigger::Resume, kNow, kNow - 61 * kMinute, name, untouched) == milliseconds(5000),
            "leaving manual more than an hour after the last check checks 5 s later");
        require(decide(Trigger::Resume, kNow, kNow - 5 * kMinute, name, middle) == hours(6),
            "leaving manual soon after a check arms the periodic check");
    }

    // "Only when I check": nothing in the background; the button still works.
    const QString manual = QStringLiteral("manual");
    require(!decide(Trigger::Launch, kNow, 0, manual, untouched), "manual skips the launch check");
    require(!decide(Trigger::Foreground, kNow, kNow - 600 * kMinute, manual, untouched),
        "manual skips the foreground check");
    require(!decide(Trigger::Periodic, kNow, kNow, manual, middle), "manual arms no periodic check");
    require(decide(Trigger::Manual, kNow, 0, manual, untouched) == milliseconds(0), "manual still checks on demand");

    // A check in which anything failed is tried again after 1, 5, 15 and then
    // every 60 minutes, without jitter; a successful one goes back to 6 h.
    const QString ask = QStringLiteral("ask");
    const minutes ladder[] = { minutes(1), minutes(5), minutes(15), minutes(60), minutes(60), minutes(60) };
    for (int failed = 1; failed <= 6; ++failed) {
        require(decide(Trigger::Periodic, kNow, kNow, ask, untouched, {}, failed) == ladder[failed - 1],
            "a failed check is retried on the ladder");
    }
    require(decide(Trigger::Periodic, kNow, kNow, ask, middle, {}, 0) == hours(6), "success resets the ladder");
    require(decide(Trigger::Foreground, kNow, kNow - 2 * kMinute, ask, untouched, {}, 1) == milliseconds(5000),
        "a return a while after a failed check checks 5 s later, however recent the check");
    require(!decide(Trigger::Foreground, kNow, kNow - kMinute / 2, ask, untouched, {}, 1),
        "a return sooner than the first retry after a failed check leaves it to the retry");
    require(decide(Trigger::Resume, kNow, kNow - kMinute, ask, untouched, {}, 1) == milliseconds(5000),
        "leaving manual after a failed check checks 5 s later");
    require(!decide(Trigger::Periodic, kNow, kNow, manual, untouched, {}, 1)
            && !decide(Trigger::Foreground, kNow, kNow, manual, untouched, {}, 1),
        "only when I check retries nothing in the background");

    // Jitter: within ±30 min of 6 h, whatever the random source returns.
    const QString automatic = QStringLiteral("auto");
    require(decide(Trigger::Periodic, kNow, kNow, automatic, [] { return 0.0; }) == hours(6) - minutes(30),
        "the earliest periodic check is 5 h 30 min away");
    const auto latest = decide(Trigger::Periodic, kNow, kNow, automatic, [] { return 0.999999; });
    require(latest <= hours(6) + minutes(30) && latest > hours(6) + minutes(29),
        "the latest periodic check is just under 6 h 30 min away");
    for (const double unit : { -1.0, 2.0 }) {
        const auto delay = decide(Trigger::Periodic, kNow, kNow, automatic, [unit] { return unit; });
        require(delay >= hours(6) - minutes(30) && delay <= hours(6) + minutes(30),
            "an out-of-range random value stays within the jitter bounds");
    }
    return 0;
}
