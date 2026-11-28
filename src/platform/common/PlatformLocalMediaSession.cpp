#include "platform/PlatformLocalMediaSession.h"

#include <QMutex>

#include <cmath>
#include <utility>

namespace Spool {
namespace {

    constexpr auto timelineInterval = std::chrono::seconds(5);
    constexpr qsizetype metadataLimit = 512;
    constexpr qsizetype artworkLimit = 4 * 1024 * 1024;

    QString mediaText(const QString& text)
    {
        QString result;
        result.reserve(qMin(text.size(), metadataLimit));
        bool pendingSpace = false;
        for (qsizetype i = 0; i < text.size(); ++i) {
            const QChar character = text.at(i);
            if (character.isSpace()) {
                pendingSpace = !result.isEmpty();
                continue;
            }
            if (character.category() == QChar::Other_Control
                || (character.category() == QChar::Other_Format && character != QChar(0x200C)
                    && character != QChar(0x200D))) {
                continue;
            }
            const bool surrogatePair
                = character.isHighSurrogate() && i + 1 < text.size() && text.at(i + 1).isLowSurrogate();
            if (character.isSurrogate() && !surrogatePair)
                continue;
            if (result.size() + pendingSpace + (surrogatePair ? 2 : 1) > metadataLimit)
                break;
            if (pendingSpace)
                result += QLatin1Char(' ');
            pendingSpace = false;
            result += character;
            if (surrogatePair)
                result += text.at(++i);
        }
        return result;
    }

} // namespace

struct PlatformLocalMediaSession::CommandTarget {
    QMutex mutex;
    PlatformLocalMediaSession *session = nullptr;
};

PlatformLocalMediaSession::PlatformLocalMediaSession(std::unique_ptr<LocalMediaSessionBackend> backend)
    : m_backend(std::move(backend))
    , m_commandTarget(std::make_shared<CommandTarget>())
{
    m_commandTarget->session = this;
}

PlatformLocalMediaSession::~PlatformLocalMediaSession()
{
    {
        const QMutexLocker lock(&m_commandTarget->mutex);
        m_commandTarget->session = nullptr;
    }
    clear();
}

void PlatformLocalMediaSession::update(LocalMediaSessionState state, bool discontinuity, Clock::time_point now)
{
    if (state.status == LocalMediaStatus::Inactive) {
        clear();
        return;
    }
    const bool trackChanged = !active() || state.trackId != m_state.trackId;
    state.metadata.title = mediaText(state.metadata.title);
    if (state.metadata.title.isEmpty())
        state.metadata.title = QStringLiteral("Spool");
    state.metadata.artist = mediaText(state.metadata.artist);
    state.metadata.album = mediaText(state.metadata.album);
    if (state.metadata.artworkPng.size() > artworkLimit)
        state.metadata.artworkPng.clear();
    state.durationMs = qMax<qint64>(0, state.durationMs);
    state.positionMs = qMax<qint64>(0, state.positionMs);
    if (state.durationMs > 0)
        state.positionMs = qMin(state.positionMs, state.durationMs);
    else
        state.canSeek = false;
    state.rate = std::isfinite(state.rate) && state.rate > 0 ? qBound(0.2, state.rate, 4.0) : 1.0;

    const bool statusChanged = state.status != m_state.status || state.rate != m_state.rate;
    const bool timelineChanged = state.durationMs != m_state.durationMs || state.canSeek != m_state.canSeek;
    const LocalMediaSessionChanges changes {
        trackChanged || state.metadata != m_state.metadata,
        trackChanged || statusChanged || state.canChangeRate != m_state.canChangeRate
            || state.canGoNext != m_state.canGoNext || state.canGoPrevious != m_state.canGoPrevious,
        trackChanged || statusChanged || timelineChanged || discontinuity
            || (state.positionMs != m_state.positionMs && now - m_lastTimelineUpdate >= timelineInterval),
    };
    if (changes.timeline)
        m_lastTimelineUpdate = now;
    else
        state.positionMs = m_state.positionMs;
    m_state = std::move(state);
    if (trackChanged)
        m_backend->setCommandHandler(commandHandler());
    if (changes.metadata || changes.controls || changes.timeline)
        m_backend->publish(m_state, changes);
}

void PlatformLocalMediaSession::clear()
{
    if (!active())
        return;
    ++m_commandGeneration;
    m_state = {};
    m_backend->clear();
}

LocalMediaCommandHandler PlatformLocalMediaSession::commandHandler()
{
    const auto generation = ++m_commandGeneration;
    return [targetRef = std::weak_ptr(m_commandTarget), generation](LocalMediaCommand command) {
        const auto target = targetRef.lock();
        if (!target)
            return;
        const QMutexLocker lock(&target->mutex);
        if (auto *session = target->session) {
            QMetaObject::invokeMethod(
                session,
                [session, generation, command] {
                    if (generation == session->m_commandGeneration)
                        session->dispatch(command);
                },
                Qt::QueuedConnection);
        }
    };
}

void PlatformLocalMediaSession::dispatch(LocalMediaCommand command)
{
    if (!active())
        return;
    if (const auto *seek = std::get_if<LocalMediaSeek>(&command)) {
        if (m_state.canSeek)
            emit seekRequested(qBound<qint64>(0, seek->positionMs, m_state.durationMs));
        return;
    }
    if (const auto *rate = std::get_if<LocalMediaRate>(&command)) {
        if (m_state.canChangeRate && std::isfinite(rate->rate) && rate->rate >= 0.25 && rate->rate <= 4.0)
            emit rateRequested(rate->rate);
        return;
    }
    switch (std::get<LocalMediaButton>(command)) {
    case LocalMediaButton::Play:
        emit pauseRequested(false);
        break;
    case LocalMediaButton::Pause:
        emit pauseRequested(true);
        break;
    case LocalMediaButton::Stop:
        emit stopRequested();
        break;
    case LocalMediaButton::Next:
        if (m_state.canGoNext)
            emit nextRequested();
        break;
    case LocalMediaButton::Previous:
        if (m_state.canGoPrevious)
            emit previousRequested();
        break;
    }
}

} // namespace Spool
