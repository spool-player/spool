#include "PlaybackTrackParser.h"
#include "MpvPath.h"

extern "C" {
#include <mpv/client.h>
}

#include <QByteArray>
#include <QCoreApplication>
#include <QDir>
#include <QLocale>
#include <QRegularExpression>
#include <QVariantMap>

#include <algorithm>
#include <cstdint>
#include <cstring>
#include <iterator>
#include <limits>

namespace Spool {

namespace {

    const mpv_node *mapValue(const mpv_node *node, const char *key)
    {
        if (!node || node->format != MPV_FORMAT_NODE_MAP || !node->u.list)
            return nullptr;

        const mpv_node_list *list = node->u.list;
        for (int i = 0; i < list->num; ++i) {
            if (list->keys[i] && std::strcmp(list->keys[i], key) == 0)
                return &list->values[i];
        }
        return nullptr;
    }

    // mpv tidies a path and writes it as its system does, with backslashes on
    // Windows. An address stays as it is.
    QString fileKey(const QString& file)
    {
        return file.contains(QLatin1String("://")) ? file : QDir::cleanPath(QDir::fromNativeSeparators(file));
    }

    QString nodeString(const mpv_node *node)
    {
        if (!node)
            return {};
        if (node->format == MPV_FORMAT_STRING && node->u.string)
            return QString::fromUtf8(node->u.string);
        if (node->format == MPV_FORMAT_INT64)
            return QString::number(node->u.int64);
        if (node->format == MPV_FORMAT_FLAG)
            return node->u.flag ? QStringLiteral("yes") : QStringLiteral("no");
        return {};
    }

    int64_t nodeInt(const mpv_node *node, int64_t fallback = 0)
    {
        if (!node)
            return fallback;
        if (node->format == MPV_FORMAT_INT64)
            return node->u.int64;
        if (node->format == MPV_FORMAT_STRING && node->u.string) {
            bool valid = false;
            const auto value = QByteArray(node->u.string).toLongLong(&valid);
            return valid ? value : fallback;
        }
        return fallback;
    }

    double nodeDouble(const mpv_node *node, double fallback = 0.0)
    {
        if (!node)
            return fallback;
        if (node->format == MPV_FORMAT_DOUBLE)
            return node->u.double_;
        if (node->format == MPV_FORMAT_INT64)
            return static_cast<double>(node->u.int64);
        if (node->format == MPV_FORMAT_STRING && node->u.string)
            return QByteArray(node->u.string).toDouble();
        return fallback;
    }

    bool nodeFlag(const mpv_node *node)
    {
        if (!node)
            return false;
        if (node->format == MPV_FORMAT_FLAG)
            return node->u.flag != 0;
        if (node->format == MPV_FORMAT_STRING && node->u.string)
            return std::strcmp(node->u.string, "yes") == 0 || std::strcmp(node->u.string, "true") == 0;
        return false;
    }

    QString prettyLanguage(QString lang)
    {
        lang = lang.trimmed().toLower();
        if (lang == QStringLiteral("und") || lang.isEmpty())
            return {};

        const QLocale::Language language = QLocale::codeToLanguage(QStringView(lang));
        if (language != QLocale::AnyLanguage)
            return QLocale::languageToString(language);

        const int hyphen = lang.indexOf(QLatin1Char('-'));
        const int underscore = lang.indexOf(QLatin1Char('_'));
        const int regionSeparator = hyphen < 0 ? underscore : (underscore < 0 ? hyphen : qMin(hyphen, underscore));
        if (regionSeparator > 0) {
            const QLocale::Language regionLanguage = QLocale::codeToLanguage(QStringView(lang).left(regionSeparator));
            if (regionLanguage != QLocale::AnyLanguage)
                return QLocale::languageToString(regionLanguage);
        }

        return lang.toUpper();
    }

