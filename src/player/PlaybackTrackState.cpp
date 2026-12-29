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
    if (!restartingSession || m_lastSubtitleStream < 0) {
        m_lastSubtitleStream = m_lastSubtitleId = -1;
        m_lastSubtitleChosen = false;
    }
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
    m_markedSubtitles.clear();
    m_subtitleFiles.clear();
    m_picture = {};
    m_shownSubtitle.reset();
    m_secondarySubtitleIndex = 0;
    m_audioRequest = m_subtitleRequest = m_secondaryRequest = 0;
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
    return preference ? PlaybackTrackParser::match(m_subtitlePreferences, *preference) : -1;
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
    const int index = PlaybackTrackParser::match(trackPreferences(kind), *preference);
    return index >= 0 ? std::optional<int>(index) : std::nullopt;
}

// Within the requested language and role, prefer ordinary subtitles. Keep
// mpv's current choice on a tie, then the file's order (default before forced).
int PlaybackTrackState::preferredSubtitle(const QString& key, std::optional<bool> forced, bool marked) const
{
    const int shown = selectedSubtitleIndex();
    const auto selected = m_subtitlePreferences.value(shown);
    if (key.isEmpty()) {
        if (shown <= 0 && !m_markedSubtitles.isEmpty())
            return m_markedSubtitles.first();
        if (shown > 0 && !selected.key.startsWith(QLatin1String("lang:")))
            return shown;
    }
    const QString language = key.isEmpty() ? selected.key : key;
    int best = 0;
    int bestScore = -1;
    const auto consider = [&](int row) {
        const auto& track = m_subtitlePreferences.at(row);
        if ((forced && track.forced != *forced) || (!forced && shown > 0 && !selected.forced && track.forced)
            || (!language.isEmpty() && !PlaybackTrackParser::sameLanguage(track.key, language)))
            return;
        const int score = 4 * !track.roles + 2 * (!language.isEmpty() && track.key == language) + (row == shown);
        if (score > bestScore) {
            bestScore = score;
            best = row;
        }
    };
    if (marked) {
        for (const int row : m_markedSubtitles)
            consider(row);
    } else {
        for (int row = 1; row < m_subtitlePreferences.size(); ++row)
            consider(row);
    }
    return best;
}

std::optional<int> PlaybackTrackState::markedSubtitleTarget(const QString& preferredLanguage) const
{
    const int shown = selectedSubtitleIndex();
    // A subtitle on without a mark is a file beside the film: it stays.
    if (m_markedSubtitles.isEmpty() || (shown > 0 && !m_markedSubtitles.contains(shown)))
        return std::nullopt;
    int row = preferredSubtitle(PlaybackTrackParser::languageKey(preferredLanguage), {}, true);
    if (!row)
        row = preferredSubtitle({}, {}, true);
    return row == shown ? std::nullopt : std::optional(row);
}

std::optional<int> PlaybackTrackState::forcedSubtitleTarget(const QString& preferredLanguage) const
{
    const int shown = selectedSubtitleIndex();
    const auto isLanguage = [](const QString& key) { return key.startsWith(QLatin1String("lang:")); };
    const auto selected = m_subtitlePreferences.value(shown);
    const QString sound = m_audioPreferences.value(m_selectedAudioIndex).key;
    for (const QString& language : { PlaybackTrackParser::languageKey(preferredLanguage), sound }) {
        if (isLanguage(language)) {
            if (const int row = preferredSubtitle(language, true))
                return row;
        }
    }
    if (!selected.forced)
        return std::nullopt;
    // mpv takes every file beside the film. One in a third language helps nobody.
    return isLanguage(sound) && isLanguage(selected.key) ? 0 : shown;
}

std::optional<int> PlaybackTrackState::automaticSubtitleTarget(const SubtitlePreferences& preferences) const
{
    const int shown = selectedSubtitleIndex();
    if (!m_subtitleFiles.value(shown).isEmpty()
        && !m_subtitlePreferences.value(shown).key.startsWith(QLatin1String("lang:")))
        return std::nullopt;
    const auto preferred = PlaybackTrackParser::languageKey(preferences.language);
    const auto sound = m_audioPreferences.value(m_selectedAudioIndex).key;
    const bool always = preferences.mode == QLatin1String("Always");
    // Before conversion the source may not have said what sound plays yet.
    if (!always && sound.isEmpty() && m_selectedAudioIndex < 0)
        return std::nullopt;
    const bool understood = !preferred.isEmpty() && PlaybackTrackParser::sameLanguage(sound, preferred);
    if (!preferred.isEmpty() && (always || !understood)) {
        if (const int row = preferredSubtitle(preferred, false))
            return row;
    }
    if (always) {
        if (const int row = preferredSubtitle(preferred, {}))
            return row;
        return preferredSubtitle({}, {});
    }
    if (shown > 0 && !isForcedSubtitle(shown)) {
        if (understood && PlaybackTrackParser::sameLanguage(m_subtitlePreferences.value(shown).key, preferred))
            return 0;
        return std::nullopt;
    }
    return forcedSubtitleTarget(preferences.language);
}

