#include "provider/ProviderMediaPage.h"
#include "TestMain.h"
#include "TestRequire.h"
#include "provider/ScriptRuntime.h"

#include <QCoreApplication>
#include <QJSEngine>

#include <cstdlib>
#include <iostream>
#include <limits>
#include <stdexcept>

namespace {
using SpoolTests::require;
template <typename T> void rejects(QCoro::Task<T> task, const char *code, const char *message)
{
    bool rejected = false;
    try {
        QCoro::waitFor(std::move(task));
    } catch (const std::exception& error) {
        rejected = QByteArrayView(error.what()) == QByteArrayView(code);
    }
    require(rejected, message);
}

using Spool::ScriptRuntime;

void testRuntimeBoundaries(ScriptRuntime& runtime)
{
    const auto result = [&](const QString& kind, QVariantMap args = {}) {
        args.insert(QStringLiteral("kind"), kind);
        return runtime.call("a", "testResult", args);
    };
    const QString longestCode = QStringLiteral("a") + QString(47, QLatin1Char('0'));
    rejects(result("rejection", { { "message", longestCode } }), longestCode.toLatin1().constData(),
        "the longest stable provider rejection code is preserved");
    for (const QString& message : { longestCode + QLatin1Char('0'), QStringLiteral("http_401\n"),
             QStringLiteral("HTTP_401"), QStringLiteral("error with a message"), QString() }) {
        rejects(result("rejection", { { "message", message } }), "provider_error",
            "malformed provider error codes collapse to a stable generic error");
    }
    for (const QString& kind : { QStringLiteral("nan"), QStringLiteral("infinite"), QStringLiteral("too-deep") }) {
        rejects(result(kind), "invalid_result", "malformed ordinary RPC results use a stable native error");
    }
    rejects(runtime.call("a", "notAnOperation"), "unsupported_operation", "an absent operation is distinguished");
    rejects(runtime.call("unknown", "state"), "source_unavailable", "an absent account is distinguished");
    rejects(
        runtime.callMediaPage("a", "testResult",
            { { "kind", "page" }, { "page", QVariantMap { { "items", QVariantList {} }, { "exhausted", false } } } }),
        "invalid_pagination", "pagination failures cross the bridge with their own error code");
    rejects(runtime.callItem("a", "testResult", { { "kind", "item" } }), "invalid_result",
        "missing detail item is rejected");
    rejects(runtime.callItem("a", "testResult",
                { { "kind", "item" }, { "item", QVariantMap { { "id", "id" }, { "runtimeTicks", "-1" } } } }),
        "invalid_result", "invalid detail ticks get the same native validation as a page row");
    const auto item = QCoro::waitFor(runtime.callItem("a", "testResult",
        { { "kind", "item" }, { "item", QVariantMap { { "id", "id" }, { "resumeTicks", "9223372036854775807" } } } }));
    require(item.id == "id" && item.resumeTicks == std::numeric_limits<qint64>::max(),
        "details preserve exact tick values above JS safe integer range");
}

void testCancellation(ScriptRuntime& runtime)
{
    const auto awaitPage = [&](const char *source, const char *id, const char *scope) {
        return runtime.callMediaPage(
            QLatin1String(source), "awaitPage", { { "id", QLatin1String(id) } }, QLatin1String(scope));
    };
    const auto releasePage = [&](const char *source, const char *id) {
        require(QCoro::waitFor(runtime.call(QLatin1String(source), "releasePage", { { "id", QLatin1String(id) } }))
                    .value("released")
                    .toBool(),
            "the matching fixture operation started before its gate was released");
    };
    const auto checkPage = [&](Spool::ProviderMediaPage page, const char *id) {
        require(page.items.size() == 1 && page.items.front().id == QLatin1String(id),
            "the uncancelled operation returns the matching typed page");
    };

    // Invocations to the worker are queued in order. The fixture gates settle
    // only on an explicit release so no timer or event-loop speed is required.
    auto cancelled = awaitPage("a", "cancelled", "closed-action");
    auto alsoCancelled = awaitPage("a", "also-cancelled", "closed-action");
    auto sibling = awaitPage("a", "sibling", "open-action");
    auto unscoped = awaitPage("a", "unscoped", "");
    auto differentSource = awaitPage("b", "other-account", "closed-action");
    runtime.cancelScope("a", "closed-action");
    runtime.cancelScope("a", "");
    rejects(std::move(cancelled), "action_cancelled", "cancellation settles the matching page");
    rejects(std::move(alsoCancelled), "action_cancelled", "cancellation settles all calls in the scope");
    auto reusedScope = awaitPage("a", "reused-scope", "closed-action");
    releasePage("a", "cancelled");
    releasePage("a", "also-cancelled");
    releasePage("a", "sibling");
    releasePage("a", "unscoped");
    releasePage("a", "reused-scope");
    releasePage("b", "other-account");
    checkPage(QCoro::waitFor(std::move(sibling)), "sibling");
    checkPage(QCoro::waitFor(std::move(unscoped)), "unscoped");
    checkPage(QCoro::waitFor(std::move(reusedScope)), "reused-scope");
    checkPage(QCoro::waitFor(std::move(differentSource)), "other-account");

    auto removed = awaitPage("b", "old-account", "");
    runtime.removeSource("b");
    rejects(std::move(removed), "source_removed", "removing a source settles its pending typed operation");
    rejects(runtime.call("b", "state"), "source_unavailable", "removed source rejects further invocations");
    QCoro::waitFor(runtime.addSource("b", { { "label", "Replacement" } }, {}));
    auto replacement = awaitPage("b", "old-account", "");
    releasePage("b", "old-account");
    const auto page = QCoro::waitFor(std::move(replacement));
    checkPage(page, "old-account");
    require(page.items.front().title == "Replacement old-account", "a reused source ID gets a fresh JS object");
}
}

