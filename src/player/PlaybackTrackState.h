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
    // The row to tick: what mpv shows, else what the server drew, else Off;
    // -1 while nobody says whether the one asked for was drawn.
    int selectedSubtitleIndex() const;
    int secondarySubtitleIndex() const
    {
        return m_secondarySubtitleIndex;
    }
    std::optional<QByteArrayList> secondarySubtitleCommand(int index) const;
    void applySecondarySubtitleSelection(int index, quint64 request = 0)
    {
        m_secondarySubtitleIndex = index;
        m_secondaryRequest = request;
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
    std::optional<int> automaticSubtitleTarget(const SubtitlePreferences& preferences) const;
    bool isForcedSubtitle(int index) const
    {
        return m_subtitlePreferences.value(index).forced;
    }
    std::optional<SeriesTrackPreference> explicitTrackPreference(TrackKind kind, int index, bool remember = true);
    // The playing tracks by language rather than index, to carry them to
    // another copy of the same title.
    SeriesTrackPreferences selectedTrackPreferences() const;
    bool explicitlySelected(TrackKind kind) const;
    bool clearChapters();
    void applyParsedTracks(const ParsedPlaybackTracks& tracks);
    void setChapters(const QVariantList& chapters);
    bool setCurrentChapter(int chapter);

    std::optional<int> toggleSubtitleTarget(const QString& language = {}) const;
    std::optional<int> cycleSubtitleTarget() const;
    std::optional<int> enableSubtitleTarget(const QString& language = {}) const;
    bool lastSubtitleChosen() const
    {
        return m_lastSubtitleChosen && lastSubtitleRow() > 0;
    }
    std::optional<int> cycleAudioTarget() const;

    // The source stream a row stands for, and the row of a stream; -1 for none.
    int streamIndex(TrackKind kind, int index) const;
    int rowForStream(TrackKind kind, int streamIndex) const;
    // Tracks the viewer chose and does not have yet, by stream number. They
    // outlive a stream: the next one is to bring them.
    StreamChoice& awaited()
    {
        return m_awaited;
    }
    const StreamChoice& awaited() const
    {
        return m_awaited;
    }
    // Whether the server has to send another stream before this row can play.
    bool needsNewStream(TrackKind kind, int index) const;
    // The streams playing now, without what only the server knows.
    StreamChoice playingStreams() const;

    std::optional<QByteArrayList> subtitleCommand(int index) const;
    std::optional<QByteArrayList> audioCommand(int index) const;
    // With the number of the request to mpv, the choice stands until mpv has
    // answered it: a track list from before that names the track of before.
    void applySubtitleSelection(int index, quint64 request = 0);
    void applyAudioSelection(int index, quint64 request = 0);
    void selectionAnswered(quint64 request);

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
    QList<int> m_subtitleStreams { -1 };
    QList<int> m_markedSubtitles;
    QStringList m_subtitleFiles;
    StreamChoice m_awaited;
    PictureSubtitle m_picture;
    // The row mpv shows itself, 0 for none; empty until it lists its tracks.
    std::optional<int> m_shownSubtitle;
    int preferredSubtitle(const QString& key, std::optional<bool> forced, bool marked = false) const;
    int lastSubtitleRow() const;
    void noteSubtitle(int row);
    int m_lastSubtitleStream = -1;
    int m_lastSubtitleId = -1;
    bool m_lastSubtitleChosen = false;
    int m_secondarySubtitleIndex = 0;
    // The last choice of each kind that mpv has not answered, 0 for none.
    quint64 m_audioRequest = 0;
    quint64 m_subtitleRequest = 0;
    quint64 m_secondaryRequest = 0;
    QStringList m_audioTracks;
    QList<int> m_audioIds;
    QList<int> m_audioStreams;
    int m_selectedAudioIndex = -1;
    QVariantList m_chapters;
    int m_currentChapter = -1;
};

} // namespace Spool