std::optional<SeriesTrackPreference> PlaybackTrackState::explicitTrackPreference(
    TrackKind kind, int index, bool remember)
{
    if (kind == TrackKind::Subtitle && index > 0 && remember) {
        noteSubtitle(index);
        m_lastSubtitleChosen = true;
    }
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
    const auto selected
        = [](quint64& request, const QList<int>& ids, int row, const QList<int>& listed, int listedRow) {
              const qsizetype chosen = request && row >= 0 && row < ids.size() ? listed.indexOf(ids[row]) : -1;
              if (chosen >= 0)
                  return int(chosen);
              // The chosen track is gone, and the choice with it.
              request = 0;
              return listedRow;
          };
    const int shown = selected(m_subtitleRequest, m_subtitleIds, m_shownSubtitle.value_or(-1), tracks.subtitleIds,
        tracks.selectedSubtitleIndex);
    m_secondarySubtitleIndex = selected(
        m_secondaryRequest, m_subtitleIds, m_secondarySubtitleIndex, tracks.subtitleIds, tracks.secondarySubtitleIndex);
    m_selectedAudioIndex
        = selected(m_audioRequest, m_audioIds, m_selectedAudioIndex, tracks.audioIds, tracks.selectedAudioIndex);
    m_subtitleTracks = tracks.subtitleLabels;
    m_subtitleIds = tracks.subtitleIds;
    m_subtitleStreams = tracks.subtitleStreams;
    m_markedSubtitles = tracks.markedSubtitles;
    m_subtitleFiles = tracks.subtitleFiles;
    m_picture = tracks.picture;
    m_subtitlePreferences = tracks.subtitlePreferences;
    // Before it opens a file, mpv lists no tracks at all. That does not turn subtitles off for the coming film.
    if (tracks.any())
        m_shownSubtitle = shown;
    else if (m_shownSubtitle > 0)
        m_shownSubtitle.reset();
    noteSubtitle(selectedSubtitleIndex());
    m_audioTracks = tracks.audioLabels;
    m_audioIds = tracks.audioIds;
    m_audioStreams = tracks.audioStreams;
    m_audioPreferences = tracks.audioPreferences;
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

int PlaybackTrackState::lastSubtitleRow() const
{
    return m_lastSubtitleStream >= 0 ? rowForStream(TrackKind::Subtitle, m_lastSubtitleStream)
                                     : int(m_subtitleIds.indexOf(m_lastSubtitleId));
}

void PlaybackTrackState::noteSubtitle(int row)
{
    if (row <= 0 || row >= m_subtitleIds.size())
        return;
    const int stream = streamIndex(TrackKind::Subtitle, row);
    const int id = m_subtitleIds.at(row);
    if (stream != m_lastSubtitleStream || (stream < 0 && id != m_lastSubtitleId))
        m_lastSubtitleChosen = false;
    m_lastSubtitleStream = stream;
    m_lastSubtitleId = id;
}

std::optional<int> PlaybackTrackState::toggleSubtitleTarget(const QString& language) const
{
    return enableSubtitleTarget(language).value_or(0);
}

std::optional<int> PlaybackTrackState::cycleSubtitleTarget() const
{
    if (m_subtitleTracks.size() <= 1)
        return std::nullopt;
    return (selectedSubtitleIndex() + 1) % m_subtitleTracks.size();
}

std::optional<int> PlaybackTrackState::enableSubtitleTarget(const QString& language) const
{
    if (selectedSubtitleIndex() != 0 || m_subtitleTracks.size() <= 1)
        return std::nullopt;
    const int last = lastSubtitleRow();
    if (last > 0)
        return last;
    const auto key = PlaybackTrackParser::languageKey(language);
    if (!key.isEmpty()) {
        if (const int row = preferredSubtitle(key, {}))
            return row;
    }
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
    // A drawn subtitle only leaves the picture with the stream. Once a stream
    // was asked for without one, that is believed until the server says else.
    return m_picture.maybeThere();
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

void PlaybackTrackState::applySubtitleSelection(int index, quint64 request)
{
    if (index < 0 || index >= m_subtitleIds.size())
        return;

    noteSubtitle(index);
    m_shownSubtitle = m_subtitleIds[index] == ParsedPlaybackTracks::kNotInStream ? 0 : index;
    m_subtitleRequest = request;
}

void PlaybackTrackState::applyAudioSelection(int index, quint64 request)
{
    if (index < 0 || index >= m_audioIds.size())
        return;

    m_selectedAudioIndex = index;
    m_audioRequest = request;
}

void PlaybackTrackState::selectionAnswered(quint64 request)
{
    for (quint64 *open : { &m_audioRequest, &m_subtitleRequest, &m_secondaryRequest }) {
        if (*open == request)
            *open = 0;
    }
}

} // namespace Spool
