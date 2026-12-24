// Playing another copy of the same title: the player's Source menu and the
// offer to switch after heavy buffering.
#include "AppController.h"

#include "../common/AsyncTask.h"
#include "../player/PlayQueueController.h"
#include "../player/PlaybackFailurePolicy.h"
#include "../player/PlayerController.h"
#include "../provider/SourceHub.h"

#include <QDebug>

namespace Spool {

void AppController::connectSourceSwitching()
{
    m_rebufferClock.start();
    // A long stall changes no player state, so it is looked at while it lasts.
    m_rebufferTick.setInterval(1000);
    connect(&m_rebufferTick, &QTimer::timeout, this, &AppController::observeBuffering);
    // An offer left alone goes away like a dismissed one.
    m_bufferingPromptExpiry.setSingleShot(true);
    m_bufferingPromptExpiry.setInterval(30'000);
    connect(&m_bufferingPromptExpiry, &QTimer::timeout, this, &AppController::dismissBufferingPrompt);
    connect(m_player, &PlayerController::playbackStateChanged, this, &AppController::observeBuffering);
    connect(m_player, &PlayerController::sessionActiveChanged, this, [this] {
        observeBuffering();
        emit playbackSourcesChanged();
    });
}

QStringList AppController::playbackAlternates() const
{
    if (!m_player->sessionActive() || m_activePlaybackLive || m_activePlaybackItem.id.isEmpty() || inGroup())
        return {};
    return m_provider->alternatesOf(m_activePlaybackItem.id);
}

void AppController::setBufferingPrompt(const QVariantMap& prompt)
{
    if (m_bufferingPrompt == prompt)
        return;
    m_bufferingPrompt = prompt;
    if (prompt.isEmpty())
        m_bufferingPromptExpiry.stop();
    else
        m_bufferingPromptExpiry.start();
    emit bufferingPromptChanged();
}

void AppController::observeBuffering()
{
    const QString itemId = m_player->sessionActive() ? m_activePlaybackItem.id : QString();
    if (itemId != m_rebufferItemId) {
        m_rebuffer.reset();
        m_rebufferItemId = itemId;
        setBufferingPrompt({});
    }
    if (itemId.isEmpty()) {
        m_rebufferTick.stop();
        return;
    }
    if (m_player->buffering() && !m_rebuffer.fired())
        m_rebufferTick.start();
    else
        m_rebufferTick.stop();
    if (m_rebuffer.update(
            m_rebufferClock.elapsed(), m_player->fileLoaded(), m_player->buffering(), m_player->seeking()))
        offerBetterSource(itemId);
}

void AppController::offerBetterSource(const QString& itemId)
{
    const QStringList alternates = playbackAlternates();
    if (alternates.size() < 2 || m_dismissedSourcePrompts.contains(alternates.constFirst()))
        return;
    qInfo() << "app: heavy buffering; looking for a better source";
    m_provider->noteHeavyBuffering(itemId);
    Async::runScoped(
        this, m_provider->sourceChoices(itemId),
        [this, itemId](const std::vector<RankedSource>& ranked) {
            if (m_activePlaybackItem.id != itemId || !m_player->sessionActive())
                return;
            // The copy that stalled now ranks below every copy that should play.
            const auto index = SourceRanking::betterCopy(ranked, itemId);
            if (!index)
                return;
            const RankedSource *better = &ranked[*index];
            QVariantMap prompt = SourceHub::sourceChoiceRow(*better, m_provider->originOf(better->candidate.itemId));
            const QString name = prompt.value(QStringLiteral("name")).toString();
            prompt.insert(QStringLiteral("message"),
                better->quality.isEmpty() ? tr("Buffering a lot. Switch to %1?").arg(name)
                                          : tr("Buffering a lot. Switch to %1 (%2)?").arg(name, better->quality));
            setBufferingPrompt(prompt);
        },
        [](const std::exception_ptr&) {}, "buffering source offer");
}

void AppController::acceptBufferingPrompt()
{
    const QString itemId = m_bufferingPrompt.value(QStringLiteral("itemId")).toString();
    setBufferingPrompt({});
    if (!itemId.isEmpty())
        switchPlaybackSource(itemId);
}

void AppController::dismissBufferingPrompt()
{
    if (m_bufferingPrompt.isEmpty())
        return;
    // Not again for this title, whichever copy plays next.
    const QStringList alternates = m_provider->alternatesOf(m_activePlaybackItem.id);
    m_dismissedSourcePrompts.insert(alternates.value(0, m_activePlaybackItem.id));
    setBufferingPrompt({});
}

void AppController::switchPlaybackSource(const QString& itemId)
{
    const QString current = m_activePlaybackItem.id;
    if (itemId.isEmpty() || itemId == current)
        return;
    if (inGroup()) {
        showErrorToast(tr("Leave the playback group to switch source."));
        return;
    }
    if (!m_player->sessionActive() || !playbackAlternates().contains(itemId))
        return;
    const qint64 positionTicks = playbackPositionTicks(m_player->positionSeconds());
    const qint64 runtimeTicks = m_activePlaybackItem.runtimeTicks;
    const SeriesTrackPreferences tracks = m_player->selectedTrackPreferences();
    const bool paused = m_player->paused();
    setBufferingPrompt({});
    if (!beginAttempt({ .asker = PlayAttempt::Asker::Queue, .itemId = itemId, .local = true }))
        return;
    // The copy that plays now is not let go before the other one is known.
    m_attempt->playedId = current;
    const auto generation = lookUp(tr("Switching source…"));
    setStage(PlayAttempt::Stage::Starting);
    Async::runLatest(
        this, m_catalog->fetchItemDetails(itemId), m_playbackLoadGeneration, generation,
        [this, current, positionTicks, runtimeTicks, tracks, paused](const MovieItem& details) {
            if (!playbackStarting() || m_activePlaybackItem.id != current || !m_player->sessionActive()) {
                endAttempt();
                return;
            }
            // Another cut of the film: the same moment, not the same second,
            // and never past its end.
            const MovieItem next = PlaybackFailurePolicy::retryItem(
                details, SourceRanking::mapPosition(positionTicks, runtimeTicks, details.runtimeTicks));
            const MovieItem previous = m_activePlaybackItem;
            const bool queued = m_playQueue->currentItem().id == current;
            if (queued)
                m_playQueue->replaceCurrent(next);
            m_activePlaybackItem = next;
            m_attempt->playedId = next.id;
            m_upNextPolicy = {};
            Async::runScoped(
                this, startPlayback(next, paused, false, -2, -2, false, {}, tracks), []() {},
                [this, previous, next, queued](const std::exception_ptr& error) {
                    // The copy that was playing still is: everything goes back to it.
                    if (m_player->sessionActive() && m_activePlaybackItem.id == next.id) {
                        if (queued && m_playQueue->currentItem().id == next.id)
                            m_playQueue->replaceCurrent(previous);
                        m_activePlaybackItem = previous;
                        m_provider->returnPlaybackTo(previous.id);
                        emit playbackSourcesChanged();
                    }
                    startFailed(error);
                },
                "playback source switch");
        },
        [this](const std::exception_ptr& error) { startFailed(error); }, "playback source details");
}

} // namespace Spool
