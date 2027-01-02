#include "player/PlaybackPositionTracker.h"

#include "TestMain.h"
#include "TestRequire.h"

#include <QDebug>

#include <cmath>
#include <cstdlib>

using Spool::PlaybackPositionTracker;

namespace {

using SpoolTests::require;

bool near(double actual, double expected)
{
    return std::abs(actual - expected) < 0.01;
}

// mpv takes every seek asked for so far, moves once and says it has landed.
void land(PlaybackPositionTracker& tracker)
{
    tracker.seekQueued(tracker.issuedSeeks());
    tracker.seekStarted();
    tracker.settleSeek();
}

} // namespace

SPOOL_TEST_MAIN("playback-position-tracker")
{
    // Every row starts at six seconds. A landing is enough only when the
    // viewer chose to stay there, or accepted it by leaving on purpose.
    struct Case {
        const char *what;
        void (*act)(PlaybackPositionTracker&);
        double saved;
    };
    const Case cases[] {
        { "seek while paused",
            [](auto& p) {
                p.beginSeek(39, true);
                land(p);
                p.update(39);
            },
            39 },
        { "paused chapter step",
            [](auto& p) {
                p.beginBlindSeek(true);
                land(p);
                p.update(28);
            },
            28 },
        { "re-aim while paused",
            [](auto& p) {
                p.beginSeek(20);
                p.replaceSeek(39, true);
                land(p);
                p.update(38);
            },
            38 },
        { "leave after landing",
            [](auto& p) {
                p.beginSeek(39);
                land(p);
                p.update(38);
                p.accept();
            },
            38 },
        { "retry before first sample", [](auto& p) { p.restart(39); }, 6 },
        { "retry at a stationary target",
            [](auto& p) {
                p.restart(39);
                p.update(39);
            },
            6 },
        { "third try",
            [](auto& p) {
                p.restart(39);
                p.update(39);
                p.clear();
                p.restart(39);
                p.update(39);
            },
            6 },
        { "paused jump lands after the stream rejoins",
            [](auto& p) {
                p.beginSeek(39, true);
                p.clear();
                p.restart(39);
                p.update(39);
            },
            39 },
        { "paused jump before replacement loads", [](auto& p) { p.restart(39, true); }, 6 },
    };
    bool passed = true;
    for (const auto& test : cases) {
        PlaybackPositionTracker position;
        position.update(6);
        test.act(position);
        if (!near(position.confirmedPosition(), test.saved)) {
            qWarning() << test.what << "saved" << position.confirmedPosition() << "expected" << test.saved;
            passed = false;
        }
    }
    require(passed, "a seek or retry saved the wrong position");

    PlaybackPositionTracker tracker;
    tracker.reset();
    tracker.setDuration(100.0);
    require(near(tracker.position(), 0.0), "reset invented a position before mpv reported one");
    require(near(tracker.clamp(120.0), 100.0), "duration clamp failed");

    tracker.update(40.0);
    require(near(tracker.position(), 40.0), "an mpv sample outside a seek was not taken");
    tracker.update(41.0);
    require(near(tracker.position(), 41.0), "mpv is the position when no seek is in flight");

    // A seek moves the position at once and holds it there: mpv keeps
    // reporting where playback was until the seek completes.
    tracker.beginSeek(80.0);
    require(tracker.seekInFlight(), "a dispatched seek was not counted as in flight");
    require(near(tracker.position(), 80.0), "a seek did not move the position to its target");
    tracker.update(41.5);
    require(near(tracker.position(), 80.0), "a sample from before the seek was taken");
    require(near(tracker.estimatedPosition(1.0, true), 80.0), "the seek target was extrapolated past");

    // Reporting the target is not playing it: a seek whose data never comes
    // does that too.
    PlaybackPositionTracker ended;
    ended.reset();
    ended.setDuration(100.0);
    require(ended.played(), "a file played from its beginning needs no more proof");
    ended.update(12.0);
    ended.beginSeek(99.0);
    land(ended);
    require(!ended.played(), "a seek alone was taken for playback");
    ended.update(99.0);
    require(!ended.played(), "a report of the seek's own target was taken for playback");
    ended.update(99.0);
    require(near(ended.confirmedPosition(), 12.0), "repeated target samples overwrote the last played position");
    ended.update(99.04);
    require(near(ended.confirmedPosition(), 99.04), "movement below the repaint threshold did not confirm the seek");
    require(ended.played(), "a clock that moved on after a seek was not taken for playback");
    ended.reset(99.0);
    require(!ended.played(), "a start near the end was taken for playback");
    require(near(ended.confirmedPosition(), 99.0), "the resume seed was lost before the first sample");
    ended.update(99.0);
    require(ended.played(), "a file that starts where it was asked to did not count as playing");

    // The restart is what says the seek landed; from there mpv is the
    // position again, keyframe rounding and all.
    land(tracker);
    require(!tracker.seekInFlight(), "a settled seek stayed in flight");
    tracker.update(78.5);
    require(near(tracker.confirmedPosition(), 41.0), "a rounded landing was taken for playback");
    require(near(tracker.position(), 78.5), "mpv's own position after a seek was not taken");

    // The bug this is built around: a second gesture measures from where the
    // first one was aimed, not from where playback still is, and a third from
    // the second -- never from an older seek's starting point.
    tracker.reset();
    tracker.setDuration(1000.0);
    tracker.update(500.0);
    tracker.beginSeek(510.0);
    tracker.update(500.2);
    tracker.beginSeek(tracker.position() + 10.0);
    require(near(tracker.position(), 520.0), "a chained seek did not compound on the one in flight");
    tracker.beginSeek(tracker.position() + 10.0);
    require(near(tracker.position(), 530.0), "a third seek fell back to an older seek's position");
    // mpv had begun the first when it took the second, and has not heard of
    // the third.
    tracker.seekQueued(tracker.issuedSeeks() - 2);
    tracker.seekStarted();
    tracker.seekQueued(tracker.issuedSeeks() - 1);
    tracker.settleSeek();
    require(tracker.seekInFlight(), "one restart settled every seek in flight");
    tracker.update(505.0);
    require(near(tracker.position(), 530.0), "a sample belonging to an earlier seek was taken");
    // It carries out only the last of those it takes before it moves again.
    tracker.seekQueued(tracker.issuedSeeks());
    tracker.seekStarted();
    tracker.settleSeek();
    require(!tracker.seekInFlight(), "one restart did not settle all the seeks before it");
    tracker.update(528.0);
    require(near(tracker.position(), 528.0), "the position did not return to mpv once the seeks settled");

    // A seek that never gets confirmed -- mpv folded two into one restart --
    // gives the position back to mpv without giving up where it was aimed.
    tracker.beginSeek(600.0);
    tracker.abandonSeeks();
    require(!tracker.seekInFlight(), "abandoning left a seek in flight");
    require(near(tracker.position(), 600.0), "abandoning a seek dropped back to a stale position");
    tracker.update(598.0);
    require(near(tracker.position(), 598.0), "mpv was not believed again after a seek was abandoned");

    // A seek queued before the core can take one is re-aimed, not counted
    // again: only one command goes out, so only one restart comes back.
    tracker.reset();
    tracker.setDuration(1000.0);
    tracker.beginSeek(100.0);
    tracker.replaceSeek(200.0);
    require(near(tracker.position(), 200.0), "re-aiming a queued seek did not move the position");
    land(tracker);
    require(!tracker.seekInFlight(), "a re-aimed seek was counted twice");

    // A chapter step lands wherever mpv decides, so the position stands until
    // it reports one -- but the samples on the way there are still stale.
    tracker.reset();
    tracker.setDuration(1000.0);
    tracker.update(300.0);
    tracker.beginBlindSeek();
    require(near(tracker.position(), 300.0), "a blind seek invented a position");
    tracker.update(301.0);
    require(near(tracker.position(), 300.0), "a sample from before a blind seek was taken");
    land(tracker);
    tracker.update(120.0);
    require(near(tracker.position(), 120.0), "a chapter step backwards was rejected");

    tracker.clear();
    require(near(tracker.position(), 0.0), "clear did not reset position");
    require(near(tracker.duration(), 0.0), "clear did not reset duration");
    require(!tracker.seekInFlight(), "clear left a seek in flight");

    // A restart resumes where the viewer was, so the seeded position stands in
    // until mpv reports one of its own.
    tracker.reset(344.5);
    require(near(tracker.position(), 344.5), "reset did not seed the resume position");
    tracker.setDuration(600.0);
    require(near(tracker.position(), 344.5), "a later duration moved the seeded position");
    tracker.update(345.0);
    require(near(tracker.position(), 345.0), "the first mpv sample after a seeded reset was rejected");
    tracker.reset(-5.0);
    require(near(tracker.position(), 0.0), "a negative seed was not clamped away");

    // What has played adds up across jumps, and a jump itself adds nothing.
    tracker.reset(300.0);
    tracker.setDuration(600.0);
    tracker.update(300.0);
    tracker.update(310.0);
    tracker.beginSeek(20.0);
    land(tracker);
    tracker.update(20.0);
    tracker.update(25.0);
    require(near(tracker.playedSeconds(), 15.0), "a jump counted as playback, or playback before it was forgotten");
    tracker.restart(25.0);
    require(near(tracker.playedSeconds(), 0.0), "a new stream inherited what the last one had played");
    return EXIT_SUCCESS;
}
