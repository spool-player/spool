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
    QCoro::Task<PlaybackSession> resolvePlayback(MovieItem, bool, bool, StreamChoice) override
    {
        co_return PlaybackSession {};
    }
    QCoro::Task<std::vector<MediaSegment>> fetchMediaSegments(QString, QString) override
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

// One that its server follows, also while it is paused.
PlaybackSession openSession()
{
    auto result = session();
    result.playSessionId = QStringLiteral("session");
    return result;
}

PlaybackSession film()
{
    auto result = session();
    result.itemType = QStringLiteral("Movie");
    result.runtimeTicks = 3600 * qint64(10'000'000);
    return result;
}

// Only a session on the server needs to hear that the pause goes on.
void pausedWithoutASession()
{
    for (const bool open : { false, true }) {
        ReportingSource source;
        PlaybackReporter reporter(&source);
        size_t reads = 0;
        reporter.setCheckPlace([&](PastPlay play, bool) -> QCoro::Task<PlaybackPlace> {
            ++reads;
            co_return PlaybackPlace { play.known, true };
        });
        auto paused = film();
        paused.playSessionId = open ? QStringLiteral("session") : QString();
        reporter.start(paused, 1, 100, false);
        const qint64 minute = 60 * qint64(10'000'000);
        reporter.reportProgress(minute, true, 1, 100, false, QStringLiteral("pause"));
        for (int i = 0; i < 6; ++i)
            reporter.reportProgress(minute, true, 1, 100, false);
        const size_t told = open ? 7 : 1;
        require(source.calls.size() == 1 + told && reads == told, "an unchanged pause is told once without a session");
        reporter.reportProgress(2 * minute, true, 1, 100, false, QStringLiteral("seek"));
        reporter.reportProgress(2 * minute, false, 1, 100, false, QStringLiteral("unpause"));
        reporter.reportProgress(3 * minute, false, 1, 100, false);
        require(source.calls.size() == 4 + told, "a seek and playing on are told");
    }
}

// The viewer goes on just as the session is closed for a newer play elsewhere.
void goingOnWhileTheSessionCloses()
{
    constexpr qint64 minute = 60 * qint64(10'000'000);
    for (const bool converted : { false, true }) {
        ReportingSource source;
        PlaybackReporter reporter(&source);
        bool taken = false;
        reporter.setCheckPlace([&](PastPlay play, bool) -> QCoro::Task<PlaybackPlace> {
            co_return PlaybackPlace { { false, taken ? 5 * minute : *play.known.resumeTicks, {} }, !taken };
        });
        int closed = 0;
        QObject::connect(&reporter, &PlaybackReporter::sessionClosed, &reporter, [&] { ++closed; });
        auto playing = film();
        playing.playSessionId = QStringLiteral("session");
        playing.playMethod = converted ? QStringLiteral("Transcode") : QStringLiteral("DirectPlay");
        playing.startTimeTicks = minute;
        reporter.start(playing, 1, 100, false);
        reporter.reportProgress(2 * minute, true, 1, 100, false, QStringLiteral("pause"));
        taken = source.holdStop = true;
        reporter.reportProgress(2 * minute, true, 1, 100, false);
        const size_t stop = source.calls.size() - 1;
        require(source.calls.at(stop)->kind == ReportingSource::Stop && closed == 1, "the player hears of the close");
        reporter.reportProgress(2 * minute, false, 1, 100, false, QStringLiteral("unpause"));
        source.release(stop);
        if (converted) {
            // The player opens a new conversion, and only that one is started.
            source.holdStop = false;
            reporter.stop(2 * minute, false, 1, false, QStringLiteral("restart"));
            playing.playSessionId = QStringLiteral("next");
            playing.report.transition = QStringLiteral("restart");
            reporter.start(playing, 1, 100, false);
        }
        waitUntil([&] { return source.calls.size() > stop + 1; }, "the film goes on");
        const auto& next = *source.calls.at(stop + 1);
        require(next.kind == ReportingSource::Start && next.session.report.transition == QStringLiteral("restart")
                && next.session.playSessionId == playing.playSessionId,
            "as the same play, in the stream that is left");
    }
}