    QString prettySubtitleCodec(QString codec)
    {
        codec = codec.trimmed().toLower();
        if (codec == QStringLiteral("subrip") || codec == QStringLiteral("srt"))
            return QStringLiteral("SRT");
        if (codec == QStringLiteral("ass") || codec.contains(QStringLiteral("ass")))
            return QStringLiteral("ASS");
        if (codec == QStringLiteral("ssa"))
            return QStringLiteral("SSA");
        if (codec.contains(QStringLiteral("pgs")) || codec.contains(QStringLiteral("hdmv")))
            return QStringLiteral("PGS");
        if (codec.contains(QStringLiteral("dvd")) || codec.contains(QStringLiteral("vobsub")))
            return QStringLiteral("DVD");
        if (codec.contains(QStringLiteral("webvtt")) || codec == QStringLiteral("vtt"))
            return QStringLiteral("VTT");
        if (codec.isEmpty())
            return {};
        return codec.toUpper();
    }

    // The codecs mpv draws as pictures (sub/sd_lavc.c).
    bool isImageSubtitle(const QString& codec)
    {
        static const QStringList codecs { QStringLiteral("hdmv_pgs_subtitle"), QStringLiteral("dvd_subtitle"),
            QStringLiteral("dvb_subtitle"), QStringLiteral("dvb_teletext"), QStringLiteral("xsub"),
            QStringLiteral("arib_caption") };
        return codecs.contains(codec);
    }

    QString cleanTrackTitle(QString title)
    {
        title = title.trimmed();
        while (true) {
            const int open = title.lastIndexOf(QLatin1Char('['));
            const int close = title.endsWith(QLatin1Char(']')) ? title.size() - 1 : -1;
            if (open < 0 || close < 0 || open >= close)
                break;
            title = title.left(open).trimmed();
        }
        return title;
    }

    int trackRoles(const QString& title, const mpv_node *track, bool defaultAudio)
    {
        using Track = SeriesTrackPreference;
        static const QRegularExpression commentary(
            QStringLiteral(
                R"((?<!no )\b(commentary|commentaries|kommentar\w*|audiokommentar\w*|commentaires?|coment[aá]rios?|comment[oi]|комментари\w*)\b)"),
            QRegularExpression::CaseInsensitiveOption | QRegularExpression::UseUnicodePropertiesOption);
        static const QRegularExpression description(
            QStringLiteral(
                R"(\b(ad|audio[ -]?(descriptions?|deskription|descripci[oó]n|descrizione|descriç[aã]o)|hörfilm|h[oö]rfassung|descriptive audio|visually impaired|malvoyants?|non vedenti|тифлокомментарий)\b)"),
            QRegularExpression::CaseInsensitiveOption | QRegularExpression::UseUnicodePropertiesOption);
        static const QRegularExpression hearing(
            QStringLiteral(
                R"(\b(sdh|cc|hearing[ -]impaired|hard of hearing|closed captions?|schwerhörige|malentendants?|sordos|non udenti)\b)"),
            QRegularExpression::CaseInsensitiveOption | QRegularExpression::UseUnicodePropertiesOption);
        const auto marked = [&](const char *flag) { return track && nodeFlag(mapValue(track, flag)); };
        int roles = 0;
        // A default sports feed can be called "English commentary". A source
        // may only have a title to identify a director's commentary.
        const bool labelled
            = !defaultAudio || (!track && title.contains(QLatin1String("director"), Qt::CaseInsensitive));
        if (marked("commentary") || (labelled && commentary.match(title).hasMatch()))
            roles |= Track::Commentary;
        if (marked("visual-impaired") || description.match(title).hasMatch())
            roles |= Track::Description;
        if (marked("hearing-impaired") || hearing.match(title).hasMatch())
            roles |= Track::HearingImpaired;
        return roles;
    }

