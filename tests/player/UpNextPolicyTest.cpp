#include "player/UpNextPolicy.h"

#include "TestMain.h"
#include "TestRequire.h"

#include <limits>

using Spool::UpNextPolicy;
using SpoolTests::require;

namespace {

UpNextPolicy::Playback playingEpisode()
{
    UpNextPolicy::Playback playback;
    playback.nextEpisodeId = QStringLiteral("next");
    playback.enabled = true;
    playback.playing = true;
    playback.durationSeconds = 120;
    return playback;
}

void expectHidden(UpNextPolicy& policy, const UpNextPolicy::Playback& playback, const char *message)
{
    const auto countdown = policy.update(playback);
    require(countdown.remainingSeconds == 0 && !countdown.advance, message);
}

void endWithoutCredits()
{
    UpNextPolicy policy;
    auto playback = playingEpisode();
    playback.positionSeconds = 109.99;
    expectHidden(policy, playback, "ordinary episodes wait until the last ten seconds");
    playback.positionSeconds = 110;
    const auto start = policy.update(playback);
    require(start.remainingSeconds == 10 && start.progress == 0 && !start.hasCredits && !start.advance,
        "countdown starts at ten");
    playback.positionSeconds = 115;
    const auto halfway = policy.update(playback);
    require(halfway.remainingSeconds == 5 && halfway.progress == 0.5, "countdown follows playback position");
    playback.positionSeconds = 119.8;
    require(policy.update(playback).remainingSeconds == 1, "the displayed clock rounds up");
    playback.positionSeconds = 120;
    expectHidden(policy, playback, "natural EOF advances when the last frames finish");
    playback.durationSeconds = 125;
    require(policy.update(playback).remainingSeconds == 5, "a longer duration keeps playing past the old EOF");
}

void creditsAndSpeed()
{
    UpNextPolicy policy;
    auto playback = playingEpisode();
    playback.creditsStartSeconds = 90;
    playback.speed = 2;
    playback.positionSeconds = 89;
    expectHidden(policy, playback, "credits do not trigger before their marker");
    playback.positionSeconds = 90;
    const auto start = policy.update(playback);
    require(start.remainingSeconds == 10 && start.hasCredits, "credits start a ten-second countdown at double speed");
    playback.positionSeconds = 100;
    require(policy.update(playback).remainingSeconds == 5, "countdown accounts for playback speed");
    playback.positionSeconds = 110;
    require(policy.update(playback).advance, "credits can advance before natural EOF");
    expectHidden(policy, playback, "the same playback consumes the advance only once");

    policy = {};
    playback.speed = 1;
    playback.creditsStartSeconds = 114;
    playback.positionSeconds = 116;
    require(policy.update(playback).remainingSeconds == 4, "a late start is capped by natural EOF");
    playback.positionSeconds = 120;
    expectHidden(policy, playback, "a late credits countdown leaves completion to natural EOF");
}

void gatedPlaybackAndSeeking()
{
    UpNextPolicy policy;
    auto playback = playingEpisode();
    playback.creditsStartSeconds = 90;
    playback.positionSeconds = 90;
    playback.enabled = false;
    expectHidden(policy, playback, "disabled auto-advance or group ownership blocks the countdown");
    playback.enabled = true;
    playback.nextEpisodeId.clear();
    expectHidden(policy, playback, "there must be a queued episode");
    playback.nextEpisodeId = QStringLiteral("next");
    playback.playing = false;
    expectHidden(policy, playback, "paused or scrubbing playback does not open the overlay");
    playback.playing = true;
    require(policy.update(playback).remainingSeconds == 10, "active playback can open the overlay");
    playback.positionSeconds = 94;
    playback.playing = false;
    expectHidden(policy, playback, "pausing conceals the overlay");
    playback.playing = true;
    require(policy.update(playback).remainingSeconds == 6, "resuming retains the media deadline");
    playback.positionSeconds = 100;
    playback.seeking = true;
    expectHidden(policy, playback, "seeking prevents expiry and drops the old deadline");
    playback.positionSeconds = 89;
    playback.seeking = false;
    expectHidden(policy, playback, "seeking before credits cancels the countdown");
    playback.positionSeconds = 90;
    require(policy.update(playback).remainingSeconds == 10, "returning to credits starts a new countdown");
}

void expiryRequiresActivePlayback()
{
    UpNextPolicy policy;
    auto playback = playingEpisode();
    playback.creditsStartSeconds = 90;
    playback.positionSeconds = 90;
    require(policy.update(playback).remainingSeconds == 10, "credits start a countdown");

    playback.positionSeconds = 100;
    playback.playing = false;
    expectHidden(policy, playback, "a paused or scrubbing position at the deadline cannot advance");
    playback.seeking = true;
    expectHidden(policy, playback, "seeking discards the expired deadline");

    playback.seeking = false;
    playback.playing = true;
    require(policy.update(playback).remainingSeconds == 10, "resuming inside the credits starts a fresh countdown");
    playback.positionSeconds = 110;
    require(policy.update(playback).advance, "the fresh countdown advances exactly once during playback");
    expectHidden(policy, playback, "further position updates cannot advance a second time");
}

void queueChangesAndChoices()
{
    UpNextPolicy policy;
    auto playback = playingEpisode();
    playback.creditsStartSeconds = 90;
    playback.positionSeconds = 90;
    require(policy.update(playback).remainingSeconds == 10, "first candidate is offered");
    playback.nextEpisodeId = QStringLiteral("replacement");
    playback.positionSeconds = 97;
    require(policy.update(playback).remainingSeconds == 10, "queue replacement has its own countdown");
    policy.choose(UpNextPolicy::Choice::WatchCredits);
    expectHidden(policy, playback, "watching credits suppresses the countdown for this episode");
    require(policy.allowsEpisodeAdvanceAtEnd(), "watching credits allows normal continuation at EOF");

    policy = {};
    require(policy.update(playback).remainingSeconds == 10, "a new episode has a fresh policy");
    policy.choose(UpNextPolicy::Choice::Dismiss);
    playback.nextEpisodeId = QStringLiteral("other");
    expectHidden(policy, playback, "dismissal survives queue edits during the episode");
    require(!policy.allowsEpisodeAdvanceAtEnd(), "dismissal also cancels automatic continuation at EOF");
}

void invalidTiming()
{
    UpNextPolicy policy;
    auto playback = playingEpisode();
    playback.positionSeconds = std::numeric_limits<double>::quiet_NaN();
    expectHidden(policy, playback, "an invalid playback position cannot trigger the countdown");
    playback.positionSeconds = 110;
    playback.durationSeconds = 0;
    expectHidden(policy, playback, "the duration must be known");
    playback.creditsStartSeconds = 110;
    require(policy.update(playback).remainingSeconds == 10, "a valid credits cue can trigger with unknown duration");
    playback.creditsStartSeconds.reset();
    expectHidden(policy, playback, "losing the credits without a duration clears the countdown");
    playback.durationSeconds = 120;
    playback.speed = 0;
    expectHidden(policy, playback, "the playback clock must be advancing");
    playback.speed = 1;
    playback.creditsStartSeconds = 130;
    require(policy.update(playback).remainingSeconds == 10, "an out-of-range marker falls back to natural EOF");
}

} // namespace

SPOOL_TEST_MAIN("up-next-policy")
{
    endWithoutCredits();
    creditsAndSpeed();
    gatedPlaybackAndSeeking();
    expiryRequiresActivePlayback();
    queueChangesAndChoices();
    invalidTiming();
    return 0;
}
