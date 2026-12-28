#include "app/RebufferMonitor.h"

#include "TestMain.h"
#include "TestRequire.h"

using Spool::RebufferMonitor;
using SpoolTests::require;

namespace {

// Plays from `start`, then buffers for `length` ms; returns whether it fired.
bool rebuffer(RebufferMonitor& monitor, qint64 start, qint64 length)
{
    bool fired = monitor.update(start, true, true, false);
    for (qint64 t = start + 1000; t <= start + length; t += 1000)
        fired |= monitor.update(t, true, true, false);
    fired |= monitor.update(start + length, true, false, false);
    return fired;
}

} // namespace

SPOOL_TEST_MAIN("rebuffer-monitor")
{
    RebufferMonitor monitor;
    // Opening fills the cache before anything plays: not a rebuffer.
    require(!monitor.update(0, false, true, false) && !monitor.update(20'000, true, true, false),
        "the first fill never counts, however long");
    require(!monitor.update(21'000, true, false, false), "playback starts");
    require(!rebuffer(monitor, 30'000, 7'000), "a 7 s stall is tolerated");
    monitor.reset();
    monitor.update(0, true, false, false);
    require(rebuffer(monitor, 10'000, 8'000), "an 8 s stall fires");
    require(!monitor.repeated(), "one long interruption never triggers a conversion");
    require(monitor.fired() && !rebuffer(monitor, 60'000, 20'000), "it fires once per item");

    require(!monitor.repeated() && !rebuffer(monitor, 90'000, 1000) && monitor.repeated(),
        "repeated interruptions are still noticed after an earlier source offer");

    monitor.reset();
    monitor.update(0, true, false, false);
    require(
        !rebuffer(monitor, 10'000, 1'000) && !rebuffer(monitor, 50'000, 1'000), "two short rebuffers are not enough");
    require(rebuffer(monitor, 100'000, 1'000), "a third inside two minutes fires");

    monitor.reset();
    monitor.update(0, true, false, false);
    require(!rebuffer(monitor, 10'000, 1'000) && !rebuffer(monitor, 80'000, 1'000) && !rebuffer(monitor, 140'000, 1'000)
            && !rebuffer(monitor, 210'000, 1'000),
        "rebuffers spread over more than two minutes do not add up");

    // Seeks refill the cache: those are not rebuffers, and get extra time.
    monitor.reset();
    monitor.update(0, true, false, false);
    for (qint64 t : { 10'000, 30'000, 50'000, 70'000 }) {
        monitor.update(t, true, false, true);
        require(!rebuffer(monitor, t + 500, 2'000), "a refill after a seek is not a rebuffer");
    }
    require(!monitor.repeated(), "seek refills never lower the quality");
    monitor.update(99'000, true, false, true);
    require(!rebuffer(monitor, 99'500, 10'000), "a seek's refill gets grace on top of the stall allowance");
    monitor.update(120'000, true, false, true);
    require(rebuffer(monitor, 121'000, 12'000), "but a very long one after a seek still fires");
    return 0;
}
