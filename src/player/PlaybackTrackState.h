#pragma once

#include "PlaybackTrackParser.h"

#include <QByteArray>
#include <QByteArrayList>
#include <QList>
#include <QStringList>
#include <QVariantList>

#include <optional>

namespace Spool {

class PlaybackTrackState final {
public:
    QStringList subtitleTracks() const;
    bool subtitlesEnabled() const;
    int selectedSubtitleIndex() const;
    int secondarySubtitleIndex() const
    {
        return m_secondarySubtitleIndex;
    }
    std::optional<QByteArrayList> secondarySubtitleCommand(int index) const;
    void applySecondarySubtitleSelection(int index)
    {
        m_secondarySubtitleIndex = index;
    }
    QStringList audioTracks() const;
    int selectedAudioIndex() const;
    QVariantList chapters() const;
    bool hasChapters() const;
    int currentChapter() const;

    void resetForPlayback(
        const SeriesTrackPreferences& preferences = {}, bool carrySecondary = false, bool restartingSession = false);
    int takeSecondarySubtitleTarget();
    std::optional<int> takeRememberedTrackTarget(TrackKind kind);
    // Which marked subtitle to show in place of mpv's choice.
    std::optional<int> markedSubtitleTarget(const QString& preferredLanguage) const;
    // The forced subtitle for a viewer who wants no other, 0 for none.
    std::optional<int> forcedSubtitleTarget(const QString& preferredLanguage) const;
    bool isForcedSubtitle(int index) const
    {
        return m_subtitlePreferences.value(index).forced;
    }
    bool selectedSubtitleIsBitmap() const
    {
        return m_subtitleBitmap.value(m_selectedSubtitleIndex, false);
    }
    std::optional<SeriesTrackPreference> explicitTrackPreference(TrackKind kind, int index);
    // The playing tracks by language rather than index, to carry them to
    // another copy of the same title.
    SeriesTrackPreferences selectedTrackPreferences() const;
    bool explicitlySelected(TrackKind kind) const;
    bool clearChapters();
    void applyParsedTracks(const ParsedPlaybackTracks& tracks);
    void setChapters(const QVariantList& chapters);
    bool setCurrentChapter(int chapter);

    std::optional<int> toggleSubtitleTarget() const;
    std::optional<int> cycleSubtitleTarget() const;
    std::optional<int> enableSubtitleTarget() const;
    std::optional<int> cycleAudioTarget() const;

    std::optional<QByteArrayList> subtitleCommand(int index) const;
    std::optional<QByteArrayList> audioCommand(int index) const;
    void applySubtitleSelection(int index);
    void applyAudioSelection(int index);

private:
    const QList<SeriesTrackPreference>& trackPreferences(TrackKind kind) const;
    std::optional<SeriesTrackPreference>& pendingPreference(TrackKind kind);

    SeriesTrackPreferences m_pendingPreferences;
    std::optional<SeriesTrackPreference> m_pendingSecondary;
    bool m_explicitAudio = false;
    bool m_explicitSubtitle = false;
    QList<SeriesTrackPreference> m_audioPreferences;
    QList<SeriesTrackPreference> m_subtitlePreferences { SeriesTrackPreference {} };
    QStringList m_subtitleTracks { QStringLiteral("Off") };
    QList<int> m_subtitleIds { -1 };
    QList<bool> m_subtitleBitmap { false };
    QList<int> m_markedSubtitles;
    int m_selectedSubtitleIndex = 0;
    int m_secondarySubtitleIndex = 0;
    bool m_subtitlesEnabled = true;
    QStringList m_audioTracks;
    QList<int> m_audioIds;
    int m_selectedAudioIndex = -1;
    QVariantList m_chapters;
    int m_currentChapter = -1;
};

} // namespace Spool
