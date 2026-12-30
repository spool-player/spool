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

Spool::MediaSourceInfo file(const char *name, int width, int height, const char *codec, int mbit,
    const QStringList& audio = { "eng" }, const char *range = "SDR")
{
    Spool::MediaSourceInfo source;
    source.name = QString::fromUtf8(name);
    source.bitRate = mbit * 1'000'000;
    Spool::MediaStreamInfo stream;
    stream.type = "Video";
    stream.codec = codec;
    stream.width = width;
    stream.height = height;
    stream.videoRangeType = range;
    source.streams.append(stream);
    for (const QString& language : audio) {
        stream = {};
        stream.type = "Audio";
        stream.language = language;
        stream.index = int(source.streams.size());
        source.streams.append(stream);
    }
    return source;
}

QList<int> order(const QList<Spool::MediaSourceInfo>& files, const SourceRanking::Limits& limits,
    const QString& title = {}, int picked = -1)
{
    Spool::MovieItem item;
    item.title = title;
    item.runtimeTicks = 3600LL * 10'000'000;
    item.mediaSources = files;
    return SourceRanking::versions(item, limits, picked);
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

    // Which file of one title plays. Without a choice the server's first one stays.
    const auto uhd = [](const char *name = "4K", QStringList audio = { "eng" }) {
        return file(name, 3840, 2160, "hevc", 50, audio, "HDR10");
    };
    const auto hd = [](const char *name = "1080p", QStringList audio = { "eng" }) {
        return file(name, 1920, 1080, "h264", 10, audio);
    };
    const SourceRanking::Limits none;
    const SourceRanking::Limits noHevc { .codecs = { "h264" }, .restrictCodecs = true };
    const auto limit = [](qint64 mbit) { return SourceRanking::Limits { .bitrate = mbit * 1'000'000 }; };
    using Order = QList<int>;

    require(order({ uhd(), hd() }, none) == Order({ 0, 1 }), "HDR and a big picture are no reasons to leave a file");
    require(order({ hd(), uhd() }, none) == Order({ 0, 1 }), "nothing better replaces a first file that plays");
    require(order({ hd("untagged", { "und" }), uhd("German", { "ger" }) }, none).first() == 0
            && order({ hd("English", {}), uhd("German", {}) }, none).first() == 0,
        "a bigger picture never brings another or an unknown language");

    require(order({ uhd(), hd() }, noHevc) == Order({ 1, 0 }), "a missing decoder is a reason");
    require(order({ uhd(), hd() }, limit(20)) == Order({ 1, 0 }), "so is the bitrate limit");
    require(order({ uhd(), hd() }, { .maxHeight = 1080 }) == Order({ 1, 0 }), "and the viewer's own picture limit");
    require(order({ uhd(), hd() }, limit(5)) == Order({ 0, 1 }), "one that needs converting too is no gain");
    auto vague = uhd();
    vague.bitRate = 0;
    require(order({ vague, hd() }, limit(20)).first() == 0, "an unknown bitrate is no reason");
    vague = uhd();
    vague.streams[0].codec.clear();
    require(order({ vague, hd() }, noHevc).first() == 0, "nor is an unknown codec");
    require(order({ file("ultrawide", 2560, 1080, "h264", 10), hd() }, { .maxHeight = 1080 }).first() == 0,
        "the server counts lines, not the width");
    vague = hd();
    vague.bitRate = 0;
    require(order({ uhd(), vague }, limit(20)).first() == 0, "unknown is no promise of fitting");
    vague = hd();
    vague.streams[0].codec.clear();
    require(order({ uhd(), vague }, noHevc).first() == 0, "nor of a decoder");
    require(
        order({ file("remux", 1920, 1080, "h264", 35), file("small 4K", 3840, 2160, "hevc", 12) }, limit(25)).first()
            == 0,
        "whether a bigger picture plays here is not known");
    require(order({ uhd(), file("DVD", 720, 480, "h264", 2) }, noHevc) == Order({ 0, 1 }),
        "converting the first beats a much smaller picture");
    require(order({ uhd(), file("cropped", 1872, 1036, "h264", 20), file("scope", 1920, 800, "h264", 5) }, noHevc)
            == Order({ 1, 2, 0 }),
        "a cropped picture is the same size, and equal ones keep the server's order");

    require(
        order({ uhd("4K", { "ger" }), hd("1080p", { "deu" }) }, noHevc).first() == 1, "ger and deu are one language");
    require(order({ uhd("4K", { "eng", "fre" }), hd() }, noHevc) == Order({ 0 }), "no language goes missing");
    // Both files speak the same languages, but the default track decides which one is heard.
    const auto starting = [](Spool::MediaSourceInfo source, int track) {
        source.streams[track].isDefault = true;
        return source;
    };
    const QStringList two { "eng", "ger" };
    require(order({ starting(uhd("4K", two), 1), starting(hd("1080p", two), 2) }, noHevc) == Order({ 0, 1 }),
        "the file that would play another language waits for a refusal");
    require(order({ uhd("4K", two), starting(hd("1080p", two), 2) }, noHevc).first() == 0
            && order({ uhd("4K", two), hd("1080p", { "ger", "eng" }) }, noHevc).first() == 0,
        "without a mark the first track is the one that is heard");
    require(order({ starting(uhd("4K", two), 2), starting(hd("1080p", { "ger", "eng" }), 1) }, noHevc).first() == 1,
        "the order of the tracks changes nothing");
    require(order({ starting(uhd("4K", two), 1), starting(hd("1080p", { "eng", "ger", "" }), 3) }, noHevc).first() == 0,
        "a default track without a language is no promise");
    auto unindexed = starting(uhd("4K", two), 1);
    auto other = starting(hd("1080p", two), 2);
    for (auto *file : { &unindexed, &other })
        for (auto& stream : file->streams)
            stream.index = -1;
    require(order({ unindexed, other }, noHevc).first() == 0,
        "two unknown starting tracks are no assurance of the same language");
    auto german = noHevc;
    german.tracks = { .audioLanguage = "ger", .audioMode = "Smart" };
    require(order({ starting(uhd("4K", two), 1), starting(hd("1080p", two), 2) }, german).first() == 1,
        "the viewer's language is heard from either file");
    require(order({ uhd(), hd("1080p", two) }, german).first() == 0, "but not where only the other file has it");
    auto series = noHevc;
    series.audio = Spool::SeriesTrackPreference { .key = "lang:de", .occurrence = 1 };
    require(order({ starting(uhd("4K", two), 1), starting(hd("1080p", two), 2) }, series).first() == 1
            && order({ uhd(), hd("1080p", two) }, series).first() == 0,
        "nor does what is remembered for a series change it");
    require(order({ uhd(), hd("1080p", { "eng", "" }) }, noHevc).first() == 1, "an extra unnamed track does no harm");
    for (const QStringList& audio : { QStringList {}, QStringList { "und" }, QStringList { "eng", "" } })
        require(order({ uhd("4K", audio), hd() }, noHevc) == Order({ 0, 1 }), "unknown languages only after a refusal");
    require(order({ hd(), hd("untagged", { "und" }), file("720p", 1280, 720, "h264", 5) }, none) == Order({ 0, 2, 1 }),
        "after a refusal a known language goes first");

    // The same edition, a word in the film's own title and a word inside another are no marks.
    for (const auto& [first, second] : std::initializer_list<std::pair<const char *, const char *>> {
             { "Theatrical 4K", "Theatrical 1080p" }, { "Extended 4K", "1080p extended cut" },
             { "Director's Cut 4K", "Directors.Cut.1080p" }, { "Vivre ou mourir 4K", "1080p" },
             { "Show 2160p", "Show.SBS.WEB-DL.1080p" }, { "4K", "Uncutter 1080p" }, { "4K", "Remastered" } })
        require(order({ uhd(first), hd(second) }, noHevc) == Order({ 1, 0 }), "both are the same edition");
    for (const char *title : { "Uncut Gems", "Step Up 3D" })
        require(order({ uhd(title), hd() }, noHevc, title) == Order({ 1, 0 }), "the title marks nothing");
    for (const char *mark : { "3D", "HSBS", "H-OU", "Commentary", "Director's Cut", "Extended", "Unrated", "Theatrical",
             "Black and Chrome" }) {
        require(
            order({ uhd(), hd(mark) }, noHevc) == Order({ 0 }) && order({ uhd(mark), hd() }, noHevc) == Order({ 0 }),
            "another presentation never plays by itself");
        require(order({ uhd(), hd(mark) }, noHevc, {}, 1).first() == 1, "the viewer can choose it");
    }
    auto marked = hd();
    marked.path = "Film.3D.mkv";
    require(order({ uhd(), marked }, noHevc) == Order({ 0 }), "the file name counts too");
    auto longer = hd();
    longer.runtimeTicks = item.runtimeTicks * 2;
    require(order({ uhd(), longer, hd() }, noHevc) == Order({ 2, 0 })
            && order({ uhd(), longer }, none, {}, 1) == Order({ 1 }),
        "another length never plays by itself");
    require(order({ uhd(), hd() }, noHevc, {}, 0) == Order({ 0, 1 }), "a choice stays even if it is converted");
    return 0;
}
