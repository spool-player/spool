#include "player/PlaybackReporter.h"

#include "TestMain.h"
#include "TestWait.h"

#include <QCoreApplication>
#include <QCoroFuture>
#include <QDateTime>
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
        PlaybackReply reply;
    };
    const char *refusal = "fixture report failure";
    // Given to the reports sent from now on.
    PlaybackReply reply;
    bool holdStart = false;
    bool holdProgress = false;
    bool holdStop = false;
    PlaybackSource *context = this;
    bool reports = true;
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
    bool reportsPlayback() const override
    {
        return reports;
    }
    PlaybackSource *reportingContext(const QString&) override
    {
        return context;
    }
    QCoro::Task<PlaybackSession> resolvePlayback(MovieItem, bool, bool) override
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

    QCoro::Task<PlaybackReply> record(Kind kind, PlaybackSession session, qint64 ticks, bool paused, double rate,
        int volume, bool muted, bool failed, bool hold)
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
        call->reply = reply;
        call->gate.start();
        calls.push_back(call);
        if (hold)
            co_await call->gate.future();
        call->completed = true;
        if (call->reject)
            throw std::runtime_error(refusal);
        co_return call->reply;
    }
    QCoro::Task<PlaybackReply> reportPlaybackStart(
        PlaybackSession session, double rate, int volume, bool muted) override
    {
        co_return co_await record(Start, std::move(session), 0, false, rate, volume, muted, false, holdStart);
    }
    QCoro::Task<PlaybackReply> reportPlaybackProgress(
        PlaybackSession session, qint64 ticks, bool paused, double rate, int volume, bool muted) override
    {
        co_return co_await record(
            Progress, std::move(session), ticks, paused, rate, volume, muted, false, holdProgress);
    }
    QCoro::Task<PlaybackReply> reportPlaybackStopped(
        PlaybackSession session, qint64 ticks, bool failed, double rate) override
    {
        co_return co_await record(Stop, std::move(session), ticks, false, rate, 0, false, failed, holdStop);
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
    reporter.stop(4, false, 1, true);
    require(source.calls.size() == 4 && watched.back() == second,
        "a replaced source hears nothing more, and nobody marks its completion unasked");
}

// A session is only ever reported to the source it began with. When that one is
// gone, whoever writes the viewer's changes hears what it knew and how it ended.
void stopsWithoutTheirSource()
{
    constexpr qint64 begun = 1'000'000'000;
    constexpr qint64 position = 2'000'000'000;
    ReportingSource source;
    ReportingSource successor;
    PlaybackReporter reporter(&source);
    // The mark and the position that were known, and those it ended with.
    struct Lost {
        quint64 id;
        std::optional<bool> knownPlayed;
        std::optional<qint64> knownTicks;
        std::optional<bool> played;
        std::optional<qint64> ticks;
        bool operator==(const Lost&) const = default;
    };
    std::vector<Lost> lost;
    int accepted = 0;
    int marked = 0;
    QObject::connect(&reporter, &PlaybackReporter::stopLost, &reporter,
        [&](const QString&, quint64 id, const UserState& known, const UserState& ended) {
            lost.push_back({ id, known.played, known.resumeTicks, ended.played, ended.resumeTicks });
        });
    QObject::connect(&reporter, &PlaybackReporter::stopAccepted, &reporter, [&](quint64) { ++accepted; });
    QObject::connect(&reporter, &PlaybackReporter::watchedPersistenceRequested, &reporter,
        [&](const QString&, quint64) { ++marked; });
    const auto begin = [&](const char *type = "Movie", bool live = false) {
        source.context = &source;
        auto playing = session();
        playing.itemType = QLatin1StringView(type);
        playing.played = true;
        playing.startTimeTicks = begun;
        playing.runtimeTicks = 5 * position;
        playing.live = live;
        reporter.start(playing, 1, 100, false);
    };
    const auto last
        = [&](const Lost& expected, const char *rule) { require(!lost.empty() && lost.back() == expected, rule); };

    begin();
    source.context = &successor;
    reporter.reportProgress(position, false, 1, 100, false);
    last({ reporter.stop(position, false), true, begun, {}, position }, "a stop its source never heard of is not lost");
    begin();
    reporter.reportProgress(position, false, 1, 100, false);
    source.context = &successor;
    last({ reporter.stop(2 * position, false), {}, position, {}, 2 * position },
        "a source that was told a position is known to hold that");
    begin();
    source.context = &successor;
    last({ reporter.stop(1, false), true, begun, {}, 0 }, "one too early to resume from clears it");
    begin();
    source.context = &successor;
    last({ reporter.stop(position, false, 1, true), true, begun, true, {} }, "a completion ends as a mark");
    require(!marked, "and is not written without asking");
    begin();
    source.context = &successor;
    last({ reporter.stop(position, true), true, begun, {}, {} }, "a failed play says nothing about its item");
    begin("Video", true);
    source.context = &successor;
    last({ reporter.stop(position, false), true, begun, {}, {} }, "nor does a live stream");
    for (const char *type : { "Audio", "AudioBook", "Trailer" }) {
        begin(type);
        source.context = &successor;
        last({ reporter.stop(position, false, 1, true), true, begun, {}, {} }, "nor does what carries no mark");
    }

    source.holdStop = true;
    const auto before = lost.size();
    for (const bool refused : { false, true }) {
        begin();
        const auto sent = reporter.stop(position, false);
        source.context = &successor;
        source.release(source.calls.size() - 1, refused);
        waitUntil([&] { return !reporter.stopInFlight(); }, "the old source's answer arrives");
        if (refused)
            last({ sent, true, begun, {}, position }, "one that may have arrived is for the next source to say");
        else
            require(accepted == 1 && lost.size() == before, "one the old source still took is not lost");
    }
    begin();
    const auto replayed = reporter.stop(position, false);
    const auto held = source.calls.size() - 1;
    begin();
    source.context = &successor;
    source.release(held, true);
    waitUntil([&] { return lost.back().id == replayed; }, "a stop is lost after the item was played again");
    last({ replayed, true, begun, {}, {} }, "and has no say then");
    reporter.stop(position, false);
    require(successor.calls.empty(), "the next source is not told of a play it did not see");

    const auto others = lost.size();
    source.reports = false;
    begin();
    source.context = &successor;
    reporter.stop(position, false);
    source.context = nullptr;
    reporter.start(session(), 1, 100, false);
    require(reporter.stop(position, false) == 0 && lost.size() == others,
        "a source that keeps no reports loses none, and neither does a play without one");
    begin();
    source.context = &successor;
    last({ reporter.stop(position, false, 1, true), true, begun, true, {} }, "but its completions are written here");
}

