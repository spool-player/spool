#include "PlaybackTrackState.h"

#include <algorithm>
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
    m_subtitleBitmap = { false };
    m_markedSubtitles.clear();
    m_selectedSubtitleIndex = 0;
    m_secondarySubtitleIndex = 0;
    m_subtitlesEnabled = true;
    m_audioTracks.clear();
    m_audioIds.clear();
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

std::optional<int> PlaybackTrackState::markedSubtitleTarget(const QString& preferredLanguage) const
{
    // A subtitle on without a mark is a file beside the film: it stays.
    if (m_markedSubtitles.isEmpty()
        || (m_selectedSubtitleIndex > 0 && !m_markedSubtitles.contains(m_selectedSubtitleIndex)))
        return std::nullopt;
    const QString language = PlaybackTrackParser::languageKey(preferredLanguage);
    const auto preferred
        = [&](int index) { return !language.isEmpty() && m_subtitlePreferences.value(index).key == language; };
    if (m_selectedSubtitleIndex > 0 && (language.isEmpty() || preferred(m_selectedSubtitleIndex)))
        return std::nullopt;
    const auto match = std::find_if(m_markedSubtitles.cbegin(), m_markedSubtitles.cend(), preferred);
    if (match != m_markedSubtitles.cend())
        return *match;
    // mpv leaves a forced track off when the sound is in another language.
    return m_selectedSubtitleIndex > 0 ? std::nullopt : std::optional<int>(m_markedSubtitles.first());
}

std::optional<int> PlaybackTrackState::forcedSubtitleTarget(const QString& preferredLanguage) const
{
    // Without a language, a track is known by its title.
    const auto isLanguage = [](const QString& key) { return key.startsWith(QLatin1String("lang:")); };
    const auto selected = m_subtitlePreferences.value(m_selectedSubtitleIndex);
    const QString sound = m_audioPreferences.value(m_selectedAudioIndex).key;
    for (const QString& language : { PlaybackTrackParser::languageKey(preferredLanguage), sound }) {
        const auto fits = [&](const SeriesTrackPreference& track) { return track.forced && track.key == language; };
        if (!isLanguage(language))
            continue;
        if (fits(selected))
            return m_selectedSubtitleIndex;
        const auto match = std::find_if(m_subtitlePreferences.cbegin(), m_subtitlePreferences.cend(), fits);
        if (match != m_subtitlePreferences.cend())
            return int(match - m_subtitlePreferences.cbegin());
    }
    if (!selected.forced)
        return std::nullopt;
    // mpv takes every file beside the film. One in a third language helps nobody.
    return isLanguage(sound) && isLanguage(selected.key) ? 0 : m_selectedSubtitleIndex;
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
    m_subtitleBitmap = tracks.subtitleBitmap;
    m_markedSubtitles = tracks.markedSubtitles;
    m_subtitlePreferences = tracks.subtitlePreferences;
    m_selectedSubtitleIndex = tracks.selectedSubtitleIndex;
    m_secondarySubtitleIndex = tracks.secondarySubtitleIndex;
    // Before it opens a file, mpv lists no tracks at all. That does not turn subtitles off for the coming film.
    if (tracks.hasVideo || !tracks.audioIds.isEmpty() || tracks.subtitleIds.size() > 1)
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

std::optional<QByteArrayList> PlaybackTrackState::subtitleCommand(int index) const
{
    if (index < 0 || index >= m_subtitleIds.size())
        return std::nullopt;

    const int trackId = m_subtitleIds[index];
    return QByteArrayList { QByteArrayLiteral("no-osd"), QByteArrayLiteral("set"), QByteArrayLiteral("sid"),
        trackId < 0 ? QByteArrayLiteral("no") : QByteArray::number(trackId) };
}

std::optional<QByteArrayList> PlaybackTrackState::secondarySubtitleCommand(int index) const
{
    if (index != 0 && (m_selectedSubtitleIndex <= 0 || index == m_selectedSubtitleIndex))
        return std::nullopt;
    auto command = subtitleCommand(index);
    if (command)
        (*command)[2] = QByteArrayLiteral("secondary-sid");
    return command;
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
