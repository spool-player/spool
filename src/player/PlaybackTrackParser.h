#pragma once

#include "../media/MediaTypes.h"

#include <QList>
#include <QStringList>
#include <QVariantList>

struct mpv_node;

namespace Spool {

// The rows of the audio and subtitle menus. `...Ids` holds each row's mpv
// track, `...Streams` the number its provider gives the stream, or -1.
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
    int selectedSubtitleIndex = 0;
    int secondarySubtitleIndex = 0;
    QStringList audioLabels;
    QList<int> audioIds;
    QList<int> audioStreams;
    QList<SeriesTrackPreference> audioPreferences;
    int selectedAudioIndex = -1;
    PictureSubtitle picture;
    // A moving picture: neither a cover nor a still image.
    bool hasVideo = false;
};

class PlaybackTrackParser final {
public:
    static ParsedPlaybackTracks parseTracks(const mpv_node *node);
    static QVariantList parseChapters(const mpv_node *node);
    // Ties each row to its source stream. For a converted stream, also adds
    // the source's tracks the server left out, which it can be asked for.
    static void addSourceStreams(ParsedPlaybackTracks& tracks, const PlaybackSession& session);
    // "Japanese", or the title of a track without a language; empty for neither.
    static QString trackName(const MediaStreamInfo& stream);
    // The stream a remembered choice means in these, if it is there.
    static std::optional<int> streamFor(
        const QList<MediaStreamInfo>& streams, TrackKind kind, const SeriesTrackPreference& preference);
};

} // namespace Spool