// A retry can follow a failed open, or race the answer to the first start.
void firstSuccessfulStart()
{
    for (const QString opening : { "unopened", "refused", "delivered" }) {
        ReportingSource source;
        PlaybackReporter reporter(&source);
        auto next = film();
        if (opening != "unopened") {
            source.holdStart = true;
            reporter.start(next, 1, 100, false);
            reporter.stop(0, true);
            source.holdStart = false;
        }
        next.report.transition = "restart";
        reporter.start(next, 1, 100, false);
        if (opening != "unopened")
            source.release(0, opening == "refused");
        waitUntil([&] { return source.calls.size() == (opening == "unopened" ? 1 : 3); }, "the retry opens");
        const auto& start = *source.calls.back();
        require(start.kind == ReportingSource::Start
                && start.session.report.transition == (opening == "delivered" ? "restart" : ""),
            "only a start the source accepted makes the next one a restart");
    }
}

// The queue or the volume can change while a stream is still opening.
void progressBeforeTheFirstFrame()
{
    ReportingSource source;
    PlaybackReporter reporter(&source);
    const auto opening = film();
    reporter.hold(opening);
    reporter.reportProgress(0, false, 1, 100, false, QStringLiteral("volume"));
    require(source.calls.empty(), "a stream that has yet to open reports nothing");
    source.holdStart = true;
    reporter.start(opening, 1, 100, false);
    source.release(0, false);
    waitUntil([&] { return source.calls.front()->completed; }, "the start is answered");
    require(
        std::ranges::count_if(source.calls, [](const auto& call) { return call->kind == ReportingSource::Start; }) == 1,
        "and starts once");
}

// The other stream opens and plays on before the first one's start is answered.
void lateStartOfAnotherStream()
{
    ReportingSource source;
    PlaybackReporter reporter(&source);
    auto next = film();
    source.holdStart = true;
    reporter.start(next, 1, 100, false);
    reporter.reportProgress(1000, true, 1, 100, false, QStringLiteral("pause"));
    source.holdStart = false;
    reporter.stop(1000, false, 1, false, QStringLiteral("restart"));
    next.report.transition = QStringLiteral("restart");
    reporter.start(next, 1, 100, false);
    source.release(0, false);
    waitUntil([&] { return source.calls.size() == 3; }, "the other stream starts after the stop");
    require(source.calls.back()->kind == ReportingSource::Start
            && source.calls.back()->session.report.transition == QStringLiteral("restart"),
        "it goes on with a play that the source knows by now");
}

void latePauseBeforeRewind()
{
    constexpr qint64 minute = 60 * 10'000'000LL;
    ReportingSource source;
    PlaybackReporter reporter(&source);
    auto next = film();
    qint64 held = 20 * minute;
    reporter.setCheckPlace([&](PastPlay play, bool newPause) -> QCoro::Task<PlaybackPlace> {
        // An undated change could belong to another device.
        co_return PlaybackPlace { { false, held, {} }, newPause || play.known.resumeTicks == held };
    });
    reporter.start(next, 1, 100, false);
    reporter.reportProgress(held, false, 1, 100, false, QStringLiteral("tick"));
    source.holdProgress = true;
    reporter.reportProgress(30 * minute, true, 1, 100, false, QStringLiteral("pause"));
    waitUntil([&] { return source.calls.size() == 3; }, "the pause is on its way");
    reporter.stop(30 * minute, false, 1, false, QStringLiteral("restart"));
    next.report.transition = QStringLiteral("restart");
    reporter.start(next, 1, 100, false);
    held = 30 * minute;
    source.release(2);
    waitUntil([&] { return source.calls.size() == 5; }, "the new stream starts after the old pause");
    reporter.reportProgress(15 * minute, false, 1, 100, false, QStringLiteral("seek"));
    source.holdStop = true;
    reporter.stop(15 * minute, false);
    source.release(5, true);
    waitUntil([&] { return source.calls.size() == 7; }, "the rewind reaches Stop");
    source.holdStop = false;
    source.release(6, true);
    waitUntil([&] { return !reporter.holdsStop(next.itemId); }, "the retried stop settles");
    require(source.calls.size() == 8 && source.calls.back()->kind == ReportingSource::Stop
            && source.calls.back()->ticks == 15 * minute && !source.calls.back()->failed,
        "a late pause from the same play cannot undo a rewind");
}

