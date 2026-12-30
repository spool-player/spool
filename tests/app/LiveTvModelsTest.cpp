#include "TestMain.h"
#include "TestRequire.h"
#include "TestWait.h"
#include "app/LiveSessionOpener.h"
#include "app/LiveTvController.h"
#include "app/LiveTvGuideModel.h"
#include "common/AsyncTask.h"
#include "common/RequestGeneration.h"
#include "player/PlaybackReporter.h"
#include "provider/LiveTvSource.h"
#include "provider/SourceHub.h"

#include <QCoreApplication>
#include <QCoroFuture>
#include <QElapsedTimer>
#include <QPromise>
#include <QSet>
#include <QTimer>

#include <algorithm>
#include <functional>
#include <memory>
#include <stdexcept>

namespace Spool {
// The pause after a failed guide request is minutes long.
struct LiveTvModelsTestAccess {
    static QTimer& airingTimer(LiveTvController& live)
    {
        return live.m_airingTimer;
    }
};
} // namespace Spool

using namespace Spool;
using SpoolTests::require;

namespace {

constexpr qint64 kHour = 3600 * 1000LL;

// A lineup and guide source whose guide blocks answer only when the test
// says, so loading order and the in-flight cap are visible.
class FakeLiveTv final : public LiveTvSource {
public:
    struct GuideCall {
        QStringList channelIds;
        qint64 startMs = 0;
        qint64 endMs = 0;
        QString scope;
        std::shared_ptr<QPromise<std::vector<LiveProgramme>>> answer;
    };

    QHash<QString, std::vector<MovieItem>> lineups;
    QList<int> channelOffsets;
    QList<std::optional<QString>> channelCursors;
    // Pages by cursor and never says how many channels there are, as a
    // provider may: the total then reads as the rows so far.
    bool seekable = false;
    bool holdSecond = false;
    QPromise<void> second;
    bool cursorPaging = false;
    bool failChannels = false;
    std::vector<MovieItem> onNow;
    std::function<void(int offset)> pageAsked;
    std::vector<GuideCall> guideCalls;
    QStringList cancelled;
    QHash<QString, LiveGuideRange> ranges;

    QCoro::Task<PagedMovieItems> fetchChannels(
        QString accountId, int offset, int limit, LiveTvChannelQuery query, QString) override
    {
        channelOffsets.append(offset);
        channelCursors.append(query.cursor);
        if (pageAsked)
            pageAsked(offset);
        if (failChannels)
            throw std::runtime_error("http_503");
        if (offset == 100 && std::exchange(holdSecond, false)) {
            second.start();
            auto future = second.future();
            co_await qCoro(future).waitForFinished();
        }
        const std::vector<MovieItem>& all = lineups[accountId];
        PagedMovieItems page;
        for (int row = offset; row < std::min<int>(offset + limit, static_cast<int>(all.size())); ++row)
            page.items.push_back(all[size_t(row)]);
        page.totalRecordCount = static_cast<int>(all.size());
        page.seekable = seekable;
        page.startIndex = offset;
        page.limit = limit;
        page.exhausted = offset + limit >= static_cast<int>(all.size());
        if (cursorPaging) {
            page.totalRecordCount = offset + static_cast<int>(page.items.size());
            if (!page.exhausted)
                page.nextCursor = QStringLiteral("after-%1").arg(page.totalRecordCount);
        }
        co_return page;
    }

    QCoro::Task<std::vector<LiveProgramme>> fetchGuide(
        QStringList channelIds, qint64 startMs, qint64 endMs, QString scope) override
    {
        auto answer = std::make_shared<QPromise<std::vector<LiveProgramme>>>();
        answer->start();
        guideCalls.push_back({ channelIds, startMs, endMs, scope, answer });
        auto future = answer->future();
        co_return co_await qCoro(future).takeResult();
    }

    QCoro::Task<std::vector<MovieItem>> fetchOnNow(int) override
    {
        co_return onNow;
    }

    QCoro::Task<LiveGuideRange> fetchGuideRange(QString accountId) override
    {
        co_return ranges.value(accountId);
    }

    void cancelLiveTvRequests(const QString& scope) override
    {
        cancelled.append(scope);
    }
};

// Pumps events until done, for at most limitMs, and returns how long the event
// loop ran. A pause of the whole machine counts as one short turn of the loop.
qint64 pumpFor(const std::function<bool()>& done, int limitMs)
{
    QElapsedTimer turn;
    qint64 ranNs = 0;
    do {
        turn.start();
        SpoolTests::waitForEvent(done, 10);
        ranNs += std::min<qint64>(turn.nsecsElapsed(), 20'000'000);
    } while (!done() && ranNs < limitMs * 1'000'000LL);
    return ranNs / 1'000'000;
}

void settle(const std::function<bool()>& done = [] { return false; }, int limitMs = 200)
{
    SpoolTests::waitForEvent(done, limitMs);
}

// Playback whose resolve opens a live stream and whose stop report closes
// it, logging both in order. Resolves and stops can be held for the test to
// let go; a stop otherwise lands on the next turn of the event loop, as a
// provider's does.
class FakePlayback final : public PlaybackSource {
public:
    struct Held {
        PlaybackSession session;
        std::shared_ptr<QPromise<PlaybackSession>> answer;
    };

    QStringList events;
    bool holdResolves = false;
    bool holdStops = false;
    std::vector<Held> resolves;
    std::vector<std::shared_ptr<QPromise<void>>> stops;
    int sessions = 0;

    QByteArray mediaRequestHeaders() const override
    {
        return {};
    }
    QUrl mediaOrigin() const override
    {
        return {};
    }
    bool signedIn() const override
    {
        return true;
    }
    QCoro::Task<PlaybackSession> resolvePlayback(MovieItem item, bool, bool, StreamChoice) override
    {
        PlaybackSession session;
        session.itemId = item.id;
        session.itemType = item.itemType;
        session.live = true;
        session.playSessionId = QStringLiteral("ps-%1").arg(++sessions);
        events.append(QStringLiteral("open ") + item.id);
        if (!holdResolves)
            co_return session;
        auto answer = std::make_shared<QPromise<PlaybackSession>>();
        answer->start();
        resolves.push_back({ session, answer });
        auto future = answer->future();
        co_return co_await qCoro(future).takeResult();
    }
    QCoro::Task<std::vector<MediaSegment>> fetchMediaSegments(QString, QString) override
    {
        co_return {};
    }
    QCoro::Task<std::vector<MovieItem>> fetchSeriesEpisodes(QString) override
    {
        co_return {};
    }
    QCoro::Task<PlaybackReply> reportPlaybackStart(PlaybackSession, double, int, bool) override
    {
        co_return {};
    }
    QCoro::Task<PlaybackReply> reportPlaybackProgress(PlaybackSession, qint64, bool, double, int, bool) override
    {
        co_return {};
    }
    QCoro::Task<PlaybackReply> reportPlaybackStopped(PlaybackSession session, qint64, bool, double) override
    {
        events.append(QStringLiteral("close ") + session.itemId);
        auto done = std::make_shared<QPromise<void>>();
        done->start();
        if (holdStops)
            stops.push_back(done);
        else
            QTimer::singleShot(0, [done] { done->finish(); });
        auto future = done->future();
        co_await qCoro(future).waitForFinished();
        co_return {};
    }
};

void deliver(FakePlayback::Held& held)
{
    held.answer->addResult(held.session);
    held.answer->finish();
}

// The app's channel path around the parts under test: a newer play
// supersedes an older one, the playing channel is let go through its
// reporter, and an opened channel goes to the "player" (the reporter).
struct Tuner {
    FakePlayback playback;
    LiveSessionOpener opener { &playback };
    PlaybackReporter reporter { &playback };
    RequestGeneration generation;
    bool playing = false;
    QStringList played;
    std::function<void(const MovieItem&)> started;

