#include "player/PlaybackTrackParser.h"

#include "TestMain.h"
#include "TestRequire.h"
#include "player/PlaybackTrackState.h"

extern "C" {
#include <mpv/client.h>
}

#include <QDebug>

#include <cstdlib>
#include <limits>

using Spool::ParsedPlaybackTracks;
using Spool::PlaybackTrackParser;

namespace {

mpv_node stringNode(const char *value)
{
    mpv_node node {};
    node.format = MPV_FORMAT_STRING;
    node.u.string = const_cast<char *>(value);
    return node;
}

mpv_node intNode(int64_t value)
{
    mpv_node node {};
    node.format = MPV_FORMAT_INT64;
    node.u.int64 = value;
    return node;
}

mpv_node doubleNode(double value)
{
    mpv_node node {};
    node.format = MPV_FORMAT_DOUBLE;
    node.u.double_ = value;
    return node;
}

mpv_node flagNode(bool value)
{
    mpv_node node {};
    node.format = MPV_FORMAT_FLAG;
    node.u.flag = value ? 1 : 0;
    return node;
}

mpv_node listNode(mpv_format format, mpv_node_list *list)
{
    mpv_node node {};
    node.format = format;
    node.u.list = list;
    return node;
}

using SpoolTests::require;

} // namespace

