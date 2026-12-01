#include "platform/PlatformLocalMediaSession.h"

#include "TestMain.h"

#include <QCoreApplication>
#include <QEvent>

#include <cstdlib>
#include <iostream>
#include <limits>
#include <thread>
#include <utility>

using namespace Spool;
using namespace std::chrono_literals;

namespace {

void require(bool condition, const char *message)
{
    if (condition)
        return;
    std::cerr << message << '\n';
    std::exit(EXIT_FAILURE);
}

struct BackendLog {
    LocalMediaCommandHandler handler;
    LocalMediaSessionState state;
    LocalMediaSessionChanges changes;
    int subscriptions = 0;
    int publications = 0;
    int clears = 0;
    int destructions = 0;
};

class RecordingBackend final : public LocalMediaSessionBackend {
public:
    explicit RecordingBackend(BackendLog& log)
        : m_log(log)
    {
    }

    ~RecordingBackend() override
    {
        ++m_log.destructions;
    }

    void setCommandHandler(LocalMediaCommandHandler handler) override
    {
        m_log.handler = std::move(handler);
        ++m_log.subscriptions;
    }

    void publish(const LocalMediaSessionState& state, const LocalMediaSessionChanges& changes) override
    {
        m_log.state = state;
        m_log.changes = changes;
        ++m_log.publications;
    }