// The jump lands at the starting place. While Start waits to retry,
// another device plays on from there.
void jumpBehindFailedStart()
{
    constexpr qint64 second = 10'000'000;
    ReportingSource source;
    source.holdStart = true;
    PlaybackReporter reporter(&source);
    auto playing = film();
    playing.startTimeTicks = 100 * second;
    playing.playSessionId = QStringLiteral("session");
    reporter.start(playing, 1, 100, false);
    source.release(0, true);
    reporter.reportProgress(130 * second, true, 1, 100, false, QStringLiteral("pause"));
    reporter.reportProgress(100 * second, true, 1, 100, false, QStringLiteral("seek"));
    reporter.setCheckPlace([](PastPlay, bool newPause) -> QCoro::Task<PlaybackPlace> {
        co_return PlaybackPlace { { false, 2000 * second, QStringLiteral("later") }, newPause };
    });
    reporter.stop(100 * second, false);
    waitUntil([&] { return !reporter.holdsStop(playing.itemId); }, "the refused start settles");
    require(source.calls.size() == 2 && source.calls.back()->failed && source.calls.back()->ticks == 2000 * second,
        "the failed start cannot turn a stop into a new pause over the other play");
}

// The same film starts again behind a stop that fails.
void restartBehindAFailingStop(bool retry)
{
    ReportingSource source;
    PlaybackReporter reporter(&source);
    std::vector<std::shared_ptr<QPromise<void>>> reads;
    reporter.setCheckPlace([&](PastPlay play, bool) -> QCoro::Task<PlaybackPlace> {
        const auto read = std::make_shared<QPromise<void>>();
        read->start();
        reads.push_back(read);
        co_await read->future();
        co_return PlaybackPlace { play.known, true };
    });
    int marks = 0;
    QObject::connect(&reporter, &PlaybackReporter::watchedPersistenceRequested, [&] { ++marks; });
    reporter.start(film(), 1, 100, false);
    const auto place = film().runtimeTicks * 9 / 10;
    if (!retry) {
        reporter.reportProgress(place, true, 1, 100, false, QStringLiteral("pause"));
        reads.at(0)->finish();
        waitUntil([&] { return source.calls.size() == 2; }, "the pause arrives");
    }
    source.holdStop = true;
    reporter.stop(place, false, 1, true);
    if (retry) {
        source.release(1, true);
        waitUntil([&] { return reads.size() == 1; }, "the retry looks at the source");
    }
    const auto before = source.calls.size();
    reporter.start(film(), 1, 100, false);
    require(source.calls.size() == before, "the start waits for the stop");
    reads.back()->finish();
    waitUntil([&] { return source.calls.size() > before; }, "the source has answered");
    if (!retry) {
        require(source.calls.back()->kind == ReportingSource::Stop, "the first stop is still sent");
        source.release(before, true);
    }
    require(source.calls.size() == before + (retry ? 1 : 2) && source.calls.back()->kind == ReportingSource::Start,
        "the start does not wait for another attempt");
    require(marks == 1, "the film stays watched");
}

