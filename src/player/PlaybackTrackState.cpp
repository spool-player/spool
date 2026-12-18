#include "PlaybackTrackState.h"

#include <utility>

namespace Spool {

QStringList PlaybackTrackState::subtitleTracks() const
{
    auto labels = m_subtitleTracks;
    for (const auto& info : m_deferred) {
        QString label = info.title.isEmpty() ? info.language : info.title;
        labels.append(label.isEmpty() ? QObject::tr("External subtitle") : label);
    }
    return labels;
}

void PlaybackTrackState::deferSubtitle(const MediaStreamInfo& stream)
{
    if (deferredIndex(stream.deliveryUrl) < 0)
        m_deferred.append(stream);
}

const MediaStreamInfo *PlaybackTrackState::deferredSubtitle(int index) const
{
    const auto row = index - m_subtitleTracks.size();
    return row >= 0 && row < m_deferred.size() ? &m_deferred[row] : nullptr;
}

int PlaybackTrackState::deferredIndex(const QString& url) const
{
    for (int i = 0; i < m_deferred.size(); ++i)
        if (m_deferred[i].deliveryUrl == url)
            return m_subtitleTracks.size() + i;
    return -1;
}

void PlaybackTrackState::subtitleLoaded(const QString& url)
{
    m_deferred.removeIf([&](const auto& info) { return info.deliveryUrl == url; });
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

void PlaybackTrackState::resetForPlayback(const SeriesTrackPreferences& preferences)
{
    m_pendingPreferences = preferences;
    m_explicitAudio = false;
    m_deferred.clear();
    m_explicitSubtitle = false;
    m_audioPreferences.clear();
    m_subtitlePreferences = { SeriesTrackPreference {} };
    m_subtitleTracks = { QStringLiteral("Off") };
    m_subtitleIds = { -1 };
    m_selectedSubtitleIndex = 0;
    m_subtitlesEnabled = true;
    m_audioTracks.clear();
    m_audioIds.clear();
    m_selectedAudioIndex = -1;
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
    m_subtitlePreferences = tracks.subtitlePreferences;
    m_selectedSubtitleIndex = tracks.selectedSubtitleIndex;
    m_subtitlesEnabled = tracks.selectedSubtitleIndex > 0;
    m_audioTracks = tracks.audioLabels;
    m_audioIds = tracks.audioIds;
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
    return subtitleTracks().size() > 1 ? std::optional<int>(1) : std::optional<int>(0);
}

std::optional<int> PlaybackTrackState::cycleSubtitleTarget() const
{
    if (subtitleTracks().size() <= 1)
        return std::nullopt;
    return (m_selectedSubtitleIndex + 1) % subtitleTracks().size();
}

std::optional<int> PlaybackTrackState::enableSubtitleTarget() const
{
    if (m_selectedSubtitleIndex > 0 || subtitleTracks().size() <= 1)
        return std::nullopt;
    return 1;
}

std::optional<int> PlaybackTrackState::cycleAudioTarget() const
{
    if (m_audioTracks.size() <= 1)
        return std::nullopt;
    return (m_selectedAudioIndex + 1) % m_audioTracks.size();
}

std::optional<QByteArrayList> PlaybackTrackState::subtitleCommand(int index) const
{
    if (index < 0 || index >= m_subtitleIds.size())
        return std::nullopt;

    const int trackId = m_subtitleIds[index];
    return QByteArrayList { QByteArrayLiteral("no-osd"), QByteArrayLiteral("set"), QByteArrayLiteral("sid"),
        trackId < 0 ? QByteArrayLiteral("no") : QByteArray::number(trackId) };
}

std::optional<QByteArrayList> PlaybackTrackState::audioCommand(int index) const
{
    if (index < 0 || index >= m_audioIds.size())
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
    m_subtitlesEnabled = m_subtitleIds[index] >= 0;
}

void PlaybackTrackState::applyAudioSelection(int index)
{
    if (index < 0 || index >= m_audioIds.size())
        return;

    m_selectedAudioIndex = index;
}

} // namespace Spool