    void clear() override
    {
        // A native callback may already be running as the event is revoked.
        m_log.handler(LocalMediaButton::Pause);
        m_log.handler = {};
        m_log.state = {};
        ++m_log.clears;
    }

private:
    BackendLog& m_log;
};

LocalMediaSessionState playingTrack()
{
    LocalMediaSessionState state;
    state.trackId = QStringLiteral("first");
    state.metadata.kind = LocalMediaKind::Audio;
    state.metadata.title = QStringLiteral("Song");
    state.status = LocalMediaStatus::Playing;
    state.durationMs = 60'000;
    state.canSeek = true;
    state.canChangeRate = true;
    return state;
}

void drainCommands()
{
    QCoreApplication::sendPostedEvents(nullptr, QEvent::MetaCall);
}

void testPublication()
{
    BackendLog log;
    PlatformLocalMediaSession session(std::make_unique<RecordingBackend>(log));
    const PlatformLocalMediaSession::Clock::time_point start {};
    session.update({}, false, start);
    require(log.publications == 0 && log.clears == 0, "idle playback touched the backend");

    auto state = playingTrack();
    state.status = LocalMediaStatus::Changing;
    session.update(state, false, start);
    require(session.active() && log.subscriptions == 1 && log.publications == 1, "opening did not activate session");
    require(log.changes.metadata && log.changes.controls && log.changes.timeline, "opening omitted state fields");

    state.status = LocalMediaStatus::Playing;
    state.positionMs = 120;
    session.update(state, false, start + 100ms);
    require(log.publications == 2 && log.state.status == LocalMediaStatus::Playing && log.state.positionMs == 120,
        "opening to playback did not publish immediately");
    require(!log.changes.metadata && log.changes.controls && log.changes.timeline,
        "playback transition republished metadata or omitted timeline");

    state.positionMs = 4'000;
    session.update(state, false, start + 5099ms);
    require(log.publications == 2, "a position tick bypassed throttling");
    state.canGoNext = true;
    session.update(state, false, start + 5099ms);
    require(log.publications == 3 && log.changes.controls && !log.changes.timeline && log.state.positionMs == 120,
        "queue changes did not publish independently of position");
    state.positionMs = 5'000;
    session.update(state, false, start + 5100ms);
    require(log.publications == 4 && log.state.positionMs == 5'000 && log.changes.timeline && !log.changes.controls
            && !log.changes.metadata,
        "elapsed interval did not publish latest position alone");
    session.update(state, false, start + 11s);
    require(log.publications == 4, "an identical snapshot was published");

    state.status = LocalMediaStatus::Paused;
    state.positionMs = 6'000;
    session.update(state, false, start + 12s);
    require(log.state.status == LocalMediaStatus::Paused && log.state.positionMs == 6'000,
        "pause did not freeze the timeline at the latest position");
    state.positionMs = 26'000;
    session.update(state, true, start + 12100ms);
    require(log.state.positionMs == 26'000 && log.changes.timeline && !log.changes.controls,
        "an explicit paused seek did not bypass throttling");
    state.positionMs = 8'000;
    state.durationMs = 10'000;
    state.canSeek = false;
    session.update(state, false, start + 12200ms);
    require(log.changes.timeline && !log.state.canSeek && log.state.durationMs == 10'000,
        "updated timeline bounds did not publish immediately");
    state.rate = 1.5;
    session.update(state, false, start + 12300ms);
    require(
        log.changes.controls && log.changes.timeline && log.state.rate == 1.5, "rate change did not rebase timeline");

    state.trackId = QStringLiteral("second");
    state.positionMs = 0;
    session.update(state, false, start + 12400ms);
    require(log.subscriptions == 2 && log.changes.metadata && log.changes.controls && log.changes.timeline
            && log.state.trackId == state.trackId && log.state.positionMs == 0,
        "new track with identical metadata did not replace the session state");
    session.update({});
    session.clear();
    require(!session.active() && !log.handler && log.clears == 1, "inactive state did not clear exactly once");
}

void testMetadata()
{
    BackendLog log;
    PlatformLocalMediaSession session(std::make_unique<RecordingBackend>(log));
    auto state = playingTrack();
    state.metadata.title = QStringLiteral("  A\n\tB<3 ") + QChar(0) + QChar(0x202e) + QStringLiteral("\U0001f3b5  ");
    state.metadata.artist = QStringLiteral(" \u0915\u0932\u093e\u0915\u093e\u0930\u200d \u2764\ufe0f  ");
    state.metadata.album = QString(511, QLatin1Char('x')) + QStringLiteral("\U0001f600");
    state.metadata.artworkPng = "cover bytes";
    state.positionMs = state.durationMs + 1;
    session.update(state);
    require(log.state.metadata.title == QStringLiteral("A B<3 \U0001f3b5"),
        "title lost display characters or kept controls");
    require(log.state.metadata.artist == QStringLiteral("\u0915\u0932\u093e\u0915\u093e\u0930\u200d \u2764\ufe0f"),
        "artist lost valid Unicode");
    require(log.state.metadata.album == QString(511, QLatin1Char('x')), "metadata truncation split a surrogate pair");
    require(log.state.metadata.artworkPng == state.metadata.artworkPng, "thumbnail was discarded");
    require(log.state.positionMs == state.durationMs, "position exceeded duration");

    state.metadata.title = QString(1, QChar(0xd800)) + QLatin1Char('\n');
    state.metadata.artworkPng = QByteArray(4 * 1024 * 1024 + 1, 'x');
    state.durationMs = -10;
    state.positionMs = -20;
    state.rate = std::numeric_limits<double>::quiet_NaN();
    session.update(state);
    require(log.state.metadata.title == QStringLiteral("Spool"), "invalid title did not use the fallback");
    require(log.state.metadata.artworkPng.isEmpty(), "oversized artwork was exposed");
    require(log.state.durationMs == 0 && log.state.positionMs == 0 && !log.state.canSeek && log.state.rate == 1.0,
        "invalid timeline data was exposed");

    state.metadata.title = QString(513, QLatin1Char('y'));
    session.update(state);
    require(log.state.metadata.title.size() == 512, "long title was not bounded");
    const int publications = log.publications;
    state.metadata.title += QStringLiteral("ignored suffix");
    session.update(state);
    require(log.publications == publications, "metadata deduplication compared raw rather than sanitized values");
}

void testCommandsAndTeardown()
{
    BackendLog log;
    LocalMediaCommandHandler stale;
    QList<bool> pauseRequests;
    QList<qint64> seeks;
    QList<double> rates;
    int next = 0;
    int previous = 0;
    int stops = 0;
    {
        PlatformLocalMediaSession session(std::make_unique<RecordingBackend>(log));
        QObject::connect(&session, &PlatformLocalMediaSession::pauseRequested, &session,
            [&](bool paused) { pauseRequests.append(paused); });
        QObject::connect(&session, &PlatformLocalMediaSession::seekRequested, &session,
            [&](qint64 position) { seeks.append(position); });
        QObject::connect(
            &session, &PlatformLocalMediaSession::rateRequested, &session, [&](double rate) { rates.append(rate); });
        QObject::connect(&session, &PlatformLocalMediaSession::nextRequested, &session, [&] { ++next; });
        QObject::connect(&session, &PlatformLocalMediaSession::previousRequested, &session, [&] { ++previous; });
        QObject::connect(&session, &PlatformLocalMediaSession::stopRequested, &session, [&] {
            ++stops;
            session.clear();
        });

        auto state = playingTrack();
        state.canGoNext = true;
        state.canGoPrevious = true;
        session.update(state);
        std::thread nativeThread([handler = log.handler] {
            handler(LocalMediaButton::Pause);
            handler(LocalMediaButton::Play);
            handler(LocalMediaButton::Next);
            handler(LocalMediaButton::Previous);
            handler(LocalMediaSeek { -500 });
            handler(LocalMediaSeek { 10'000 });
            handler(LocalMediaSeek { 61'000 });
            handler(LocalMediaRate { 1.5 });
            handler(LocalMediaRate { 0.0 });
            handler(LocalMediaRate { 5.0 });
            handler(LocalMediaRate { std::numeric_limits<double>::infinity() });
        });
        nativeThread.join();
        require(pauseRequests.isEmpty() && seeks.isEmpty() && next == 0, "native callback ran outside Qt thread");
        drainCommands();
        require(pauseRequests == QList<bool> { true, false } && next == 1 && previous == 1,
            "button mapping dispatched incorrect requests");
        require(seeks == QList<qint64> { 0, 10'000, 60'000 } && rates == QList<double> { 1.5 },
            "seek clamping or rate validation failed");

        state.canSeek = state.canChangeRate = state.canGoNext = state.canGoPrevious = false;
        session.update(state);
        log.handler(LocalMediaButton::Next);
        log.handler(LocalMediaButton::Previous);
        log.handler(LocalMediaSeek { 100 });
        log.handler(LocalMediaRate { 1.0 });
        drainCommands();
        require(next == 1 && previous == 1 && seeks.size() == 3 && rates.size() == 1,
            "unavailable commands reached playback");

        const auto firstTrack = log.handler;
        firstTrack(LocalMediaButton::Pause);
        state.trackId = QStringLiteral("successor");
        session.update(state);
        firstTrack(LocalMediaButton::Play);
        drainCommands();
        require(pauseRequests.size() == 2, "retired track still accepted commands");

        const auto stopped = log.handler;
        stopped(LocalMediaButton::Stop);
        stopped(LocalMediaButton::Pause);
        drainCommands();
        require(
            stops == 1 && log.clears == 1 && pauseRequests.size() == 2, "stop did not invalidate pending callbacks");

        session.update(state);
        stopped(LocalMediaButton::Pause);
        drainCommands();
        require(pauseRequests.size() == 2, "callbacks from before stop crossed into the new activation");
        stale = log.handler;
        stale(LocalMediaButton::Pause);
    }
    stale(LocalMediaButton::Play);
    drainCommands();
    require(log.clears == 2 && log.destructions == 1 && !log.handler && pauseRequests.size() == 2,
        "teardown retained metadata or allowed native callbacks");
}

} // namespace

SPOOL_TEST_MAIN("local-media-session")
{
    QCoreApplication app(argc, argv);
    testPublication();
    testMetadata();
    testCommandsAndTeardown();
    return EXIT_SUCCESS;
}