SPOOL_TEST_MAIN("provider-media-page")
{
    QCoreApplication app(argc, argv);
    using namespace Spool;
    QJSEngine engine;
    const auto read = [&](const QString& expression, int limit = 100) {
        const QJSValue value = engine.evaluate(expression);
        require(!value.isError(), "fixture is valid JavaScript");
        return Detail::readProviderMediaPage(value, limit);
    };
    const auto invalid = [&](const QString& expression, int limit = 100, const char *code = "invalid_media_page") {
        bool rejected = false;
        try {
            read(expression, limit);
        } catch (const std::exception& error) {
            rejected = QByteArrayView(error.what()) == QByteArrayView(code);
        }
        if (!rejected)
            std::cerr << expression.left(120).toStdString() << '\n';
        require(rejected, "invalid typed page must reject");
    };
    const auto page = read(QStringLiteral(R"JS(({
        total: 2, exhausted: false, cursor: 'opaque:next', items: [{
            id: 'film', title: 'Example', type: 'Movie', year: 2020,
            externalIds: {IMDb: 'tt123', Tmdb: '456', tvdb: '789'},
            runtimeTicks: '9007199254740993', resumeTicks: '123456789',
            favorite: true, played: false, genres: ['Drama'], people: [{id: 'p', name: 'Person'}]
        }]
    }))JS"));
    const auto& movie = page.items.front();
    require(movie.id == "film" && movie.title == "Example" && movie.sortName == movie.title,
        "native listing fields and fallback sort title are populated");
    require(movie.runtimeTicks == 9007199254740993LL && movie.resumeTicks == 123456789,
        "exact decimal ticks never round through a JS double");
    require(movie.imdbId == "tt123" && movie.tmdbId == "456", "external identifiers are matched without case");
    require(page.cursor == QStringLiteral("opaque:next") && page.total == 2 && !page.exhausted,
        "pagination retains opaque cursor, known total and exhaustion separately");
    require(movie.genres.size() == 1 && movie.people.size() == 1 && movie.favorite,
        "bounded metadata lists and native flags are copied");
    const auto exact = read(QStringLiteral(R"JS(({
        items: [{id:'edge', runtimeTicks:'9223372036854775807', resumeTicks:9007199254740991, year:2147483647}],
        seekable:true, total:1, exhausted:true
    }))JS"));
    require(exact.items.front().runtimeTicks == std::numeric_limits<qint64>::max()
            && exact.items.front().resumeTicks == 9007199254740991LL
            && exact.items.front().year == std::numeric_limits<int>::max() && exact.seekable && exact.total == 1,
        "largest decimal, JS safe-integer and native int values decode exactly");
    const auto unicode = read(QStringLiteral(R"JS(({
        items: [{id:'العربية', title:'🪐'.repeat(2048), overview:'é'.repeat(65536), genres:['עברית','日本語']}],
        exhausted:true
    }))JS"));
    require(unicode.items.front().id == QStringLiteral("العربية")
            && unicode.items.front().title == QStringLiteral("🪐").repeated(2048)
            && unicode.items.front().overview == QStringLiteral("é").repeated(65536)
            && unicode.items.front().genres == QStringList { QStringLiteral("עברית"), QStringLiteral("日本語") },
        "UTF-16 limits accept exact-length supplementary titles and preserve RTL metadata");
    const auto textBudget = read(
        QStringLiteral("({items:Array.from({length:32},()=>({id:'x',overview:'x'.repeat(65535)})),exhausted:true})"));
    require(textBudget.items.size() == 32, "page permits exactly the aggregate UTF-16 text budget");
    // Live TV: a channel says what airs on it; a programme where and when.
    const auto lineup = read(QStringLiteral(R"JS(({
        exhausted: true, items: [
            {id:'ch', type:'TvChannel', title:'One', channelNumber:'7.1', radio:true,
             airing:{id:'p', channelId:'ch', title:'News', startMs:1000, endMs:2000}},
            {id:'p2', type:'TvProgram', title:'Film', channelId:'ch', channelName:'One', startMs:3000, endMs:4000}]
    }))JS"));
    const auto& channel = lineup.items.front();
    require(channel.channelNumber == "7.1" && channel.radio && channel.airingId == "p" && channel.airingTitle == "News"
            && channel.airingStartMs == 1000 && channel.airingEndMs == 2000,
        "a channel carries its number and what is airing on it");
    const auto& programme = lineup.items.back();
    require(programme.channelId == "ch" && programme.channelName == "One" && programme.startMs == 3000
            && programme.endMs == 4000,
        "a programme carries its channel and airing window");
    invalid(QStringLiteral(
        "({exhausted:true,items:[{id:'ch',airing:{id:'p',channelId:'ch',title:'x',startMs:5,endMs:5}}]})"));
    const auto guide = [&](const QString& expression) {
        const QJSValue value = engine.evaluate(expression);
        require(!value.isError(), "guide fixture is valid JavaScript");
        return Detail::readProviderGuide(value, 3);
    };
    const auto cells = guide(QStringLiteral(R"JS(({programmes: [
        {id:'a', channelId:'ch', title:'A', startMs:0, endMs:1800000, season:2, episode:5, flags:['live','hd']},
        {id:'b', channelId:'ch', title:'B', startMs:1800000, endMs:3600000}]}))JS"));
    require(cells.size() == 2 && cells[0].season == 2 && cells[0].episode == 5
            && cells[0].flags == QStringList { QStringLiteral("live"), QStringLiteral("hd") } && cells[1].season == -1,
        "guide cells keep their numbering and flags, and say when they have none");
    for (const char *bad : { "({programmes:[{id:'a',channelId:'ch',startMs:10,endMs:10}]})",
             "({programmes:[{id:'',channelId:'ch',startMs:0,endMs:10}]})",
             "({programmes:[{id:'a',startMs:0,endMs:10}]})",
             "({programmes:[1,2,3,4].map(i=>({id:'p'+i,channelId:'c',startMs:i,endMs:i+1}))})" }) {
        bool rejected = false;
        try {
            guide(QString::fromLatin1(bad));
        } catch (const std::exception&) {
            rejected = true;
        }
        require(rejected, "a guide cell without an identity, a channel or a window, or past the limit, is refused");
    }
    const auto empty = read(QStringLiteral("({items: [], total: null, cursor: null, exhausted: true})"));
    require(empty.items.empty() && !empty.total && !empty.cursor && empty.exhausted,
        "unknown total is not a fabricated zero");
    const auto sparse = read(QStringLiteral("({items: [{id:'x', year:null, season:0, episode:0}], exhausted:true})"));
    require(sparse.items.front().year == 0 && sparse.items.front().seasonNumber == 0,
        "nullable metadata and season zero are valid");
    read(QStringLiteral("({items: [], cursor:'next', exhausted:false})")); // sparse filtered page may advance
    const auto occurrences
        = read(QStringLiteral("({items:[{id:'song',entryId:'first'},{id:'song',entryId:'second'}],exhausted:true})"));
    require(occurrences.items[0].id == occurrences.items[1].id
            && occurrences.items[0].playlistItemId == QStringLiteral("first")
            && occurrences.items[1].playlistItemId == QStringLiteral("second"),
        "duplicate media occurrences retain their independent container entry identities");
    const auto ranged = read(QStringLiteral(R"JS(({
        items: [
            {id:'ep-1-2', type:'Episode', title:'Double Premiere', season:1, episode:1, episodeEnd:2,
             mediaFileId:'file:abc', coveredItemIds:['ep-1','ep-2','ep-1','']},
            {id:'ep-bad-end', type:'Episode', title:'Single', season:1, episode:3, episodeEnd:2},
            {id:'ep-no-start', type:'Episode', title:'No Start', season:1, episodeEnd:4}
        ], exhausted:true
    }))JS"));
    require(ranged.items.size() == 3 && ranged.items[0].episodeNumber == 1 && ranged.items[0].episodeNumberEnd == 2
            && ranged.items[0].mediaFileId == QStringLiteral("file:abc")
            && ranged.items[0].coveredItemIds == QStringList({ QStringLiteral("ep-1"), QStringLiteral("ep-2") }),
        "provider page parses episodeEnd, mediaFileId and deduplicated coveredItemIds");
    require(ranged.items[1].episodeNumberEnd == 0 && ranged.items[2].episodeNumberEnd == 0,
        "episodeEnd that does not extend episodeNumber is normalized to zero");
    invalid(QStringLiteral("({items:[{id:'x',episodeEnd:-1}],exhausted:true})"));
    invalid(QStringLiteral("({items:[{id:'x',episodeEnd:2.5}],exhausted:true})"));
    invalid(QStringLiteral("({items:[{id:'x',episodeEnd:'two'}],exhausted:true})"));
    invalid(QStringLiteral("({items:[{id:'x',mediaFileId:42}],exhausted:true})"));
    invalid(QStringLiteral("({items:[{id:'x',coveredItemIds:[42]}],exhausted:true})"));
    invalid(QStringLiteral("({items:[{id:'x',coveredItemIds:Array(65).fill('id')}],exhausted:true})"));
    const auto counts = read(QStringLiteral(R"JS(({
        items: [
            {id:'s-absent', type:'Series', title:'Absent', childCount:10},
            {id:'s-zero', type:'Series', title:'Zero', childCount:10, unplayedCount:0},
            {id:'s-five', type:'Series', title:'Five', childCount:10, unplayedCount:5}
        ], exhausted:true
    }))JS"));
    require(counts.items.size() == 3 && counts.items[0].unplayedCount == -1 && counts.items[1].unplayedCount == 0
            && counts.items[2].unplayedCount == 5,
        "provider page keeps absent unplayedCount (-1) distinct from 0 and parses positive counts");
    for (const QString& bad :
        { QStringLiteral("-1"), QStringLiteral("2.5"), QStringLiteral("'two'"), QStringLiteral("true") })
        invalid(QStringLiteral("({items:[{id:'s',type:'Series',unplayedCount:%1}],exhausted:true})").arg(bad));
    const auto analyzed = read(QStringLiteral(R"JS(({
        items: [{id:'episode', variants:[{id:'file', streams:[
            {index:-1, type:'Video', codec:'h264', frameRate:23.976},
            {type:'Audio'}, {index:-1, type:'Subtitle', external:true},
            {index:0, type:'Video'}
        ]}]}], exhausted:true
    }))JS"));
    const auto& streams = analyzed.items.front().mediaSources.front().streams;
    require(streams.size() == 4 && streams[0].index == -1 && streams[1].index == -1 && streams[2].index == -1
            && streams[2].isExternal && streams[3].index == 0 && streams[0].frameRate == 23.976,
        "unindexed media analysis and sidecars retain the native sentinel without inventing file tracks");
    for (const QString& index : { QStringLiteral("-2"), QStringLiteral("-1.5"), QStringLiteral("Infinity"),
             QStringLiteral("NaN"), QStringLiteral("2147483648"), QStringLiteral("'-1'") })
        invalid(
            QStringLiteral("({items:[{id:'x',variants:[{id:'f',streams:[{index:%1}]}]}],exhausted:true})").arg(index));
    invalid(QStringLiteral("({items:[{id:'x',variants:[{id:'f',streams:[{index:-1,width:-1}]}]}],exhausted:true})"));
    invalid(QStringLiteral("({items:[{id:'song',entryId:42}],exhausted:true})"));
    invalid(QStringLiteral("null"));
    invalid(QStringLiteral("({items: {}, exhausted: true})"));
    invalid(QStringLiteral("({items: [], exhausted: 'true'})"));
    invalid(QStringLiteral("({items: [], exhausted: false, cursor: null})"), 100, "invalid_pagination");
    invalid(QStringLiteral("({items: [], exhausted: false, cursor: ''})"), 100, "invalid_pagination");
    invalid(QStringLiteral("({items: [], exhausted: false, cursor: 7})"));
    invalid(QStringLiteral("({items: [], exhausted: false, cursor: 'x'.repeat(4097)})"));
    invalid(QStringLiteral("({items: [], exhausted: true, total: -1})"));
    invalid(QStringLiteral("({items: [{title:'no id'}], exhausted: true})"));
    for (const QString& ticks : { QStringLiteral("NaN"), QStringLiteral("Infinity"), QStringLiteral("-Infinity"),
             QStringLiteral("-1"), QStringLiteral("'-1'"), QStringLiteral("0.5"), QStringLiteral("'1e3'"),
             QStringLiteral("' 100 '"), QStringLiteral("'+1'"), QStringLiteral("''"), QStringLiteral("true"),
             QStringLiteral("9007199254740992"), QStringLiteral("'9223372036854775808'") }) {
        for (const QString& field : { QStringLiteral("runtimeTicks"), QStringLiteral("resumeTicks") })
            invalid(QStringLiteral("({items:[{id:'x',%1:%2}],exhausted:true})").arg(field, ticks));
    }
    invalid(QStringLiteral("({items: [{id:'x', year:2020.5}], exhausted:true})"));
    invalid(QStringLiteral("({items: [{id:'x', year:2147483648}], exhausted:true})"));
    invalid(QStringLiteral("({items: [{id:'x', communityRating:NaN}], exhausted:true})"));
    invalid(QStringLiteral("({items: [{id:'x', title:42}], exhausted:true})"));
    invalid(QStringLiteral("({items: [{id:'x', favorite:'false'}], exhausted:true})"));
    invalid(QStringLiteral("({items: [,], exhausted:true})"));
    for (const QString& malformedList : { QStringLiteral("[null]"), QStringLiteral("[,]"), QStringLiteral("[42]"),
             QStringLiteral("Array(257).fill('genre')") })
        invalid(QStringLiteral("({items:[{id:'x',genres:%1}],exhausted:true})").arg(malformedList));
    invalid(QStringLiteral("({items: [{id:'x'},{id:'y'}], exhausted:true})"), 1);
    invalid(QStringLiteral("({items: [], exhausted:true})"), 0);
    invalid(QStringLiteral("({items: Array(1001).fill({id:'x'}), exhausted:true})"), 1001);
    invalid(QStringLiteral("({items: [{id:'x', title:'🪐'.repeat(2048)+'x'}], exhausted:true})"));
    invalid(QStringLiteral("({items: [{id:'x', overview:'x'.repeat(65537)}], exhausted:true})"));
    invalid(
        QStringLiteral("({items:Array.from({length:32},()=>({id:'x',overview:'x'.repeat(65536)})),exhausted:true})"));
    invalid(QStringLiteral("({items:[{id:'x',externalIds:{['x'.repeat(2097152)]:'id'}}],exhausted:true})"));

    const QString entry = SpoolTests::fixturePath("tests/providers/fixtures/provider.mjs");
    ScriptRuntime runtime(entry, QVariantMap {});
    QCoro::waitFor(runtime.addSource("a", { { "label", "A" } }, {}));
    QCoro::waitFor(runtime.addSource("b", { { "label", "B" } }, {}));
    auto a = runtime.callMediaPage("a", "mediaPage", { { "count", 72 } });
    auto b = runtime.callMediaPage("b", "mediaPage", { { "count", 72 } });
    const auto resultA = QCoro::waitFor(std::move(a));
    const auto resultB = QCoro::waitFor(std::move(b));
    require(resultA.items.size() == 72 && resultB.items.size() == 72, "worker delivers complete typed pages");
    require(resultA.items.front().id == resultB.items.front().id,
        "sources are isolated; the hub, not the worker, scopes overlapping IDs");
    rejects(runtime.callMediaPage("a", "mediaPage", { { "count", 4 } }, {}, 3), "invalid_result",
        "requested output bound enforced");
    rejects(runtime.callMediaPage("a", "mediaPage", { { "count", 1 } }, {}, 0), "invalid_result",
        "invalid caller bound rejected");
    testRuntimeBoundaries(runtime);
    testCancellation(runtime);
    require(QCoro::waitFor(runtime.call("b", "state")).contains("calls"),
        "small RPC path still works after typed-page validation failure/cancellation");
    require(QCoro::waitFor(runtime.callMediaPage("a", "mediaPage", { { "count", 1 } })).items.size() == 1,
        "invalid result does not kill the source");
    return 0;
}
