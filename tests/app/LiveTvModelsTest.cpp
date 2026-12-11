#include "TestMain.h"
#include "TestRequire.h"
#include "app/LiveTvController.h"
#include "app/LiveTvGuideModel.h"
#include "provider/LiveTvSource.h"

#include <QCoreApplication>
#include <QCoroFuture>
#include <QElapsedTimer>
#include <QPromise>

#include <functional>
#include <memory>
#include <stdexcept>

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
        std::shared_ptr<QPromise<std::vector<LiveProgramme>>> answer;
    };

    QHash<QString, std::vector<MovieItem>> lineups;
    QList<int> channelOffsets;
    std::vector<GuideCall> guideCalls;
    QHash<QString, LiveGuideRange> ranges;

    QCoro::Task<PagedMovieItems> fetchChannels(
        QString accountId, int offset, int limit, LiveTvChannelQuery, QString) override
    {
        channelOffsets.append(offset);
        const std::vector<MovieItem>& all = lineups.value(accountId);
        PagedMovieItems page;
        for (int row = offset; row < std::min<int>(offset + limit, static_cast<int>(all.size())); ++row)
            page.items.push_back(all[size_t(row)]);
        page.totalRecordCount = static_cast<int>(all.size());
        page.startIndex = offset;
        page.limit = limit;
        page.exhausted = offset + limit >= static_cast<int>(all.size());
        co_return page;
    }

    QCoro::Task<std::vector<LiveProgramme>> fetchGuide(
        QStringList channelIds, qint64 startMs, qint64 endMs, QString) override
    {
        auto answer = std::make_shared<QPromise<std::vector<LiveProgramme>>>();
        answer->start();
        guideCalls.push_back({ channelIds, startMs, endMs, answer });
        auto future = answer->future();
        co_return co_await qCoro(future).takeResult();
    }

    QCoro::Task<std::vector<MovieItem>> fetchOnNow(int) override
    {
        co_return {};
    }

    QCoro::Task<LiveGuideRange> fetchGuideRange(QString accountId) override
    {
        co_return ranges.value(accountId);
    }
};

void settle(const std::function<bool()>& done = [] { return false; })
{
    QElapsedTimer timer;
    timer.start();
    do
        QCoreApplication::processEvents(QEventLoop::AllEvents, 10);
    while (!done() && timer.elapsed() < 200);
}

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

    // A failed block is not kept, so showing it again asks again.
    fail(source.guideCalls[1]);
    settle();
    guide.show(50, 60, slot + kHour, slot + 4 * kHour);
    require(
        source.guideCalls.size() == 4 && source.guideCalls[3].channelIds.constFirst() == QStringLiteral("acct:ch50"),
        "a block that failed loads again next time it is shown");
}

void guideJoinsBlockEdges()
{
    FakeLiveTv source;
    LiveTvGuideModel guide(&source);
    guide.setChannels(channelIds(3));
    const qint64 edge = 200 * LiveTvGuideModel::kBlockMs;
    guide.show(0, 2, edge - kHour, edge + kHour);
    require(source.guideCalls.size() == 2, "a window across a block edge needs both blocks");
    const LiveProgramme across = programme("across", "acct:ch1", edge - 30 * 60 * 1000, edge + 30 * 60 * 1000);
    answer(source.guideCalls[0], { programme("before", "acct:ch1", edge - kHour, edge - 30 * 60 * 1000), across });
    answer(source.guideCalls[1], { across, programme("after", "acct:ch1", edge + 30 * 60 * 1000, edge + kHour) });
    settle([&] { return !guide.loading(); });
    require(programmeIds(guide, 1)
            == QStringList { QStringLiteral("before"), QStringLiteral("across"), QStringLiteral("after") },
        "a programme across the edge shows once, in start order");
    require(guide.programmeAt(1, edge).value(QStringLiteral("id")) == QStringLiteral("across")
            && guide.adjacentProgramme(1, edge, 1).value(QStringLiteral("id")) == QStringLiteral("after")
            && guide.adjacentProgramme(1, edge, -1).value(QStringLiteral("id")) == QStringLiteral("before"),
        "focus moves a programme at a time across the edge");
    require(programmeIds(guide, 0).isEmpty() && guide.programmeAt(0, edge).isEmpty(),
        "a channel's row never shows another channel's programmes");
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
    lineup[5] = channel(QStringLiteral("a:program"), {}, QStringLiteral("TvProgram"));
    source.lineups.insert(QStringLiteral("a"), lineup);
    source.lineups.insert(QStringLiteral("b"), { channel(QStringLiteral("b:one"), QStringLiteral("1")) });
    source.ranges.insert(QStringLiteral("a"), { 1000, 5000 });
    source.ranges.insert(QStringLiteral("b"), { 1000, 9000 });
    std::vector<QString> tuned;
    LiveTvController live(&source,
        { [] {
             return QVariantList { QVariantMap { { QStringLiteral("id"), QStringLiteral("a") } },
                 QVariantMap { { QStringLiteral("id"), QStringLiteral("b") } } };
         },
            [](const QString& id) { return id.section(QLatin1Char(':'), 0, 0); },
            [&](const MovieItem& item) { tuned.push_back(item.id); } });
    live.refresh();
    settle([&] { return !live.loading(); });
    require(live.accountId() == QStringLiteral("a") && source.channelOffsets == QList<int> { 0, 100, 200 },
        "the first Live TV account's lineup loads a page at a time");
    require(live.channels()->count() == 219 && live.guide()->rowCount() == 219,
        "the lineup and the guide hold only its channels");
    require(live.guideEndMs() == 5000, "the guide reaches as far as the account's guide data");

    require(!live.channelUp(), "with nothing playing there is no channel to move from");
    live.notePlaying(live.channels()->movieAt(0));
    require(live.channelDown() && tuned.back() == QStringLiteral("a:ch219"), "down from the first channel wraps");
    live.notePlaying(live.channels()->movieAt(218));
    require(live.channelUp() && tuned.back() == QStringLiteral("a:ch0"), "up from the last channel wraps");
    require(live.lastChannel() && tuned.back() == QStringLiteral("a:ch0"), "last channel goes back to the one before");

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

    // Zapping walks the playing channel's own lineup.
    live.notePlaying(channel(QStringLiteral("b:one"), QStringLiteral("1")));
    settle([&] { return !live.loading(); });
    require(live.accountId() == QStringLiteral("b") && live.channels()->count() == 1,
        "a channel from another account brings its lineup");
    require(live.guideEndMs() == 9000, "and that account's guide range");
}

} // namespace

SPOOL_TEST_MAIN("live-tv-models")
{
    QCoreApplication app(argc, argv);
    guideBlocksLoadByScreenful();
    guideJoinsBlockEdges();
    guideKeepsRecentBlocks();
    lineupZappingAndNumbers();
    return 0;
}
