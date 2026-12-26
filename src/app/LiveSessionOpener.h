#pragma once

#include "../media/MediaTypes.h"
#include "../provider/PlaybackSource.h"

#include <QCoroSignal>
#include <QCoroTask>
#include <QFuture>
#include <QList>
#include <QObject>
#include <QPointer>

#include <chrono>
#include <functional>
#include <memory>
#include <optional>

template <typename T> class QPromise;

namespace Spool {

// Opens live channels so that a tuner is never asked for two at once.
// Resolving a channel opens its stream on the server. Before the next
// channel resolves, an earlier open still under way is waited for, however
// long it takes: cut off, it would take a tuner that nothing then closes.
// Then the playing channel is released and earlier opens that never played
// are closed; only that wait is bounded, by kReleaseWaitMs. A channel that
// resolves after a newer play has superseded it is closed rather than
// returned: its stop report is what makes the provider close the stream.
class LiveSessionOpener final : public QObject {
    Q_OBJECT

public:
    // Jellyfin 12.4 takes about 2.1 s to stop a transcoded live session: it
    // ends ffmpeg, then the session, then the stream. The wait is bounded so
    // a server that never answers cannot hold zapping up.
    static constexpr int kReleaseWaitMs = 4000;

    explicit LiveSessionOpener(PlaybackSource *source, QObject *parent = nullptr);

    // `release`, when set, lets the playing live session go; `current` says
    // whether this open is still the one wanted. Empty when it is not.
    QCoro::Task<std::optional<PlaybackSession>> open(MovieItem channel, bool forceTranscode, StreamChoice streams,
        std::function<QCoro::Task<void>()> release, std::function<bool()> current);
    // Reports a resolved live session that never reached the player stopped.
    void close(const PlaybackSession& session);

private:
    void close(const PlaybackSession& session, std::shared_ptr<QPromise<void>> done);
    QCoro::Task<void> settle(std::function<QCoro::Task<void>()> release, QList<QFuture<void>> earlier);

    QPointer<PlaybackSource> m_source;
    // Resolves still under way; the next open waits for them without a bound.
    QList<QFuture<void>> m_resolving;
    // Opens and closes still under way; the next open waits for them, bounded.
    QList<QFuture<void>> m_pending;
};

// Waits until `emitter` says that stop report `reportId` has settled.
template <typename Emitter>
QCoro::Task<void> stopSettled(Emitter *emitter, void (Emitter::*settled)(quint64), quint64 reportId)
{
    const QPointer<Emitter> guard(emitter);
    while (guard && reportId != 0) {
        const std::optional<quint64> id = co_await qCoro(guard.data(), settled, std::chrono::seconds(30));
        if (!id || *id == reportId)
            co_return;
    }
}

// Holds a resolved live session until the player takes it, and closes it if
// the player never does.
class LiveSessionClaim final {
public:
    LiveSessionClaim(LiveSessionOpener *opener, const PlaybackSession& session);
    ~LiveSessionClaim();
    LiveSessionClaim(const LiveSessionClaim&) = delete;
    LiveSessionClaim& operator=(const LiveSessionClaim&) = delete;

    void handOff()
    {
        m_session.reset();
    }

private:
    QPointer<LiveSessionOpener> m_opener;
    std::optional<PlaybackSession> m_session;
};

} // namespace Spool
