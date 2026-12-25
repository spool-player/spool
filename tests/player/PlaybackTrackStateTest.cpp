#include "player/PlaybackTrackState.h"

#include "TestMain.h"
#include "TestRequire.h"

#include <QDebug>
#include <QVariantMap>

#include <cstdlib>
#include <limits>

using Spool::ParsedPlaybackTracks;
using Spool::PlaybackTrackState;
using Spool::SeriesTrackPreference;
using Spool::SeriesTrackPreferences;
using Spool::TrackKind;

namespace {

using SpoolTests::require;

bool commandEquals(const std::optional<QByteArrayList>& command, const QByteArrayList& expected)
{
    return command.has_value() && *command == expected;
}

void testChapterBoundaries()
{
    PlaybackTrackState state;
    require(state.chapters().isEmpty() && !state.hasChapters() && state.currentChapter() == -1,
        "new playback has no current chapter");
    require(!state.clearChapters() && !state.setCurrentChapter(-1), "empty chapter state is unchanged");
    require(state.setCurrentChapter(0), "the chapter property can arrive before the chapter list");
    require(state.clearChapters() && state.currentChapter() == -1,
        "clearing a current chapter without a list still needs a change notification");

    const QVariantMap start { { QStringLiteral("title"), QStringLiteral("البداية") },
        { QStringLiteral("start"), 0.0 } };
    const QVariantMap end { { QStringLiteral("title"), QStringLiteral("Epilogue") },
        { QStringLiteral("start"), 3600.125 } };
    state.setChapters({ start });
    require(state.chapters() == QVariantList { start } && !state.hasChapters(),
        "a single chapter is retained without enabling chapter navigation");
    require(state.setCurrentChapter(0), "first chapter is a valid selection");
    state.setChapters({ start, end });
    require(state.chapters() == QVariantList { start, end } && state.hasChapters() && state.currentChapter() == 0,
        "the chapter list preserves timestamps and a separately observed current chapter");
    require(state.setCurrentChapter(1) && !state.setCurrentChapter(1), "last chapter reports change once");
    require(state.setCurrentChapter(-1) && !state.setCurrentChapter(-1), "mpv can clear the current chapter");
    require(state.clearChapters() && !state.clearChapters() && !state.hasChapters(),
        "clearing a populated list reports change once");

    state.setChapters({ start, end });
    state.setCurrentChapter(1);
    state.resetForPlayback({}, false, true);
    require(state.chapters() == QVariantList { start, end } && state.currentChapter() == 1,
        "restarting the same item preserves chapters and the selected chapter");
    state.resetForPlayback();
    require(state.chapters().isEmpty() && !state.hasChapters() && state.currentChapter() == -1,
        "starting a new playback clears chapters from the previous file");
}

void testTrackBoundaries()
{
    PlaybackTrackState state;
    state.applyParsedTracks({});
    require(state.selectedSubtitleIndex() == 0 && state.subtitlesEnabled() && state.selectedAudioIndex() == -1,
        "the empty list before a file leaves automatic subtitles on and audio unselected");
    require(state.toggleSubtitleTarget() == 0 && !state.enableSubtitleTarget() && !state.cycleSubtitleTarget()
            && !state.cycleAudioTarget(),
        "empty lists offer no track to enable or cycle to");

    ParsedPlaybackTracks filmWithoutSubtitles;
    filmWithoutSubtitles.hasVideo = true;
    state.applyParsedTracks(filmWithoutSubtitles);
    require(!state.subtitlesEnabled(), "a film without a selected subtitle marks subtitles off");
    state.applyParsedTracks({});
    require(!state.subtitlesEnabled(), "an empty list does not turn them on again");

    ParsedPlaybackTracks tracks;
    tracks.subtitleLabels.append(QStringLiteral("English (Forced)"));
    tracks.subtitleIds.append(9);
    tracks.audioLabels = { QStringLiteral("Japanese") };
    tracks.audioIds = { 2 };
    state.applyParsedTracks(tracks);
    require(state.enableSubtitleTarget() == 1 && state.toggleSubtitleTarget() == 1 && state.cycleSubtitleTarget() == 1,
        "one real subtitle can be enabled from Off");
    require(!state.cycleAudioTarget(), "a single audio track does not cycle");

    tracks.subtitleLabels.append(tracks.subtitleLabels.at(1));
    tracks.subtitleIds.append(10);
    tracks.audioLabels.append(tracks.audioLabels.front());
    tracks.audioIds.append(4);
    state.applyParsedTracks(tracks);
    require(state.cycleAudioTarget() == 0, "cycling from no audio selection starts at the first track");
    require(state.subtitleTracks().size() == 3 && state.audioTracks().size() == 2,
        "identical display labels preserve independent tracks");
    require(state.subtitleCommand(1).value_or(QByteArrayList {}).value(3) == "9"
            && state.subtitleCommand(2).value_or(QByteArrayList {}).value(3) == "10"
            && state.audioCommand(0).value_or(QByteArrayList {}).value(3) == "2"
            && state.audioCommand(1).value_or(QByteArrayList {}).value(3) == "4",
        "duplicate labels resolve to their own mpv IDs");
    state.applySubtitleSelection(2);
    state.applyAudioSelection(1);
    require(state.subtitlesEnabled() && state.cycleSubtitleTarget() == 0 && !state.enableSubtitleTarget()
            && state.cycleAudioTarget() == 0,
        "the last audio and subtitle indices wrap to the first entry");
    for (const int index : { std::numeric_limits<int>::min(), -1, 3, std::numeric_limits<int>::max() }) {
        require(
            !state.subtitleCommand(index) && !state.audioCommand(index), "out-of-range indices produce no commands");
        state.applySubtitleSelection(index);
        state.applyAudioSelection(index);
    }
    require(!state.audioCommand(2) && state.selectedSubtitleIndex() == 2 && state.selectedAudioIndex() == 1,
        "invalid commands and selections preserve the last valid track indices");

    state.resetForPlayback();
    require(state.selectedSubtitleIndex() == 0 && state.subtitlesEnabled() && state.selectedAudioIndex() == -1
            && !state.subtitleCommand(1) && !state.audioCommand(0),
        "reset drops obsolete IDs and permits automatic selection on the next file");
}

} // namespace

SPOOL_TEST_MAIN("playback-track-state")
{
    PlaybackTrackState state;

    ParsedPlaybackTracks tracks;
    tracks.subtitleLabels = { QStringLiteral("Off"), QStringLiteral("English"), QStringLiteral("French") };
    tracks.subtitleIds = { -1, 3, 4 };
    tracks.subtitleBitmap = { false, true, false };
    tracks.selectedSubtitleIndex = 1;
    tracks.audioLabels = { QStringLiteral("Stereo"), QStringLiteral("Commentary") };
    tracks.audioIds = { 1, 2 };
    tracks.selectedAudioIndex = 0;
    state.applyParsedTracks(tracks);

    require(state.selectedSubtitleIsBitmap(), "selected PGS track reports bitmap");
    state.applySubtitleSelection(2);
    require(!state.selectedSubtitleIsBitmap(), "switching to a text track clears bitmap flag");
    state.applySubtitleSelection(1);
    require(state.selectedSubtitleIsBitmap(), "switching back to bitmap track restores flag");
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

    testChapterBoundaries();
    testTrackBoundaries();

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
