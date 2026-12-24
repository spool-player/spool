#pragma once

#include "../media/SeriesTrackPreferences.h"

#include <QList>
#include <QStringList>
#include <QVariantList>

struct mpv_node;

namespace Spool {

struct ParsedPlaybackTracks {
    QStringList subtitleLabels { QStringLiteral("Off") };
    QList<int> subtitleIds { -1 };
    QList<SeriesTrackPreference> subtitlePreferences { SeriesTrackPreference {} };
    int selectedSubtitleIndex = 0;
    int secondarySubtitleIndex = 0;
    QStringList audioLabels;
    QList<int> audioIds;
    QList<SeriesTrackPreference> audioPreferences;
    int selectedAudioIndex = -1;
    // A moving picture: neither a cover nor a still image.
    bool hasVideo = false;
};

class PlaybackTrackParser final {
public:
    static ParsedPlaybackTracks parseTracks(const mpv_node *node);
    static QVariantList parseChapters(const mpv_node *node);
};

} // namespace Spool
