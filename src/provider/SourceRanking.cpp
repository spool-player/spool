#include "SourceRanking.h"

#include "../common/ByteSize.h"
#include "../player/PlaybackTrackParser.h"
#include "StreamQualityControl.h"

#include <QCoreApplication>
#include <QHash>
#include <QRegularExpression>
#include <QSet>
#include <algorithm>
#include <cmath>
#include <tuple>

namespace Spool::SourceRanking {

namespace {
    constexpr qint64 kTicksPerSecond = 10'000'000;
    // A switch or resume lands no later than this before a copy's end.
    constexpr qint64 kEndMarginTicks = 30 * kTicksPerSecond;

    QString codecName(const QString& codec)
    {
        if (codec == QStringLiteral("hevc"))
            return QStringLiteral("HEVC");
        if (codec == QStringLiteral("h264"))
            return QStringLiteral("H.264");
        if (codec == QStringLiteral("mpeg2video"))
            return QStringLiteral("MPEG-2");
        return codec.toUpper();
    }

    // Worse problems sort later among the sources that probably won't play.
    int severity(const SourceCandidate& candidate)
    {
        if (candidate.lookupOnly)
            return 5;
        if (!candidate.reachable)
            return 4;
        if (!candidate.decodable)
            return 3;
        if (candidate.onDevice)
            return 0;
        if (candidate.buffering)
            return 2;
        if (candidate.linkBitrate > 0 && candidate.bitrate > candidate.linkBitrate)
            return 1;
        return 0;
    }
} // namespace

QString normalizedCodec(const QString& codec)
{
    const QString value = codec.trimmed().toLower();
    if (value == QStringLiteral("h265") || value == QStringLiteral("hvc1") || value == QStringLiteral("hev1")
        || value == QStringLiteral("x265"))
        return QStringLiteral("hevc");
    if (value == QStringLiteral("avc") || value == QStringLiteral("avc1") || value == QStringLiteral("x264"))
        return QStringLiteral("h264");
    if (value == QStringLiteral("av01"))
        return QStringLiteral("av1");
    if (value == QStringLiteral("mpeg2"))
        return QStringLiteral("mpeg2video");
    return value;
}

bool decodable(const QString& codec, const QStringList& codecs, bool restrict)
{
    const QString wanted = normalizedCodec(codec);
    if (!restrict || wanted.isEmpty())
        return true;
    return std::any_of(
        codecs.cbegin(), codecs.cend(), [&](const QString& known) { return normalizedCodec(known) == wanted; });
}

void applyDetails(SourceCandidate& candidate, const MovieItem& details, int index)
{
    candidate.detailsKnown = true;
    candidate.lookupOnly = !details.playable;
    candidate.runtimeTicks = std::max<qint64>(0, details.runtimeTicks);
    if (details.mediaSources.isEmpty())
        return;
    const MediaSourceInfo& source = details.mediaSources.at(index);
    for (const MediaStreamInfo& stream : source.streams) {
        if (stream.type.compare(QStringLiteral("Video"), Qt::CaseInsensitive) != 0)
            continue;
        // A 3840×1600 scope picture is still 4K.
        candidate.height = std::max(stream.height, stream.width * 9 / 16);
        candidate.hdr = hdrFormatLabel(stream);
        candidate.videoCodec = normalizedCodec(stream.codec);
        break;
    }
    candidate.sizeBytes = std::max<qint64>(0, source.size);
    candidate.bitrate = std::max(0, source.bitRate);
    const qint64 runtime = source.runtimeTicks > 0 ? source.runtimeTicks : details.runtimeTicks;
    candidate.runtimeTicks = std::max<qint64>(0, runtime);
    if (candidate.bitrate <= 0 && candidate.sizeBytes > 0 && runtime >= kTicksPerSecond)
        candidate.bitrate = candidate.sizeBytes * 8 / (runtime / kTicksPerSecond);
}

namespace {
    // Cropping and encoder alignment can take some pixels off either edge.
    int pictureSize(int height)
    {
        for (const int size : { 2160, 1440, 1080, 720 })
            if (height >= size * 95 / 100)
                return size;
        return height > 0 ? 480 : 0;
    }

    struct Languages {
        QSet<QString> named;
        bool complete = false; // There is sound, and every track names its language.
    };

    Languages languages(const MediaSourceInfo& source)
    {
        Languages result;
        bool unnamed = false;
        for (const auto& stream : source.streams) {
            if (stream.type.compare(QStringLiteral("Audio"), Qt::CaseInsensitive) != 0)
                continue;
            const auto language = PlaybackTrackParser::languageKey(stream.language);
            if (language.isEmpty())
                unnamed = true;
            else
                result.named.insert(language);
        }
        result.complete = !unnamed && !result.named.isEmpty();
        return result;
    }

    // Lower case, whole words, one space around each.
    QString words(const QString& text)
    {
        static const QRegularExpression separators(
            QStringLiteral(R"([^\p{L}\p{N}]+)"), QRegularExpression::UseUnicodePropertiesOption);
        return QLatin1Char(' ') + text.toLower().replace(separators, QStringLiteral(" ")).trimmed() + QLatin1Char(' ');
    }

