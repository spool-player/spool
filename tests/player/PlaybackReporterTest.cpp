#include "player/PlaybackReporter.h"

#include "TestMain.h"
#include "TestWait.h"

#include <QCoreApplication>
#include <QCoroFuture>
#include <QPromise>

#include <memory>
#include <stdexcept>

using namespace Spool;

namespace {
using SpoolTests::require;
using SpoolTests::waitUntil;

class ReportingSource final : public PlaybackSource {
public:
    enum Kind { Start, Progress, Stop };
    struct Call {
        Kind kind;
        PlaybackSession session;
        qint64 ticks;
        bool paused;
        double rate;
        int volume;
        bool muted;
        bool failed;
        QPromise<void> gate;
        bool completed = false;
        bool reject = false;
    };
    bool holdStart = false;
    bool holdProgress = false;
    bool holdStop = false;
    PlaybackSource *context = this;
    std::vector<std::shared_ptr<Call>> calls;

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
    PlaybackSource *reportingContext(const QString&) override
    {
        return context;
    }
    QCoro::Task<PlaybackSession> resolvePlayback(MovieItem, bool) override
    {
        co_return PlaybackSession {};
    }
    QCoro::Task<std::vector<MediaSegment>> fetchMediaSegments(QString) override
    {
        co_return std::vector<MediaSegment> {};
    }
    QCoro::Task<std::vector<MovieItem>> fetchSeriesEpisodes(QString) override
    {
        co_return std::vector<MovieItem> {};
    }