SPOOL_TEST_MAIN("playback-track-parser")
{
    char *subtitleKeys[] = {
        const_cast<char *>("type"),
        const_cast<char *>("id"),
        const_cast<char *>("lang"),
        const_cast<char *>("title"),
        const_cast<char *>("codec"),
        const_cast<char *>("forced"),
        const_cast<char *>("external"),
        const_cast<char *>("selected"),
        const_cast<char *>("default"),
    };
    mpv_node subtitleValues[] = {
        stringNode("sub"),
        intNode(3),
        stringNode("eng"),
        stringNode("English [PGS]"),
        stringNode("hdmv_pgs_subtitle"),
        flagNode(true),
        flagNode(false),
        flagNode(true),
        flagNode(true),
    };
    mpv_node_list subtitleMap {
        9,
        subtitleValues,
        subtitleKeys,
    };

    char *audioKeys[] = {
        const_cast<char *>("type"),
        const_cast<char *>("id"),
        const_cast<char *>("lang"),
        const_cast<char *>("title"),
        const_cast<char *>("codec"),
        const_cast<char *>("audio-channels"),
        const_cast<char *>("selected"),
        const_cast<char *>("replaygain-track-gain"),
        const_cast<char *>("replaygain-track-peak"),
        const_cast<char *>("replaygain-album-gain"),
        const_cast<char *>("replaygain-album-peak"),
    };
    mpv_node audioValues[] = {
        stringNode("audio"),
        intNode(7),
        stringNode("jpn"),
        stringNode("Main"),
        stringNode("aac"),
        intNode(6),
        flagNode(true),
        doubleNode(-2.5),
        doubleNode(0.75),
        doubleNode(4),
        doubleNode(1),
    };
    mpv_node_list audioMap {
        11,
        audioValues,
        audioKeys,
    };

    mpv_node trackValues[] = {
        listNode(MPV_FORMAT_NODE_MAP, &subtitleMap),
        listNode(MPV_FORMAT_NODE_MAP, &audioMap),
    };
    mpv_node_list trackList {
        2,
        trackValues,
        nullptr,
    };
    const mpv_node tracksNode = listNode(MPV_FORMAT_NODE_ARRAY, &trackList);

    const ParsedPlaybackTracks tracks = PlaybackTrackParser::parseTracks(&tracksNode);
    {
        subtitleKeys[6] = const_cast<char *>("hearing-impaired");
        subtitleValues[6] = flagNode(true);
        auto marked = PlaybackTrackParser::parseTracks(&tracksNode);
        marked.subtitleIds.append(4);
        marked.subtitlePreferences.append(tracks.subtitlePreferences.last());
        marked.markedSubtitles.append(2);
        Spool::PlaybackTrackState state;
        state.applyParsedTracks(marked);
        require(state.markedSubtitleTarget("eng") == 2, "ordinary subtitles win over hearing-impaired when both fit");
        Spool::SubtitlePreferences prefs;
        prefs.mode = "Always";
        prefs.language = "eng";
        require(state.automaticSubtitleTarget(prefs) == 2, "Always prefers the ordinary subtitle too");
        marked.subtitlePreferences[1].forced = false;
        marked.subtitlePreferences[2] = { "lang:fr", 1 };
        state.applyParsedTracks(marked);
        prefs.language.clear();
        require(!state.markedSubtitleTarget({}) && state.automaticSubtitleTarget(prefs) == 1,
            "an ordinary subtitle in another language cannot displace the one shown");
        marked.subtitlePreferences[2] = { "lang:en", 1, true };
        state.applyParsedTracks(marked);
        require(!state.markedSubtitleTarget("eng") && state.automaticSubtitleTarget(prefs) == 1,
            "forced lines cannot displace full subtitles");
        marked.subtitlePreferences[1] = { "lang:ar", 1 };
        marked.subtitlePreferences[2].forced = false;
        marked.selectedSubtitleIndex = 0;
        marked.markedSubtitles = { 2 };
        state.applyParsedTracks(marked);
        require(state.automaticSubtitleTarget(prefs) == 2, "Always starts with the source mark");
        marked.selectedSubtitleIndex = 1;
        marked.markedSubtitles = { 1 };
        prefs.language = "eng";
        marked.subtitlePreferences[1] = { {}, -1 };
        marked.subtitlePreferences[2] = { "lang:en", 1 };
        marked.subtitleFiles[1] = "Film.srt";
        state.applyParsedTracks(marked);
        require(!state.automaticSubtitleTarget(prefs), "an untagged subtitle file stays selected");
        marked.subtitleFiles[1].clear();
        marked.subtitlePreferences[1] = { "lang:en", 1, false, {}, Spool::SeriesTrackPreference::HearingImpaired };
        marked.subtitlePreferences.removeLast();
        marked.subtitleIds.removeLast();
        state.applyParsedTracks(marked);
        require(state.automaticSubtitleTarget(prefs) == 1, "SDH is available when it is the only fit");
        subtitleKeys[6] = const_cast<char *>("external");
        subtitleValues[6] = flagNode(false);
    }
    require(tracks.subtitleIds == QList<int>({ -1, 3 }), "subtitle ids were not parsed");
    require(tracks.imageSubtitle, "the PGS subtitle shown is an image");
    require(tracks.subtitleLabels == QStringList({ QStringLiteral("Off"), QStringLiteral("English (Forced) - PGS") }),
        "subtitle labels were not normalized");
    subtitleValues[4] = stringNode("subrip");
    const auto text = PlaybackTrackParser::parseTracks(&tracksNode);
    require(!text.imageSubtitle && !text.anyImageSubtitle, "SRT is not an image");
    subtitleValues[4] = stringNode("hdmv_pgs_subtitle");
    require(tracks.selectedSubtitleIndex == 1, "selected subtitle was not preserved");
    require(tracks.audioIds == QList<int>({ 7 }), "audio ids were not parsed");
    require(tracks.audioLabels == QStringList({ QStringLiteral("Japanese (Main) - 6ch, AAC") }),
        "audio labels were not normalized");
    require(tracks.replayGain.trackGainDb == -2.5 && tracks.replayGain.trackPeak == 0.75
            && tracks.replayGain.albumGainDb == 4 && tracks.replayGain.albumPeak == 1,
        "read ReplayGain from the selected audio track for media info");
    audioValues[6] = flagNode(false);
    require(!PlaybackTrackParser::parseTracks(&tracksNode).replayGain.trackGainDb, "ignore other tracks' gains");
    audioValues[6] = flagNode(true);
    require(tracks.selectedAudioIndex == 0, "selected audio track was not preserved");

    {
        Spool::SubtitlePreferences prefs;
        prefs.audioMode = "Smart";
        prefs.audioLanguage = "jpn";
        const auto check = [&](ParsedPlaybackTracks list) {
            list.audioPreferences.append({ "lang:de", 1 });
            list.audioPreferences.append({ "lang:fr", 1 });
            list.defaultAudio = 0;
            list.originalAudio = 2;
            require(list.automaticAudio(prefs) == 2, "original sound beats a special track in the preferred language");
            list.audioPreferences.append({ "lang:ja", 2 });
            require(list.automaticAudio(prefs) == 3, "an ordinary dub wins when available");
        };
        for (const char *flag : { "commentary", "visual-impaired" }) {
            audioKeys[6] = const_cast<char *>(flag);
            check(PlaybackTrackParser::parseTracks(&tracksNode));
        }
        audioKeys[6] = const_cast<char *>("selected");
        for (const char *title :
            { "Director's Commentary", "Audiokommentar", "Commentaire audio", "Comentarios", "Commento del regista",
                "Audio Description", "Audiodeskription", "Audiodescripción", "Audiodescrizione", "Français [AD]" }) {
            audioValues[3] = stringNode(title);
            check(PlaybackTrackParser::parseTracks(&tracksNode));
        }
        audioKeys[6] = const_cast<char *>("default");
        audioValues[3] = stringNode("English commentary");
        require(!PlaybackTrackParser::parseTracks(&tracksNode).audioPreferences.first().roles,
            "the file default can be sports commentary");
        audioKeys[6] = const_cast<char *>("selected");
        audioValues[3] = stringNode("No commentary");
        require(!PlaybackTrackParser::parseTracks(&tracksNode).audioPreferences.first().roles,
            "no commentary means ordinary sound");
        audioValues[3] = stringNode("Main");
        prefs.audioLanguage = "nno";
        auto norwegian = tracks;
        norwegian.audioPreferences.append({ PlaybackTrackParser::languageKey("no"), 1 });
        require(norwegian.automaticAudio(prefs) == 1, "generic Norwegian sound matches Nynorsk");
    }
    auto laterEpisodeTracks = [&] {
        audioValues[2] = stringNode("JA_jp");
        subtitleValues[2] = stringNode("en-US");
        return PlaybackTrackParser::parseTracks(&tracksNode);
    }();
    require(tracks.audioPreferences == laterEpisodeTracks.audioPreferences
            && tracks.audioPreferences.front().key == QStringLiteral("lang:ja"),
        "mpv language aliases and region codes should share an identity");
    require(tracks.subtitlePreferences == laterEpisodeTracks.subtitlePreferences
            && tracks.subtitlePreferences.last().forced && tracks.subtitlePreferences.last().occurrence == 1,
        "forced tracks should preserve their role across language spellings");
    subtitleValues[5] = flagNode(false);
    const auto fullSubtitle = PlaybackTrackParser::parseTracks(&tracksNode);
    require(fullSubtitle.subtitlePreferences.last() != tracks.subtitlePreferences.last(),
        "a forced and a full subtitle track are distinct identities");
    audioValues[2] = stringNode("und");
    const auto titleOnly = PlaybackTrackParser::parseTracks(&tracksNode);
    require(titleOnly.audioPreferences.front().key == QStringLiteral("title:main"),
        "a title identifies tracks without a tagged language");
    audioValues[3] = stringNode("");
    const auto untagged = PlaybackTrackParser::parseTracks(&tracksNode);
    require(untagged.audioPreferences.front().occurrence < 0, "untagged tracks cannot be reliably remembered");
    audioValues[2] = stringNode("jpn");
    audioValues[3] = stringNode("Main");
    subtitleValues[5] = flagNode(true);

    Spool::PlaybackTrackState state;
    state.applyParsedTracks(tracks);
    require(state.selectedSubtitleIndex() == 1 && state.subtitlesEnabled(),
        "state reflects the forced track that mpv actually selected");
    char *secondKeys[] = { const_cast<char *>("type"), const_cast<char *>("id"), const_cast<char *>("selected"),
        const_cast<char *>("main-selection"), const_cast<char *>("codec") };
    mpv_node secondValues[]
        = { stringNode("sub"), intNode(19), flagNode(true), intNode(1), stringNode("hdmv_pgs_subtitle") };
    mpv_node_list secondMap { 5, secondValues, secondKeys };
    mpv_node dualValues[] = { trackValues[0], listNode(MPV_FORMAT_NODE_MAP, &secondMap) };
    mpv_node_list dualList { 2, dualValues, nullptr };
    const auto dualNode = listNode(MPV_FORMAT_NODE_ARRAY, &dualList);
    subtitleValues[4] = stringNode("subrip");
    const auto mixed = PlaybackTrackParser::parseTracks(&dualNode);
    require(!mixed.imageSubtitle && mixed.anyImageSubtitle, "a PGS translation beside SRT is an image too");
    subtitleValues[4] = stringNode("hdmv_pgs_subtitle");
    state.applyParsedTracks(PlaybackTrackParser::parseTracks(&dualNode));
    require(state.selectedSubtitleIndex() == 1 && state.secondarySubtitleIndex() == 2,
        "the second selected track must not replace the primary PGS track");
    require(!state.secondarySubtitleCommand(1) && !state.secondarySubtitleCommand(3)
            && state.secondarySubtitleCommand(2) == QByteArrayList { "no-osd", "set", "secondary-sid", "19" }
            && state.secondarySubtitleCommand(0)->last() == "no",
        "secondary track validation and mpv ids");
    state.resetForPlayback();
    require(state.secondarySubtitleIndex() == 0, "clear the second track between files");
    subtitleValues[2] = stringNode("  en_US  ");
    subtitleValues[3] = stringNode("English forced [PGS]");
    subtitleValues[7] = flagNode(false);
    state.applyParsedTracks(PlaybackTrackParser::parseTracks(&tracksNode));
    require(state.subtitleTracks().value(1) == QStringLiteral("English (English forced) - PGS"),
        "regional language is recognized and a forced title gets no duplicate marker");
    require(state.selectedSubtitleIndex() == 0 && !state.subtitlesEnabled(),
        "forced and default flags alone do not override mpv's subtitle selection");

    for (const mpv_node& id : { stringNode("invalid"), stringNode("9223372036854775808"), intNode(-1),
             intNode(int64_t { 1 } << 32), intNode(std::numeric_limits<int64_t>::max()) }) {
        subtitleValues[1] = id;
        const auto parsed = PlaybackTrackParser::parseTracks(&tracksNode);
        require(parsed.subtitleIds == QList<int> { -1 } && parsed.audioIds == QList<int> { 7 },
            "malformed or out-of-range subtitle ids never masquerade as real tracks");
    }
    subtitleValues[1] = stringNode("2147483647");
    require(PlaybackTrackParser::parseTracks(&tracksNode).subtitleIds == QList<int> { -1, 2147483647 },
        "largest supported decimal track id stays exact");

    char *chapterKeys[] = {
        const_cast<char *>("title"),
        const_cast<char *>("time"),
    };
    mpv_node chapterValues[] = {
        stringNode(""),
        doubleNode(42.5),
    };
    mpv_node_list chapterMap {
        2,
        chapterValues,
        chapterKeys,
    };
    mpv_node chapters[] = {
        listNode(MPV_FORMAT_NODE_MAP, &chapterMap),
    };
    mpv_node_list chapterList {
        1,
        chapters,
        nullptr,
    };
    const mpv_node chaptersNode = listNode(MPV_FORMAT_NODE_ARRAY, &chapterList);

    const QVariantList parsedChapters = PlaybackTrackParser::parseChapters(&chaptersNode);
    require(parsedChapters.size() == 1, "chapter count was not parsed");
    const QVariantMap chapter = parsedChapters.front().toMap();
    require(chapter.value(QStringLiteral("title")).toString() == QStringLiteral("Chapter 1"),
        "empty chapter title did not receive a fallback");
    require(chapter.value(QStringLiteral("start")).toDouble() == 42.5, "chapter start was not parsed");

    // A cover and a still image are artwork; only a moving picture is video.
    const auto hasVideo = [](const char *flag) {
        char *keys[] = { const_cast<char *>("type"), const_cast<char *>("id"), const_cast<char *>(flag) };
        mpv_node values[] = { stringNode("video"), intNode(1), flagNode(true) };
        mpv_node_list map { 3, values, keys };
        mpv_node tracks[] = { listNode(MPV_FORMAT_NODE_MAP, &map) };
        mpv_node_list list { 1, tracks, nullptr };
        const mpv_node node = listNode(MPV_FORMAT_NODE_ARRAY, &list);
        return PlaybackTrackParser::parseTracks(&node).hasVideo;
    };
    require(hasVideo("selected") && !hasVideo("albumart") && !hasVideo("image"), "artwork is not video");

    return EXIT_SUCCESS;
}
