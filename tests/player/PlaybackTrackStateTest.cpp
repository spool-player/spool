#include "player/PlaybackTrackState.h"

#include "TestMain.h"
#include "TestRequire.h"

#include <QDebug>
#include <QDir>
#include <QVariantMap>

#include <cstdlib>
#include <limits>
#include <utility>

using Spool::MediaStreamInfo;
using Spool::ParsedPlaybackTracks;
using Spool::PlaybackSession;
using Spool::PlaybackTrackParser;
using Spool::PlaybackTrackState;
using Spool::SeriesTrackPreference;
using Spool::SeriesTrackPreferences;
using Spool::StreamChoice;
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

    state.explicitTrackPreference(TrackKind::Subtitle, 2);
    state.applySubtitleSelection(0);
    require(state.lastSubtitleChosen(), "a manual choice stays the viewer's own");
    require(state.toggleSubtitleTarget() == 2 && state.enableSubtitleTarget() == 2,
        "turning subtitles back on restores the last track shown");
    state.resetForPlayback();
    require(state.selectedSubtitleIndex() == 0 && state.subtitlesEnabled() && state.selectedAudioIndex() == -1
            && !state.subtitleCommand(1) && !state.audioCommand(0),
        "reset drops obsolete IDs and permits automatic selection on the next file");
}

// mpv answers a choice after it has made it. Until then its lists may be older
// than the choice, and may have rows the player did not know when it was made.
void testListsOlderThanAChoice()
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

    state.applyAudioSelection(1, 1);
    state.applySubtitleSelection(0, 2);
    state.applySubtitleSelection(2, 3);
    state.applySecondarySubtitleSelection(1, 4);
    ParsedPlaybackTracks older = tracks;
    older.subtitleLabels.insert(1, QStringLiteral("A file"));
    older.subtitleIds.insert(1, 9);
    older.selectedSubtitleIndex = 2;
    state.applyParsedTracks(older);
    require(
        state.selectedAudioIndex() == 1 && state.selectedSubtitleIndex() == 3 && state.secondarySubtitleIndex() == 2,
        "an older list moves the chosen rows and does not undo the choice");
    state.selectionAnswered(2);
    state.applyParsedTracks(tracks);
    require(state.selectedSubtitleIndex() == 2, "the answer to a choice before the last one says nothing about it");
    for (const quint64 request : { 1, 3, 4 })
        state.selectionAnswered(request);
    state.applyParsedTracks(tracks);
    require(
        state.selectedAudioIndex() == 0 && state.selectedSubtitleIndex() == 1 && state.secondarySubtitleIndex() == 0,
        "after the answers mpv is believed again");

    state.applySubtitleSelection(2, 5);
    ParsedPlaybackTracks without = tracks;
    without.subtitleLabels.removeLast();
    without.subtitleIds.removeLast();
    without.selectedSubtitleIndex = 0;
    state.applyParsedTracks(without);
    state.applyParsedTracks(tracks);
    require(state.selectedSubtitleIndex() == 1, "a choice ends with its track, and Off was not chosen");

    state.applySubtitleSelection(2, 6);
    state.resetForPlayback();
    state.applyParsedTracks(tracks);
    require(state.selectedSubtitleIndex() == 1, "a choice in one film says nothing about the next");
}

MediaStreamInfo stream(int index, const char *type, const char *language, bool external = false)
{
    MediaStreamInfo info;
    info.index = index;
    info.type = QLatin1String(type);
    info.language = QLatin1String(language);
    info.isExternal = external;
    if (external)
        info.deliveryUrl = QStringLiteral("http://media.example/%1.srt").arg(index);
    return info;
}