    void appendTrackPreference(QList<SeriesTrackPreference>& preferences, QString language, const QString& title,
        bool forced, const mpv_node *track = nullptr, bool defaultAudio = false)
    {
        language = PlaybackTrackParser::languageKey(language);
        const QString name = cleanTrackTitle(title).simplified().toCaseFolded();
        const QString key = !language.isEmpty() ? language
            : !name.isEmpty()                   ? QStringLiteral("title:") + name
                                                : QString();
        // A wholly untagged track cannot be safely identified on another file.
        const int occurrence = key.isEmpty()
            ? -1
            : 1 + std::count_if(preferences.cbegin(), preferences.cend(), [&](const auto& preference) {
                  return preference.key == key && preference.forced == forced;
              });
        preferences.append({ key, occurrence, forced, name, trackRoles(title, track, defaultAudio) });
    }

    QString subtitleLabel(
        const QString& language, const QString& title, QString codec, bool forced, bool external, qsizetype number)
    {
        codec = prettySubtitleCodec(std::move(codec));
        QString label = language.isEmpty()
            ? QCoreApplication::translate("PlaybackTrackParser", "Subtitle %1").arg(number)
            : language;
        if (!title.isEmpty() && title.compare(language, Qt::CaseInsensitive) != 0)
            label += QStringLiteral(" (%1)").arg(title);
        if (forced && !title.contains(QStringLiteral("forced"), Qt::CaseInsensitive))
            label = QCoreApplication::translate("PlaybackTrackParser", "%1 (Forced)").arg(label);
        if (external)
            label = QCoreApplication::translate("PlaybackTrackParser", "%1 (External)").arg(label);
        if (!codec.isEmpty())
            label += QStringLiteral(" - %1").arg(codec);
        return label;
    }

    QString audioLabel(
        const QString& language, const QString& title, const QString& codec, int channels, qsizetype number)
    {
        QString label = language.isEmpty() ? QCoreApplication::translate("PlaybackTrackParser", "Audio %1").arg(number)
                                           : language;
        if (!title.isEmpty() && title.compare(language, Qt::CaseInsensitive) != 0)
            label += QStringLiteral(" (%1)").arg(title);

        QStringList tail;
        if (channels > 0) {
            tail.push_back(channels == 1 ? QCoreApplication::translate("PlaybackTrackParser", "Mono")
                    : channels == 2      ? QCoreApplication::translate("PlaybackTrackParser", "Stereo")
                                         : QCoreApplication::translate("PlaybackTrackParser", "%1ch").arg(channels));
        }
        if (!codec.isEmpty())
            tail.push_back(codec.toUpper());
        if (!tail.isEmpty())
            label += QStringLiteral(" - %1").arg(tail.join(QStringLiteral(", ")));
        return label;
    }

    QList<MediaStreamInfo> streamsOf(const QList<MediaStreamInfo>& streams, TrackKind kind)
    {
        const QLatin1String type(kind == TrackKind::Audio ? "Audio" : "Subtitle");
        QList<MediaStreamInfo> result;
        std::copy_if(streams.cbegin(), streams.cend(), std::back_inserter(result),
            [&](const MediaStreamInfo& stream) { return stream.type.compare(type, Qt::CaseInsensitive) == 0; });
        return result;
    }

    // The order of the file, which is the order mpv lists it in. A converted
    // stream's subtitles arrive with the extracted ones last.
    QList<MediaStreamInfo> inFileOrder(QList<MediaStreamInfo> streams)
    {
        streams.removeIf([](const MediaStreamInfo& stream) { return stream.index < 0; });
        std::stable_sort(streams.begin(), streams.end(),
            [](const MediaStreamInfo& left, const MediaStreamInfo& right) { return left.index < right.index; });
        return streams;
    }

    // A provider's title already names the language and format.
    QString sourceLabel(const MediaStreamInfo& stream, TrackKind kind, qsizetype number)
    {
        const QString title = cleanTrackTitle(stream.title);
        if (!title.isEmpty())
            return title;
        const QString language = prettyLanguage(stream.language);
        return kind == TrackKind::Audio
            ? audioLabel(language, {}, stream.codec, stream.channels, number)
            : subtitleLabel(language, {}, stream.codec, stream.isForced, stream.isExternal, number);
    }

