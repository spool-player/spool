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
            const auto better = std::find_if(
                ranked.begin(), ranked.end(), [&](const RankedSource& source) { return source.problem.isEmpty(); });
            if (better == ranked.end() || better->candidate.itemId == itemId)
                return;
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
    const SeriesTrackPreferences tracks = m_player->selectedTrackPreferences();
    const bool paused = m_player->paused();
    setBufferingPrompt({});
    const auto generation = cancelPendingPlaybackRequests();
    if (!m_playbackLoadGeneration.isCurrent(generation))
        return;
    setBusy(true, tr("Switching source…"));
    Async::runLatest(
        this, m_catalog->fetchItemDetails(itemId), m_playbackLoadGeneration, generation,
        [this, current, positionTicks, tracks, paused](const MovieItem& details) {
            if (m_activePlaybackItem.id != current || !m_player->sessionActive()) {
                setBusy(false);
                return;
            }
            const MovieItem next = PlaybackFailurePolicy::retryItem(details, positionTicks);
            if (m_playQueue->currentItem().id == current)
                m_playQueue->replaceCurrent(next);
            m_activePlaybackItem = next;
            m_upNextPolicy = {};
            Async::runScoped(
                this, startPlayback(next, paused, false, -2, -2, false, {}, tracks), []() {},
                [this](const std::exception_ptr& error) {
                    setBusy(false);
                    showFailure(exceptionMessage(error));
                },
                "playback source switch");
        },
        [this](const std::exception_ptr& error) {
            setBusy(false);
            showFailure(exceptionMessage(error));
        },
        "playback source details");
}

} // namespace Spool
