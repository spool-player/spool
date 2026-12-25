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
    QList<bool> subtitleBitmap { false };
    QList<SeriesTrackPreference> subtitlePreferences { SeriesTrackPreference {} };
    // Marked inside the film: tracks to show by default, then forced ones.
    QList<int> markedSubtitles;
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
    // One key for every spelling of a language, empty without one.
    static QString languageKey(QString language);
};

} // namespace Spool
