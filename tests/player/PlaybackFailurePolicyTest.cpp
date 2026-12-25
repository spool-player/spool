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

    require(PlaybackFailurePolicy::shouldResumeInterrupted(0.0, 1200.0),
        "an interruption after real progress resumes where it broke");
    require(!PlaybackFailurePolicy::shouldResumeInterrupted(1200.0, 1200.0),
        "a resume that ends where it started must not resume again");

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
    const auto update
        = [](Stall& stall, qint64 nowMs, qint64 bytes, qint64 retries, bool waiting = true, bool active = true) {
              return stall.update(nowMs, active, waiting, bytes, retries, retries, 225'000.0);
          };

    // Case A: server sends a little, breaks off repeatedly, no new picture for 60 s.
    {
        Stall stall;
        require(!update(stall, 0, 100'000, 0), "waiting starts");
        require(!update(stall, 20'000, 116'384, 1), "first break is too early");
        require(!update(stall, 40'000, 132'768, 2), "40 s is still within the grace window");
        require(!update(stall, 59'000, 149'152, 3), "just under 60 s does not fire");
        require(update(stall, 60'000, 149'152, 3), "repeated breaks with tiny bytes fire at 60 s");
    }

    // Case C: server stays silent for 60 s (zero bytes arriving).
    {
        Stall stall;
        require(!update(stall, 0, 500'000, 0), "silence starts");
        require(!update(stall, 40'000, 500'000, 2), "40 s silent does not fire");
        require(!update(stall, 59'999, 500'000, 3), "under 60 s silent does not fire");
        require(update(stall, 60'000, 500'000, 3), "60 s silent fires");
    }

    // Never: slow but steady link (0 breaks, bytes keep arriving even below bitrate).
    {
        Stall stall;
        qint64 bytes = 100'000;
        for (qint64 t = 0; t <= 120'000; t += 1000, bytes += 15'000)
            require(!update(stall, t, bytes, 0), "a slow steady link never fires");
    }

    // Never: breaks once, then steady.
    {
        Stall stall;
        require(!update(stall, 0, 100'000, 0), "start");
        require(!update(stall, 5'000, 110'000, 1), "one break");
        for (qint64 t = 10'000; t <= 120'000; t += 5000)
            require(!update(stall, t, 110'000 + t * 2, 1), "a single break never fires");
    }

    // Never: enough bytes compared with what the film needs, even with retries.
    {
        Stall stall;
        require(!update(stall, 0, 0, 0), "start");
        require(!update(stall, 30'000, 2'000'000, 1), "halfway");
        require(!update(stall, 60'000, 4'000'000, 2), "arrived >= 25% of need does not fire");
    }

    // Never: 40 s gone, then picture resumes.
    {
        Stall stall;
        require(!update(stall, 0, 500'000, 0), "start");
        require(!update(stall, 40'000, 500'000, 2), "40 s gone");
        require(!update(stall, 41'000, 1'000'000, 2, false), "resumed playback resets the wait");
        require(!update(stall, 65'000, 1'000'000, 2, true), "a later wait starts from zero");
    }

    // Never: paused, background, live, or local (active == false) resets the wait.
    {
        Stall stall;
        require(!update(stall, 0, 500'000, 0), "start");
        require(!update(stall, 55'000, 500'000, 3), "nearly 60 s");
        require(!update(stall, 56'000, 500'000, 3, true, false), "inactive resets");
        require(!update(stall, 120'000, 500'000, 5, true, false), "stays quiet while inactive");
        require(!update(stall, 121'000, 500'000, 5, true, true), "re-anchors when active again");
        require(!update(stall, 180'000, 500'000, 5, true, true), "still under 60 s after resuming");
        require(update(stall, 181'000, 500'000, 5, true, true), "fires 60 s after becoming active again");
    }

    // Never: sought by hand a moment ago (reset() clears the anchor).
    {
        Stall stall;
        require(!update(stall, 0, 500'000, 0), "start");
        require(!update(stall, 55'000, 500'000, 3), "nearly 60 s");
        stall.reset();
        require(!update(stall, 56'000, 500'000, 3), "seek re-anchors");
        require(!update(stall, 70'000, 500'000, 4), "14 s after a seek does not fire");
    }

    return EXIT_SUCCESS;
}
