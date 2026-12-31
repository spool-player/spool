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

    // A film that has measured the line as too slow for it need not stop
    // three times: on a line of a twelfth of the film each stop lasts close
    // to a minute, and three do not even fit into two minutes.
    // The film needs 20 Mbit/s. What films are held to because of the line
    // is 3: the film measured it while it waited.
    constexpr qint64 kFilm = 20'000'000;
    constexpr qint64 kSlowLine = 3'000'000;
    monitor.reset();
    monitor.update(0, true, true, false);
    require(!monitor.lowers(20'000, kSlowLine, kFilm), "the first fill lowers nothing, however slow the line");
    monitor.update(28'000, true, false, false);
    monitor.update(30'000, true, true, false);
    require(!monitor.lowers(37'000, kSlowLine, kFilm), "a stop is given eight seconds first");
    // A server that was silent for a while leaves no number: one
    // interruption is no reason to show a film at a poor quality to its end.
    require(!monitor.lowers(38'000, 0, kFilm), "a long stop on a line nothing is known of lowers nothing");
    require(!monitor.lowers(38'000, 30'000'000, kFilm) && !monitor.lowers(38'000, kFilm, kFilm),
        "nor does one on a line that carries the film");
    require(
        monitor.lowers(38'000, kSlowLine, kFilm), "one long stop on a line too slow for the film lowers the quality");
    require(!monitor.lowers(39'000, kSlowLine, kFilm), "and only once for a film");

    monitor.reset();
    monitor.update(0, true, false, false);
    monitor.update(10'000, true, false, true);
    monitor.update(10'500, true, true, false);
    require(!monitor.lowers(30'000, kSlowLine, kFilm), "a refill after a seek lowers nothing");

    monitor.reset();
    monitor.update(0, true, false, false);
    rebuffer(monitor, 10'000, 1'000);
    rebuffer(monitor, 40'000, 1'000);
    require(!monitor.lowers(41'000, 0, kFilm), "two short stops lower nothing");
    rebuffer(monitor, 100'000, 1'000);
    require(monitor.lowers(101'000, 0, kFilm), "three stops lower the quality without a word about the line");

    // The rung a film goes to is chosen by what arrived. In a film's first
    // seconds, over connections still coming up, that is less than the line
    // carries, and a film is lowered once only.
    monitor.reset();
    monitor.update(0, true, false, false);
    rebuffer(monitor, 3'000, 1'000);
    rebuffer(monitor, 7'000, 1'000);
    monitor.update(11'000, true, true, false);
    require(monitor.repeated() && !monitor.lowers(11'000, 0, kFilm) && !monitor.lowers(19'000, 0, kFilm),
        "three stops in a film's first twenty seconds lower nothing yet");
    require(monitor.lowers(20'000, 0, kFilm), "they do when the film has had time to show what the line carries");

    using Rung = Spool::StreamQualityControl::Rung;
    const std::vector<Rung> ladder { { "40", 40'000'000, 2160 }, { "20", 20'000'000, 1080 }, { "8", 8'000'000, 1080 },
        { "4", 4'000'000, 720 }, { "1.5", 1'500'000, 480 } };
    const auto lower = [&](qint64 film, int limit, qint64 line) {
        const auto rung = Spool::lowerRung(ladder, film, limit, line);
        return rung ? rung->bitrate : 0;
    };
    require(lower(60'000'000, 0, 0) == 20'000'000, "without a word about the line: the best under half the film");
    require(lower(60'000'000, 0, 3'400'000) == 1'500'000, "with a measured line: the best the line carries");
    require(lower(60'000'000, 0, 9'000'000) == 8'000'000, "and no lower than the line asks for");
    require(lower(60'000'000, 0, 500'000) == 1'500'000, "under every quality: the lowest there is");
    require(lower(60'000'000, 720, 0) == 4'000'000, "the viewer's limit on the picture's height holds");
    require(lower(2'000'000, 0, 0) == 0, "a film with nothing under half of it stays as it is");
    return 0;
}
