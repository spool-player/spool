#include "LiveSessionOpener.h"

#include "../common/AsyncTask.h"

#include <QCoroFuture>
#include <QDebug>
#include <QPromise>
#include <QTimer>

#include <stdexcept>

namespace Spool {
namespace {

    void finish(const std::shared_ptr<QPromise<void>>& promise)
    {
        if (promise && !promise->future().isFinished())
            promise->finish();
    }

    // Finishes the promise on the way out unless it has been taken.
    struct FinishOnExit {
        std::shared_ptr<QPromise<void>> promise;
        ~FinishOnExit()
        {
            finish(promise);
        }
    };

} // namespace

LiveSessionOpener::LiveSessionOpener(PlaybackSource *source, QObject *parent)
    : QObject(parent)
    , m_source(source)
{
}

QCoro::Task<void> LiveSessionOpener::settle(std::function<QCoro::Task<void>()> release, QList<QFuture<void>> earlier)
{
    if (release)
        co_await release();
    for (QFuture<void>& future : earlier)
        co_await qCoro(future).waitForFinished();
}

QCoro::Task<std::optional<PlaybackSession>> LiveSessionOpener::open(MovieItem channel, bool forceTranscode,
    StreamChoice streams, std::function<QCoro::Task<void>()> release, std::function<bool()> current)
{
    const QPointer<LiveSessionOpener> guard(this);
    const auto finished = [](const QFuture<void>& future) { return future.isFinished(); };
    m_resolving.removeIf(finished);
    m_pending.removeIf(finished);
    const QList<QFuture<void>> resolving = m_resolving;
    const QList<QFuture<void>> earlier = m_pending;
    auto resolved = std::make_shared<QPromise<void>>();
    resolved->start();
    m_resolving.append(resolved->future());
    FinishOnExit resolvedOnExit { resolved };
    auto opened = std::make_shared<QPromise<void>>();
    opened->start();
    m_pending.append(opened->future());
    FinishOnExit settledOnExit { opened };

    if (release || !earlier.isEmpty()) {
        auto released = std::make_shared<QPromise<void>>();
        released->start();
        Async::runScoped(
            this, settle(std::move(release), earlier), [released] { finish(released); },
            [released](const std::exception_ptr&) { finish(released); }, "live session release");
        for (QFuture<void> future : resolving)
            co_await qCoro(future).waitForFinished();
        if (!guard)
            co_return std::nullopt;
        QTimer::singleShot(kReleaseWaitMs, Qt::PreciseTimer, this, [released] { finish(released); });
        co_await qCoro(released->future()).waitForFinished();
        if (!guard)
            co_return std::nullopt;
    }
    if (!current())
        co_return std::nullopt;
    if (!m_source)
        throw std::runtime_error("playback_unavailable");

    PlaybackSession session
        = co_await m_source->resolvePlayback(std::move(channel), forceTranscode, false, std::move(streams));
    if (!guard)
        co_return std::nullopt;
    if (!current()) {
        if (session.live) {
            qInfo() << "live tv: closing a channel a newer play superseded";
            // Later opens wait for this one until its stream has closed.
            close(session, std::exchange(settledOnExit.promise, nullptr));
        }
        co_return std::nullopt;
    }
    co_return session;
}

void LiveSessionOpener::close(const PlaybackSession& session)
{
    auto done = std::make_shared<QPromise<void>>();
    done->start();
    m_pending.append(done->future());
    close(session, std::move(done));
}

void LiveSessionOpener::close(const PlaybackSession& session, std::shared_ptr<QPromise<void>> done)
{
    if (!session.live || !m_source) {
        finish(done);
        return;
    }
    Async::runScoped(
        this, m_source->reportPlaybackStopped(session, 0, false, 1.0), [done](const PlaybackReply&) { finish(done); },
        [done](const std::exception_ptr&) { finish(done); }, "live session close");
}

LiveSessionClaim::LiveSessionClaim(LiveSessionOpener *opener, const PlaybackSession& session)
    : m_opener(opener)
{
    if (session.live)
        m_session = session;
}

LiveSessionClaim::~LiveSessionClaim()
{
    if (m_session && m_opener) {
        qInfo() << "live tv: closing a channel that never reached the player";
        m_opener->close(*m_session);
    }
}

} // namespace Spool
