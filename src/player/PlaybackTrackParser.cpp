#include "PlaybackTrackParser.h"

extern "C" {
#include <mpv/client.h>
}

#include <QByteArray>
#include <QLocale>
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

    void appendTrackPreference(
        QList<SeriesTrackPreference>& preferences, QString language, const QString& title, bool forced)
    {
        language = language.trimmed().toLower();
        language.replace(QLatin1Char('_'), QLatin1Char('-'));
        language = language.section(QLatin1Char('-'), 0, 0);
        const auto localeLanguage = QLocale::codeToLanguage(language);
        if (localeLanguage != QLocale::AnyLanguage)
            language = QLocale::languageToCode(localeLanguage);
        if (language == QLatin1String("und"))
            language.clear();
        const QString key = !language.isEmpty() ? QStringLiteral("lang:") + language
            : !title.isEmpty()                  ? QStringLiteral("title:") + title.toCaseFolded()
                                                : QString();
        // A wholly untagged track cannot be safely identified on another file.
        const int occurrence = key.isEmpty()
            ? -1
            : 1 + std::count_if(preferences.cbegin(), preferences.cend(), [&](const auto& preference) {
                  return preference.key == key && preference.forced == forced;
              });
        preferences.append({ key, occurrence, forced });
    }

    QString subtitleLabel(
        const QString& language, const QString& title, QString codec, bool forced, bool external, qsizetype number)
    {
        codec = prettySubtitleCodec(std::move(codec));
        QString label = language.isEmpty() ? QStringLiteral("Subtitle %1").arg(number) : language;
        if (!title.isEmpty() && title.compare(language, Qt::CaseInsensitive) != 0)
            label += QStringLiteral(" (%1)").arg(title);
        if (forced && !title.contains(QStringLiteral("forced"), Qt::CaseInsensitive))
            label += QStringLiteral(" (Forced)");
        if (external)
            label += QStringLiteral(" (External)");
        if (!codec.isEmpty())
            label += QStringLiteral(" - %1").arg(codec);
        return label;
    }

    QString audioLabel(
        const QString& language, const QString& title, const QString& codec, int channels, qsizetype number)
    {
        QString label = language.isEmpty() ? QStringLiteral("Audio %1").arg(number) : language;
        if (!title.isEmpty() && title.compare(language, Qt::CaseInsensitive) != 0)
            label += QStringLiteral(" (%1)").arg(title);

        QStringList tail;
        if (channels > 0) {
            tail.push_back(channels == 1 ? QStringLiteral("Mono")
                    : channels == 2      ? QStringLiteral("Stereo")
                                         : QStringLiteral("%1ch").arg(channels));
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

    void addSourceAudio(ParsedPlaybackTracks& tracks, const QList<MediaStreamInfo>& streams, std::optional<int> asked)
    {
        // A converted stream has one audio track, untagged more often than not.
        if (tracks.audioIds.size() != 1 || streams.size() < 2)
            return;
        ParsedPlaybackTracks listed;
        qsizetype fallback = 0;
        for (const MediaStreamInfo& stream : streams) {
            const qsizetype row = listed.audioIds.size();
            if (stream.isDefault && !streams.at(fallback).isDefault)
                fallback = row;
            listed.audioLabels.append(sourceLabel(stream, TrackKind::Audio, row + 1));
            listed.audioIds.append(ParsedPlaybackTracks::kNotInStream);
            listed.audioStreams.append(stream.index);
            appendTrackPreference(listed.audioPreferences, stream.language, {}, false);
        }
        qsizetype carried = asked ? listed.audioStreams.indexOf(*asked) : -1;
        if (carried < 0) {
            // Its language settles it when only one source track has that.
            const SeriesTrackPreference playing = tracks.audioPreferences.value(0);
            const auto sameLanguage = [&](const SeriesTrackPreference& other) { return other.key == playing.key; };
            if (playing.occurrence > 0
                && std::count_if(listed.audioPreferences.cbegin(), listed.audioPreferences.cend(), sameLanguage) == 1)
                carried = listed.audioPreferences.indexOf(playing);
        }
        tracks.audioAssumed = carried < 0;
        if (carried < 0)
            carried = fallback;
        listed.audioIds[carried] = tracks.audioIds.constFirst();
        tracks.audioLabels = listed.audioLabels;
        tracks.audioIds = listed.audioIds;
        tracks.audioStreams = listed.audioStreams;
        tracks.audioPreferences = listed.audioPreferences;
        if (tracks.selectedAudioIndex >= 0)
            tracks.selectedAudioIndex = int(carried);
    }

    void addSourceSubtitles(
        ParsedPlaybackTracks& tracks, const QList<MediaStreamInfo>& streams, std::optional<int> asked)
    {
        // Subtitle files are added beside the stream in the order they are
        // listed. The others are in it only when the server put them there.
        QList<int> insideRows;
        QList<int> besideRows;
        for (int row = 1; row < tracks.subtitleIds.size(); ++row)
            (tracks.subtitleExternal.value(row) ? besideRows : insideRows).append(row);
        const auto insideStreams = std::count_if(
            streams.cbegin(), streams.cend(), [](const MediaStreamInfo& stream) { return !stream.isExternal; });
        if (insideStreams <= insideRows.size() || tracks.subtitleIds.size() > streams.size())
            return;

        ParsedPlaybackTracks listed;
        QList<int> oldRows { 0 };
        const auto keep = [&](int row, int stream) {
            oldRows.append(row);
            listed.subtitleIds.append(tracks.subtitleIds.at(row));
            listed.subtitleStreams.append(stream);
            listed.subtitleExternal.append(tracks.subtitleExternal.at(row));
        };
        for (const MediaStreamInfo& stream : inFileOrder(streams)) {
            const qsizetype number = listed.subtitleIds.size();
            if (stream.isExternal) {
                qsizetype place = 0;
                for (const MediaStreamInfo& other : streams) {
                    if (other.index == stream.index)
                        break;
                    place += other.isExternal;
                }
                // One mpv has not loaded cannot be shown, by the server either.
                if (place >= besideRows.size())
                    continue;
                keep(besideRows.at(place), stream.index);
                besideRows[place] = 0;
            } else if (asked == stream.index && insideRows.size() == 1) {
                keep(insideRows.takeFirst(), stream.index);
            } else {
                oldRows.append(-1);
                listed.subtitleIds.append(
                    asked == stream.index ? ParsedPlaybackTracks::kInPicture : ParsedPlaybackTracks::kNotInStream);
                listed.subtitleStreams.append(stream.index);
                listed.subtitleExternal.append(false);
            }
            listed.subtitleLabels.append(sourceLabel(stream, TrackKind::Subtitle, number));
            appendTrackPreference(listed.subtitlePreferences, stream.language, {}, stream.isForced);
        }
        // Whatever else mpv found stays selectable.
        for (const int row : insideRows + besideRows) {
            if (row <= 0)
                continue;
            keep(row, -1);
            listed.subtitleLabels.append(tracks.subtitleLabels.at(row));
            listed.subtitlePreferences.append(tracks.subtitlePreferences.at(row));
        }
        listed.selectedSubtitleIndex = int(tracks.selectedSubtitleIndex > 0
                ? oldRows.indexOf(tracks.selectedSubtitleIndex)
                : std::max<qsizetype>(0, listed.subtitleIds.indexOf(ParsedPlaybackTracks::kInPicture)));
        tracks.secondarySubtitleIndex = int(oldRows.indexOf(tracks.secondarySubtitleIndex));
        tracks.selectedSubtitleIndex = listed.selectedSubtitleIndex;
        tracks.subtitleLabels = listed.subtitleLabels;
        tracks.subtitleIds = listed.subtitleIds;
        tracks.subtitleStreams = listed.subtitleStreams;
        tracks.subtitleExternal = listed.subtitleExternal;
        tracks.subtitlePreferences = listed.subtitlePreferences;
        tracks.subtitleRequested = asked.has_value();
    }

} // namespace

ParsedPlaybackTracks PlaybackTrackParser::parseTracks(const mpv_node *node)
{
    ParsedPlaybackTracks result;
    if (!node || node->format != MPV_FORMAT_NODE_ARRAY || !node->u.list)
        return result;

    const mpv_node_list *tracks = node->u.list;
    for (int i = 0; i < tracks->num; ++i) {
        const mpv_node *track = &tracks->values[i];
        const QString type = nodeString(mapValue(track, "type"));
        const int64_t rawId = nodeInt(mapValue(track, "id"), -1);
        if (rawId < 0 || rawId > std::numeric_limits<int>::max())
            continue;
        const int id = static_cast<int>(rawId);

        if (type == QStringLiteral("sub")) {
            const QString language = prettyLanguage(nodeString(mapValue(track, "lang")));
            const QString title = cleanTrackTitle(nodeString(mapValue(track, "title")));
            const bool forced = nodeFlag(mapValue(track, "forced"));
            const bool external = nodeFlag(mapValue(track, "external"));

            result.subtitleLabels.push_back(
                subtitleLabel(language, title, nodeString(mapValue(track, "codec")), forced, external, id));
            result.subtitleExternal.push_back(external);
            result.subtitleIds.push_back(id);
            appendTrackPreference(result.subtitlePreferences, nodeString(mapValue(track, "lang")), title, forced);
            if (nodeFlag(mapValue(track, "selected"))) {
                // Both tracks are selected. Their order in the file is unrelated to their role.
                if (nodeInt(mapValue(track, "main-selection")) == 1)
                    result.secondarySubtitleIndex = result.subtitleIds.size() - 1;
                else
                    result.selectedSubtitleIndex = result.subtitleIds.size() - 1;
            }
        } else if (type == QStringLiteral("audio")) {
            const QString language = prettyLanguage(nodeString(mapValue(track, "lang")));
            const QString title = cleanTrackTitle(nodeString(mapValue(track, "title")));
            const int channels = static_cast<int>(nodeInt(mapValue(track, "audio-channels"), 0));

            result.audioLabels.push_back(
                audioLabel(language, title, nodeString(mapValue(track, "codec")), channels, id));
            result.audioIds.push_back(id);
            appendTrackPreference(result.audioPreferences, nodeString(mapValue(track, "lang")), title, false);
            if (nodeFlag(mapValue(track, "selected")))
                result.selectedAudioIndex = result.audioIds.size() - 1;
        }
    }

    return result;
}

void PlaybackTrackParser::addSourceStreams(ParsedPlaybackTracks& tracks, const PlaybackSession& session)
{
    const QList<MediaStreamInfo> audio = streamsOf(session.mediaStreams, TrackKind::Audio);
    const QList<MediaStreamInfo> subtitles = streamsOf(session.mediaStreams, TrackKind::Subtitle);
    const auto streamAt = [](const QList<MediaStreamInfo>& streams, qsizetype place) {
        return place < streams.size() ? streams.at(place).index : -1;
    };
    // mpv lists what a stream holds in the source's order.
    tracks.audioStreams.clear();
    for (qsizetype row = 0; row < tracks.audioIds.size(); ++row)
        tracks.audioStreams.append(streamAt(audio, row));
    tracks.subtitleStreams = { -1 };
    for (qsizetype row = 1; row < tracks.subtitleIds.size(); ++row)
        tracks.subtitleStreams.append(streamAt(subtitles, row - 1));
    if (!session.converted())
        return;
    addSourceAudio(tracks, inFileOrder(audio), session.requestedStreams.audio);
    addSourceSubtitles(tracks, subtitles, session.requestedStreams.subtitle);
}

std::optional<int> PlaybackTrackParser::streamFor(
    const QList<MediaStreamInfo>& streams, TrackKind kind, const SeriesTrackPreference& preference)
{
    if (kind == TrackKind::Subtitle && preference.occurrence == 0)
        return -1;
    const QList<MediaStreamInfo> ordered = inFileOrder(streamsOf(streams, kind));
    QList<SeriesTrackPreference> preferences;
    for (const MediaStreamInfo& stream : ordered)
        appendTrackPreference(preferences, stream.language, {}, kind == TrackKind::Subtitle && stream.isForced);
    const qsizetype place = preferences.indexOf(preference);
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
            title = QStringLiteral("Chapter %1").arg(i + 1);

        QVariantMap entry;
        entry.insert(QStringLiteral("title"), title);
        entry.insert(QStringLiteral("start"), nodeDouble(mapValue(chapter, "time"), 0.0));
        chapters.push_back(entry);
    }
    return chapters;
}

} // namespace Spool
