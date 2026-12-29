#include "SourceRanking.h"

#include "../common/ByteSize.h"
#include "StreamQualityControl.h"

#include <QCoreApplication>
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

QString edition(const MovieItem& item, int index)
{
    SourceCandidate file;
    applyDetails(file, item, index);
    return QString::number(file.height) + (file.hdr.isEmpty() ? QStringLiteral("/sdr/") : QStringLiteral("/hdr/"))
        + item.mediaSources.at(index).name;
}

QList<int> versions(const MovieItem& item, const Limits& limits, int picked)
{
    QList<int> order;
    if (item.mediaSources.isEmpty())
        return order;
    SourceCandidate cut;
    applyDetails(cut, item, std::max(0, picked));
    QList<SourceCandidate> files;
    for (int i = 0; i < item.mediaSources.size(); ++i) {
        SourceCandidate file;
        applyDetails(file, item, i);
        files.append(file);
        if (sameRuntime(cut.runtimeTicks, file.runtimeTicks))
            order.append(i);
    }
    const auto key = [&](int i) {
        const auto& file = files.at(i);
        const int excess = limits.height > 0 ? std::max(0, file.height - limits.height) : 0;
        const qint64 over = limits.bitrate > 0 ? std::max<qint64>(0, file.bitrate - limits.bitrate) : 0;
        const bool converts = excess || over || (!limits.hdr && !file.hdr.isEmpty())
            || !decodable(file.videoCodec, limits.codecs, limits.restrictCodecs);
        return std::tuple(i != picked, converts, excess, over, -file.height, file.hdr.isEmpty(), -file.bitrate);
    };
    std::stable_sort(order.begin(), order.end(), [&](int a, int b) { return key(a) < key(b); });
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