void stopWithoutAStart()
{
    ReportingSource source;
    PlaybackReporter reporter(&source);
    reporter.hold(session());
    require(!reporter.stop(500, true) && source.calls.empty(), "an unopened direct file has no session to close");
    auto converted = session();
    converted.playMethod = "Transcode";
    reporter.hold(converted);
    require(reporter.stop(500, false) != 0 && source.calls.size() == 1 && source.calls[0]->kind == ReportingSource::Stop
            && source.calls[0]->failed,
        "a play nobody saw ends on the server without moving its place");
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
    reporter.reportProgress(900, true, 1.5, 30, false, QStringLiteral("seek"));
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
    bool startReported = false;
    QObject::connect(&reporter, &PlaybackReporter::watchedPersistenceRequested, &reporter,
        [&](const QString&, quint64, qint64, bool delivered) {
            ++watched;
            startReported = delivered;
        });
    reporter.start(session(), 1, 100, false);
    reporter.reportProgress(10, false, 1, 100, false);
    reporter.reportProgress(20, true, 1, 100, false);
    const size_t held = stopDuringStart ? 0 : 1;
    reporter.stop(30, false, 1, true);
    require(source.calls.size() == held + 1 && watched == 0, "stop and watched persistence wait for in-flight report");
    source.release(held, rejected);
    waitUntil([&] { return watched == 1; }, "late callback drains stop and watched persistence");
    require(
        startReported == !(stopDuringStart && rejected), "a late start reply decides whether the mark needs a date");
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
    for (const char *type : { "Audio", "Trailer" }) {
        begin(type);
        source.context = &successor;
        last({ reporter.stop(position, false, 1, true), true, begun, {}, {} }, "nor does what carries no mark");
    }
    begin("AudioBook");
    source.context = &successor;
    last({ reporter.stop(position, false), true, begun, {}, position }, "an audiobook ends at its place");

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

// The app goes into the background, where the system may end it without a stop.
void keptPlace()
{
    constexpr qint64 second = 10'000'000;
    ReportingSource source;
    source.holdProgress = true;
    PlaybackReporter reporter(&source);
    std::vector<std::pair<qint64, quint64>> reached;
    int taken = 0;
    QObject::connect(&reporter, &PlaybackReporter::reached, &reporter,
        [&](const PastPlay& play, quint64 id) { reached.emplace_back(play.positionTicks, id); });
    QObject::connect(&reporter, &PlaybackReporter::placeTaken, &reporter, [&] { ++taken; });
    auto film = session();
    film.itemType = QStringLiteral("Movie");
    film.runtimeTicks = 100 * second;
    film.startTimeTicks = 10 * second;
    reporter.start(film, 1, 100, false);
    reporter.keepPlace();
    require(reached.empty(), "a play that has not moved leaves nothing to keep");
    reporter.reportProgress(20 * second, false, 1, 100, false);
    reporter.reportProgress(30 * second, true, 1, 100, false, QStringLiteral("pause"));
    reached.clear();
    reporter.keepPlace();
    require(reached.size() == 1 && reached[0].first == 30 * second && reached[0].second,
        "a pause whose report is still out is handed on as it is left");
    source.release(1);
    waitUntil([&] { return source.calls.size() == 3; }, "the pause is reported");
    require(!taken, "an older report that lands says nothing about it");
    reporter.reportProgress(40 * second, false, 1, 100, false, QStringLiteral("seek"));
    require(reached.size() == 2 && reached[1].first == 40 * second && reached[1].second == reached[0].second,
        "until the source has it, a later place takes over");
    source.release(2, true);
    waitUntil([&] { return source.calls.size() == 4; }, "the later place is reported");
    require(!taken, "a refused report is no answer");
    source.release(3);
    require(taken == 1, "the source has it");
    reached.clear();
    reporter.keepPlace();
    require(reached.empty(), "and needs it no second time");
    source.holdProgress = false;
    reporter.reportProgress(50 * second, true, 1, 100, false, QStringLiteral("pause"));
    waitUntil([&] { return source.calls.size() == 5; }, "a report that gets through");
    QCoreApplication::processEvents();
    require(
        taken == 1 && reached.size() == 1 && reached[0].second, "a regular pause saves once without removing on reply");
}

// A last report nobody may ever answer is handed on, to be told later.
void reachedPositions()
{
    constexpr qint64 second = 10'000'000;
    ReportingSource source;
    source.holdStop = true;
    PlaybackReporter reporter(&source);
    std::vector<std::pair<PastPlay, quint64>> reached;
    QObject::connect(&reporter, &PlaybackReporter::reached, &reporter,
        [&](const PastPlay& play, quint64 id) { reached.emplace_back(play, id); });
    auto film = session();
    film.itemType = QStringLiteral("Movie");
    film.runtimeTicks = 100 * second;
    film.startTimeTicks = 10 * second;
    film.datePlayed = QStringLiteral("before");
    reporter.start(film, 1, 100, false);
    reporter.reportProgress(11 * second, false, 1, 100, false);
    require(reached.empty(), "a play that has not moved is none");
    reporter.reportProgress(20 * second, false, 1, 100, false);
    require(reached.size() == 1 && reached[0].first.itemId == film.itemId && reached[0].second
            && reached[0].first.positionTicks == 20 * second && reached[0].first.runtimeTicks == film.runtimeTicks
            && !reached[0].first.played && reached[0].first.known.datePlayed == film.datePlayed,
        "one that has is said while it plays on, with what it began from");
    reporter.reportProgress(25 * second, false, 1, 100, false);
    require(reached.size() == 1, "now and then");
    reporter.reportProgress(30 * second, true, 1, 100, false, QStringLiteral("pause"));
    require(reached.size() == 2, "and at once when it pauses");
    const qint64 paused = QDateTime::currentMSecsSinceEpoch();
    SpoolTests::waitForEvent([] { return false; }, 30);
    const auto stopped = reporter.stop(30 * second, false);
    require(reached.size() == 3 && reached[2].second == stopped && reached[2].first.positionTicks == 30 * second
            && reached[2].first.deviceAtMs <= paused,
        "a stop hours after the pause is no newer than the pause");
    require(reporter.holdsStop(film.itemId), "the reporter has it until it is answered");
    source.release(source.calls.size() - 1);
    require(!reporter.holdsStop(film.itemId), "and no longer");

    reached.clear();
    reporter.start(film, 1, 100, false);
    reporter.reportProgress(20 * second, false, 1, 100, false);
    reporter.stop(21 * second, false);
    require(reached.size() == 2 && reached.back().first.positionTicks == 21 * second,
        "the stop keeps the exact final position even just after a checkpoint");
    source.release(source.calls.size() - 1);

    // The seek landed but did not advance before pause. Until the viewer
    // accepts it by leaving, progress still carries the previous position.
    reached.clear();
    reporter.start(film, 1, 100, false);
    reporter.reportProgress(film.startTimeTicks, true, 1, 100, false, QStringLiteral("pause"));
    const auto landed = QDateTime::currentMSecsSinceEpoch();
    waitUntil([&] { return QDateTime::currentMSecsSinceEpoch() > landed; }, "the pause predates the stop");
    reporter.reportProgress(film.startTimeTicks, true, 1, 100, false);
    require(reached.empty(), "pausing alone does not confirm a jump");
    reporter.stop(99 * second, false, 1, true);
    require(reached.size() == 1 && reached.front().first.positionTicks == 99 * second
            && reached.front().first.deviceAtMs > 0 && reached.front().first.deviceAtMs <= landed,
        "a jump accepted at close keeps the time of the pause, even after another tick");
    source.release(source.calls.size() - 1);

    reached.clear();
    reporter.start(film, 1, 100, false);
    reporter.stop(99 * second, false, 1, true);
    const qint64 ended = QDateTime::currentMSecsSinceEpoch();
    SpoolTests::waitForEvent([] { return false; }, 30);
    source.release(source.calls.size() - 1);
    require(reached.size() == 2 && reached[1].first.played && reached[1].first.known.stopped
            && reached[1].first.deviceAtMs <= ended,
        "a watched mark says when the film last moved, and that the stop was taken");

    reached.clear();
    auto channel = film;
    channel.live = true;
    auto song = film;
    song.itemType = QStringLiteral("Audio");
    for (const auto& other : { channel, song }) {
        reporter.start(other, 1, 100, false);
        reporter.stop(50 * second, false);
        source.release(source.calls.size() - 1);
    }
    require(reached.empty(), "a channel or a song has no place to keep");
    reporter.start(song, 1, 100, false);
    reporter.stop(99 * second, false, 1, true);
    const auto finished = QDateTime::currentMSecsSinceEpoch();
    source.release(source.calls.size() - 1);
    require(reached.size() == 1 && reached.front().first.played && !reached.front().first.positionTicks
            && reached.front().first.deviceAtMs > 0 && reached.front().first.deviceAtMs <= finished,
        "a finished song leaves one dated play and no checkpoint");

    reached.clear();
    auto podcast = song;
    podcast.runtimeTicks = 3 * 3600 * second;
    podcast.startTimeTicks = 6000 * second;
    reporter.start(podcast, 1, 100, false);
    reporter.stop(6100 * second, false);
    source.release(source.calls.size() - 1);
    require(!reached.empty() && reached.back().first.positionTicks == 6100 * second && !reached.back().first.played,
        "and leaves its new place like a film");

    reached.clear();
    auto chapter = film;
    chapter.itemType = QStringLiteral("AudioBook");
    reporter.start(chapter, 1, 100, false);
    reporter.reportProgress(20 * second, false, 1, 100, false);
    require(reached.size() == 1 && reached.front().first.positionTicks == 20 * second,
        "an audiobook tells the places on its way, however short the chapter");
    reporter.stop(21 * second, false);
    source.release(source.calls.size() - 1);
    require(reached.size() == 2 && reached.back().first.positionTicks == 21 * second, "and the last one");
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
    reporter.start(openSession(), 1, 100, false);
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
    reporter.start(openSession(), 1, 100, false);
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
    firstSuccessfulStart();
    progressBeforeTheFirstFrame();
    lateStartOfAnotherStream();
    latePauseBeforeRewind();
    stopWithoutAStart();
    pausedWithoutASession();
    goingOnWhileTheSessionCloses();
    jumpBehindFailedStart();
    restartBehindAFailingStop(false);
    restartBehindAFailingStop(true);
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
    reachedPositions();
    keptPlace();
    retryOrdering();
    reasonsSurviveRetries();
    reasonsSurviveWaiting();
    sourceEndsPlay();
    destructionDuringReport();
    std::cout << "playback-reporter: cadence, barriers, stop races and teardown passed\n";
    return EXIT_SUCCESS;
}