    // Which source stream the one track mpv found is. Its own language settles
    // it when a single stream has that, before anything the server says.
    int carriedStream(const SeriesTrackPreference& playing, const QList<MediaStreamInfo>& streams,
        const QList<SeriesTrackPreference>& languages, std::optional<int> delivered)
    {
        const auto tagged
            = [](const SeriesTrackPreference& track) { return track.key.startsWith(QLatin1String("lang:")); };
        const auto same = [&](const SeriesTrackPreference& other) {
            return PlaybackTrackParser::sameLanguage(other.key, playing.key);
        };
        const qsizetype matches = tagged(playing) ? std::count_if(languages.cbegin(), languages.cend(), same) : 0;
        if (matches == 1)
            return streams.at(std::find_if(languages.cbegin(), languages.cend(), same) - languages.cbegin()).index;
        for (qsizetype row = 0; delivered && row < streams.size(); ++row) {
            if (streams.at(row).index == *delivered
                && (!tagged(playing) || !tagged(languages.at(row)) || same(languages.at(row))))
                return *delivered;
        }
        return -1;
    }

    void addSourceAudio(
        ParsedPlaybackTracks& tracks, const QList<MediaStreamInfo>& streams, std::optional<int> delivered)
    {
        // A converted stream has one audio track, untagged more often than not.
        if (tracks.audioIds.size() != 1 || streams.size() < 2)
            return;
        ParsedPlaybackTracks listed;
        for (const MediaStreamInfo& stream : streams) {
            listed.audioLabels.append(sourceLabel(stream, TrackKind::Audio, listed.audioIds.size() + 1));
            listed.audioIds.append(ParsedPlaybackTracks::kNotInStream);
            listed.audioStreams.append(stream.index);
            appendTrackPreference(
                listed.audioPreferences, stream.language, stream.title, false, nullptr, stream.isDefault);
        }
        const int carried
            = carriedStream(tracks.audioPreferences.value(0), streams, listed.audioPreferences, delivered);
        // Nobody says which it is: every row stays selectable and none is ticked.
        const int row = carried < 0 ? -1 : int(listed.audioStreams.indexOf(carried));
        if (row >= 0)
            listed.audioIds[row] = tracks.audioIds.constFirst();
        if (tracks.selectedAudioIndex >= 0)
            tracks.selectedAudioIndex = row;
        tracks.audioLabels = listed.audioLabels;
        tracks.audioIds = listed.audioIds;
        tracks.audioStreams = listed.audioStreams;
        tracks.audioPreferences = listed.audioPreferences;
    }

