#include "player/PlaybackFailurePolicy.h"

#include "TestMain.h"
#include "TestRequire.h"

#include <mpv/client.h>

#include <cmath>
#include <cstdlib>
#include <iostream>
#include <limits>

namespace {

using SpoolTests::require;

} // namespace

SPOOL_TEST_MAIN("playback-failure-policy")
{
    using Spool::PlaybackFailurePolicy;

    const auto reload = PlaybackFailurePolicy::shouldReloadAudio;
    require(
        reload(QStringLiteral("null"), "", "auto", false), "a returning endpoint recovers an automatic null fallback");
    require(!reload(QStringLiteral("wasapi"), "", "auto", false)
            && !reload(QStringLiteral("null"), "null", "auto", false)
            && !reload(QStringLiteral("null"), "wasapi,null", "auto", false)
            && !reload(QStringLiteral("null"), "", "wasapi/speakers", false)
            && !reload(QStringLiteral("null"), "", "auto", true) && !reload(QStringLiteral("null"), {}, "auto", false),
        "keep live, explicitly chosen, muted or unknown outputs alone");

    require(
        PlaybackFailurePolicy::isRetryableCodecFailure(QStringLiteral("DirectPlay"), true, MPV_ERROR_UNKNOWN_FORMAT),
        "an early direct-play container failure should retry through the server");
    require(PlaybackFailurePolicy::isRetryableCodecFailure(QStringLiteral("DirectStream"), true, MPV_ERROR_UNSUPPORTED),
        "an early direct-stream codec failure should retry through the server");
    require(
        !PlaybackFailurePolicy::isRetryableCodecFailure(QStringLiteral("DirectPlay"), true, MPV_ERROR_LOADING_FAILED),
        "network, authentication, and TLS-shaped load failures must not masquerade as codec errors");
    require(
        !PlaybackFailurePolicy::isRetryableCodecFailure(QStringLiteral("DirectPlay"), false, MPV_ERROR_UNKNOWN_FORMAT),
        "failure after playback has loaded must not restart a watched item");
    require(!PlaybackFailurePolicy::isRetryableCodecFailure(QStringLiteral("Transcode"), true, MPV_ERROR_UNSUPPORTED),
        "a failed fallback session must not recurse");

    require(PlaybackFailurePolicy::shouldStartCodecFallback(true, false, false),
        "the first classified direct-play failure should start one fallback");
    require(!PlaybackFailurePolicy::shouldStartCodecFallback(true, true, false),
        "a fallback failure must be surfaced instead of retried");
    require(!PlaybackFailurePolicy::shouldStartCodecFallback(true, false, true),
        "a SyncPlay member must not independently schedule a replacement stream");

    using FileEnd = PlaybackFailurePolicy::FileEnd;
    require(
        PlaybackFailurePolicy::classifyFileEnd(false, MPV_END_FILE_REASON_EOF, 1200.0, 2640.0) == FileEnd::Interrupted,
        "a stream cut off mid-episode must not count as finishing it");
    require(
        PlaybackFailurePolicy::classifyFileEnd(false, MPV_END_FILE_REASON_EOF, 2638.5, 2640.0) == FileEnd::Completed,
        "an end within the duration's rounding is the item finishing");
    require(PlaybackFailurePolicy::classifyFileEnd(false, MPV_END_FILE_REASON_EOF, 2639.0, 2640.0, false)
            == FileEnd::Interrupted,
        "an end reached by a seek after which nothing played is not the item finishing");
    require(PlaybackFailurePolicy::classifyFileEnd(false, MPV_END_FILE_REASON_EOF, 95.0, 0.0) == FileEnd::Completed,
        "a stream with no known duration ends when it says it does");
    require(PlaybackFailurePolicy::classifyFileEnd(false, MPV_END_FILE_REASON_STOP, 2639.0, 2640.0) == FileEnd::Stopped,
        "a stop near the end is still a stop");
    require(PlaybackFailurePolicy::classifyFileEnd(true, MPV_END_FILE_REASON_ERROR, 1200.0, 2640.0) == FileEnd::Failed,
        "an mpv error stays a failure");
    require(PlaybackFailurePolicy::classifyFileEnd(false, MPV_END_FILE_REASON_EOF, 90.0, 100.0) == FileEnd::Interrupted,
        "a synthetic EOF at the watched percentage is still interrupted, not a natural queue-advancing end");
    require(PlaybackFailurePolicy::classifyLiveFileEnd(false, MPV_END_FILE_REASON_EOF) == FileEnd::Interrupted,
        "a live stream that ends has dropped, not finished");
    require(PlaybackFailurePolicy::classifyLiveFileEnd(false, MPV_END_FILE_REASON_STOP) == FileEnd::Stopped,
        "stopping a live stream is a stop");
    require(PlaybackFailurePolicy::classifyLiveFileEnd(true, MPV_END_FILE_REASON_ERROR) == FileEnd::Failed,
        "a live stream that cannot be read is a failure");
    require(!PlaybackFailurePolicy::watchedOnStop(false, false, true, true, 90.0, 100.0, 90),
        "an interruption at the configured position cannot use explicit-stop completion");
    require(!PlaybackFailurePolicy::watchedOnStop(true, false, true, true, 95.0, 0.0, 90),
        "unknown runtime has no watched percentage");
    require(!PlaybackFailurePolicy::watchedOnStop(
                true, false, true, true, 95.0, std::numeric_limits<double>::quiet_NaN(), 90),
        "a nonfinite runtime cannot invent watched completion");
    require(!PlaybackFailurePolicy::watchedOnStop(true, true, true, true, 95.0, 100.0, 90),
        "a loaded playback failure remains ineligible even after the threshold");
    require(PlaybackFailurePolicy::watchedOnStop(true, false, true, true, 18.0, 20.0, 90),
        "the exact numerical percentage boundary is inclusive even when native seek timestamps quantize");
    require(!PlaybackFailurePolicy::watchedOnStop(true, false, true, true, std::nextafter(18.0, 0.0), 20.0, 90),
        "even the adjacent double below the boundary is not watched");
    require(PlaybackFailurePolicy::watchedOnStop(true, false, true, true, std::nextafter(18.0, 20.0), 20.0, 90),
        "the adjacent double above the boundary is watched");
    require(PlaybackFailurePolicy::watchedOnStop(true, false, true, true, 20.0, 20.0, 100),
        "a100-percent device threshold requires the full known duration");
    require(PlaybackFailurePolicy::watchedOnStop(true, false, true, true, 10.0, 20.0, 50),
        "the lowest device threshold also includes its exact numerical boundary");

    require(PlaybackFailurePolicy::shouldResumeInterrupted(0.0, 1200.0, 0.0),
        "an interruption after real progress resumes where it broke");
    require(!PlaybackFailurePolicy::shouldResumeInterrupted(1200.0, 1200.0, 0.0),
        "a resume that ends where it started must not resume again");
    require(PlaybackFailurePolicy::shouldResumeInterrupted(3000.0, 1200.0, 600.0),
        "ten minutes played after a jump backwards are progress");
    require(!PlaybackFailurePolicy::shouldResumeInterrupted(3000.0, 610.0, 10.0),
        "a few seconds after a jump backwards are not");

    Spool::MovieItem original;
    original.id = QStringLiteral("item");
    original.resumeTicks = 1;
    const Spool::MovieItem retry = PlaybackFailurePolicy::retryItem(original, 42'000'000);
    require(retry.id == original.id && retry.resumeTicks == 42'000'000,
        "fallback should preserve the item while resuming at the failed position");

    Spool::PlaybackSession fallback;
    fallback.playMethod = QStringLiteral("Transcode");
    const std::vector<Spool::PlaybackQueueItem> queue {
        { QStringLiteral("item"), QStringLiteral("playlist-item") },
        { QStringLiteral("next"), QStringLiteral("playlist-next") },
    };
    PlaybackFailurePolicy::prepareFallbackSession(fallback, queue, { 3, 7 });
    require(fallback.codecFallback && fallback.restoreStreams == Spool::StreamChoice { 3, 7 }
            && fallback.nowPlayingQueue.size() == 2
            && fallback.nowPlayingQueue[0].playlistItemId == QStringLiteral("playlist-item")
            && fallback.nowPlayingQueue[1].itemId == QStringLiteral("next") && fallback.audioStreamIndex == 3
            && fallback.subtitleStreamIndex == 7,
        "fallback should preserve queue and selected stream state");

    using Stall = PlaybackFailurePolicy::StreamStall;

    // Case A: grows once by 1.2 s, then drops and re-fetches the same 1.2 s repeatedly.
    {
        Stall stall;
        require(!stall.update(0, true, 12.0, 12.0, 0), "start");
        require(!stall.update(1000, true, 12.0, 13.2, 0), "first growth sets furthest end");
        for (int s = 2; s <= 60; ++s) {
            const double cache = (s % 4 == 0) ? 0.0 : 1.2;
            require(!stall.update(s * 1000LL, true, 12.0, 12.0 + cache, 0), "waiting 59 s after furthest end");
        }
        require(stall.update(61'000, true, 12.0, 13.2, 0), "re-fetching the same stretch fires after 60 s");
    }

    // Case C: server stays silent for 60 s.
    {
        Stall stall;
        for (int s = 0; s < 60; ++s)
            require(!stall.update(s * 1000LL, true, 12.0, 12.0, 0), "under 60 s silent does not fire");
        require(stall.update(60'000, true, 12.0, 12.0, 0), "60 s silent fires");
    }

    // Never: a trickle, however thin. The rule is about silence.
    {
        Stall stall;
        for (int s = 0; s <= 300; ++s)
            require(!stall.update(s * 1000LL, true, 12.0, 12.0 + (s / 50) * 0.02, 0), "a trickle never fires");
    }

    // A seek back: its data ends long before what had been read ahead. Once it
    // has got as far as it gets, going back and forth there is nothing new.
    {
        Stall stall;
        require(!stall.update(0, true, 3000.0, 3050.0, 0), "the wait before the seek");
        stall.reset();
        for (int s = 1; s <= 180; ++s)
            require(!stall.update(s * 1000LL, true, 3000.0, 2950.0 + s * 0.05, 0), "data for an earlier place counts");
        for (int s = 181; s < 240; ++s)
            require(!stall.update(s * 1000LL, true, 3000.0, 2950.0 + s % 2, 0), "and 59 s without any do not fire");
        require(stall.update(240'000, true, 3000.0, 2950.0, 0), "60 s without any fire");
    }

    // The same when the watch looked before mpv told the new end: the old one
    // is no mark for the data of the earlier place. It falls once, not again.
    for (const double between : { 3050.0, 0.0 }) {
        Stall stall;
        require(!stall.update(1000, true, 3000.0, 3050.0, 0), "the end from before the seek");
        require(!stall.update(2000, true, 3000.0, between, 0), "none yet for the new place");
        for (int s = 3; s <= 180; ++s)
            require(!stall.update(s * 1000LL, true, 3000.0, 2950.0 + s * 0.05, 0), "slow data for an earlier place");
        for (int s = 181; s < 240; ++s)
            require(!stall.update(s * 1000LL, true, 3000.0, 2950.0 + s % 2, 0), "and 59 s without any do not fire");
        require(stall.update(240'000, true, 3000.0, 2950.0, 0), "60 s without any fire");
    }

    // The seek reaches a server that says nothing more, whatever mpv tells.
    for (const double end : { 3050.0, 0.0 }) {
        Stall stall;
        for (int s = 0; s < 60; ++s)
            require(!stall.update(s * 1000LL, true, 3000.0, s < 2 ? 3050.0 : end, 0), "59 s of silence do not fire");
        require(stall.update(60'000, true, 3000.0, end, 0), "60 s of silence fire");
    }

    // A lower cache end alone is no evidence of new data.
    {
        Stall stall;
        for (int s = 0; s < 60; ++s)
            require(!stall.update(s * 1000LL, true, 3000.0, s < 59 ? 3050.0 : 2950.0, 0), "still waiting");
        require(stall.update(60'000, true, 3000.0, 2950.0, 0), "a falling end cannot buy another minute");
    }

    // Never: bytes that make no cache end yet, such as those of a seek without
    // an index or of a second sound track.
    {
        Stall stall;
        for (int s = 0; s <= 300; ++s)
            require(!stall.update(s * 1000LL, true, 12.0, 12.0, s / 50), "new bytes never fire");
        for (int s = 301; s < 360; ++s)
            require(!stall.update(s * 1000LL, true, 12.0, 12.0, 6), "59 s without any do not fire");
        require(stall.update(360'000, true, 12.0, 12.0, 6), "60 s without any fire");
    }

    // Never: slow link playing in bursts (e.g. 80 Mbit film on 4 Mbit link: 4 s in 80 s = 0.05 s/s).
    {
        Stall stall;
        for (int s = 0; s <= 120; ++s)
            require(!stall.update(s * 1000LL, true, 12.0, 12.0 + s * 0.05, 0), "growing cache never fires");
    }

    // Never: 40 s gone, then picture resumes.
    {
        Stall stall;
        for (int s = 0; s <= 40; ++s)
            require(!stall.update(s * 1000LL, true, 12.0, 12.0, 0), "40 s silent does not fire");
        require(!stall.update(41'000, false, 12.5, 14.5, 0), "resumed playback resets the wait");
        for (int s = 42; s <= 100; ++s)
            require(!stall.update(s * 1000LL, true, 12.5, 12.5, 0), "a later wait starts from zero");
        require(stall.update(102'000, true, 12.5, 12.5, 0), "and fires 60 s into the new wait");
    }

    // Never: waking from sleep (> 5 s gap between ticks resets the wait).
    {
        Stall stall;
        for (int s = 0; s <= 55; ++s)
            require(!stall.update(s * 1000LL, true, 12.0, 12.0, 0), "55 s before sleep");
        require(!stall.update(175'000, true, 12.0, 12.0, 0), "first tick after 120 s sleep resets");
        for (int s = 176; s <= 234; ++s)
            require(!stall.update(s * 1000LL, true, 12.0, 12.0, 0), "fresh 60 s window after waking");
        require(stall.update(235'000, true, 12.0, 12.0, 0), "fires 60 s after waking");
    }

    // cache-pause=no: keep the cache end fixed so only the audio clock
    // can restart the wait. Once it drains, small fluctuations do not count.
    {
        Stall stall;
        for (int s = 0; s <= 120; ++s)
            require(!stall.update(s * 1000LL, true, s / 16.0, 7.5, 0), "62.5 ms per tick keeps playback alive");
        for (int s = 121; s < 180; ++s)
            require(!stall.update(s * 1000LL, true, 7.5 - (s % 2) / 32.0, 7.5, 0), "under 60 s does not fire");
        require(stall.update(180'000, true, 7.5, 7.5, 0), "31.25 ms of jitter still fires at 60 s");
    }

    // Never: paused, background, live, or local (not waiting) resets the wait.
    {
        Stall stall;
        for (int s = 0; s <= 55; ++s)
            require(!stall.update(s * 1000LL, true, 12.0, 12.0, 0), "55 s stalled");
        require(!stall.update(56'000, false, 12.0, 12.0, 0), "inactive resets");
        require(!stall.update(120'000, false, 12.0, 12.0, 0), "stays quiet while inactive");
        for (int s = 121; s <= 180; ++s)
            require(!stall.update(s * 1000LL, true, 12.0, 12.0, 0), "under 60 s after active again");
        require(stall.update(181'000, true, 12.0, 12.0, 0), "fires 60 s after becoming active again");
    }

    // A seek starts the wait anew, also where nothing moves.
    {
        Stall stall;
        for (int s = 0; s <= 55; ++s)
            require(!stall.update(s * 1000LL, true, 12.0, 12.0, 0), "55 s stalled");
        stall.reset();
        for (int s = 56; s < 116; ++s)
            require(!stall.update(s * 1000LL, true, 12.0, 12.0, 0), "59 s after a seek do not fire");
        require(stall.update(116'000, true, 12.0, 12.0, 0), "and 60 s do");
    }

    return EXIT_SUCCESS;
}
