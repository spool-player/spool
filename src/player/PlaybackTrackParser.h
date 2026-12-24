#pragma once

#include "../media/MediaTypes.h"

#include <QList>
#include <QStringList>
#include <QVariantList>

struct mpv_node;

namespace Spool {

// The rows of the audio and subtitle menus. `...Ids` holds each row's mpv
// track, `...Streams` the number its provider gives the stream, or -1.
struct ParsedPlaybackTracks {
    // Rows a converted stream has no mpv track for: a subtitle the server
    // draws into the picture, and tracks it left out.
    static constexpr int kInPicture = -2;
    static constexpr int kNotInStream = -3;

    QStringList subtitleLabels { QStringLiteral("Off") };
    QList<int> subtitleIds { -1 };
    QList<int> subtitleStreams { -1 };
    QList<bool> subtitleExternal { false };
    QList<SeriesTrackPreference> subtitlePreferences { SeriesTrackPreference {} };
    int selectedSubtitleIndex = 0;
    int secondarySubtitleIndex = 0;
    QStringList audioLabels;
    QList<int> audioIds;
    QList<int> audioStreams;
    QList<SeriesTrackPreference> audioPreferences;
    int selectedAudioIndex = -1;
    // The server chose the audio of a converted stream, and which it took is
    // a guess.
    bool audioAssumed = false;
    // The server was told which subtitle to use, or that it is Off.
    bool subtitleRequested = true;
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
};

} // namespace Spool