void endedSessionsAreForgotten()
{
    ReportingSource source;
    PlaybackReporter reporter(&source);
    const QString title = QString::fromLatin1("a title only this session names");
    {
        auto playing = session();
        playing.title = title;
        reporter.start(playing, 1, 100, false);
    }
    reporter.stop(1, false);
    waitUntil([&] { return !reporter.stopInFlight(); }, "the stop is settled");
    source.calls.clear();
    require(title.isDetached(), "nothing of a session is left once its stop is settled");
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

// A last report nobody may ever answer is handed on, to be told later.
void unsentStops()
{
    ReportingSource source;
    source.holdStop = true;
    PlaybackReporter reporter(&source);
    std::vector<std::pair<PastPlay, quint64>> unsent;
    QObject::connect(&reporter, &PlaybackReporter::stopUnsent, &reporter,
        [&](const PastPlay& play, quint64 id) { unsent.emplace_back(play, id); });
    auto film = session();
    film.itemType = QStringLiteral("Movie");
    film.runtimeTicks = 1000;
    const auto stop = [&](PlaybackSession playing, bool watched, bool failed = false) {
        source.calls.clear();
        reporter.start(playing, 1, 100, false);
        const auto id = reporter.stop(900, failed, 1, watched);
        reporter.noteUnsentStops();
        return id;
    };
    const qint64 before = QDateTime::currentMSecsSinceEpoch();
    const auto lost = stop(film, false, true);
    require(unsent.size() == 1 && unsent[0].second == lost && unsent[0].first.itemId == film.itemId
            && unsent[0].first.positionTicks == 900 && unsent[0].first.runtimeTicks == 1000
            && unsent[0].first.deviceAtMs >= before && !unsent[0].first.played.value_or(true),
        "a report still out is handed on when Spool may be closed");
    unsent.clear();
    for (size_t attempt = 1; attempt <= 3; ++attempt) {
        require(unsent.empty(), "a report that is sent again is not given up yet");
        waitUntil([&] { return source.calls.size() == attempt + 1; }, "the report is sent");
        source.release(attempt, true);
    }
    require(unsent.size() == 1 && unsent[0].second == lost, "one that used up its tries is handed on");
    unsent.clear();
    stop(film, true);
    source.release(1);
    auto channel = film;
    channel.live = true;
    stop(channel, false);
    source.release(1);
    stop(session(), false);
    source.release(1);
    require(unsent.empty(), "a watched mark is written on its own, and a channel or a song has no place to keep");
    // The last answer decides, here the only one: a replay waits for it.
    source.refusal = "http_404";
    source.calls.clear();
    reporter.start(film, 1, 100, false);
    reporter.stop(900, false);
    reporter.start(film, 1, 100, false);
    source.release(1, true);
    reporter.noteUnsentStops();
    require(unsent.empty(), "a refusal for good, or a newer play, leaves nothing to tell");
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

// A source sees why and when even when the report that said so failed.
void reasonsSurviveRetries()
{
    ReportingSource source;
    source.holdProgress = true;
    PlaybackReporter reporter(&source);
    reporter.start(session(), 1, 100, false);
    require(source.calls[0]->session.report.deviceAtMs > 0, "a start carries this device's clock");
    reporter.reportProgress(1, true, 1, 100, false, QStringLiteral("pause"), true, 600);
    const auto first = source.calls[1]->session.report;
    require(first.reason == QStringLiteral("pause") && first.buffering == true && first.runtimeTicks == 600
            && first.deviceAtMs > 0,
        "a report carries what the player said");
    reporter.reportProgress(2, true, 1, 100, false);
    source.release(1, true);
    waitUntil([&] { return source.calls.size() == 3; }, "the waiting tick follows the failed pause");
    require(source.calls[2]->ticks == 2 && source.calls[2]->session.report.reason == QStringLiteral("pause")
            && source.calls[2]->session.report.buffering == false,
        "a tick that overtakes a failed pause still says there was one");
    source.release(2, true);
    waitUntil([&] { return reporter.retryingProgress(); }, "the second failure backs off");
    const qint64 sampledAt = source.calls[2]->session.report.deviceAtMs;
    waitUntil([&] { return source.calls.size() == 4; }, "the retry goes out");
    require(source.calls[3]->session.report.deviceAtMs == sampledAt
            && source.calls[3]->session.report.reason == QStringLiteral("pause"),
        "a report sent again keeps its reason and the time of its position");
    source.release(3);
    waitUntil([&] { return source.calls[3]->completed; }, "the retry is accepted");
    reporter.reportProgress(3, true, 1, 100, false);
    require(source.calls[4]->session.report.reason == QStringLiteral("tick"), "an accepted reason is not repeated");
    source.release(4);
    reporter.stop(4, false, 1, false, QStringLiteral("advance"));
    require(source.calls[5]->session.report.transition == QStringLiteral("advance")
            && source.calls[5]->session.report.runtimeTicks == 600,
        "a stop says what follows and repeats the known length");
}

// A report that waits is replaced by the next one, but not its reason.
void reasonsSurviveWaiting()
{
    ReportingSource source;
    source.holdStart = true;
    PlaybackReporter reporter(&source);
    reporter.start(session(), 1, 100, false);
    reporter.reportProgress(1, true, 1, 100, false, QStringLiteral("pause"));
    reporter.reportProgress(2, true, 1, 100, false);
    require(source.calls.size() == 1, "progress waits for the start");
    source.release(0);
    waitUntil([&] { return source.calls.size() == 2; }, "the waiting report follows the start");
    require(source.calls[1]->ticks == 2 && source.calls[1]->session.report.reason == QStringLiteral("pause"),
        "a tick that overtakes a waiting pause still says there was one");
}

void sourceEndsPlay()
{
    ReportingSource source;
    PlaybackReporter reporter(&source);
    int ended = 0;
    std::vector<quint64> states;
    QObject::connect(&reporter, &PlaybackReporter::endedBySource, &reporter, [&](const QVariantMap&) {
        ++ended;
        source.holdStop = true;
        reporter.stop(10, false);
    });
    QObject::connect(&reporter, &PlaybackReporter::userStateReceived, &reporter,
        [&](const QString&, const UserState&, quint64 stop) { states.push_back(stop); });
    reporter.start(session(), 1, 100, false);
    source.reply = { QVariantMap { { QStringLiteral("code"), QStringLiteral("over") } }, UserState { true, {}, {} } };
    reporter.reportProgress(10, false, 1, 100, false);
    require(ended == 1 && source.calls.size() == 3 && source.calls[2]->kind == ReportingSource::Stop,
        "an ended play sends its one stop");
    bool settled = false;
    QObject::connect(&reporter, &PlaybackReporter::stopSettled, &reporter, [&](quint64) { settled = true; });
    source.release(2, true);
    waitUntil([&] { return settled; }, "a refused stop of an ended play is given up, not retried");
    require(ended == 1 && source.calls.size() == 3, "an ended play ends once");

    source.holdStop = false;
    source.reply = {};
    reporter.start(session(), 1, 100, false);
    source.reply = { {}, UserState { {}, {}, 5 } };
    const auto stop = reporter.stop(20, false);
    require(states == std::vector<quint64> { 0, stop }, "a state says which stop it answers");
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
    stopsWithoutTheirSource();
    endedSessionsAreForgotten();
    acceptedStops();
    unsentStops();
    retryOrdering();
    reasonsSurviveRetries();
    reasonsSurviveWaiting();
    sourceEndsPlay();
    destructionDuringReport();
    std::cout << "playback-reporter: cadence, barriers, stop races and teardown passed\n";
    return EXIT_SUCCESS;
}
