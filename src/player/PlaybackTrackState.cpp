#include "PlaybackTrackState.h"

#include <utility>

namespace Spool {

QStringList PlaybackTrackState::subtitleTracks() const
{
    return m_subtitleTracks;
}

bool PlaybackTrackState::subtitlesEnabled() const
{
    return m_subtitlesEnabled;
}

int PlaybackTrackState::selectedSubtitleIndex() const
{
    return m_selectedSubtitleIndex;
}

QStringList PlaybackTrackState::audioTracks() const
{
    return m_audioTracks;
}

int PlaybackTrackState::selectedAudioIndex() const
{
    return m_selectedAudioIndex;
}

QVariantList PlaybackTrackState::chapters() const
{
    return m_chapters;
}

bool PlaybackTrackState::hasChapters() const
{
    return m_chapters.size() > 1;
}

int PlaybackTrackState::currentChapter() const
{
    return m_currentChapter;
}

void PlaybackTrackState::resetForPlayback(
    const SeriesTrackPreferences& preferences, bool carrySecondary, bool restartingSession)
{
    m_pendingSecondary.reset();
    if (carrySecondary) {
        const auto preference = m_subtitlePreferences.value(m_secondarySubtitleIndex);
        if (preference.occurrence > 0)
            m_pendingSecondary = preference;
    }
    m_pendingPreferences = preferences;
    m_explicitAudio = false;
    m_explicitSubtitle = false;
    m_audioPreferences.clear();
    m_subtitlePreferences = { SeriesTrackPreference {} };
    m_subtitleTracks = { QStringLiteral("Off") };
    m_subtitleIds = { -1 };
    m_subtitleStreams = { -1 };
    m_subtitleRequested = true;
    m_selectedSubtitleIndex = 0;
    m_secondarySubtitleIndex = 0;
    m_subtitlesEnabled = true;
    m_audioTracks.clear();
    m_audioIds.clear();
    m_audioStreams.clear();
    m_audioAssumed = false;
    m_selectedAudioIndex = -1;
    // Chapters belong to the item, even when a retry or quality change
    // replaces the underlying streams and their track IDs.
    if (!restartingSession)
        clearChapters();
}

int PlaybackTrackState::takeSecondarySubtitleTarget()
{
    const auto preference = std::exchange(m_pendingSecondary, std::nullopt);
    return preference ? m_subtitlePreferences.indexOf(*preference) : -1;
}

const QList<SeriesTrackPreference>& PlaybackTrackState::trackPreferences(TrackKind kind) const
{
    return kind == TrackKind::Audio ? m_audioPreferences : m_subtitlePreferences;
}

std::optional<SeriesTrackPreference>& PlaybackTrackState::pendingPreference(TrackKind kind)
{
    return kind == TrackKind::Audio ? m_pendingPreferences.audio : m_pendingPreferences.subtitle;
}

std::optional<int> PlaybackTrackState::takeRememberedTrackTarget(TrackKind kind)
{
    const auto preference = std::exchange(pendingPreference(kind), std::nullopt);
    if (!preference)
        return std::nullopt;
    const int index = trackPreferences(kind).indexOf(*preference);
    return index >= 0 ? std::optional<int>(index) : std::nullopt;
}

std::optional<SeriesTrackPreference> PlaybackTrackState::explicitTrackPreference(TrackKind kind, int index)
{
    pendingPreference(kind).reset();
    (kind == TrackKind::Audio ? m_explicitAudio : m_explicitSubtitle) = true;
    const auto& preferences = trackPreferences(kind);
    if (index < 0 || index >= preferences.size() || preferences[index].occurrence < 0)
        return std::nullopt;
    return preferences[index];
}

SeriesTrackPreferences PlaybackTrackState::selectedTrackPreferences() const
{
    const auto at = [](const QList<SeriesTrackPreference>& preferences, int index) {
        return index >= 0 && index < preferences.size() && preferences[index].occurrence >= 0
            ? std::optional(preferences[index])
            : std::nullopt;
    };
    return { at(m_audioPreferences, m_selectedAudioIndex),
        at(m_subtitlePreferences, m_subtitlesEnabled ? m_selectedSubtitleIndex : 0) };
}

bool PlaybackTrackState::explicitlySelected(TrackKind kind) const
{
    return kind == TrackKind::Audio ? m_explicitAudio : m_explicitSubtitle;
}

bool PlaybackTrackState::clearChapters()
{
    const bool changed = !m_chapters.isEmpty() || m_currentChapter != -1;
    m_chapters.clear();
    m_currentChapter = -1;
    return changed;
}

void PlaybackTrackState::applyParsedTracks(const ParsedPlaybackTracks& tracks)
{
    m_subtitleTracks = tracks.subtitleLabels;
    m_subtitleIds = tracks.subtitleIds;
    m_subtitleStreams = tracks.subtitleStreams;
    m_subtitleRequested = tracks.subtitleRequested;
    m_subtitlePreferences = tracks.subtitlePreferences;
    m_selectedSubtitleIndex = tracks.selectedSubtitleIndex;
    m_secondarySubtitleIndex = tracks.secondarySubtitleIndex;
    m_subtitlesEnabled = tracks.selectedSubtitleIndex > 0;
    m_audioTracks = tracks.audioLabels;
    m_audioIds = tracks.audioIds;
    m_audioStreams = tracks.audioStreams;
    m_audioAssumed = tracks.audioAssumed;
    m_audioPreferences = tracks.audioPreferences;
    m_selectedAudioIndex = tracks.selectedAudioIndex;
}

void PlaybackTrackState::setChapters(const QVariantList& chapters)
{
    m_chapters = chapters;
}

bool PlaybackTrackState::setCurrentChapter(int chapter)
{
    if (m_currentChapter == chapter)
        return false;
    m_currentChapter = chapter;
    return true;
}

std::optional<int> PlaybackTrackState::toggleSubtitleTarget() const
{
    if (m_selectedSubtitleIndex > 0)
        return 0;
    return m_subtitleTracks.size() > 1 ? std::optional<int>(1) : std::optional<int>(0);
}

std::optional<int> PlaybackTrackState::cycleSubtitleTarget() const
{
    if (m_subtitleTracks.size() <= 1)
        return std::nullopt;
    return (m_selectedSubtitleIndex + 1) % m_subtitleTracks.size();
}

std::optional<int> PlaybackTrackState::enableSubtitleTarget() const
{
    if (m_selectedSubtitleIndex > 0 || m_subtitleTracks.size() <= 1)
        return std::nullopt;
    return 1;
}

std::optional<int> PlaybackTrackState::cycleAudioTarget() const
{
    if (m_audioTracks.size() <= 1)
        return std::nullopt;
    return (m_selectedAudioIndex + 1) % m_audioTracks.size();
}

int PlaybackTrackState::streamIndex(TrackKind kind, int index) const
{
    return (kind == TrackKind::Audio ? m_audioStreams : m_subtitleStreams).value(index, -1);
}

int PlaybackTrackState::rowForStream(TrackKind kind, int streamIndex) const
{
    if (streamIndex < 0)
        return kind == TrackKind::Audio ? -1 : 0;
    return int((kind == TrackKind::Audio ? m_audioStreams : m_subtitleStreams).indexOf(streamIndex));
}

bool PlaybackTrackState::serverMayDrawSubtitle() const
{
    return !m_subtitleRequested && m_subtitleIds.contains(ParsedPlaybackTracks::kNotInStream);
}

bool PlaybackTrackState::needsNewStream(TrackKind kind, int index) const
{
    const QList<int>& ids = kind == TrackKind::Audio ? m_audioIds : m_subtitleIds;
    if (index < 0 || index >= ids.size())
        return false;
    if (ids[index] == ParsedPlaybackTracks::kNotInStream)
        return true;
    if (kind == TrackKind::Audio)
        return m_audioAssumed;
    // A drawn subtitle only leaves the picture with the stream. The server may
    // also have drawn one by itself: Off, chosen while Off already shows, asks
    // it not to.
    const qsizetype drawn = ids.indexOf(ParsedPlaybackTracks::kInPicture);
    return drawn >= 0 ? index != drawn : index == 0 && m_selectedSubtitleIndex == 0 && serverMayDrawSubtitle();
}

StreamChoice PlaybackTrackState::playingStreams() const
{
    StreamChoice playing;
    const int audio = m_audioAssumed ? -1 : streamIndex(TrackKind::Audio, m_selectedAudioIndex);
    if (audio >= 0)
        playing.audio = audio;
    const int subtitle = m_subtitlesEnabled ? streamIndex(TrackKind::Subtitle, m_selectedSubtitleIndex) : -1;
    if (subtitle >= 0 || m_explicitSubtitle || !serverMayDrawSubtitle())
        playing.subtitle = subtitle;
    return playing;
}

std::optional<QByteArrayList> PlaybackTrackState::subtitleCommand(int index) const
{
    if (index < 0 || index >= m_subtitleIds.size() || m_subtitleIds[index] == ParsedPlaybackTracks::kNotInStream)
        return std::nullopt;

    // A subtitle in the picture needs mpv to show none of its own.
    const int trackId = m_subtitleIds[index];
    return QByteArrayList { QByteArrayLiteral("no-osd"), QByteArrayLiteral("set"), QByteArrayLiteral("sid"),
        trackId < 0 ? QByteArrayLiteral("no") : QByteArray::number(trackId) };
}

std::optional<QByteArrayList> PlaybackTrackState::secondarySubtitleCommand(int index) const
{
    if (index != 0
        && (m_selectedSubtitleIndex <= 0 || index == m_selectedSubtitleIndex || m_subtitleIds.value(index, -1) < 0))
        return std::nullopt;
    auto command = subtitleCommand(index);
    if (command)
        (*command)[2] = QByteArrayLiteral("secondary-sid");
    return command;
}

std::optional<QByteArrayList> PlaybackTrackState::audioCommand(int index) const
{
    if (index < 0 || index >= m_audioIds.size() || m_audioIds[index] == ParsedPlaybackTracks::kNotInStream)
        return std::nullopt;

    const int trackId = m_audioIds[index];
    return QByteArrayList { QByteArrayLiteral("no-osd"), QByteArrayLiteral("set"), QByteArrayLiteral("aid"),
        trackId < 0 ? QByteArrayLiteral("no") : QByteArray::number(trackId) };
}

void PlaybackTrackState::applySubtitleSelection(int index)
{
    if (index < 0 || index >= m_subtitleIds.size())
        return;

    m_selectedSubtitleIndex = index;
    m_subtitlesEnabled = index > 0;
}

void PlaybackTrackState::applyAudioSelection(int index)
{
    if (index < 0 || index >= m_audioIds.size())
        return;

    m_selectedAudioIndex = index;
}

} // namespace Spool
