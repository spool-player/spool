#include "app/RebufferMonitor.h"
#include "player/QueueStall.h"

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
    using Spool::QueueStall;
    const QueueStall::Sample dry { 30, 120, 0, 0, true, false, false, false, false, true };
    const auto uninterrupted = [&](auto change, const char *reason) {
        QueueStall queue;
        auto sample = dry;
        for (int second = 0; second < 12; ++second) {
            change(sample);
            require(!queue.update(second * 1000, sample), reason);
        }
    };
    uninterrupted(
        [](auto& s) {
            s.ahead = 2;
            s.bytes = 800;
        },
        "small low-rate packets cover seconds");
    uninterrupted([](auto& s) { s.position += 1; }, "a tiny queue under pressure still plays");
    uninterrupted([](auto& s) { s.bytes = 200000; }, "a sparse video track leaves audio queued");
    uninterrupted([](auto& s) { s.bytes = 5000000; }, "a sparse audio track leaves video queued");
    uninterrupted([](auto& s) { s.position = 118; }, "the final seconds drain normally");
    uninterrupted([](auto& s) { s.eof = true; }, "an early EOF is not buffering");
    uninterrupted([](auto& s) { s.paused = true; }, "viewer pause");
    uninterrupted([](auto& s) { s.live = true; }, "live TV");
    uninterrupted([](auto& s) { s.video = false; }, "music");
    uninterrupted([](auto& s) { s.underrun = false; }, "no reader is waiting");
    uninterrupted([](auto& s) { s.bytes = -1; }, "a missing sample gives no evidence");
    uninterrupted([](auto& s) { s.duration = 0; }, "unknown duration cannot rule out the end");
    auto nearlyDry = dry;
    nearlyDry.ahead = 0.05;
    nearlyDry.bytes = 1024;
    QueueStall brief;
    require(!brief.update(0, nearlyDry) && !brief.update(5000, nearlyDry) && !brief.update(5400, nearlyDry)
            && brief.update(6100, nearlyDry),
        "a brief hiccup is ignored before a sustained near-empty queue");
    nearlyDry.seeking = true;
    require(!brief.update(6400, nearlyDry), "a jump clears a previous stall");
    QueueStall projected;
    auto moving = dry;
    moving.end = 35;
    for (int second = 0; second <= 10; ++second) {
        moving.position = 30 + second;
        require(projected.update(second * 1000, moving) == (second >= 6),
            "Starfish plays its own queue before the projected clock runs past the last packet");
    }
    moving.end = 42;
    require(!projected.update(11000, moving), "resumed progress clears a stall even with little room for packets");
    QueueStall queue;
    auto jump = dry;
    jump.seeking = true;
    require(!queue.update(0, dry) && !queue.update(2000, dry) && !queue.update(3000, jump) && !queue.update(4000, dry)
            && !queue.update(6000, dry) && !queue.update(7000, dry),
        "opening and jumping get grace before timing an empty queue");
    RebufferMonitor disk;
    disk.update(0, true, false, false);
    for (int second = 8; second <= 20; ++second) {
        const bool stalled = queue.update(second * 1000, dry);
        require(stalled, "a sustained empty queue with no progress buffers");
        disk.update(second * 1000, true, stalled, false);
    }
    require(disk.fired() && !disk.repeated(), "a sleeping disk offers another source without conversion");
    auto refill = dry;
    refill.ahead = 0.1;
    refill.bytes = 50000;
    refill.underrun = false;
    require(queue.update(21000, refill), "a trickle does not split one interruption");
    refill.ahead = 1.5;
    require(!queue.update(22000, refill), "a refill clears buffering");
    for (int second : { 23, 26 }) {
        for (int tick = 0; tick < 3; ++tick) {
            const auto now = (second + tick) * 1000;
            disk.update(now, true, queue.update(now, tick == 2 ? refill : dry), false);
        }
    }
    require(disk.repeated(), "three distinct stops trigger the quality rule");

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