    QCoro::Task<void> record(Kind kind, PlaybackSession session, qint64 ticks, bool paused, double rate, int volume,
        bool muted, bool failed, bool hold)
    {
        auto call = std::make_shared<Call>();
        call->kind = kind;
        call->session = std::move(session);
        call->ticks = ticks;
        call->paused = paused;
        call->rate = rate;
        call->volume = volume;
        call->muted = muted;
        call->failed = failed;
        call->gate.start();
        calls.push_back(call);
        if (hold)
            co_await call->gate.future();
        call->completed = true;
        if (call->reject)
            throw std::runtime_error("fixture report failure");
    }
    QCoro::Task<void> reportPlaybackStart(PlaybackSession session, double rate, int volume, bool muted) override
    {
        co_await record(Start, std::move(session), 0, false, rate, volume, muted, false, holdStart);
    }
    QCoro::Task<void> reportPlaybackProgress(
        PlaybackSession session, qint64 ticks, bool paused, double rate, int volume, bool muted) override
    {
        co_await record(Progress, std::move(session), ticks, paused, rate, volume, muted, false, holdProgress);
    }
    QCoro::Task<void> reportPlaybackStopped(PlaybackSession session, qint64 ticks, bool failed, double rate) override
    {
        co_await record(Stop, std::move(session), ticks, false, rate, 0, false, failed, holdStop);
    }
    void release(size_t index, bool reject = false)
    {
        const auto call = calls.at(index);
        call->reject = reject;
        call->gate.finish();
        waitUntil([&] { return call->completed; }, "held provider report completes");
    }
};

PlaybackSession session(const QString& id = QStringLiteral("movie"))
{
    PlaybackSession result;
    result.itemId = id;
    return result;
}

void cadenceAndImmediateUpdates()
{
    ReportingSource source;
    PlaybackReporter reporter(&source);
    reporter.reportProgress(1, false, 1, 100, false);
    require(reporter.stop(1, false) == 0 && source.calls.empty(), "inactive reporting is a no-op");
    reporter.start(session(), 1.25, 42, true);
    require(source.calls.size() == 1 && source.calls[0]->kind == ReportingSource::Start && source.calls[0]->rate == 1.25
            && source.calls[0]->volume == 42 && source.calls[0]->muted,
        "start preserves the playback settings");
    // The player owns the periodic clock; each supplied tick is sent immediately
    // when the previous report has drained, including pause and seek updates.
    reporter.reportProgress(10, false, 1.25, 42, true);
    reporter.reportProgress(20, true, 1.25, 30, false);
    reporter.reportProgress(900, true, 1.5, 30, false);
    require(source.calls.size() == 4 && source.calls[2]->paused && source.calls[3]->ticks == 900
            && source.calls[3]->rate == 1.5,
        "periodic, pause and seek updates report immediately");
    const auto id = reporter.stop(901, true, 1.5);
    require(id != 0 && source.calls.size() == 5 && source.calls.back()->kind == ReportingSource::Stop
            && source.calls.back()->ticks == 901 && source.calls.back()->failed && source.calls.back()->rate == 1.5,
        "one final stop preserves position, failure and speed");
    reporter.reportProgress(999, false, 1, 100, false);
    require(
        reporter.stop(999, false) == 0 && source.calls.size() == 5, "stop is idempotent and invalidates later ticks");
}

void startBarrierAndCoalescing()
{
    ReportingSource source;
    source.holdStart = source.holdProgress = true;
    PlaybackReporter reporter(&source);
    reporter.start(session(), 1, 100, false);
    reporter.reportProgress(10, false, 1, 100, false);
    reporter.reportProgress(20, true, 1, 50, true);
    require(source.calls.size() == 1, "progress cannot overtake start");
    source.release(0);
    waitUntil([&] { return source.calls.size() == 2; }, "start drains pending progress");
    require(source.calls[1]->ticks == 20 && source.calls[1]->paused && source.calls[1]->volume == 50
            && source.calls[1]->muted,
        "pending ticks coalesce to the latest complete snapshot");
    require(reporter.setStreamIndexes(2, 3) && !reporter.setStreamIndexes(2, 3), "stream selection changes only once");
    require(reporter.setQueue({ { QStringLiteral("next"), QStringLiteral("entry") } }, {}, true), "queue accepted");
    reporter.reportProgress(30, false, 1, 80, false);
    reporter.reportProgress(40, true, 1.25, 90, false);
    require(source.calls.size() == 2, "only one progress report is in flight");
    source.release(1);
    waitUntil([&] { return source.calls.size() == 3; }, "progress completion drains latest tick");
    const auto& latest = source.calls[2];
    require(latest->ticks == 40 && latest->session.audioStreamIndex == 2 && latest->session.subtitleStreamIndex == 3
            && latest->session.nowPlayingQueue.size() == 1 && latest->session.repeatMode.isEmpty()
            && latest->session.shuffled,
        "next report carries updated stream and group queue metadata");
    reporter.stop(50, false);
    source.release(2);
    waitUntil([&] { return source.calls.size() == 4; }, "stop follows outstanding progress");
}

void stopInvalidatesLateCallbacks(bool stopDuringStart, bool rejected)
{
    ReportingSource source;
    source.holdStart = stopDuringStart;
    source.holdProgress = !stopDuringStart;
    PlaybackReporter reporter(&source);
    int watched = 0;
    QObject::connect(&reporter, &PlaybackReporter::watchedPersistenceRequested, &reporter,
        [&](const QString&, quint64) { ++watched; });
    reporter.start(session(), 1, 100, false);
    reporter.reportProgress(10, false, 1, 100, false);
    reporter.reportProgress(20, true, 1, 100, false);
    const size_t held = stopDuringStart ? 0 : 1;
    reporter.stop(30, false, 1, true);
    require(source.calls.size() == held + 1 && watched == 0, "stop and watched persistence wait for in-flight report");
    source.release(held, rejected);
    waitUntil([&] { return watched == 1; }, "late callback drains stop and watched persistence");
    reporter.reportProgress(1000, false, 1, 100, false);
    QCoreApplication::sendPostedEvents();
    require(source.calls.size() == held + 2 && source.calls.back()->kind == ReportingSource::Stop,
        "late success or failure cannot restart pending progress after stop");
    require(!reporter.setQueue({}, {}, false) && !reporter.setStreamIndexes(4, 5), "stopped session rejects metadata");
}

void oldSessionCannotDrainNewSession()
{
    ReportingSource source;
    source.holdProgress = true;
    PlaybackReporter reporter(&source);
    reporter.start(session(QStringLiteral("old")), 1, 100, false);
    reporter.reportProgress(10, false, 1, 100, false);
    reporter.stop(11, false);
    reporter.start(session(QStringLiteral("new")), 1, 100, false);
    reporter.reportProgress(20, false, 1, 100, false);
    reporter.reportProgress(21, true, 1, 100, false);
    source.release(1);
    waitUntil([&] { return source.calls.size() == 5; }, "old stop drains");
    require(source.calls.back()->session.itemId == QStringLiteral("old")
            && source.calls.back()->kind == ReportingSource::Stop,
        "old completion only stops its own session");
    source.release(3);
    waitUntil([&] { return source.calls.size() == 6; }, "new progress drains independently");
    require(source.calls.back()->ticks == 21 && source.calls.back()->session.itemId == QStringLiteral("new"),
        "new session retains its pending pause update");
    reporter.stop(22, false);
    source.release(5);
}

void orderedStopsAndContextReplacement()
{
    ReportingSource source;
    source.holdStop = true;
    PlaybackReporter reporter(&source);
    std::vector<quint64> watched;
    QObject::connect(&reporter, &PlaybackReporter::watchedPersistenceRequested, &reporter,
        [&](const QString&, quint64 id) { watched.push_back(id); });
    reporter.start(session(), 1, 100, false);
    const auto first = reporter.stop(1, false, 1, true);
    reporter.start(session(), 1, 100, false);
    const auto second = reporter.stop(2, false, 1, true);
    require(second > first && source.calls.size() == 2, "same-item stops serialize across sessions");
    source.release(1);
    waitUntil([&] { return source.calls.size() == 3; }, "second stop follows first");
    require(watched == std::vector<quint64> { first }, "first watched notification follows first stop");
    source.release(2);
    waitUntil([&] { return watched.size() == 2; }, "second watched notification drains");
    require(watched.back() == second, "watched notifications preserve session order");

    reporter.start(session(), 1, 100, false);
    source.context = nullptr;
    reporter.reportProgress(3, false, 1, 100, false);
    require(source.calls.size() == 4 && reporter.stop(4, false, 1, true) == 0,
        "replaced reporting context invalidates retries and watched mutation");
}

void acceptedStops()
{
    ReportingSource source;
    source.holdStop = true;
    PlaybackReporter reporter(&source);
    std::vector<quint64> accepted;
    QObject::connect(
        &reporter, &PlaybackReporter::stopAccepted, &reporter, [&](quint64 id) { accepted.push_back(id); });
    reporter.start(session(), 1, 100, false);
    require(!reporter.stopInFlight(), "a running session has no stop in flight");
    const auto saved = reporter.stop(1, false);
    require(reporter.stopInFlight() && accepted.empty(), "a sent stop is in flight until the source answers");
    source.release(1);
    waitUntil([&] { return !reporter.stopInFlight(); }, "an answered stop is no longer in flight");
    require(accepted == std::vector<quint64> { saved }, "an answered stop is accepted");

    reporter.start(session(), 1, 100, false);
    reporter.stop(2, false);
    source.release(3, true);
    waitUntil([&] { return !reporter.stopInFlight(); }, "a stop waiting for its retry is not in flight");
    require(accepted.size() == 1, "a refused stop is not accepted");
}

void retryOrdering()
{
    ReportingSource source;
    source.holdProgress = source.holdStop = true;
    PlaybackReporter reporter(&source);
    reporter.start(session(), 1, 100, false);
    reporter.reportProgress(1, false, 1, 100, false);
    source.release(1, true);
    reporter.reportProgress(2, true, 1, 100, false);
    require(source.calls.size() == 3 && source.calls.back()->paused, "a fresh pause bypasses a failed tick's backoff");
    source.release(2);
    reporter.stop(3, false);
    reporter.start(session(), 1, 100, false);
    reporter.reportProgress(4, true, 1, 100, false);
    require(source.calls.back()->kind == ReportingSource::Stop, "a replay cannot overtake an outstanding stop");
    source.release(3, true);
    waitUntil([&] { return source.calls.back()->ticks == 4; }, "a replay retires a rejected stop");
    source.release(5);
    reporter.stop(5, false);
    source.release(6, true);
    require(!reporter.stopInFlight(), "the second stop is in backoff");
    reporter.start(session(), 1, 100, false);
    reporter.reportProgress(6, false, 1, 100, false);
    reporter.stop(7, false);
    require(reporter.stopInFlight(), "shutdown drains a successor behind a failed stop");
    source.release(8);
    require(source.calls.back()->ticks == 7, "the newest stop drains without waiting for backoff");
    source.release(9);
}

void destructionDuringReport()
{
    for (const bool holdStart : { false, true }) {
        ReportingSource source;
        source.holdStart = holdStart;
        source.holdProgress = !holdStart;
        auto reporter = std::make_unique<PlaybackReporter>(&source);
        int notifications = 0;
        QObject::connect(reporter.get(), &PlaybackReporter::reportFailed, &source,
            [&](const QString&, const QString&) { ++notifications; });
        reporter->start(session(), 1, 100, false);
        reporter->reportProgress(10, false, 1, 100, false);
        const size_t held = holdStart ? 0 : 1;
        reporter.reset();
        source.release(held, true);
        QCoreApplication::sendPostedEvents();
        require(source.calls.size() == held + 1 && notifications == 0,
            "destroyed reporter ignores late failure without scheduling more work");
    }
    auto source = std::make_unique<ReportingSource>();
    PlaybackReporter reporter(source.get());
    reporter.start(session(), 1, 100, false);
    source.reset();
    reporter.reportProgress(1, false, 1, 100, false);
    require(reporter.stop(2, false) != 0, "destroyed source permits a clean local stop");
}
} // namespace

SPOOL_TEST_MAIN("playback-reporter")
{
    QCoreApplication app(argc, argv);
    cadenceAndImmediateUpdates();
    startBarrierAndCoalescing();
    for (bool start : { false, true })
        for (bool rejected : { false, true })
            stopInvalidatesLateCallbacks(start, rejected);
    oldSessionCannotDrainNewSession();
    orderedStopsAndContextReplacement();
    acceptedStops();
    retryOrdering();
    destructionDuringReport();
    std::cout << "playback-reporter: cadence, barriers, stop races and teardown passed\n";
    return EXIT_SUCCESS;
}
