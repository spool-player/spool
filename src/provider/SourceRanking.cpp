#include "SourceRanking.h"

#include "StreamQualityControl.h"

#include <algorithm>
#include <cmath>
#include <tuple>

namespace Spool::SourceRanking {

namespace {
    constexpr qint64 kTicksPerSecond = 10'000'000;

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

    QString sizeLabel(qint64 bytes)
    {
        const double gb = double(bytes) / 1e9;
        if (gb >= 10)
            return QString::number(std::llround(gb)) + QStringLiteral(" GB");
        if (gb >= 1)
            return QString::number(gb, 'f', 1) + QStringLiteral(" GB");
        return QString::number(std::max<qint64>(1, std::llround(double(bytes) / 1e6))) + QStringLiteral(" MB");
    }

    // Worse problems sort later among the sources that probably won't play.
    int severity(const SourceCandidate& candidate)
    {
        if (!candidate.reachable)
            return 4;
        if (!candidate.decodable)
            return 3;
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

void applyDetails(SourceCandidate& candidate, const MovieItem& details)
{
    candidate.detailsKnown = true;
    if (details.mediaSources.isEmpty())
        return;
    // The first variant is the one a play resolves.
    const MediaSourceInfo& source = details.mediaSources.constFirst();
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
    if (candidate.bitrate <= 0 && candidate.sizeBytes > 0 && runtime >= kTicksPerSecond)
        candidate.bitrate = candidate.sizeBytes * 8 / (runtime / kTicksPerSecond);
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
        parts.append(sizeLabel(candidate.sizeBytes));
    else if (candidate.bitrate > 0)
        parts.append(StreamQualityControl::formatBitrate(candidate.bitrate));
    return parts.join(QStringLiteral(" · "));
}

QString problem(const SourceCandidate& candidate)
{
    switch (severity(candidate)) {
    case 4:
        return QStringLiteral("Offline");
    case 3:
        return QStringLiteral("This device can't play %1").arg(codecName(candidate.videoCodec));
    case 2:
        return QStringLiteral("Buffered a lot just now");
    case 1:
        return QStringLiteral("May buffer: %1, link ~%2")
            .arg(StreamQualityControl::formatBitrate(candidate.bitrate),
                StreamQualityControl::formatBitrate(candidate.linkBitrate));
    default:
        return {};
    }
}

std::vector<RankedSource> rank(std::vector<SourceCandidate> candidates)
{
    std::stable_sort(candidates.begin(), candidates.end(), [](const SourceCandidate& a, const SourceCandidate& b) {
        // Known quality beats unknown; then resolution, HDR and bitrate.
        const auto key = [](const SourceCandidate& c) {
            const bool known = c.height > 0 || c.bitrate > 0;
            return std::make_tuple(severity(c), !known, -c.height, c.hdr.isEmpty(), -c.bitrate, c.order);
        };
        return key(a) < key(b);
    });
    std::vector<RankedSource> ranked;
    ranked.reserve(candidates.size());
    for (SourceCandidate& candidate : candidates) {
        RankedSource entry { std::move(candidate), {}, {} };
        entry.quality = qualityLabel(entry.candidate);
        entry.problem = problem(entry.candidate);
        ranked.push_back(std::move(entry));
    }
    return ranked;
}

} // namespace Spool::SourceRanking
