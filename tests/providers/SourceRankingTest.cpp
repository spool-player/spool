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
    require(ranked[3].problem == QStringLiteral("This device can’t play AV1")
            && ranked[4].problem == QStringLiteral("Offline") && !ranked[2].problem.isEmpty(),
        "each deranked copy says why");
    require(SourceRanking::decodable(QStringLiteral("HEVC"), { QStringLiteral("h265") }, true)
            && SourceRanking::decodable(QStringLiteral("avc1"), { QStringLiteral("h264") }, true)
            && SourceRanking::decodable(QStringLiteral("av1"), {}, false)
            && SourceRanking::decodable(QString(), { QStringLiteral("h264") }, true),
        "codec names are compared by family, and only when the device restricts codecs");

    // A download never buffers and leads; a codec it can't decode still deranks it.
    SourceCandidate download = copy("download", 3, 1080, 30'000'000);
    download.onDevice = true;
    download.buffering = true;
    download.linkBitrate = 10'000'000;
    ranked = SourceRanking::rank({ copy("remote", 0, 2160, 20'000'000), download });
    require(ids(ranked) == QStringList({ "download", "remote" }) && ranked[0].problem.isEmpty(),
        "a downloaded copy ranks first and is never deranked for the network");
    download.decodable = false;
    require(!SourceRanking::problem(download).isEmpty(), "a download this device can't decode is still deranked");

    // A copy that only describes the title ranks after every other, even offline ones.
    SourceCandidate lookup = copy("lookup", 0, 2160, 20'000'000);
    lookup.lookupOnly = true;
    SourceCandidate down = copy("down", 1, 480, 1'000'000);
    down.reachable = false;
    ranked = SourceRanking::rank({ lookup, down, copy("hd", 2, 1080, 8'000'000) });
    require(ids(ranked) == QStringList({ "hd", "down", "lookup" })
            && ranked[2].problem == QStringLiteral("Nothing to play from here"),
        "a lookup-only copy ranks last and says it has nothing to play");
    Spool::MovieItem described;
    described.playable = false;
    SourceCandidate describedFacts;
    SourceRanking::applyDetails(describedFacts, described);
    require(describedFacts.lookupOnly, "details that declare nothing to play mark the copy lookup-only");

    // Cuts: copies of different lengths show the length and are not offered unprompted.
    constexpr qint64 minute = 60LL * 10'000'000;
    SourceCandidate theatrical = copy("theatrical", 0, 1080, 8'000'000);
    theatrical.runtimeTicks = 100 * minute;
    theatrical.buffering = true;
    SourceCandidate pal = copy("pal", 1, 2160, 20'000'000);
    pal.runtimeTicks = 96 * minute;
    SourceCandidate twin = copy("twin", 2, 1080, 8'000'000);
    twin.runtimeTicks = 101 * minute;
    ranked = SourceRanking::rank({ theatrical, pal, twin });
    require(ids(ranked) == QStringList({ "pal", "twin", "theatrical" })
            && ranked[0].quality == QStringLiteral("4K · H.264 · 20 Mbps · 1 h 36 min"),
        "when copies run to different lengths each row says how long it is");
    const auto sameCut = SourceRanking::betterCopy(ranked, QStringLiteral("theatrical"));
    require(sameCut && ranked[*sameCut].candidate.itemId == QStringLiteral("twin"),
        "heavy buffering offers the best copy of the same length, never another cut");
    require(!SourceRanking::betterCopy(SourceRanking::rank({ theatrical, pal }), QStringLiteral("theatrical")),
        "no offer when only another cut would play");
    ranked = SourceRanking::rank({ theatrical, twin });
    require(ranked[0].quality == QStringLiteral("1080p · H.264 · 8.0 Mbps"),
        "lengths within 2% are the same cut and are not shown");
    const auto offer = SourceRanking::betterCopy(ranked, QStringLiteral("theatrical"));
    require(offer && ranked[*offer].candidate.itemId == QStringLiteral("twin"),
        "the offer is the best playable copy of the same length");
    require(!SourceRanking::betterCopy(ranked, QStringLiteral("twin")), "no offer when the playing copy is the best");

    // Positions carry by proportion between cuts and never land at the end.
    require(SourceRanking::mapPosition(50 * minute, 100 * minute, 101 * minute) == 50 * minute,
        "the same cut keeps the position");
    require(SourceRanking::mapPosition(50 * minute, 100 * minute, 96 * minute) == 48 * minute,
        "another cut keeps the proportion");
    require(SourceRanking::mapPosition(99 * minute, 100 * minute, 0) == 99 * minute,
        "an unknown length keeps the position");
    require(SourceRanking::mapPosition(100 * minute, 100 * minute, 100 * minute) == 100 * minute - 30LL * 10'000'000,
        "a position at the end is pulled back before it");

    // Bitrate falls back to size over runtime.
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
            && facts.hdr == QStringLiteral("Dolby Vision") && facts.bitrate == 10'000'000
            && facts.runtimeTicks == item.runtimeTicks,
        "details give height from scope width, codec family, HDR and an estimated bitrate");
    source.streams[0].width = 3840;
    source.streams[0].height = 2160;
    source.bitRate = 40000000;
    item.mediaSources.prepend(source);
    item.mediaSources.append(item.mediaSources.last());
    require(SourceRanking::versions(item, { .height = 720 }) == QList<int>({ 1, 2, 0 }),
        "when every version needs conversion, choose the nearest above the target, then server order");
    item.mediaSources[1].runtimeTicks = item.runtimeTicks * 2;
    require(SourceRanking::versions(item, { .bitrate = 20000000 }) == QList<int>({ 2, 0 })
            && SourceRanking::versions(item, {}, 1) == QList<int>({ 1 }),
        "fallback never crosses cuts");
    auto hd = item.mediaSources.last();
    hd.streams[0].videoRangeType = "SDR";
    hd.bitRate = 10000000;
    auto wide = hd;
    wide.streams[0].width = 3840;
    wide.bitRate = 20000000;
    item.mediaSources = { hd, wide };
    require(
        SourceRanking::versions(item, { .height = 1440 }).first() == 1, "one size above a 1440 screen plays directly");
    require(
        SourceRanking::versions(item, { .height = 1080 }).first() == 0, "two sizes above a screen lose to direct HD");
    require(SourceRanking::versions(item, { .height = 1440, .maxHeight = 1080 }).first() == 0,
        "an explicit limit is absolute");
    item.mediaSources[1].streams[0].width = 2560;
    require(SourceRanking::versions(item, { .height = 1080 }).first() == 1, "1440 is one size above HD");
    item.mediaSources[1] = wide;
    item.mediaSources[0].bitRate = 30000000;
    require(SourceRanking::versions(item, { .bitrate = 25000000, .height = 1080 }).first() == 1,
        "a small 4K file beats converting HD");
    item.mediaSources = { hd, {} };
    require(SourceRanking::versions(item, { .bitrate = 8000000 }).first() == 0, "unknown is no promise of fitting");
    item.mediaSources = { hd, wide };
    item.mediaSources[1].bitRate = 0;
    item.mediaSources[1].size = 0;
    require(SourceRanking::versions(item, { .bitrate = 15000000 }).first() == 0,
        "a known direct file beats a larger picture with no rate under a limit");
    item.mediaSources = { hd, hd };
    item.mediaSources[1].bitRate++;
    require(SourceRanking::versions(item, {}).first() == 0, "equal pictures keep server order");
    for (const auto name : { "3D HSBS", "Commentary", "Director's Cut", "Extended", "Unrated", "Theatrical" }) {
        wide.name = name;
        item.mediaSources = { hd, wide };
        require(SourceRanking::versions(item, {}) == QList<int> { 0 }, "never switch to another presentation");
        require(SourceRanking::versions(item, {}, 1).first() == 1, "the viewer can choose it");
    }
    wide.name = "UHD";
    wide.path = "Show.S01E01.3D.mkv";
    item.mediaSources = { hd, wide };
    require(SourceRanking::versions(item, {}) == QList<int> { 0 }, "filename marks are considered too");
    wide.path.clear();
    wide.name = "Remastered";
    item.mediaSources = { hd, wide };
    require(SourceRanking::versions(item, {}).first() == 1, "remaster is not another edition");
    Spool::MediaStreamInfo audio;
    audio.type = "Audio";
    audio.language = "eng";
    item.mediaSources[0].streams.append(audio);
    audio.language = "deu";
    item.mediaSources[1].streams.append(audio);
    require(SourceRanking::versions(item, {}) == QList<int> { 0 }, "a larger picture cannot lose an audio language");
    wide.name = "DV P5";
    wide.streams[0].videoRangeType = "DOVI";
    item.mediaSources = { wide, wide };
    item.mediaSources[1].name = "HDR10";
    item.mediaSources[1].streams[0].videoRangeType = "HDR10";
    require(SourceRanking::versions(item, {}).first() == 1, "prefer HDR10 to DV profile 5");
    return 0;
}