    void addSourceSubtitles(ParsedPlaybackTracks& tracks, const QList<MediaStreamInfo>& streams,
        std::optional<int> requested, std::optional<int> delivered)
    {
        // Rows that are files know their stream. The rest are in the stream
        // only when the server put them there.
        QList<int> spareRows;
        qsizetype insideRows = 0;
        for (int row = 1; row < tracks.subtitleIds.size(); ++row) {
            spareRows.append(row);
            insideRows += tracks.subtitleFiles.at(row).isEmpty();
        }
        const auto rowOfFile = [&tracks](const MediaStreamInfo& stream) {
            return stream.deliveryUrl.isEmpty()
                ? -1
                : int(tracks.subtitleFiles.indexOf(fileKey(mpvPath(stream.deliveryUrl))));
        };
        // The server names one it does not list: no row can stand for it, but it
        // is there all the same.
        const bool listedStream = std::any_of(
            streams.cbegin(), streams.cend(), [&](const MediaStreamInfo& stream) { return stream.index == delivered; });
        if (delivered.value_or(-1) >= 0 && !listedStream && insideRows == 0)
            tracks.picture.stream = delivered;
        const auto insideStreams = std::count_if(streams.cbegin(), streams.cend(),
            [&](const MediaStreamInfo& stream) { return !stream.isExternal && rowOfFile(stream) < 0; });
        if (insideStreams <= insideRows)
            return;

        tracks.picture.confirmed = delivered.has_value();
        if (!delivered && !requested)
            tracks.picture.stream.reset();
        ParsedPlaybackTracks listed;
        QList<int> oldRows { 0 };
        const auto keep = [&](int row, int stream) {
            spareRows.removeOne(row);
            oldRows.append(row);
            listed.subtitleIds.append(tracks.subtitleIds.at(row));
            listed.subtitleStreams.append(stream);
            listed.subtitleFiles.append(tracks.subtitleFiles.at(row));
        };
        for (const MediaStreamInfo& stream : inFileOrder(streams)) {
            const qsizetype number = listed.subtitleIds.size();
            if (const int file = rowOfFile(stream); file > 0) {
                keep(file, stream.index);
            } else if (stream.isExternal) {
                // A file mpv could not load cannot be shown, by the server either.
                continue;
            } else if (delivered == stream.index && insideRows == 1) {
                keep(int(tracks.subtitleFiles.indexOf(QString(), 1)), stream.index);
            } else {
                oldRows.append(-1);
                listed.subtitleIds.append(ParsedPlaybackTracks::kNotInStream);
                if (delivered.value_or(requested.value_or(-1)) == stream.index)
                    tracks.picture.stream = stream.index;
                listed.subtitleStreams.append(stream.index);
                listed.subtitleFiles.append(QString());
            }
            listed.subtitleLabels.append(sourceLabel(stream, TrackKind::Subtitle, number));
            appendTrackPreference(listed.subtitlePreferences, stream.language, stream.title, stream.isForced);
        }
        // Whatever else mpv found stays selectable.
        for (const int row : QList<int>(spareRows)) {
            keep(row, -1);
            listed.subtitleLabels.append(tracks.subtitleLabels.at(row));
            listed.subtitlePreferences.append(tracks.subtitlePreferences.at(row));
        }
        tracks.selectedSubtitleIndex = int(oldRows.indexOf(tracks.selectedSubtitleIndex));
        tracks.secondarySubtitleIndex = int(oldRows.indexOf(tracks.secondarySubtitleIndex));
        tracks.subtitleLabels = listed.subtitleLabels;
        tracks.subtitleIds = listed.subtitleIds;
        tracks.subtitleStreams = listed.subtitleStreams;
        tracks.subtitleFiles = listed.subtitleFiles;
        tracks.subtitlePreferences = listed.subtitlePreferences;
    }

} // namespace

QString PlaybackTrackParser::languageKey(QString language)
{
    language = language.trimmed().toLower();
    language.replace(QLatin1Char('_'), QLatin1Char('-'));
    language = language.section(QLatin1Char('-'), 0, 0);
    if (language == QLatin1String("nor") || language == QLatin1String("no"))
        return QStringLiteral("lang:no");
    const auto localeLanguage = QLocale::codeToLanguage(language);
    if (localeLanguage != QLocale::AnyLanguage)
        language = QLocale::languageToCode(localeLanguage);
    return language.isEmpty() || language == QLatin1String("und") ? QString() : QStringLiteral("lang:") + language;
}

bool PlaybackTrackParser::sameLanguage(const QString& left, const QString& right)
{
    const auto standard
        = [](const QString& key) { return key == QLatin1String("lang:nb") || key == QLatin1String("lang:nn"); };
    return left == right || (left == QLatin1String("lang:no") && standard(right))
        || (right == QLatin1String("lang:no") && standard(left));
}

ParsedPlaybackTracks PlaybackTrackParser::parseTracks(const mpv_node *node)
{
    ParsedPlaybackTracks result;
    if (!node || node->format != MPV_FORMAT_NODE_ARRAY || !node->u.list)
        return result;

    const mpv_node_list *tracks = node->u.list;
    QList<int> forcedSubtitles;
    for (int i = 0; i < tracks->num; ++i) {
        const mpv_node *track = &tracks->values[i];
        const QString type = nodeString(mapValue(track, "type"));
        const int64_t rawId = nodeInt(mapValue(track, "id"), -1);
        if (rawId < 0 || rawId > std::numeric_limits<int>::max())
            continue;
        const int id = static_cast<int>(rawId);

        if (type == QStringLiteral("video")) {
            result.hasVideo |= !nodeFlag(mapValue(track, "albumart")) && !nodeFlag(mapValue(track, "image"));
        } else if (type == QStringLiteral("sub")) {
            const QString language = prettyLanguage(nodeString(mapValue(track, "lang")));
            const QString title = cleanTrackTitle(nodeString(mapValue(track, "title")));
            const bool forced = nodeFlag(mapValue(track, "forced"));
            const bool external = nodeFlag(mapValue(track, "external"));
            const QString codec = nodeString(mapValue(track, "codec"));

            result.subtitleLabels.push_back(subtitleLabel(language, title, codec, forced, external, id));
            result.subtitleFiles.push_back(external ? nodeString(mapValue(track, "external-filename")) : QString());
            result.subtitleIds.push_back(id);
            appendTrackPreference(result.subtitlePreferences, nodeString(mapValue(track, "lang")),
                nodeString(mapValue(track, "title")), forced, track);
            if (!external) {
                if (nodeFlag(mapValue(track, "default")))
                    result.markedSubtitles.push_back(result.subtitleIds.size() - 1);
                else if (forced)
                    forcedSubtitles.push_back(result.subtitleIds.size() - 1);
            }
            if (nodeFlag(mapValue(track, "selected"))) {
                result.anyImageSubtitle |= isImageSubtitle(codec);
                // Both tracks are selected. Their order in the file is unrelated to their role.
                if (nodeInt(mapValue(track, "main-selection")) == 1) {
                    result.secondarySubtitleIndex = result.subtitleIds.size() - 1;
                } else {
                    result.selectedSubtitleIndex = result.subtitleIds.size() - 1;
                    result.imageSubtitle = isImageSubtitle(codec);
                }
            }
        } else if (type == QStringLiteral("audio")) {
            const QString language = prettyLanguage(nodeString(mapValue(track, "lang")));
            const QString title = cleanTrackTitle(nodeString(mapValue(track, "title")));
            const int channels = static_cast<int>(nodeInt(mapValue(track, "audio-channels"), 0));

            result.audioLabels.push_back(
                audioLabel(language, title, nodeString(mapValue(track, "codec")), channels, id));
            result.audioIds.push_back(id);
            if (result.defaultAudio < 0 && nodeFlag(mapValue(track, "default")))
                result.defaultAudio = result.audioIds.size() - 1;
            if (result.originalAudio < 0 && nodeFlag(mapValue(track, "original")))
                result.originalAudio = result.audioIds.size() - 1;
            appendTrackPreference(result.audioPreferences, nodeString(mapValue(track, "lang")),
                nodeString(mapValue(track, "title")), false, track, nodeFlag(mapValue(track, "default")));
            if (nodeFlag(mapValue(track, "selected"))) {
                result.selectedAudioIndex = result.audioIds.size() - 1;
                // mpv exposes its decoded tags, including its album fallback.
                if (const auto *gain = mapValue(track, "replaygain-track-gain")) {
                    result.replayGain.trackGainDb = nodeDouble(gain);
                    result.replayGain.trackPeak = nodeDouble(mapValue(track, "replaygain-track-peak"));
                    result.replayGain.albumGainDb = nodeDouble(mapValue(track, "replaygain-album-gain"));
                    result.replayGain.albumPeak = nodeDouble(mapValue(track, "replaygain-album-peak"));
                }
            }
        }
    }
    result.markedSubtitles += forcedSubtitles;

    return result;
}

void PlaybackTrackParser::addSourceStreams(ParsedPlaybackTracks& tracks, const PlaybackSession& session)
{
    const QList<MediaStreamInfo> audio = streamsOf(session.mediaStreams, TrackKind::Audio);
    const QList<MediaStreamInfo> subtitles = streamsOf(session.mediaStreams, TrackKind::Subtitle);
    // mpv lists what the stream holds in the source's order. Subtitle files
    // are told apart by their address: one that failed to load leaves no gap.
    tracks.audioStreams.clear();
    for (qsizetype row = 0; row < tracks.audioIds.size(); ++row)
        tracks.audioStreams.append(row < audio.size() ? audio.at(row).index : -1);
    tracks.subtitleStreams = { -1 };
    auto inside = subtitles.cbegin();
    for (qsizetype row = 1; row < tracks.subtitleIds.size(); ++row) {
        QString& file = tracks.subtitleFiles[row];
        if (!file.isEmpty())
            file = fileKey(file);
        const auto stream = file.isEmpty()
            ? std::find_if(inside, subtitles.cend(), [](const MediaStreamInfo& other) { return !other.isExternal; })
            : std::find_if(subtitles.cbegin(), subtitles.cend(), [&file](const MediaStreamInfo& other) {
                  return !other.deliveryUrl.isEmpty() && fileKey(mpvPath(other.deliveryUrl)) == file;
              });
        tracks.subtitleStreams.append(stream == subtitles.cend() ? -1 : stream->index);
        if (file.isEmpty())
            inside = stream == subtitles.cend() ? stream : std::next(stream);
    }
    // Before it opens a file, mpv lists no tracks at all.
    if (!session.converted() || !tracks.any())
        return;
    addSourceAudio(tracks, inFileOrder(audio), session.deliveredStreams.audio);
    addSourceSubtitles(tracks, subtitles, session.requestedStreams.subtitle, session.deliveredStreams.subtitle);
    // Only the source knows what it marked: a converted stream has lost that.
    tracks.markedSubtitles.clear();
    for (const bool byDefault : { true, false }) {
        for (const MediaStreamInfo& stream : subtitles) {
            const int row = int(tracks.subtitleStreams.indexOf(stream.index));
            if (row > 0 && stream.isDefault == byDefault && (byDefault || stream.isForced))
                tracks.markedSubtitles.append(row);
        }
    }
}

int ParsedPlaybackTracks::automaticAudio(const SubtitlePreferences& preferences) const
{
    const auto language = preferences.audioMode == QLatin1String("Smart")
        ? PlaybackTrackParser::languageKey(preferences.audioLanguage)
        : QString();
    const auto ordinary
        = [&](int row) { return row >= 0 && row < audioPreferences.size() && !audioPreferences.at(row).roles; };
    int first = -1;
    int preferred = -1;
    bool specialInLanguage = false;
    for (int row = 0; row < audioPreferences.size(); ++row) {
        const auto& track = audioPreferences.at(row);
        const bool matches = !language.isEmpty() && PlaybackTrackParser::sameLanguage(language, track.key);
        if (!ordinary(row)) {
            specialInLanguage |= matches;
            continue;
        }
        if (first < 0)
            first = row;
        if (matches
            && (preferred < 0 || (track.key == language && audioPreferences.at(preferred).key != language)
                || (row == defaultAudio && track.key == audioPreferences.at(preferred).key)))
            preferred = row;
    }
    if (preferred >= 0)
        return preferred;
    if (specialInLanguage && ordinary(originalAudio))
        return originalAudio;
    if (ordinary(defaultAudio))
        return defaultAudio;
    return ordinary(originalAudio) ? originalAudio : first;
}

std::optional<int> PlaybackTrackParser::automaticAudioStream(
    const QList<MediaStreamInfo>& streams, const SubtitlePreferences& preferences, std::optional<int> delivered)
{
    const auto audio = inFileOrder(streamsOf(streams, TrackKind::Audio));
    if (audio.size() < 2)
        return std::nullopt;
    ParsedPlaybackTracks tracks;
    for (const auto& stream : audio) {
        if (stream.isDefault && tracks.defaultAudio < 0)
            tracks.defaultAudio = tracks.audioPreferences.size();
        appendTrackPreference(tracks.audioPreferences, stream.language, stream.title, false, nullptr, stream.isDefault);
    }
    const int row = tracks.automaticAudio(preferences);
    if (row < 0)
        return std::nullopt;
    if (preferences.audioMode != QLatin1String("Smart") || preferences.audioLanguage.isEmpty()) {
        if (!delivered && row == std::max(0, tracks.defaultAudio))
            return std::nullopt;
        for (int i = 0; i < audio.size(); ++i)
            if (audio.at(i).index == delivered && !tracks.audioPreferences.at(i).roles)
                return std::nullopt;
    }
    return audio.at(row).index;
}

QString PlaybackTrackParser::heardLanguage(const QList<MediaStreamInfo>& streams,
    const SubtitlePreferences& preferences, const std::optional<SeriesTrackPreference>& remembered)
{
    const auto audio = inFileOrder(streamsOf(streams, TrackKind::Audio));
    if (audio.isEmpty())
        return {};
    auto index = remembered ? streamFor(audio, TrackKind::Audio, *remembered) : std::nullopt;
    if (!index)
        index = automaticAudioStream(audio, preferences, std::nullopt);
    // Without a wish of Spool's own the marked track plays, or else the first.
    auto track = std::find_if(audio.cbegin(), audio.cend(),
        [&index](const MediaStreamInfo& stream) { return index ? stream.index == *index : stream.isDefault; });
    return languageKey((track == audio.cend() ? audio.cbegin() : track)->language);
}

int PlaybackTrackParser::match(const QList<SeriesTrackPreference>& tracks, const SeriesTrackPreference& wanted)
{
    if (wanted.occurrence <= 0)
        return wanted.occurrence == 0 ? int(tracks.indexOf(wanted)) : -1;
    int best = -1;
    int bestScore = -1;
    for (int row = 0; row < tracks.size(); ++row) {
        const auto& track = tracks.at(row);
        if (track.occurrence <= 0 || !sameLanguage(track.key, wanted.key) || track.forced != wanted.forced
            || (track.roles & ~wanted.roles))
            continue;
        if (track == wanted)
            return row;
        const bool title = !wanted.title.isEmpty() && track.title == wanted.title;
        const int score = 8 * (track.key == wanted.key) + 4 * (track.roles == wanted.roles) + 2 * title
            + (track.occurrence == wanted.occurrence);
        if (score > bestScore) {
            bestScore = score;
            best = row;
        }
    }
    return best;
}

std::optional<int> PlaybackTrackParser::streamFor(
    const QList<MediaStreamInfo>& streams, TrackKind kind, const SeriesTrackPreference& preference)
{
    if (kind == TrackKind::Subtitle && preference.occurrence == 0)
        return -1;
    const QList<MediaStreamInfo> ordered = inFileOrder(streamsOf(streams, kind));
    QList<SeriesTrackPreference> preferences;
    for (const MediaStreamInfo& stream : ordered)
        appendTrackPreference(preferences, stream.language, stream.title,
            kind == TrackKind::Subtitle && stream.isForced, nullptr, kind == TrackKind::Audio && stream.isDefault);
    const int place = match(preferences, preference);
    return place < 0 ? std::nullopt : std::optional(ordered.at(place).index);
}

QVariantList PlaybackTrackParser::parseChapters(const mpv_node *node)
{
    QVariantList chapters;
    if (!node || node->format != MPV_FORMAT_NODE_ARRAY || !node->u.list)
        return chapters;

    const mpv_node_list *list = node->u.list;
    for (int i = 0; i < list->num; ++i) {
        const mpv_node *chapter = &list->values[i];
        QString title = nodeString(mapValue(chapter, "title"));
        if (title.isEmpty())
            title = QCoreApplication::translate("PlaybackTrackParser", "Chapter %1").arg(i + 1);

        QVariantMap entry;
        entry.insert(QStringLiteral("title"), title);
        entry.insert(QStringLiteral("start"), nodeDouble(mapValue(chapter, "time"), 0.0));
        chapters.push_back(entry);
    }
    return chapters;
}

} // namespace Spool
