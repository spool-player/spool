#include "PlaybackTrackState.h"

#include <utility>

namespace Spool {

QStringList PlaybackTrackState::subtitleTracks() const
{
    return m_subtitleTracks;
}

bool PlaybackTrackState::subtitlesEnabled() const
{
    return m_shownSubtitle != 0;
}

int PlaybackTrackState::selectedSubtitleIndex() const
{
    if (m_shownSubtitle.value_or(0) > 0)
        return *m_shownSubtitle;
    if (!m_picture.stream || !m_picture.maybeThere())
        return 0;
    return m_picture.confirmed ? rowForStream(TrackKind::Subtitle, *m_picture.stream) : -1;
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
    m_picture = {};
    m_shownSubtitle.reset();
    m_secondarySubtitleIndex = 0;
    m_audioTracks.clear();
    m_audioIds.clear();
    m_audioStreams.clear();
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
    return { at(m_audioPreferences, m_selectedAudioIndex), at(m_subtitlePreferences, selectedSubtitleIndex()) };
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
    m_picture = tracks.picture;
    m_subtitlePreferences = tracks.subtitlePreferences;
    m_shownSubtitle = tracks.selectedSubtitleIndex;
    m_secondarySubtitleIndex = tracks.secondarySubtitleIndex;
    m_audioTracks = tracks.audioLabels;
    m_audioIds = tracks.audioIds;
    m_audioStreams = tracks.audioStreams;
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
    if (selectedSubtitleIndex() != 0)
        return 0;
    return m_subtitleTracks.size() > 1 ? std::optional<int>(1) : std::optional<int>(0);
}

std::optional<int> PlaybackTrackState::cycleSubtitleTarget() const
{
    if (m_subtitleTracks.size() <= 1)
        return std::nullopt;
    return (selectedSubtitleIndex() + 1) % m_subtitleTracks.size();
}

std::optional<int> PlaybackTrackState::enableSubtitleTarget() const
{
    if (selectedSubtitleIndex() != 0 || m_subtitleTracks.size() <= 1)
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

bool PlaybackTrackState::needsNewStream(TrackKind kind, int index) const
{
    const QList<int>& ids = kind == TrackKind::Audio ? m_audioIds : m_subtitleIds;
    if (index < 0 || index >= ids.size())
        return false;
    const bool inStream = ids[index] != ParsedPlaybackTracks::kNotInStream;
    if (kind == TrackKind::Audio)
        return !inStream;
    const int stream = streamIndex(kind, index);
    if (!inStream)
        return !(m_picture.confirmed && m_picture.holds(stream));
    // A file the source does not know cannot be asked for.
    if (index > 0 && stream < 0)
        return false;
    // A drawn subtitle only leaves the picture with the stream. Off, chosen
    // while it already shows, is asked for again unless the server says so.
    return m_picture.maybeThere() || (index == 0 && !m_picture.confirmed && selectedSubtitleIndex() == 0);
}

StreamChoice PlaybackTrackState::playingStreams() const
{
    StreamChoice playing;
    const int audio = streamIndex(TrackKind::Audio, m_selectedAudioIndex);
    if (audio >= 0)
        playing.audio = audio;
    if (m_shownSubtitle.value_or(0) > 0)
        playing.subtitle = streamIndex(TrackKind::Subtitle, *m_shownSubtitle);
    else if (m_picture.confirmed || !m_picture.maybeThere())
        playing.subtitle = m_picture.stream;
    return playing;
}

std::optional<QByteArrayList> PlaybackTrackState::subtitleCommand(int index) const
{
    if (index < 0 || index >= m_subtitleIds.size())
        return std::nullopt;
    int trackId = m_subtitleIds[index];
    if (trackId == ParsedPlaybackTracks::kNotInStream) {
        if (!m_picture.holds(streamIndex(TrackKind::Subtitle, index)))
            return std::nullopt;
        // A subtitle in the picture needs mpv to show none of its own.
        trackId = -1;
    }
    return QByteArrayList { QByteArrayLiteral("no-osd"), QByteArrayLiteral("set"), QByteArrayLiteral("sid"),
        trackId < 0 ? QByteArrayLiteral("no") : QByteArray::number(trackId) };
}

std::optional<QByteArrayList> PlaybackTrackState::secondarySubtitleCommand(int index) const
{
    if (index != 0
        && (selectedSubtitleIndex() <= 0 || index == selectedSubtitleIndex() || m_subtitleIds.value(index, -1) < 0))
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

    m_shownSubtitle = m_subtitleIds[index] == ParsedPlaybackTracks::kNotInStream ? 0 : index;
}

void PlaybackTrackState::applyAudioSelection(int index)
{
    if (index < 0 || index >= m_audioIds.size())
        return;

    m_selectedAudioIndex = index;
}

} // namespace Spool
