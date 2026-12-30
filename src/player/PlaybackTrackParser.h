#pragma once

#include "../media/MediaTypes.h"

#include <QList>
#include <QStringList>
#include <QVariantList>

struct mpv_node;

namespace Spool {

// The subtitle a server drew into the picture of a converted stream.
struct PictureSubtitle {
    std::optional<int> stream = -1; // -1: none; empty: perhaps one nobody asked for
    bool confirmed = true; // false: this is what was asked for, and the server does not say

    bool maybeThere() const
    {
        return stream != -1;
    }
    bool holds(int index) const
    {
        return index >= 0 && stream == index;
    }
};

// The rows of the audio and subtitle menus. `...Ids` holds each row's mpv
// track, `...Streams` the number its provider gives the stream, or -1.
struct ParsedPlaybackTracks {
    // Rows a converted stream has no mpv track for: a subtitle the server
    // draws into the picture, and tracks it left out.
    static constexpr int kNotInStream = -3;

    QStringList subtitleLabels { QStringLiteral("Off") };
    QList<int> subtitleIds { -1 };
    QList<int> subtitleStreams { -1 };
    // The address a subtitle file was added by; empty for one in the stream.
    QStringList subtitleFiles { QString() };
    QList<SeriesTrackPreference> subtitlePreferences { SeriesTrackPreference {} };
    // Marked inside the film: tracks to show by default, then forced ones.
    QList<int> markedSubtitles;
    int selectedSubtitleIndex = 0;
    int secondarySubtitleIndex = 0;
    bool imageSubtitle = false; // the main one mpv shows
    bool anyImageSubtitle = false; // or the second one
    QStringList audioLabels;
    QList<int> audioIds;
    QList<int> audioStreams;
    QList<SeriesTrackPreference> audioPreferences;
    int selectedAudioIndex = -1;
    int defaultAudio = -1;
    int originalAudio = -1;
    int automaticAudio(const SubtitlePreferences& preferences) const;
    PictureSubtitle picture;
    Loudness replayGain;
    // A moving picture: neither a cover nor a still image.
    bool hasVideo = false;

    bool any() const
    {
        return hasVideo || !audioIds.isEmpty() || subtitleIds.size() > 1;
    }
};

class PlaybackTrackParser final {
public:
    static ParsedPlaybackTracks parseTracks(const mpv_node *node);
    static QVariantList parseChapters(const mpv_node *node);
    // Ties each row to its source stream. For a converted stream, also adds
    // the source's tracks the server left out, which it can be asked for.
    static void addSourceStreams(ParsedPlaybackTracks& tracks, const PlaybackSession& session);
    // The stream a remembered choice means in these, if it is there.
    static std::optional<int> streamFor(
        const QList<MediaStreamInfo>& streams, TrackKind kind, const SeriesTrackPreference& preference);
    static std::optional<int> automaticAudioStream(
        const QList<MediaStreamInfo>& streams, const SubtitlePreferences& preferences, std::optional<int> delivered);
    // The language that is heard when nobody chooses a track, empty when it is not known.
    static QString heardLanguage(const QList<MediaStreamInfo>& streams, const SubtitlePreferences& preferences,
        const std::optional<SeriesTrackPreference>& remembered);
    static int match(const QList<SeriesTrackPreference>& tracks, const SeriesTrackPreference& wanted);
    // One key for every spelling of a language, empty without one.
    static QString languageKey(QString language);
    static bool sameLanguage(const QString& left, const QString& right);
};

} // namespace Spool