// A source that plays from the device names its subtitle files by path. mpv
// lists them tidied, on Windows with backslashes.
void testFilesOnTheDevice()
{
    PlaybackSession session;
    session.playMethod = QStringLiteral("DirectPlay");
    session.mediaStreams = { stream(4, "Subtitle", "eng", true), stream(7, "Subtitle", "fre", true) };
    session.mediaStreams[0].deliveryUrl = QStringLiteral("C:/films/first.srt");
    session.mediaStreams[1].deliveryUrl = QStringLiteral("C:/films/./more/second.srt");
    ParsedPlaybackTracks tracks;
    tracks.subtitleLabels += { QStringLiteral("second"), QStringLiteral("first") };
    tracks.subtitleIds += { 1, 2 };
    tracks.subtitleFiles += { QDir::toNativeSeparators(QStringLiteral("C:/films/more/second.srt")),
        QDir::toNativeSeparators(QStringLiteral("C:/films/first.srt")) };
    tracks.subtitlePreferences += { SeriesTrackPreference {}, SeriesTrackPreference {} };
    PlaybackTrackParser::addSourceStreams(tracks, session);
    require(tracks.subtitleStreams == QList<int> { -1, 7, 4 }, "files on the device keep their stream numbers");
}

// What a server sends when it converts a film with two languages, a picture
// subtitle and two text ones: one audio track, and the text ones as files.
void testConvertedStream()
{
    PlaybackSession session;
    session.playMethod = QStringLiteral("Transcode");
    session.mediaStreams = { stream(0, "Video", ""), stream(1, "Audio", "eng"), stream(2, "Audio", "fre"),
        stream(4, "Subtitle", "eng"), stream(3, "Subtitle", "eng", true), stream(5, "Subtitle", "fre", true) };
    ParsedPlaybackTracks found;
    found.audioLabels = { QStringLiteral("Audio 1") };
    found.audioIds = { 1 };
    found.audioPreferences = { SeriesTrackPreference { {}, -1, false } };
    found.selectedAudioIndex = 0;
    found.subtitleLabels += { QStringLiteral("first file"), QStringLiteral("second file") };
    found.subtitleIds += { 1, 2 };
    found.subtitleFiles += { session.mediaStreams.at(4).deliveryUrl, session.mediaStreams.at(5).deliveryUrl };
    found.subtitlePreferences += { SeriesTrackPreference {}, SeriesTrackPreference {} };
    const auto stateFor = [&](const StreamChoice& delivered, ParsedPlaybackTracks tracks) {
        session.deliveredStreams = delivered;
        PlaybackTrackParser::addSourceStreams(tracks, session);
        PlaybackTrackState state;
        state.applyParsedTracks(tracks);
        return state;
    };

    PlaybackTrackState state = stateFor({}, found);
    require(state.audioTracks() == QStringList { QStringLiteral("English"), QStringLiteral("French") }
            && state.subtitleTracks().size() == 4,
        "every track of the source is listed, in the order of the file");
    require(state.rowForStream(TrackKind::Subtitle, 3) == 1 && state.rowForStream(TrackKind::Subtitle, 4) == 2
            && state.rowForStream(TrackKind::Subtitle, 5) == 3,
        "rows keep their stream numbers");
    require(state.needsNewStream(TrackKind::Audio, 1) && !state.audioCommand(1)
            && state.needsNewStream(TrackKind::Subtitle, 2) && !state.subtitleCommand(2),
        "tracks the server left out need another stream");
    require(state.needsNewStream(TrackKind::Subtitle, 1) && state.needsNewStream(TrackKind::Subtitle, 3),
        "so do subtitle files, while the server may have drawn one by itself");
    require(state.selectedAudioIndex() == -1 && state.needsNewStream(TrackKind::Audio, 0)
            && state.playingStreams() == StreamChoice {} && state.needsNewStream(TrackKind::Subtitle, 0),
        "a stream nobody describes ticks no audio, and can be asked for any track");
    require(state.selectedSubtitleIndex() == 0, "one nobody asked for or mentions is not shown as chosen");

    // Asked for one in the picture, and the server does not say.
    session.requestedStreams = { {}, 4 };
    ParsedPlaybackTracks showing = found;
    showing.selectedSubtitleIndex = 1;
    state = stateFor({}, showing);
    require(state.subtitleCommand(2)->constLast() == "no", "mpv shows none over one that may be drawn");
    state.applySubtitleSelection(2);
    require(state.selectedSubtitleIndex() == -1 && !state.subtitlesEnabled() && !state.playingStreams().subtitle,
        "neither it nor Off is claimed");
    for (int row = 0; row < 4; ++row)
        require(state.needsNewStream(TrackKind::Subtitle, row), "any choice then needs another stream");

    // Asked for a subtitle file, or for none: nothing is drawn unless the server says so.
    for (const int asked : { 5, -1 }) {
        session.requestedStreams = { {}, asked };
        state = stateFor({}, found);
        require(!state.needsNewStream(TrackKind::Subtitle, 1) && state.subtitleCommand(1)->constLast() == "1"
                && !state.needsNewStream(TrackKind::Subtitle, 3) && state.subtitleCommand(3)->constLast() == "2",
            "subtitle files beside the stream do not need another");
        require(state.selectedSubtitleIndex() == 0 && !state.needsNewStream(TrackKind::Subtitle, 0),
            "Off shows, and asking again would tell no more");
        state.applySubtitleSelection(3);
        require(state.playingStreams().subtitle == 5 && !state.needsNewStream(TrackKind::Subtitle, 0),
            "a subtitle file is known to play, and Off only hides it");
    }
    session.requestedStreams = {};

    state = stateFor({ 2, 4 }, found);
    require(state.selectedAudioIndex() == 1 && state.audioCommand(1)->constLast() == "1"
            && !state.needsNewStream(TrackKind::Audio, 1) && state.needsNewStream(TrackKind::Audio, 0),
        "the audio the server says it sent is the one in the stream");
    require(state.selectedSubtitleIndex() == 2 && !state.subtitlesEnabled()
            && state.subtitleCommand(2)->constLast() == "no" && state.playingStreams() == StreamChoice { 2, 4 },
        "a subtitle in the picture is selected while mpv shows none");
    require(!state.needsNewStream(TrackKind::Subtitle, 2) && state.needsNewStream(TrackKind::Subtitle, 0)
            && state.needsNewStream(TrackKind::Subtitle, 1),
        "it leaves the picture only with the stream");
    require(state.secondarySubtitleCommand(1).has_value(), "a file can be shown beside a subtitle in the picture");
    state.applySubtitleSelection(1);
    require(!state.secondarySubtitleCommand(2) && state.secondarySubtitleCommand(3),
        "a subtitle without an mpv track cannot be a second one");

    state = stateFor({ {}, -1 }, found);
    require(!state.needsNewStream(TrackKind::Subtitle, 0) && state.playingStreams().subtitle == -1,
        "the server says nothing is in the picture");

    const QList<MediaStreamInfo> listed = std::exchange(session.mediaStreams, {});
    ParsedPlaybackTracks film;
    film.hasVideo = true;
    state = stateFor({ {}, 4 }, film);
    require(state.selectedSubtitleIndex() == -1 && state.needsNewStream(TrackKind::Subtitle, 0),
        "a drawn subtitle nothing lists has no row, and Off is not claimed");
    session.mediaStreams = listed;

    ParsedPlaybackTracks tagged = found;
    tagged.audioPreferences = { SeriesTrackPreference { QStringLiteral("lang:fr"), 1, false } };
    state = stateFor({}, tagged);
    require(state.selectedAudioIndex() == 1 && state.playingStreams().audio == 2,
        "the language of the audio says which source track it is");

    state = stateFor({ 1, -1 }, tagged);
    require(state.selectedAudioIndex() == 1 && state.playingStreams().audio == 2,
        "and is believed over a server that says otherwise");
    session.mediaStreams[2].language = QStringLiteral("eng");
    tagged.audioPreferences = { SeriesTrackPreference { QStringLiteral("lang:en"), 1, false } };
    require(stateFor({}, tagged).selectedAudioIndex() == -1 && stateFor({ 2, -1 }, tagged).selectedAudioIndex() == 1,
        "two tracks of one language are told apart by the server alone");
    session.mediaStreams[2].language = QStringLiteral("fre");

    // The first subtitle file did not load.
    ParsedPlaybackTracks broken = found;
    broken.subtitleLabels.removeAt(1);
    broken.subtitleIds = { -1, 1 };
    broken.subtitleFiles.removeAt(1);
    broken.subtitlePreferences.removeAt(1);
    for (const char *method : { "Transcode", "DirectPlay" }) {
        session.playMethod = QLatin1String(method);
        state = stateFor({}, broken);
        const int row = state.rowForStream(TrackKind::Subtitle, 5);
        require(row > 0 && state.subtitleCommand(row)->constLast() == "1"
                && state.rowForStream(TrackKind::Subtitle, 3) == -1,
            "a subtitle file is known by its address, not by its place");
    }

    session.playMethod = QStringLiteral("DirectPlay");
    state = stateFor({}, found);
    require(state.audioTracks() == found.audioLabels && state.subtitleTracks() == found.subtitleLabels
            && !state.needsNewStream(TrackKind::Audio, 0) && !state.needsNewStream(TrackKind::Subtitle, 0),
        "direct play lists what mpv found");

    require(
        PlaybackTrackParser::streamFor(session.mediaStreams, TrackKind::Audio, { QStringLiteral("lang:fr"), 2, false })
            == 2,
        "a missing occurrence falls back to the remaining French track");
    auto sounds = QList { stream(1, "Audio", "eng"), stream(2, "Audio", "eng"), stream(3, "Audio", "eng") };
    sounds[0].isDefault = true;
    require(
        !PlaybackTrackParser::automaticAudioStream(sounds, {}, 2), "keep the ordinary sound delivered by the source");
    sounds[0].title = "Stereo";
    sounds[1].title = "Director's commentary";
    sounds[2].title = "Main";
    const SeriesTrackPreference main { "lang:en", 2, false, "main" };
    require(PlaybackTrackParser::streamFor(sounds, TrackKind::Audio, main) == 3,
        "the same title beats an earlier ordinary track and a commentary with the old number");
    sounds.removeLast();
    require(PlaybackTrackParser::streamFor(sounds, TrackKind::Audio, main) == 1, "fall back by order");
    sounds.removeFirst();
    require(!PlaybackTrackParser::streamFor(sounds, TrackKind::Audio, main), "only commentary remains");
    const QList<SeriesTrackPreference> lines { { "lang:en", 1, false, "e02 signs" },
        { "lang:en", 2, false, "e02 dialogue" } };
    require(PlaybackTrackParser::match(lines, { "lang:en", 2, false, "e01 dialogue" }) == 1,
        "changing episode titles retain the same place");
    require(
        PlaybackTrackParser::match(lines, { "lang:en", 1, false, "sdh", SeriesTrackPreference::HearingImpaired }) == 0,
        "ordinary English is a fallback for missing SDH");
    const auto remembered = [&](TrackKind kind, const char *key, int occurrence) {
        return PlaybackTrackParser::streamFor(
            session.mediaStreams, kind, SeriesTrackPreference { QLatin1String(key), occurrence, false });
    };
    require(remembered(TrackKind::Audio, "lang:fr", 1) == 2 && !remembered(TrackKind::Audio, "lang:de", 1)
            && remembered(TrackKind::Subtitle, "lang:en", 2) == 4 && remembered(TrackKind::Subtitle, "", 0) == -1,
        "a remembered choice is found by language and place, and Off is Off");
}

} // namespace

SPOOL_TEST_MAIN("playback-track-state")
{
    testFilesOnTheDevice();
    testConvertedStream();
    testListsOlderThanAChoice();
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

    state.resetForPlayback();
    tracks.selectedSubtitleIndex = 0;
    tracks.subtitlePreferences = { {}, { "lang:ar", 1 }, { "lang:en", 1 } };
    state.applyParsedTracks(tracks);
    require(
        state.toggleSubtitleTarget("eng") == 2 && state.enableSubtitleTarget("eng") == 2 && !state.lastSubtitleChosen(),
        "the preferred language is an automatic choice");
    tracks.subtitlePreferences[2].key = PlaybackTrackParser::languageKey("nor");
    state.applyParsedTracks(tracks);
    require(state.enableSubtitleTarget("nno") == 2 && state.enableSubtitleTarget("nob") == 2,
        "both Norwegian standards accept generic Norwegian");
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
    require(state.takeRememberedTrackTarget(TrackKind::Audio) == 0 && state.selectedAudioIndex() == 1,
        "missing numbered audio offers the remaining Japanese track without changing the selection itself");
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