    void play(const MovieItem& channel)
    {
        const RequestGeneration::Token token = generation.next();
        std::function<QCoro::Task<void>()> release;
        if (playing) {
            release = [this] {
                playing = false;
                return stopSettled(&reporter, &PlaybackReporter::stopSettled, reporter.stop(0, false));
            };
        }
        Async::runScoped(
            &opener,
            opener.open(channel, false, {}, std::move(release), [this, token] { return generation.isCurrent(token); }),
            [this, channel](std::optional<PlaybackSession> session) {
                if (!session)
                    return;
                reporter.start(*session, 1.0, 100, false);
                playing = true;
                played.append(session->itemId);
                if (started)
                    started(channel);
            },
            [](const std::exception_ptr&) {}, "test tune");
    }
};

void answer(FakeLiveTv::GuideCall& call, std::vector<LiveProgramme> programmes)
{
    call.answer->addResult(std::move(programmes));
    call.answer->finish();
}

void fail(FakeLiveTv::GuideCall& call)
{
    call.answer->setException(std::make_exception_ptr(std::runtime_error("network_error")));
    call.answer->finish();
}

LiveProgramme programme(const QString& id, const QString& channelId, qint64 startMs, qint64 endMs)
{
    LiveProgramme cell;
    cell.id = id;
    cell.channelId = channelId;
    cell.title = id;
    cell.startMs = startMs;
    cell.endMs = endMs;
    return cell;
}

MovieItem channel(const QString& id, const QString& number, const QString& type = QStringLiteral("TvChannel"))
{
    MovieItem item;
    item.id = id;
    item.itemType = type;
    item.title = id;
    item.channelNumber = number;
    return item;
}

QStringList channelIds(int count)
{
    QStringList ids;
    for (int i = 0; i < count; ++i)
        ids.append(QStringLiteral("acct:ch%1").arg(i));
    return ids;
}

QStringList programmeIds(const LiveTvGuideModel& guide, int row)
{
    QStringList ids;
    for (const QVariant& cell : guide.data(guide.index(row), LiveTvGuideModel::ProgrammesRole).toList())
        ids.append(cell.toMap().value(QStringLiteral("id")).toString());
    return ids;
}

void guideBlocksLoadByScreenful()
{
    FakeLiveTv source;
    LiveTvGuideModel guide(&source);
    guide.setChannels(channelIds(120));
    const qint64 slot = 100 * LiveTvGuideModel::kBlockMs;

    // A screen of 60 channels over three hours needs two blocks.
    guide.show(0, 59, slot + kHour, slot + 4 * kHour);
    require(source.guideCalls.size() == 2, "the rows on screen ask for exactly their two blocks");
    require(source.guideCalls[0].channelIds == channelIds(50) && source.guideCalls[1].channelIds.size() == 50
            && source.guideCalls[1].channelIds.constFirst() == QStringLiteral("acct:ch50"),
        "a block is fifty channels of one lineup");
    require(source.guideCalls[0].startMs == slot && source.guideCalls[0].endMs == slot + LiveTvGuideModel::kBlockMs,
        "a block is six aligned hours, whatever the window");
    require(guide.loading(), "the guide says it is loading");

    // Scrolling to the last rows wants a third block; two are in flight.
    guide.show(0, 119, slot + kHour, slot + 4 * kHour);
    require(source.guideCalls.size() == 2, "no more than two blocks load at once");
    answer(source.guideCalls[0], { programme("a", "acct:ch0", slot + kHour, slot + 2 * kHour) });
    settle([&] { return source.guideCalls.size() == 3; });
    require(source.guideCalls.size() == 3 && source.guideCalls[2].channelIds.size() == 20,
        "the waiting block starts when one lands, with the lineup's last twenty channels");
    require(programmeIds(guide, 0) == QStringList { QStringLiteral("a") }, "a landed block fills its rows");
}

// The rows on screen come from the scroll position, never from asking the
// list what is at a point: on the spacing between rows that was nothing,
// which read as every row. And however many rows are asked for, the blocks
// they need are capped, kept while shown, and each asked for once.
void guideAsksOnlyForTheScreen()
{
    FakeLiveTv source;
    LiveTvGuideModel guide(&source);
    guide.setChannels(channelIds(2000));
    const qint64 slot = 300 * LiveTvGuideModel::kBlockMs;
    const qint64 start = slot + 5 * kHour;
    const qint64 end = slot + 8 * kHour;
    const auto running = [&] {
        return std::any_of(source.guideCalls.begin(), source.guideCalls.end(),
            [](const FakeLiveTv::GuideCall& call) { return call.answer->future().isRunning(); });
    };
    const auto answerAll = [&] {
        for (int round = 0; round < 500 && (running() || guide.loading()); ++round) {
            for (auto& call : source.guideCalls) {
                if (call.answer->future().isRunning())
                    answer(call, {});
            }
            settle([&] { return running() || !guide.loading(); });
        }
    };
    const auto distinctBlocks = [&] {
        QSet<QString> keys;
        for (const auto& call : source.guideCalls)
            keys.insert(call.channelIds.constFirst() + QLatin1Char('@') + QString::number(call.startMs));
        return keys.size();
    };

    // Rows 64 px apart, 60 tall: the top edge sits on the gap after row 47,
    // and rows up to 49 show. Counting rows without the gaps would put the
    // screen in the next block.
    guide.showViewport(47 * 64 + 62, 120, 60, 4, start, end);
    answerAll();
    require(source.guideCalls.size() == 2 && source.guideCalls[0].channelIds == channelIds(50)
            && source.guideCalls[1].channelIds == channelIds(50),
        "a screen whose edge is on the spacing asks for its own block, over both six-hour slots");

    // The whole lineup at once, as a list without delegates used to ask.
    guide.show(0, 1999, start, end);
    answerAll();
    const size_t loaded = source.guideCalls.size();
    require(loaded <= size_t(LiveTvGuideModel::kMaximumBlocks) && distinctBlocks() == int(loaded),
        "the blocks one view needs are capped, and none is asked for twice");
    guide.show(0, 1999, start, end);
    answerAll();
    require(source.guideCalls.size() == loaded, "every block on screen is kept while it is shown");
}

// A block scrolled away is cancelled, so its place goes to one on screen;
// a block that fails is asked for again on its own after a growing pause,
// and the blocks waiting behind it start at once.
void guideCancelsAndRetriesBlocks()
{
    FakeLiveTv source;
    LiveTvGuideModel guide(&source);
    guide.setChannels(channelIds(200));
    const qint64 slot = 400 * LiveTvGuideModel::kBlockMs;
    const qint64 start = slot + kHour;
    const qint64 end = slot + 2 * kHour;

    guide.show(0, 10, start, end);
    require(source.guideCalls.size() == 1, "the first screen asks for its block");
    const QString first = source.guideCalls[0].scope;
    guide.show(100, 110, start, end);
    require(source.cancelled == QStringList { first } && source.guideCalls.size() == 2
            && source.guideCalls[1].channelIds.constFirst() == QStringLiteral("acct:ch100"),
        "scrolling away cancels the block, and the one on screen loads");
    answer(source.guideCalls[0], { programme("late", "acct:ch0", start, end) });
    settle();
    guide.show(0, 10, start, end);
    require(source.guideCalls.size() == 3 && programmeIds(guide, 0).isEmpty(),
        "a cancelled block's late answer never lands; showing it again asks again");

    // Two in flight; a third waits behind them.
    guide.show(0, 160, start, end);
    require(source.guideCalls.size() == 4, "no more than two blocks load at once");
    fail(source.guideCalls[3]);
    settle([&] { return source.guideCalls.size() == 5; });
    require(
        source.guideCalls.size() == 5 && source.guideCalls[4].channelIds.constFirst() == QStringLiteral("acct:ch100"),
        "a failure lets the next block on screen start at once");
    require(guide.data(guide.index(50), LiveTvGuideModel::FailedRole).toBool()
            && !guide.data(guide.index(50), LiveTvGuideModel::LoadedRole).toBool(),
        "a failed guide block is distinct from a pending one");
    answer(source.guideCalls[2], {});
    answer(source.guideCalls[4], {});
    settle([&] { return source.guideCalls.size() == 6; });
    require(
        source.guideCalls.size() == 6 && source.guideCalls[5].channelIds.constFirst() == QStringLiteral("acct:ch150"),
        "the rest of the screen loads");
    answer(source.guideCalls[5], {});
    QElapsedTimer waited;
    waited.start();
    settle([&] { return source.guideCalls.size() == 7; }, LiveTvGuideModel::kFirstRetryMs + 1000);
    require(source.guideCalls.size() == 7 && source.guideCalls[6].channelIds.constFirst() == QStringLiteral("acct:ch50")
            && waited.elapsed() >= LiveTvGuideModel::kFirstRetryMs - 200,
        "a failed block is asked for again after a pause, without a scroll");
    fail(source.guideCalls[6]);
    waited.restart();
    settle([&] { return source.guideCalls.size() == 8; }, 3 * LiveTvGuideModel::kFirstRetryMs);
    require(source.guideCalls.size() == 8 && waited.elapsed() >= 2 * LiveTvGuideModel::kFirstRetryMs - 200,
        "each failure doubles the pause");
    answer(source.guideCalls[7], { programme("back", "acct:ch50", start, end) });
    settle([&] { return !guide.loading(); });
    require(!guide.data(guide.index(50), LiveTvGuideModel::FailedRole).toBool()
            && guide.data(guide.index(50), LiveTvGuideModel::LoadedRole).toBool(),
        "a successful retry clears the failure");
    require(programmeIds(guide, 50) == QStringList { QStringLiteral("back") }, "the retried block fills its rows");
}

void largeLineup()
{
    FakeLiveTv source;
    auto& rows = source.lineups["a"];
    for (int i = 1; i <= 5000; ++i)
        rows.push_back(channel(QStringLiteral("a:%1").arg(i), QString::number(i)));
    source.seekable = true;
    source.holdSecond = true;
    ItemStateLedger ledger;
    QStringList tuned;
    LiveTvController live(&source, &ledger,
        { {}, [](const QString&) { return QStringLiteral("a"); },
            [&](const MovieItem& item, bool) { tuned.append(item.channelNumber); } });
    live.notePlaying(channel("a:1", {}));
    settle([&] { return source.channelOffsets.size() >= 3; });
    require(live.channels()->count() == 100 && live.guide()->rowCount() == 100,
        "a first page is visible while a later page waits");
    require(source.channelOffsets.size() >= 3 && source.channelOffsets.size() <= 5,
        "a seekable lineup reads a small group in parallel");
    live.enterDigit(2);
    live.enterDigit(5);
    live.enterDigit(0);
    live.enterDigit(1);
    live.commitNumber();
    require(tuned.isEmpty() && live.pendingNumber() == "2501", "a committed number waits for the list");
    source.second.finish();
    SpoolTests::waitUntil([&] { return !live.loading(); }, "large lineup finishes");
    require(live.channels()->count() == 5000 && live.guide()->rowCount() == 5000, "all five thousand rows arrive");
    require(tuned == QStringList { "2501" }, "the number entered while loading tunes once");
    tuned.clear();
    for (int digit : { 2, 5, 0, 1 })
        live.enterDigit(digit);
    require(tuned == QStringList { "2501" }, "250 does not tune before the fourth digit");
    for (int i = 5001; i <= 20001; ++i)
        rows.push_back(channel(QStringLiteral("a:%1").arg(i), QString::number(i)));
    QString warning;
    QObject::connect(&live, &LiveTvController::loadErrorToast, [&](const QString& message) { warning = message; });
    live.setAccountId("b");
    live.setAccountId("a");
    SpoolTests::waitUntil([&] { return !live.loading(); }, "bounded lineup finishes");
    require(
        live.channels()->count() == 20000 && !warning.isEmpty(), "the lineup says when it stops at twenty thousand");
}

void channelKeysAndFavorites()
{
    FakeLiveTv source;
    auto& rows = source.lineups["a"];
    rows = { channel("a:1", "1"), channel("a:21", "2.1"), channel("a:22", "2.2"), channel("a:3", "3") };
    rows[0].favorite = rows[3].favorite = true;
    ItemStateLedger ledger;
    QString tuned;
    LiveTvController live(&source, &ledger,
        { {}, [](const QString&) { return QStringLiteral("a"); },
            [&](const MovieItem& item, bool) { tuned = item.channelNumber; } });
    source.failChannels = true;
    live.notePlaying(channel("a:1", {}));
    settle([&] { return !live.loading(); });
    source.failChannels = false;
    require(live.channelUp(), "a channel key retries a missing lineup");
    settle([&] { return !live.loading(); });
    require(live.targetChannel().id == "a:21", "the waiting channel key steps from the playing channel");
    live.cancelPending();
    live.setFavoritesOnly(true);
    require(live.channels()->count() == 2 && live.channelUp() && live.targetChannel().id == "a:3",
        "channel up from a favourite walks favourites");
    live.cancelPending();
    live.enterDigit(2);
    live.commitNumber();
    require(tuned == "2.1", "a major number finds the first subchannel even outside favourites");
    live.notePlaying(rows[1]);
    require(live.channelUp() && live.targetChannel().id == "a:22", "a non-favourite steps through the whole lineup");
    live.cancelPending();
    live.setAccountId({});
    source.failChannels = true;
    live.setAccountId("a");
    settle([&] { return !live.loading(); });
    source.failChannels = false;
    live.enterDigit(3);
    live.commitNumber();
    settle([&] { return !live.loading(); });
    require(tuned == "3", "digits retry a missing lineup too");
    rows.push_back(channel("a:0", "0"));
    live.setAccountId({});
    live.setAccountId("a");
    settle([&] { return !live.loading(); });
    live.enterDigit(0);
    require(tuned == "0", "a real channel zero takes precedence over recall");
}

void playingProgramme()
{
    FakeLiveTv source;
    source.lineups["a"] = { channel("a:1", "1"), channel("a:2", "2"), channel("a:3", "3") };
    ItemStateLedger ledger;
    LiveTvController live(
        &source, &ledger, { {}, [](const QString&) { return QStringLiteral("a"); }, [](const MovieItem&, bool) {} });
    live.notePlaying(channel("a:1", {}));
    settle([&] { return !live.loading(); });
    require(live.targetChannel().channelNumber == "1", "the lineup completes a channel started from On now");
    const auto before = source.guideCalls.size();
    live.channelUp();
    live.channelUp();
    settle([&] { return source.guideCalls.size() > before; }, 3000);
    require(source.guideCalls.size() == before + 1 && source.guideCalls.back().channelIds == QStringList { "a:3" },
        "a burst asks only for the programme on the settled channel");
    const auto now = QDateTime::currentMSecsSinceEpoch();
    answer(source.guideCalls.back(), { programme("first", "a:3", now - 60000, now + 3000) });
    SpoolTests::waitUntil([&] { return live.targetChannel().airingTitle == "first"; }, "the guide fills the banner");
    SpoolTests::waitUntil([&] { return source.guideCalls.size() == before + 2; }, "the programme end asks again");
    answer(source.guideCalls.back(), { programme("next", "a:3", now + 3000, now + 600000) });
    SpoolTests::waitUntil([&] { return live.targetChannel().airingTitle == "next"; }, "the banner moves on");
}

// A lineup is paged until the source says it is done, whatever its totals
// say, and a source paging by cursor is handed the cursor back.
void lineupPagesUntilExhausted()
{
    FakeLiveTv source;
    source.cursorPaging = true;
    std::vector<MovieItem> lineup;
    for (int i = 0; i < 250; ++i)
        lineup.push_back(channel(QStringLiteral("a:ch%1").arg(i), QString::number(i + 1)));
    source.lineups.insert(QStringLiteral("a"), lineup);
    ItemStateLedger ledger;
    LiveTvController live(&source, &ledger,
        { [] { return QVariantList { QVariantMap { { QStringLiteral("id"), QStringLiteral("a") } } }; },
            [](const QString& id) { return id.section(QLatin1Char(':'), 0, 0); }, [](const MovieItem&, bool) {} });
    live.refresh();
    settle([&] { return !live.loading(); });
    require(live.channels()->count() == 250 && source.channelOffsets == QList<int> { 0, 100, 200 },
        "a lineup without a total is paged to its end");
    require(source.channelCursors
            == QList<std::optional<QString>> { std::nullopt, QStringLiteral("after-100"), QStringLiteral("after-200") },
        "each page asks after the cursor the last one gave");
}

// Two people can share a television. What one of them has must be gone before
// the other's own has loaded, and when it cannot load.
void channelsStayWithTheirAccount()
{
    const QString a = QStringLiteral("aaaaaaaa-0000-4000-8000-000000000001");
    const QString b = QStringLiteral("bbbbbbbb-0000-4000-8000-000000000002");
    const auto on = [](const QString& account, const char *id, const char *number) {
        return channel(SourceHub::scoped(account, QLatin1String(id)), QLatin1String(number));
    };
    FakeLiveTv source;
    source.lineups.insert(a, { on(a, "one", "1"), on(a, "two", "2") });
    source.lineups.insert(b, { on(b, "one", "1") });
    source.onNow = { on(a, "one", "1"), on(b, "one", "1") };
    QStringList offering { a, b };
    QStringList tuned;
    ItemStateLedger ledger;
    LiveTvController live(&source, &ledger,
        { [&] {
             QVariantList accounts;
             for (const QString& id : offering)
                 accounts.append(QVariantMap { { "id", id } });
             return accounts;
         },
            [&](const QString& id) { return SourceHub::belongsTo(id, a) ? a : b; },
            [&](const MovieItem& item, bool) { tuned.append(item.id); } });
    live.refresh();
    live.refreshOnNow();
    settle([&] { return !live.loading() && live.onNow()->count() == 2; });
    live.notePlaying(on(a, "one", "1"));
    live.notePlaying(on(a, "two", "2"));
    source.failChannels = true;
    const auto shows
        = [&](int channels) { return live.channels()->count() == channels && live.guide()->rowCount() == channels; };

    // A refresh that fails leaves an account its own channels.
    live.refresh();
    settle([&] { return !live.loading(); });
    require(shows(2) && !live.loadFailed(), "a failed refresh keeps the lineup it was to refresh");
    live.setAccountId(b);
    require(shows(0), "another account does not start out with them");
    settle([&] { return !live.loading(); });
    require(shows(0) && live.loadFailed(), "nor get them when its own cannot load");

    source.failChannels = false;
    live.setAccountId(a);
    settle([&] { return !live.loading(); });
    require(shows(2), "they are back with their account");
    offering.removeFirst();
    live.dropAccount(a);
    require(shows(0) && !live.loading() && live.guideEndMs() == 0, "an account that goes takes its lineup along");
    require(live.onNow()->count() == 1 && live.onNow()->get(0).id == on(b, "one", "1").id,
        "and its part of On Now, no more");
    require(live.targetChannel().id.isEmpty() && !live.lastChannel() && tuned.isEmpty(),
        "and leaves no channel to go back to");
}

// Changes to earlier pages survive the arrival of later ones.
void changesWhileALineupLoads()
{
    FakeLiveTv source;
    std::vector<MovieItem> lineup;
    for (int i = 0; i < 150; ++i)
        lineup.push_back(channel(QStringLiteral("a:ch%1").arg(i), QString::number(i + 1)));
    source.lineups.insert("a", lineup);
    ItemStateLedger ledger;
    source.pageAsked = [&](int offset) {
        if (offset == 0)
            return;
        ledger.publish("a:ch3", { .favorite = true }, true);
        ledger.publish("a:ch4", { .favorite = true }, false);
    };
    LiveTvController live(&source, &ledger,
        { [] { return QVariantList { QVariantMap { { "id", "a" } } }; },
            [](const QString& id) { return id.section(QLatin1Char(':'), 0, 0); }, [](const MovieItem&, bool) {} });
    live.refresh();
    settle([&] { return !live.loading(); });
    require(live.channels()->count() == 150 && live.channels()->get(3).favorite,
        "a heart set while the later pages load is on its channel");
    require(live.channels()->get(4).favorite, "and so is one its source announces");
}

void guideJoinsBlockEdges()
{
    FakeLiveTv source;
    LiveTvGuideModel guide(&source);
    guide.setChannels(channelIds(3));
    const qint64 edge = 200 * LiveTvGuideModel::kBlockMs;
    guide.show(0, 2, edge - kHour, edge + kHour);
    require(source.guideCalls.size() == 2, "a window across a block edge needs both blocks");
    LiveProgramme across = programme("across", "acct:ch1", edge - 30 * 60 * 1000, edge + 30 * 60 * 1000);
    across.thumbTag = QStringLiteral("still");
    answer(source.guideCalls[0], { programme("before", "acct:ch1", edge - kHour, edge - 30 * 60 * 1000), across });
    answer(source.guideCalls[1], { across, programme("after", "acct:ch1", edge + 30 * 60 * 1000, edge + kHour) });
    settle([&] { return !guide.loading(); });
    require(programmeIds(guide, 1)
            == QStringList { QStringLiteral("before"), QStringLiteral("across"), QStringLiteral("after") },
        "a programme across the edge shows once, in start order");
    require(guide.programmeAt(1, edge).value(QStringLiteral("thumbTag")) == across.thumbTag,
        "a sheet can show the programme picture before the details arrive");
    require(guide.programmeAt(1, edge).value(QStringLiteral("id")) == QStringLiteral("across")
            && guide.adjacentProgramme(1, edge, 1).value(QStringLiteral("id")) == QStringLiteral("after")
            && guide.adjacentProgramme(1, edge, -1).value(QStringLiteral("id")) == QStringLiteral("before"),
        "focus moves a programme at a time across the edge");
    require(programmeIds(guide, 0).isEmpty() && guide.programmeAt(0, edge).isEmpty(),
        "a channel's row never shows another channel's programmes");
}

void guideOverlappingProgrammes()
{
    FakeLiveTv source;
    LiveTvGuideModel guide(&source);
    guide.setChannels(channelIds(1));
    const qint64 start = 200 * LiveTvGuideModel::kBlockMs;
    const qint64 next = start + kHour;
    guide.show(0, 0, start, next + kHour);
    answer(source.guideCalls[0],
        { programme("early", "acct:ch0", start, next + 300000), programme("late", "acct:ch0", next, next + kHour) });
    settle([&] { return !guide.loading(); });
    const auto id = QStringLiteral("id");
    require(guide.programmeAt(0, next).value(id) == QStringLiteral("late")
            && guide.adjacentProgramme(0, start, 1).value(id) == QStringLiteral("late")
            && guide.adjacentProgramme(0, next, -1).value(id) == QStringLiteral("early"),
        "the later show owns the overlap and both neighbours are reachable");
}

void guideKeepsRecentBlocks()
{
    FakeLiveTv source;
    LiveTvGuideModel guide(&source);
    guide.setChannels(channelIds(1));
    const auto showSlot = [&](qint64 slot) {
        guide.show(0, 0, slot * LiveTvGuideModel::kBlockMs, slot * LiveTvGuideModel::kBlockMs + kHour);
        for (auto& call : source.guideCalls) {
            if (call.answer->future().isRunning())
                answer(call, {});
        }
        settle([&] { return !guide.loading(); });
    };
    for (qint64 slot = 0; slot <= LiveTvGuideModel::kMaximumBlocks; ++slot)
        showSlot(slot);
    const size_t loaded = source.guideCalls.size();
    require(loaded == size_t(LiveTvGuideModel::kMaximumBlocks + 1), "each new window loads its block once");
    showSlot(LiveTvGuideModel::kMaximumBlocks);
    require(source.guideCalls.size() == loaded, "a block shown recently is kept");
    showSlot(0);
    require(source.guideCalls.size() == loaded + 1, "past the limit, the least recently shown block is dropped");

    // A new lineup drops everything, including answers still on their way.
    guide.show(0, 0, 500 * LiveTvGuideModel::kBlockMs, 500 * LiveTvGuideModel::kBlockMs + kHour);
    auto& late = source.guideCalls.back();
    guide.setChannels({ QStringLiteral("acct:other") });
    answer(late,
        { programme(
            "stale", "acct:other", 500 * LiveTvGuideModel::kBlockMs, 500 * LiveTvGuideModel::kBlockMs + kHour) });
    settle();
    require(programmeIds(guide, 0).isEmpty(), "an answer for the old lineup never lands in the new one");
}

void lineupZappingAndNumbers()
{
    FakeLiveTv source;
    std::vector<MovieItem> lineup;
    for (int i = 0; i < 220; ++i)
        lineup.push_back(channel(QStringLiteral("a:ch%1").arg(i), QString::number(i + 1)));
    lineup.back().channelNumber = QStringLiteral("11.1");
    lineup[5] = channel(QStringLiteral("a:program"), {}, QStringLiteral("TvProgram"));
    source.lineups.insert(QStringLiteral("a"), lineup);
    source.lineups.insert(QStringLiteral("b"), { channel(QStringLiteral("b:one"), QStringLiteral("1")) });
    source.ranges.insert(QStringLiteral("a"), { 1000, 5000 });
    source.ranges.insert(QStringLiteral("b"), { 1000, 9000 });
    std::vector<QString> tuned;
    ItemStateLedger ledger;
    LiveTvController live(&source, &ledger,
        { [] {
             return QVariantList { QVariantMap { { QStringLiteral("id"), QStringLiteral("a") } },
                 QVariantMap { { QStringLiteral("id"), QStringLiteral("b") } } };
         },
            [](const QString& id) { return id.section(QLatin1Char(':'), 0, 0); },
            [&](const MovieItem& item, bool) { tuned.push_back(item.id); } });
    live.refresh();
    settle([&] { return !live.loading(); });
    require(live.accountId() == QStringLiteral("a") && source.channelOffsets == QList<int> { 0, 100, 200 },
        "the first Live TV account's lineup loads a page at a time");
    require(live.channels()->count() == 219 && live.guide()->rowCount() == 219,
        "the lineup and the guide hold only its channels");
    require(live.guideEndMs() == 5000, "the guide reaches as far as the account's guide data");

    require(!live.channelUp(), "with nothing playing there is no channel to move from");
    live.notePlaying(live.channels()->movieAt(0));
    require(live.channelDown() && tuned.empty() && live.targetChannel().id == QStringLiteral("a:ch219"),
        "down from the first channel wraps, and waits for more presses");
    settle([&] { return !tuned.empty(); }, 10000);
    require(tuned.size() == 1 && tuned.back() == QStringLiteral("a:ch219"), "the channel pressed to tunes once");
    live.notePlaying(live.channels()->movieAt(218));
    require(live.channelUp(), "up from the last channel");
    settle([&] { return tuned.size() == 2; }, 10000);
    require(tuned.back() == QStringLiteral("a:ch0"), "up from the last channel wraps");
    require(live.lastChannel() && tuned.back() == QStringLiteral("a:ch0"), "last channel goes back to the one before");

    tuned.clear();
    live.enterDigit(0);
    require(tuned.empty() && live.pendingNumber() == QStringLiteral("0"), "zero waits for more digits");
    require(live.commitNumber() && tuned.size() == 1 && tuned.back() == QStringLiteral("a:ch0"),
        "zero recalls the previous channel");
    live.notePlaying(live.channels()->movieAt(0));
    live.enterDigit(0);
    require(live.commitNumber() && tuned.back() == QStringLiteral("a:ch219"), "zero switches back again");

    tuned.clear();
    live.enterDigit(1);
    live.enterDigit(2);
    require(tuned.empty() && live.pendingNumber() == QStringLiteral("12"),
        "a number that starts others waits for more digits");
    live.enterDigit(0);
    require(tuned.size() == 1 && tuned.back() == QStringLiteral("a:ch119") && live.pendingNumber().isEmpty(),
        "a number no other starts with tunes at once");
    QString missing;
    QObject::connect(&live, &LiveTvController::numberNotFound, [&](const QString& number) { missing = number; });
    live.enterDigit(0);
    live.enterDigit(0);
    live.enterDigit(7);
    require(!live.commitNumber() && missing == QStringLiteral("007") && tuned.size() == 1,
        "a number no channel has tunes nothing and says so");

    int selected = -1;
    QObject::connect(&live, &LiveTvController::channelSelected, [&](int row) { selected = row; });
    live.enterDigit(1, true);
    live.enterDigit(2, true);
    require(selected < 0 && live.pendingNumber() == QStringLiteral("12"), "guide digits wait for a longer number");
    live.enterDigit(0, true);
    require(selected == 118 && tuned.size() == 1, "guide numbers select a lineup row without tuning");
    live.enterDigit(1, true);
    live.cancelNumber();
    require(!live.commitNumber() && selected == 118, "leaving the guide drops incomplete numbers");

    live.enterDigit(1, true);
    live.enterDigit(1, true);
    live.enterSeparator();
    live.enterDigit(1, true);
    require(selected == 218 && tuned.size() == 1, "11.1 selects the subchannel without tuning");

    // Zapping walks the playing channel's own lineup.
    live.notePlaying(channel(QStringLiteral("b:one"), QStringLiteral("1")));
    settle([&] { return !live.loading(); });
    require(live.accountId() == QStringLiteral("b") && live.channels()->count() == 1,
        "a channel from another account brings its lineup");
    require(live.guideEndMs() == 9000, "and that account's guide range");
}

std::vector<MovieItem> twentyChannels(FakeLiveTv& source, LiveTvController& live)
{
    std::vector<MovieItem> lineup;
    for (int i = 0; i < 20; ++i)
        lineup.push_back(channel(QStringLiteral("a:ch%1").arg(i), QString::number(i + 1)));
    source.lineups.insert(QStringLiteral("a"), lineup);
    live.refresh();
    settle([&] { return !live.loading(); });
    return lineup;
}

LiveTvController::Hooks tunerHooks(Tuner& tuner)
{
    return { [] { return QVariantList { QVariantMap { { QStringLiteral("id"), QStringLiteral("a") } } }; },
        [](const QString& id) { return id.section(QLatin1Char(':'), 0, 0); },
        [&tuner](const MovieItem& item, bool) { tuner.play(item); } };
}

void zapPressesGather()
{
    FakeLiveTv source;
    Tuner tuner;
    ItemStateLedger ledger;
    LiveTvController live(&source, &ledger, tunerHooks(tuner));
    tuner.started = [&](const MovieItem& item) { live.notePlaying(item); };
    twentyChannels(source, live);
    live.playChannel(0);
    settle([&] { return tuner.played.size() == 1; });
    tuner.playback.events.clear();

    QStringList targets;
    for (int press = 0; press < 3; ++press) {
        require(live.channelUp(), "channel up moves on");
        targets.append(live.targetChannel().id);
    }
    require(targets == QStringList { QStringLiteral("a:ch1"), QStringLiteral("a:ch2"), QStringLiteral("a:ch3") },
        "each press steps from the channel last asked for, and the banner can show it");
    require(tuner.playback.events.isEmpty(), "presses gather before anything resolves");
    settle([&] { return tuner.played.size() == 2; }, 2000);
    require(tuner.playback.events == QStringList { QStringLiteral("close a:ch0"), QStringLiteral("open a:ch3") },
        "three quick presses resolve one channel, three on, after closing the one playing");

    // Presses while a channel is still resolving step on from it, and the
    // channel they leave behind is closed once it opens.
    tuner.playback.events.clear();
    tuner.playback.holdResolves = true;
    require(live.channelUp(), "channel up during playback");
    settle([&] { return tuner.playback.resolves.size() == 1; }, 2000);
    require(live.channelUp() && live.channelUp() && live.targetChannel().id == QStringLiteral("a:ch6"),
        "presses during a resolve step from the channel resolving, not the one playing");
    settle([] { return false; }, 700);
    require(tuner.playback.resolves.size() == 1, "the next channel waits while an earlier one is still opening");
    deliver(tuner.playback.resolves[0]);
    settle([&] { return tuner.playback.resolves.size() == 2; }, 2000);
    require(tuner.playback.events
            == QStringList { QStringLiteral("close a:ch3"), QStringLiteral("open a:ch4"), QStringLiteral("close a:ch4"),
                QStringLiteral("open a:ch6") },
        "a superseded channel is closed before the newer one opens");
    deliver(tuner.playback.resolves[1]);
    settle([&] { return tuner.played.size() == 3; });
    require(tuner.played.back() == QStringLiteral("a:ch6"), "only the channel settled on plays");
}

void releaseComesFirst()
{
    FakeLiveTv source;
    Tuner tuner;
    ItemStateLedger ledger;
    LiveTvController live(&source, &ledger, tunerHooks(tuner));
    tuner.started = [&](const MovieItem& item) { live.notePlaying(item); };
    twentyChannels(source, live);
    live.playChannel(0);
    settle([&] { return tuner.played.size() == 1; });
    tuner.playback.events.clear();

    tuner.playback.holdStops = true;
    live.playChannel(1);
    settle([] { return false; }, 300);
    require(tuner.playback.events == QStringList { QStringLiteral("close a:ch0") },
        "the next channel does not open while the playing one is closing");
    tuner.playback.stops[0]->finish();
    settle([&] { return tuner.played.size() == 2; });
    require(tuner.playback.events == QStringList { QStringLiteral("close a:ch0"), QStringLiteral("open a:ch1") },
        "it opens once the playing channel has closed");

    // A close that never answers holds the next channel back only so long.
    tuner.playback.events.clear();
    QElapsedTimer waited;
    waited.start();
    live.playChannel(2);
    const qint64 ran = pumpFor([&] { return tuner.played.size() == 3; }, LiveSessionOpener::kReleaseWaitMs + 1000);
    require(tuner.played.size() == 3 && waited.elapsed() >= LiveSessionOpener::kReleaseWaitMs - 50
            && ran < LiveSessionOpener::kReleaseWaitMs + 1000,
        "a close that never answers delays the next channel by the bounded wait");
    require(tuner.playback.events == QStringList { QStringLiteral("close a:ch1"), QStringLiteral("open a:ch2") },
        "and the close was still asked for first");
    for (const auto& stop : tuner.playback.stops) {
        if (!stop->future().isFinished())
            stop->finish();
    }
    settle();
}

// A channel that takes longer to open than the release bound is waited for,
// not cut off: resolving the next one sooner would leave the slow one holding
// a tuner that nothing closes.
void slowOpensAreWaitedFor()
{
    FakeLiveTv source;
    Tuner tuner;
    ItemStateLedger ledger;
    LiveTvController live(&source, &ledger, tunerHooks(tuner));
    tuner.started = [&](const MovieItem& item) { live.notePlaying(item); };
    twentyChannels(source, live);
    live.playChannel(0);
    settle([&] { return tuner.played.size() == 1; });
    tuner.playback.events.clear();

    tuner.playback.holdResolves = true;
    live.playChannel(1);
    settle([&] { return tuner.playback.resolves.size() == 1; }, 2000);
    live.playChannel(2);
    settle([] { return false; }, LiveSessionOpener::kReleaseWaitMs + 500);
    require(
        tuner.playback.resolves.size() == 1, "a channel still opening after the release bound holds the next one back");
    deliver(tuner.playback.resolves[0]);
    settle([&] { return tuner.playback.resolves.size() == 2; }, 2000);
    require(tuner.playback.events
            == QStringList { QStringLiteral("close a:ch0"), QStringLiteral("open a:ch1"), QStringLiteral("close a:ch1"),
                QStringLiteral("open a:ch2") },
        "once it answers it is closed, and then the next channel opens");
    deliver(tuner.playback.resolves[1]);
    settle([&] { return tuner.played.size() == 2; });
    require(tuner.played.back() == QStringLiteral("a:ch2"), "and the next channel plays");
}

// A zap that never got there leaves the playing channel to step from once
// it is played again.
void replayedChannelIsSteppedFrom()
{
    FakeLiveTv source;
    std::vector<QString> tuned;
    ItemStateLedger ledger;
    LiveTvController live(&source, &ledger,
        { [] { return QVariantList { QVariantMap { { QStringLiteral("id"), QStringLiteral("a") } } }; },
            [](const QString& id) { return id.section(QLatin1Char(':'), 0, 0); },
            [&](const MovieItem& item, bool) { tuned.push_back(item.id); } });
    const std::vector<MovieItem> lineup = twentyChannels(source, live);
    live.notePlaying(lineup[5]);
    require(live.channelUp(), "channel up");
    settle([&] { return !tuned.empty(); }, 10000);
    require(tuned.back() == QStringLiteral("a:ch6") && live.targetChannel().id == QStringLiteral("a:ch6"),
        "the zap tunes the next channel");
    live.notePlaying(lineup[5]);
    require(live.targetChannel().id == QStringLiteral("a:ch5"),
        "a zap that failed leaves the banner on the channel played again");
    require(live.channelUp() && live.targetChannel().id == QStringLiteral("a:ch6"), "and the next press steps from it");
}

void abandonedSessionsClose()
{
    FakePlayback playback;
    LiveSessionOpener opener(&playback);
    PlaybackSession session;
    session.itemId = QStringLiteral("a:ch7");
    session.live = true;
    {
        LiveSessionClaim claim(&opener, session);
    }
    {
        LiveSessionClaim claim(&opener, session);
        claim.handOff();
    }
    PlaybackSession recording = session;
    recording.live = false;
    {
        LiveSessionClaim claim(&opener, recording);
    }
    settle();
    require(playback.events == QStringList { QStringLiteral("close a:ch7") },
        "a live session that never reaches the player is closed, one handed to it is not");
}

void lineupFailureStates()
{
    FakeLiveTv source;
    MovieItem ch;
    ch.id = QStringLiteral("a:ch0");
    ch.title = QStringLiteral("News");
    ch.channelNumber = QStringLiteral("101");
    ch.itemType = QStringLiteral("TvChannel");
    source.lineups[QStringLiteral("a")] = { ch };
    source.failChannels = true;

    ItemStateLedger ledger;
    LiveTvController live(&source, &ledger,
        { [] { return QVariantList { QVariantMap { { QStringLiteral("id"), QStringLiteral("a") } } }; },
            [](const QString& id) { return id.section(QLatin1Char(':'), 0, 0); }, [](const MovieItem&, bool) {} });
    QStringList toasts;
    QObject::connect(&live, &LiveTvController::loadErrorToast, [&](const QString& msg) { toasts.append(msg); });

    live.refresh();
    settle([&] { return !live.loading(); }, 1000);
    require(live.loadFailed() && !live.loadError().isEmpty() && live.channels()->count() == 0 && toasts.isEmpty(),
        "empty lineup failure sets loadFailed and loadError without toast");

    source.failChannels = false;
    live.refresh();
    settle([&] { return !live.loading() && live.channels()->count() == 1; }, 1000);
    require(!live.loadFailed() && live.loadError().isEmpty() && live.channels()->count() == 1,
        "retry that succeeds clears loadFailed and populates channels");

    source.failChannels = true;
    live.refresh();
    settle([&] { return !live.loading(); }, 1000);
    require(!live.loadFailed() && live.channels()->count() == 1 && toasts.size() == 1 && !toasts.first().isEmpty(),
        "failed refresh over existing channels keeps channels and emits an error toast");
}

LiveTvController::Hooks oneAccount(QStringList *tuned = nullptr)
{
    return { [] { return QVariantList { QVariantMap { { QStringLiteral("id"), QStringLiteral("a") } } }; },
        [](const QString& id) { return id.section(QLatin1Char(':'), 0, 0); },
        [tuned](const MovieItem& item, bool) {
            if (tuned)
                tuned->append(item.channelNumber);
        } };
}

void addChannels(FakeLiveTv& source, int count)
{
    source.seekable = true;
    for (int i = 1; i <= count; ++i)
        source.lineups["a"].push_back(channel(QStringLiteral("a:%1").arg(i), QString::number(i)));
}

// A television stops earlier, and says so.
void televisionLineupLimit()
{
    FakeLiveTv source;
    addChannels(source, 250);
    ItemStateLedger ledger;
    auto hooks = oneAccount();
    hooks.maximumChannels = 150;
    LiveTvController live(&source, &ledger, hooks);
    QStringList notices;
    QObject::connect(&live, &LiveTvController::loadErrorToast, [&](const QString& text) { notices.append(text); });
    live.refresh();
    settle([&] { return !live.loading(); }, 2000);
    require(live.channels()->count() == 150 && notices.size() == 1 && notices.first().contains("150"),
        "a lineup past the device's limit is cut there with a notice");
}

// The same account read again: what is on screen stays until all of it is in,
// and for good when the reading fails.
void lineupReadAgain()
{
    FakeLiveTv source;
    addChannels(source, 250);
    QStringList tuned;
    ItemStateLedger ledger;
    LiveTvController live(&source, &ledger, oneAccount(&tuned));
    live.notePlaying(channel("a:180", {}));
    settle([&] { return !live.loading(); }, 2000);
    int resets = 0;
    QObject::connect(live.guide(), &QAbstractItemModel::modelReset, [&] { ++resets; });
    source.holdSecond = true;
    source.channelOffsets.clear();
    live.refresh();
    settle([&] { return source.channelOffsets.size() >= 4; });
    require(live.loading() && live.channels()->count() == 250 && live.rowOfChannel("a:180") == 179 && resets == 0,
        "the first page of a new reading leaves the lineup and the guide alone");
    ledger.publish("a:3", { .favorite = true }, false);
    live.enterDigit(2);
    live.enterDigit(4);
    live.enterDigit(9);
    require(tuned == QStringList { "249" }, "a number tunes from the old list while it is read again");
    live.notePlaying(channel("a:250", {}));
    require(live.channelUp() && live.targetChannel().id == "a:1", "and the last channel steps to the first");
    live.cancelPending();
    source.second.finish();
    settle([&] { return !live.loading(); }, 2000);
    require(live.channels()->count() == 250 && resets == 0 && live.channels()->get(2).favorite,
        "a heart announced while the list was read again is on its channel");

    source.pageAsked = [](int offset) {
        if (offset == 100)
            throw std::runtime_error("http_503");
    };
    live.refresh();
    settle([&] { return !live.loading(); }, 2000);
    require(live.channels()->count() == 250 && resets == 0, "a reading that fails half way keeps the old list");
    live.notePlaying(channel("a:180", {}));
    source.channelOffsets.clear();
    require(live.channelUp() && live.targetChannel().id == "a:181" && source.channelOffsets.isEmpty(),
        "and a channel key steps in it without asking again");
}

// Keys work with the channels that are there. Only one that is not waits.
void keysWhileALineupLoads()
{
    FakeLiveTv source;
    addChannels(source, 250);
    QStringList tuned;
    ItemStateLedger ledger;
    LiveTvController live(&source, &ledger, oneAccount(&tuned));
    const auto waits = [&] { return live.property("waitingForChannels").toBool(); };
    source.holdSecond = true;
    live.notePlaying(channel("a:20", {}));
    settle([&] { return live.channels()->count() == 100; });
    require(live.loading() && live.channelUp() && live.targetChannel().id == "a:21",
        "a channel key steps between channels that are there");
    live.cancelPending();
    live.enterDigit(1);
    live.enterDigit(2);
    require(tuned.isEmpty() && !waits(), "a longer number may still arrive");
    settle([&] { return !tuned.isEmpty(); }, LiveTvController::kNumberEntryMs + 1000);
    require(tuned == QStringList { "12" }, "after the pause a number that is there tunes");
    live.cancelPending();
    for (int digit : { 1, 8, 0 })
        live.enterDigit(digit);
    require(live.commitNumber() && live.pendingNumber() == "180" && waits(),
        "a number that is not there yet waits for the rest and says so");
    live.cancelNumber();
    require(!waits(), "until it is taken back");
    live.notePlaying(channel("a:100", {}));
    require(live.channelUp() && waits() && live.targetChannel().id == "a:100", "so does a step past the last channel");
    source.second.finish();
    settle([&] { return !live.loading(); }, 2000);
    require(!waits() && live.targetChannel().id == "a:101", "which is taken once its channel is in");
}

// Two quick presses over the end of the part that is there, the rest slower than a press settles.
void stepsAcrossTheLoadedEnd()
{
    {
        FakeLiveTv source;
        addChannels(source, 250);
        QStringList tuned;
        ItemStateLedger ledger;
        LiveTvController live(&source, &ledger, oneAccount(&tuned));
        source.holdSecond = true;
        live.notePlaying(channel("a:99", {}));
        settle([&] { return live.channels()->count() == 100; }, 2000);
        require(live.channelUp() && live.channelUp() && live.waitingForChannels(), "a step is held");
        live.enterDigit(2, false);
        require(!live.stepping() && !live.waitingForChannels(), "a digit abandons the held step");
        source.second.finish();
        live.enterDigit(3, false);
        live.commitNumber();
        // The page still has to land: the fake source must outlive it.
        settle([&] { return !live.loading(); }, 2000);
        require(!live.loading() && tuned == QStringList { "23" }, "only the number is tuned");
    }
    for (const bool fails : { false, true }) {
        FakeLiveTv source;
        addChannels(source, 250);
        QStringList tuned;
        ItemStateLedger ledger;
        LiveTvController live(&source, &ledger, oneAccount(&tuned));
        source.holdSecond = true;
        live.notePlaying(channel("a:99", {}));
        settle([&] { return live.channels()->count() == 100; }, 2000);
        require(live.channelUp() && live.channelUp(), "two quick presses");
        settle([] { return false; }, LiveTvController::kZapSettleMs * 2);
        require(tuned.isEmpty() && live.stepping() && live.waitingForChannels(),
            "the channel in between is not tuned while the second waits");
        if (fails)
            source.second.setException(std::make_exception_ptr(std::runtime_error("http_503")));
        source.second.finish();
        settle([&] { return !tuned.isEmpty(); }, 5000);
        require(tuned == QStringList { fails ? "100" : "101" },
            fails ? "without the rest the step that was there counts" : "both presses count");
        require(!live.stepping() && !live.waitingForChannels(), "and nothing waits any more");
    }
}

// A first reading that breaks off leaves a list that keys can use.
void keysInAnIncompleteLineup()
{
    FakeLiveTv source;
    addChannels(source, 250);
    source.pageAsked = [](int offset) {
        if (offset == 100)
            throw std::runtime_error("http_503");
    };
    QStringList tuned;
    ItemStateLedger ledger;
    LiveTvController live(&source, &ledger, oneAccount(&tuned));
    live.notePlaying(channel("a:20", {}));
    settle([&] { return !live.loading(); }, 2000);
    require(live.channels()->count() == 100, "the pages before the failed one stay");
    source.channelOffsets.clear();
    require(live.channelUp() && live.channelUp() && live.targetChannel().id == "a:22",
        "channel keys step in what is there");
    settle([&] { return !tuned.isEmpty(); }, 2000);
    require(tuned == QStringList { "22" } && source.channelOffsets.isEmpty(), "without reading the list again");
    source.pageAsked = {};
    live.cancelPending();
    live.notePlaying(channel("a:1", {}));
    require(live.channelDown(), "a step to a channel that is not there");
    settle([&] { return live.targetChannel().id == "a:250"; }, 2000);
    require(live.targetChannel().id == "a:250", "reads the list again and gets there");
}

// A gap in the guide or one failed request is not the end of the evening.
void programmeAfterAGap()
{
    FakeLiveTv source;
    source.lineups["a"] = { channel("a:1", "1") };
    ItemStateLedger ledger;
    LiveTvController live(&source, &ledger, oneAccount());
    live.notePlaying(channel("a:1", {}));
    settle([&] { return !live.loading() && !source.guideCalls.empty(); });
    const auto asked = source.guideCalls.size();
    const auto now = QDateTime::currentMSecsSinceEpoch();
    require(source.guideCalls.back().endMs >= now + 3 * kHour, "the banner asks for the next few hours");
    answer(source.guideCalls.back(), { programme("next", "a:1", now + 1500, now + kHour) });
    settle([&] { return source.guideCalls.size() > asked; }, 6000);
    require(source.guideCalls.size() == asked + 1, "after a gap the banner asks again as the next programme starts");
    fail(source.guideCalls.back());
    settle();
    const int wait = LiveTvModelsTestAccess::airingTimer(live).remainingTime();
    require(wait > 60 * 1000 && wait < 10 * 60 * 1000, "a failed request is tried again after some minutes");
    LiveTvModelsTestAccess::airingTimer(live).start(0);
    settle([&] { return source.guideCalls.size() > asked + 1; });
    require(source.guideCalls.size() == asked + 2, "by asking again");
}

// With the filter on, a heart taken away takes its row and nothing else.
void favouriteRowLeaves()
{
    FakeLiveTv source;
    addChannels(source, 80);
    for (int row = 0; row < 30; ++row)
        source.lineups["a"][size_t(row)].favorite = true;
    ItemStateLedger ledger;
    LiveTvController live(&source, &ledger, oneAccount());
    live.notePlaying(channel("a:8", {}));
    settle([&] { return !live.loading(); });
    live.setFavoritesOnly(true);
    const qint64 start = 1000 * kHour;
    live.guide()->show(0, 9, start, start + kHour);
    settle([&] { return source.guideCalls.size() == 2; });
    answer(source.guideCalls.back(), { programme("on 9", "a:9", start, start + kHour) });
    settle([&] { return !live.guide()->loading(); });
    int resets = 0;
    QObject::connect(live.guide(), &QAbstractItemModel::modelReset, [&] { ++resets; });
    QObject::connect(live.channels(), &QAbstractItemModel::modelReset, [&] { ++resets; });
    ledger.publish("a:8", { .favorite = false }, true);
    require(live.channels()->count() == 29 && live.guide()->rowCount() == 29 && resets == 0,
        "a heart taken away removes one row");
    require(live.rowOfChannel("a:9") == 7 && programmeIds(*live.guide(), 7) == QStringList { "on 9" }
            && source.guideCalls.size() == 2,
        "the rows below keep their programmes");
    bool hidden = false;
    QMetaObject::invokeMethod(&live, "hiddenByFilter", Q_RETURN_ARG(bool, hidden), Q_ARG(QString, QString("a:8")));
    require(hidden, "the playing channel is known to be hidden by the filter");
    ledger.publish("a:8", { .favorite = true }, true);
    require(live.rowOfChannel("a:8") == 7 && live.guide()->channels().at(7) == "a:8" && live.guide()->rowCount() == 30
            && resets == 0,
        "a refused change puts the row back in its place");
}

// Past the first fifty rows, a row that leaves moves a channel into the
// block above. That block is read again and shows what it has meanwhile.
void guideRowsMoveBetweenBlocks()
{
    FakeLiveTv source;
    LiveTvGuideModel guide(&source);
    guide.setChannels(channelIds(60));
    const qint64 start = 1000 * kHour;
    guide.show(0, 9, start, start + kHour);
    answer(source.guideCalls.back(), { programme("on 9", "acct:ch9", start, start + kHour) });
    settle([&] { return !guide.loading(); });
    guide.removeChannel(3);
    require(guide.rowCount() == 59 && programmeIds(guide, 8) == QStringList { "on 9" },
        "programmes stay on screen while their block is read again");
    settle([&] { return source.guideCalls.size() == 2; });
    require(source.guideCalls.size() == 2 && source.guideCalls.back().channelIds.contains("acct:ch50"),
        "the block asks for the channel that moved into it");
}

} // namespace

SPOOL_TEST_MAIN("live-tv-models")
{
    QCoreApplication app(argc, argv);
    largeLineup();
    channelKeysAndFavorites();
    playingProgramme();
    guideBlocksLoadByScreenful();
    guideAsksOnlyForTheScreen();
    guideCancelsAndRetriesBlocks();
    guideJoinsBlockEdges();
    guideOverlappingProgrammes();
    guideKeepsRecentBlocks();
    lineupZappingAndNumbers();
    lineupPagesUntilExhausted();
    channelsStayWithTheirAccount();
    changesWhileALineupLoads();
    zapPressesGather();
    releaseComesFirst();
    slowOpensAreWaitedFor();
    replayedChannelIsSteppedFrom();
    abandonedSessionsClose();
    lineupFailureStates();
    televisionLineupLimit();
    lineupReadAgain();
    keysWhileALineupLoads();
    keysInAnIncompleteLineup();
    stepsAcrossTheLoadedEnd();
    programmeAfterAGap();
    favouriteRowLeaves();
    guideRowsMoveBetweenBlocks();
    return 0;
}
