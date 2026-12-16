#include "provider/SourceRanking.h"

#include "TestMain.h"
#include "TestRequire.h"

using Spool::RankedSource;
using Spool::SourceCandidate;
namespace SourceRanking = Spool::SourceRanking;
using SpoolTests::require;

namespace {

SourceCandidate copy(const char *id, int order, int height, qint64 bitrate, const char *codec = "h264")
{
    SourceCandidate candidate;
    candidate.itemId = QLatin1String(id);
    candidate.order = order;
    candidate.detailsKnown = true;
    candidate.height = height;
    candidate.bitrate = bitrate;
    candidate.videoCodec = QLatin1String(codec);
    return candidate;
}

QStringList ids(const std::vector<RankedSource>& ranked)
{
    QStringList out;
    for (const RankedSource& source : ranked)
        out.append(source.candidate.itemId);
    return out;
}

} // namespace

SPOOL_TEST_MAIN("source-ranking")
{
    // Quality order: resolution, then HDR, then bitrate; unknown quality last;
    // search order settles ties.
    SourceCandidate hdr = copy("hdr", 3, 2160, 50'000'000, "hevc");
    hdr.hdr = QStringLiteral("Dolby Vision");
    SourceCandidate unknown;
    unknown.itemId = QStringLiteral("unknown");
    unknown.order = 0;
    auto ranked = SourceRanking::rank({ unknown, copy("hd", 1, 1080, 8'000'000), copy("sdr", 2, 2160, 60'000'000), hdr,
        copy("hd-twin", 4, 1080, 8'000'000) });
    require(ids(ranked) == QStringList({ "hdr", "sdr", "hd", "hd-twin", "unknown" }),
        "copies order by resolution, HDR and bitrate, with unknown quality after known");
    require(ranked[0].quality == QStringLiteral("4K · Dolby Vision · HEVC · 50 Mbps") && ranked[4].quality.isEmpty(),
        "quality reads as resolution, range, codec and size or bitrate");
    for (const RankedSource& source : ranked)
        require(source.problem.isEmpty(), "nothing is deranked without a reason");

    // Bandwidth deranks only when both sides are known.
    SourceCandidate fast = copy("fast", 0, 2160, 80'000'000, "hevc");
    fast.linkBitrate = 25'000'000;
    SourceCandidate slowLink = copy("unmeasured", 2, 2160, 120'000'000, "hevc");
    ranked = SourceRanking::rank({ fast, copy("hd", 1, 1080, 8'000'000), slowLink });
    require(ids(ranked) == QStringList({ "unmeasured", "hd", "fast" }),
        "a copy over the measured link ranks after those that should play; unknown bandwidth is not deranked");
    require(ranked[2].problem == QStringLiteral("May buffer: 80 Mbps, link ~25 Mbps"),
        "a bandwidth derank says how far over the link it is");
    SourceCandidate fits = copy("fits", 0, 1080, 20'000'000);
    fits.linkBitrate = 25'000'000;
    require(SourceRanking::problem(fits).isEmpty(), "a copy under the link plays");

    // Codec, offline and buffering, worst last.
    SourceCandidate av1 = copy("av1", 0, 2160, 20'000'000, "av1");
    av1.decodable = SourceRanking::decodable(av1.videoCodec, { QStringLiteral("h264"), QStringLiteral("h265") }, true);
    SourceCandidate offline = copy("offline", 1, 2160, 20'000'000);
    offline.reachable = false;
    SourceCandidate stalled = copy("stalled", 2, 2160, 20'000'000);
    stalled.buffering = true;
    SourceCandidate over = copy("over", 3, 2160, 30'000'000);
    over.linkBitrate = 10'000'000;
    ranked = SourceRanking::rank({ offline, av1, stalled, over, copy("sd", 4, 480, 2'000'000) });
    require(ids(ranked) == QStringList({ "sd", "over", "stalled", "av1", "offline" }),
        "a playable copy beats every deranked one; deranked ones order by how badly they fail");
    require(ranked[3].problem == QStringLiteral("This device can't play AV1")
            && ranked[4].problem == QStringLiteral("Offline") && !ranked[2].problem.isEmpty(),
        "each deranked copy says why");
    require(SourceRanking::decodable(QStringLiteral("HEVC"), { QStringLiteral("h265") }, true)
            && SourceRanking::decodable(QStringLiteral("avc1"), { QStringLiteral("h264") }, true)
            && SourceRanking::decodable(QStringLiteral("av1"), {}, false)
            && SourceRanking::decodable(QString(), { QStringLiteral("h264") }, true),
        "codec names are compared by family, and only when the device restricts codecs");

    // Details: the first variant is what plays; bitrate falls back to size over runtime.
    Spool::MovieItem item;
    item.runtimeTicks = 3600LL * 10'000'000;
    Spool::MediaSourceInfo source;
    source.size = 4'500'000'000;
    Spool::MediaStreamInfo video;
    video.type = QStringLiteral("Video");
    video.codec = QStringLiteral("h265");
    video.width = 1920;
    video.height = 800;
    video.videoRangeType = QStringLiteral("DOVI");
    source.streams.append(video);
    item.mediaSources.append(source);
    SourceCandidate facts;
    SourceRanking::applyDetails(facts, item);
    require(facts.height == 1080 && facts.videoCodec == QStringLiteral("hevc")
            && facts.hdr == QStringLiteral("Dolby Vision") && facts.bitrate == 10'000'000,
        "details give height from scope width, codec family, HDR and an estimated bitrate");
    return 0;
}
