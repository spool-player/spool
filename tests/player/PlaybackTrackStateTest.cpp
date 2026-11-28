#include "player/PlaybackTrackState.h"

#include "TestMain.h"

#include <QDebug>
#include <QVariantMap>

#include <cstdlib>

using Spool::ParsedPlaybackTracks;
using Spool::PlaybackTrackState;
using Spool::SeriesTrackPreference;
using Spool::SeriesTrackPreferences;
using Spool::TrackKind;

namespace {

void require(bool condition, const char *message)
{
    if (condition)
        return;
    qCritical() << message;
    std::exit(EXIT_FAILURE);
}

bool commandEquals(const std::optional<QByteArrayList>& command, const QByteArrayList& expected)
{
    return command.has_value() && *command == expected;
}

} // namespace

SPOOL_TEST_MAIN("playback-track-state")
{
    PlaybackTrackState state;

    ParsedPlaybackTracks tracks;
    tracks.subtitleLabels = { QStringLiteral("Off"), QStringLiteral("English"), QStringLiteral("French") };
    tracks.subtitleIds = { -1, 3, 4 };
    tracks.selectedSubtitleIndex = 1;
    tracks.audioLabels = { QStringLiteral("Stereo"), QStringLiteral("Commentary") };
    tracks.audioIds = { 1, 2 };
    tracks.selectedAudioIndex = 0;
    state.applyParsedTracks(tracks);

    require(state.subtitlesEnabled(), "selected subtitle track should enable subtitles");
    require(state.toggleSubtitleTarget() == 0, "toggle should turn subtitles off");
    require(state.cycleSubtitleTarget() == 2, "cycle should advance subtitle index");
    require(state.cycleAudioTarget() == 1, "cycle should advance audio index");
    require(commandEquals(state.subtitleCommand(0),
                { QByteArrayLiteral("no-osd"), QByteArrayLiteral("set"), QByteArrayLiteral("sid"),
                    QByteArrayLiteral("no") }),
        "off subtitle command was wrong");
    require(commandEquals(state.subtitleCommand(2),
                { QByteArrayLiteral("no-osd"), QByteArrayLiteral("set"), QByteArrayLiteral("sid"),
                    QByteArrayLiteral("4") }),
        "subtitle command used wrong mpv id");
    require(commandEquals(state.audioCommand(1),
                { QByteArrayLiteral("no-osd"), QByteArrayLiteral("set"), QByteArrayLiteral("aid"),
                    QByteArrayLiteral("2") }),
        "audio command used wrong mpv id");

    state.applySubtitleSelection(0);
    require(!state.subtitlesEnabled(), "off subtitle selection should disable subtitles");
    require(state.enableSubtitleTarget() == 1, "enable subtitles should select first real track");

    QVariantList chapters;
    chapters.push_back(
        QVariantMap { { QStringLiteral("title"), QStringLiteral("Chapter 1") }, { QStringLiteral("start"), 0.0 } });
    chapters.push_back(
        QVariantMap { { QStringLiteral("title"), QStringLiteral("Chapter 2") }, { QStringLiteral("start"), 30.0 } });
    state.setChapters(chapters);
    require(state.hasChapters(), "two chapters should enable chapter actions");
    require(state.setCurrentChapter(1), "chapter change should report changed");
    require(!state.setCurrentChapter(1), "same chapter should not report changed");
    require(state.clearChapters(), "clearing populated chapters should report changed");
    require(!state.hasChapters(), "cleared chapters should disable chapter actions");

    state.resetForPlayback();
    require(state.subtitleTracks() == QStringList({ QStringLiteral("Off") }),
        "playback reset should restore subtitle labels");
    require(state.subtitlesEnabled(), "playback reset should allow the next file to auto-select subtitles");
    require(state.audioTracks().isEmpty(), "playback reset should clear audio labels");

    const SeriesTrackPreference japanese { QStringLiteral("lang:ja"), 1, false };
    const SeriesTrackPreference english { QStringLiteral("lang:en"), 1, false };
    const SeriesTrackPreference forcedEnglish { QStringLiteral("lang:en"), 1, true };
    const SeriesTrackPreference secondJapanese { QStringLiteral("lang:ja"), 2, false };
    const SeriesTrackPreference off;
    tracks.audioPreferences = { english, japanese };
    tracks.subtitlePreferences = { off, forcedEnglish, english };
    state.applyParsedTracks(tracks);
    require(state.explicitTrackPreference(TrackKind::Audio, 1) == japanese, "manual audio choice saves its identity");
    const auto defaultSubtitleChoice = state.explicitTrackPreference(TrackKind::Subtitle, 1);
    require(
        defaultSubtitleChoice == forcedEnglish, "explicitly choosing the already selected track still remembers it");

    ParsedPlaybackTracks nextEpisode = tracks;
    nextEpisode.audioIds = { 41, 42 };
    nextEpisode.audioPreferences = { japanese, english };
    nextEpisode.selectedAudioIndex = 1;
    nextEpisode.subtitleIds = { -1, 44, 45 };
    nextEpisode.subtitlePreferences = { off, english, forcedEnglish };
    nextEpisode.selectedSubtitleIndex = 2;
    state.resetForPlayback({ japanese, english });
    state.applyParsedTracks(nextEpisode);
    require(state.takeRememberedTrackTarget(TrackKind::Audio) == 0,
        "audio must follow language rather than index, mpv ID, or automatic default");
    require(state.takeRememberedTrackTarget(TrackKind::Subtitle) == 1,
        "full subtitle preference must not match a same-language forced track");
    require(!state.takeRememberedTrackTarget(TrackKind::Subtitle), "automatic selection should be attempted once");
    require(!state.explicitlySelected(TrackKind::Audio) && !state.explicitlySelected(TrackKind::Subtitle),
        "automatic restoring is not an explicit user action");

    state.resetForPlayback({ secondJapanese, forcedEnglish });
    state.applyParsedTracks(nextEpisode);
    require(!state.takeRememberedTrackTarget(TrackKind::Audio) && state.selectedAudioIndex() == 1,
        "missing numbered audio preserves the selected default rather than picking a different track");
    require(state.takeRememberedTrackTarget(TrackKind::Subtitle) == 2,
        "forced subtitles match the forced track regardless of same-language full subtitles");

    auto missingSubtitles = nextEpisode;
    missingSubtitles.subtitleIds = { -1, 45 };
    missingSubtitles.subtitlePreferences = { off, forcedEnglish };
    missingSubtitles.selectedSubtitleIndex = 1;
    state.resetForPlayback({ std::nullopt, english });
    state.applyParsedTracks(missingSubtitles);
    require(!state.takeRememberedTrackTarget(TrackKind::Subtitle) && state.subtitlesEnabled(),
        "a missing full subtitle must leave automatic forced subtitles alone");
    state.applyParsedTracks(nextEpisode);
    require(!state.takeRememberedTrackTarget(TrackKind::Subtitle), "a later inventory update does not retry a miss");

    state.resetForPlayback({ japanese, forcedEnglish });
    state.applyParsedTracks(nextEpisode);
    require(state.explicitTrackPreference(TrackKind::Subtitle, 0) == off
            && state.explicitlySelected(TrackKind::Subtitle) && !state.takeRememberedTrackTarget(TrackKind::Subtitle),
        "an explicit Off choice overrides a pending subtitle preference");
    require(state.takeRememberedTrackTarget(TrackKind::Audio) == 0, "manual subtitle choice leaves audio untouched");
    state.resetForPlayback({ std::nullopt, forcedEnglish });
    require(state.explicitTrackPreference(TrackKind::Subtitle, 0) == off,
        "selecting Off before the first track list arrives is still an explicit choice");
    state.applyParsedTracks(nextEpisode);
    require(!state.takeRememberedTrackTarget(TrackKind::Subtitle), "the initial inventory must not override early Off");
    state.resetForPlayback({ std::nullopt, off });
    state.applyParsedTracks(nextEpisode);
    require(state.takeRememberedTrackTarget(TrackKind::Subtitle) == 0,
        "remembered Off is distinct from no preference and overrides a forced default");
    state.resetForPlayback();
    state.applyParsedTracks(nextEpisode);
    require(!state.takeRememberedTrackTarget(TrackKind::Subtitle) && !state.takeRememberedTrackTarget(TrackKind::Audio)
            && state.selectedSubtitleIndex() == 2 && state.selectedAudioIndex() == 1,
        "another series gets its own automatic defaults");

    return EXIT_SUCCESS;
}