    // What sets a file apart as 3D, a commentary or an edition of its own. The
    // film's title is not such a mark, whatever words it is made of.
    QSet<QString> marks(const MovieItem& item, const MediaSourceInfo& source)
    {
        static const QRegularExpression mark(QStringLiteral(
            "(?<= )(?:3d|(?:h|f|half|full) ?sbs|(?:h|half|full) ou|side by side|top and bottom|commentary|director ?s"
            "|extended|unrated|theatrical|uncut|alternate cut|special edition|final cut|black and (?:white|chrome))(?= "
            ")"));
        QStringList texts { source.name, source.path, source.videoType };
        for (const auto& stream : source.streams)
            if (stream.type == "Video" || (stream.type == "Audio" && stream.isDefault))
                texts << stream.title << stream.displayTitle;
        QSet<QString> result;
        for (const QString& raw : std::as_const(texts)) {
            QString text = words(raw);
            for (const QString& title : { words(item.title), words(item.seriesName) })
                while (title.size() > 2 && text.contains(title))
                    text.replace(title, QStringLiteral(" "));
            for (auto match = mark.globalMatch(text); match.hasNext();)
                result.insert(match.next().captured().remove(QLatin1Char(' ')));
        }
        return result;
    }

    // An unknown fact is neither a reason to leave a file nor a promise that
    // another one plays.
    enum class Fit { Plays, Unknown, Converts };

    Fit fit(const SourceCandidate& facts, const MediaSourceInfo& file, const Limits& limits)
    {
        int lines = 0;
        for (const auto& stream : file.streams) {
            if (stream.type.compare(QStringLiteral("Video"), Qt::CaseInsensitive) == 0) {
                lines = stream.height;
                break;
            }
        }
        if (!decodable(facts.videoCodec, limits.codecs, limits.restrictCodecs)
            || (limits.bitrate > 0 && facts.bitrate > limits.bitrate)
            || (limits.maxHeight > 0 && lines > limits.maxHeight))
            return Fit::Converts;
        const bool known = (!limits.restrictCodecs || !facts.videoCodec.isEmpty())
            && (limits.bitrate <= 0 || facts.bitrate > 0) && (limits.maxHeight <= 0 || lines > 0);
        return known ? Fit::Plays : Fit::Unknown;
    }
}

QString edition(const MovieItem& item, int index)
{
    SourceCandidate file;
    applyDetails(file, item, index);
    const auto& name = item.mediaSources.at(index).name;
    qsizetype prefix = name.size();
    for (const auto& other : item.mediaSources) {
        qsizetype n = 0;
        while (n < prefix && n < other.name.size() && other.name[n] == name[n])
            ++n;
        prefix = n;
    }
    return QString::number(pictureSize(file.height)) + (file.hdr.isEmpty() ? "/sdr/" : "/hdr/")
        + name.mid(prefix).trimmed().toCaseFolded();
}

int matchingEdition(const MovieItem& item, const QString& saved)
{
    if (saved.isEmpty())
        return -1;
    int match = -1;
    for (int i = 0; i < item.mediaSources.size(); ++i) {
        const auto candidate = edition(item, i);
        if (candidate == saved)
            return i;
        if (match < 0 && candidate.section('/', 0, 1) == saved.section('/', 0, 1))
            match = i;
    }
    return match;
}

QList<int> versions(const MovieItem& item, const Limits& limits, int picked)
{
    if (item.mediaSources.isEmpty())
        return {};
    const int base = std::max(0, picked);
    const auto& first = item.mediaSources.at(base);
    const auto audio = languages(first);
    const auto heard = PlaybackTrackParser::heardLanguage(first.streams, limits.tracks, limits.audio);
    const auto edition = marks(item, first);
    SourceCandidate cut;
    applyDetails(cut, item, base);
    const int size = pictureSize(cut.height);
    const bool leave = picked < 0 && fit(cut, first, limits) == Fit::Converts;
    // Converting the first file keeps up to this much of its picture, so a smaller file is no gain.
    const int least = std::min({ size, 1080, limits.maxHeight > 0 ? pictureSize(limits.maxHeight) : size });

    // Files to take instead of the first, the first, then those that are only
    // better than nothing once it is refused.
    using Key = std::tuple<int, bool, bool, int, bool>;
    QHash<int, Key> keys { { base, Key { 1, false, false, 0, false } } };
    QList<int> order { base };
    for (int i = 0; i < item.mediaSources.size(); ++i) {
        const auto& source = item.mediaSources.at(i);
        SourceCandidate file;
        applyDetails(file, item, i);
        const auto spoken = languages(source);
        const bool allNamed = spoken.named.contains(audio.named);
        if (i == base || !sameRuntime(cut.runtimeTicks, file.runtimeTicks) || marks(item, source) != edition
            || (!allNamed && spoken.complete))
            continue;
        const bool plays = fit(file, source, limits) == Fit::Plays;
        const bool sameSound = !heard.isEmpty() && audio.complete && allNamed
            && PlaybackTrackParser::heardLanguage(source.streams, limits.tracks, limits.audio) == heard;
        const int picture = pictureSize(file.height);
        // Whether this device can show a bigger picture than the first file's is not known.
        const bool instead = leave && plays && sameSound && picture > 0 && picture >= least && picture <= size;
        keys.insert(i, Key { instead ? 0 : 2, !plays, !sameSound, -picture, file.hdr.isEmpty() });
        order.append(i);
    }
    std::sort(order.begin(), order.end(),
        [&](int a, int b) { return std::pair(keys.value(a), a) < std::pair(keys.value(b), b); });
    return order;
}

QString qualityLabel(const SourceCandidate& candidate)
{
    QStringList parts;
    if (candidate.height > 0)
        parts.append(StreamQualityControl::describeResolution(candidate.height));
    if (!candidate.hdr.isEmpty())
        parts.append(candidate.hdr);
    if (!candidate.videoCodec.isEmpty())
        parts.append(codecName(candidate.videoCodec));
    if (candidate.sizeBytes > 0)
        parts.append(byteSizeLabel(candidate.sizeBytes));
    else if (candidate.bitrate > 0)
        parts.append(StreamQualityControl::formatBitrate(candidate.bitrate));
    return parts.join(QStringLiteral(" · "));
}

QString problem(const SourceCandidate& candidate)
{
    switch (severity(candidate)) {
    case 5:
        return QCoreApplication::translate("SourceRanking", "Nothing to play from here");
    case 4:
        return QStringLiteral("Offline");
    case 3:
        return QCoreApplication::translate("SourceRanking", "This device can’t play %1")
            .arg(codecName(candidate.videoCodec));
    case 2:
        return QCoreApplication::translate("SourceRanking", "Buffered a lot just now");
    case 1:
        return QCoreApplication::translate("SourceRanking", "May buffer: %1, link ~%2")
            .arg(StreamQualityControl::formatBitrate(candidate.bitrate),
                StreamQualityControl::formatBitrate(candidate.linkBitrate));
    default:
        return {};
    }
}

std::vector<RankedSource> rank(std::vector<SourceCandidate> candidates)
{
    std::stable_sort(candidates.begin(), candidates.end(), [](const SourceCandidate& a, const SourceCandidate& b) {
        // A download first: it cannot buffer. Then known quality beats
        // unknown; then resolution, HDR and bitrate.
        const auto key = [](const SourceCandidate& c) {
            const bool known = c.height > 0 || c.bitrate > 0;
            return std::make_tuple(severity(c), !c.onDevice, !known, -c.height, c.hdr.isEmpty(), -c.bitrate, c.order);
        };
        return key(a) < key(b);
    });
    // Copies of different lengths are different cuts; the length tells them apart.
    const bool lengthsDiffer = std::any_of(candidates.begin(), candidates.end(), [&](const SourceCandidate& a) {
        return std::any_of(candidates.begin(), candidates.end(),
            [&](const SourceCandidate& b) { return !sameRuntime(a.runtimeTicks, b.runtimeTicks); });
    });
    std::vector<RankedSource> ranked;
    ranked.reserve(candidates.size());
    for (SourceCandidate& candidate : candidates) {
        RankedSource entry { std::move(candidate), {}, {} };
        entry.quality = qualityLabel(entry.candidate);
        if (lengthsDiffer && entry.candidate.runtimeTicks > 0) {
            const QString length = runtimeLabel(entry.candidate.runtimeTicks);
            entry.quality = entry.quality.isEmpty() ? length : entry.quality + QStringLiteral(" · ") + length;
        }
        entry.problem = problem(entry.candidate);
        ranked.push_back(std::move(entry));
    }
    return ranked;
}

bool sameRuntime(qint64 a, qint64 b)
{
    if (a <= 0 || b <= 0)
        return true;
    return std::llabs(a - b) * 50 <= std::max(a, b);
}

qint64 mapPosition(qint64 positionTicks, qint64 fromRuntimeTicks, qint64 toRuntimeTicks)
{
    qint64 position = std::max<qint64>(0, positionTicks);
    if (!sameRuntime(fromRuntimeTicks, toRuntimeTicks))
        position = qint64(double(position) * double(toRuntimeTicks) / double(fromRuntimeTicks));
    if (toRuntimeTicks > 0)
        position = std::min(position, std::max<qint64>(0, toRuntimeTicks - kEndMarginTicks));
    return position;
}

std::optional<size_t> betterCopy(const std::vector<RankedSource>& ranked, const QString& currentId)
{
    const auto current = std::find_if(
        ranked.begin(), ranked.end(), [&](const RankedSource& source) { return source.candidate.itemId == currentId; });
    const qint64 runtime = current != ranked.end() ? current->candidate.runtimeTicks : 0;
    // Only a copy ranked above the playing one is better. An unprompted jump
    // into another cut would land in the wrong scene.
    for (auto source = ranked.begin(); source != current; ++source) {
        if (source->problem.isEmpty() && sameRuntime(runtime, source->candidate.runtimeTicks))
            return size_t(source - ranked.begin());
    }
    return std::nullopt;
}

} // namespace Spool::SourceRanking
