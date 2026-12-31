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

QVariantMap AppController::versionInfo(const QString& language) const
{
    auto item = m_content->detailItem();
    const auto resumeRuntime = m_provider->resumeRuntime(item);
    int index = m_provider->versions(item).value(0);
    if (m_player->sessionActive() && item.id == m_activePlaybackItem.id) {
        for (int i = 0; i < item.mediaSources.size(); ++i)
            if (item.mediaSources.at(i).id == m_activeMediaSourceId)
                index = i;
    }
    if (!item.mediaSources.isEmpty()) {
        item.mediaSources = { item.mediaSources.at(index) };
        const auto runtime = item.mediaSources.constFirst().runtimeTicks;
        if (runtime > 0)
            item.runtimeTicks = runtime;
    }
    auto info = formatMediaInfo(item, language);
    info.insert(QStringLiteral("runtimeTicks"), item.runtimeTicks);
    info.insert(QStringLiteral("playActionLabel"), item.playActionLabel());
    info.insert(QStringLiteral("sameCut"), SourceRanking::sameRuntime(item.runtimeTicks, resumeRuntime));
    return info;
}

QVariantList AppController::versionRows(const QString& itemId, bool playing) const
{
    const auto item = playing ? m_activePlaybackItem : m_content->detailItem();
    if (item.id != itemId || item.mediaSources.size() < 2 || (playing && (!m_player->sessionActive() || inGroup()))
        || m_provider->onDevice(m_provider->accountOf(item.id)))
        return {};
    const auto resumeRuntime = playing ? item.runtimeTicks : m_provider->resumeRuntime(item);
    const int automatic = m_provider->versions(item, true).first();
    const int picked = m_provider->pickedVersion(item);
    QVariantList rows;
    for (int i = -1; i < item.mediaSources.size(); ++i) {
        const int index = i < 0 ? automatic : i;
        const auto& file = item.mediaSources.at(index);
        SourceCandidate facts;
        SourceRanking::applyDetails(facts, item, index);
        QString quality = SourceRanking::qualityLabel(facts);
        if (file.runtimeTicks > 0)
            quality += QStringLiteral(" · ") + runtimeLabel(file.runtimeTicks);
        if (!SourceRanking::sameRuntime(resumeRuntime, file.runtimeTicks))
            quality += QStringLiteral(" · ") + tr("Start from beginning");
        const auto name = file.name.isEmpty() ? tr("Version %1").arg(index + 1) : file.name;
        rows.append(QVariantMap { { "itemId", item.id }, { "file", i < 0 ? QString() : file.id },
            { "name", i < 0 ? tr("Automatic") : name },
            { "quality", i < 0 ? name + QStringLiteral(" · ") + quality : quality }, { "selected", i == picked },
            { "playing",
                m_player->sessionActive() && item.id == m_activePlaybackItem.id && i >= 0
                    && file.id == m_activeMediaSourceId } });
    }
    return rows;
}

void AppController::selectVersion(const QString& itemId, const QString& file, bool playing, bool fromStart)
{
    auto item = playing ? m_activePlaybackItem : m_content->detailItem();
    if (item.id != itemId || item.mediaSources.size() < 2 || m_busy
        || (playing && (!m_player->sessionActive() || inGroup())))
        return;
    int picked = -1;
    if (!file.isEmpty()) {
        for (int i = 0; i < item.mediaSources.size(); ++i)
            if (item.mediaSources.at(i).id == file)
                picked = i;
        if (picked < 0)
            return;
    }
    const auto previousRuntime = playing ? item.runtimeTicks : m_provider->resumeRuntime(item);
    m_provider->chooseVersion(item, picked, m_database);
    emit playbackSourcesChanged();
    const auto& next = item.mediaSources.at(m_provider->versions(item).first());
    const bool same = SourceRanking::sameRuntime(previousRuntime, next.runtimeTicks);
    if (!playing) {
        playItemId(itemId, fromStart || !same, true);
        return;
    }
    if (next.id == m_activeMediaSourceId)
        return;
    item.resumeTicks = same ? playbackPositionTicks(m_player->positionSeconds()) : 0;
    continueAttempt(tr("Starting…"));
    Async::runScoped(
        this,
        startPlayback(
            item, m_player->pauseRequested(), false, PlayStart::Version, {}, m_player->selectedTrackPreferences()),
        []() {}, [this](const std::exception_ptr& error) { startFailed(error); }, "playback version switch");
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
    if (m_player->buffering() && !(m_rebuffer.fired() && m_rebuffer.lowered()))
        m_rebufferTick.start();
    else
        m_rebufferTick.stop();
    const bool offer = m_rebuffer.update(
        m_rebufferClock.elapsed(), m_player->fileLoaded(), m_player->buffering(), m_player->seeking());
    // A film that waits for data measures the line while it waits.
    if (m_rebuffer.lowers(m_rebufferClock.elapsed(), m_provider->linkCeiling(m_provider->accountOf(itemId)),
            typedSourceAnalysis().bitrate)
        && lowerQualityAfterBuffering())
        return;
    if (offer)
        offerBetterSource(itemId);
}

bool AppController::lowerQualityAfterBuffering()
{
    if (!m_quality || m_quality->bitrateOverride() || m_quality->heightOverride() || m_busy || replacing()
        || m_activePlaybackLive || inGroup() || m_player->mediaKind() != QStringLiteral("video")
        || m_player->playbackItemId() != m_activePlaybackItem.id
        || m_activePlayMethod.compare(QStringLiteral("Transcode"), Qt::CaseInsensitive) == 0)
        return false;
    const QString account = m_provider->accountOf(m_activePlaybackItem.id);
    const auto *provider = m_provider->source(account);
    if (!provider || !provider->capabilities().testFlag(Provider::StreamQuality)
        || m_settings->effectiveValue(QStringLiteral("playback/manualStreamingBitrate"), account).toBool())
        return false;

    const auto source = typedSourceAnalysis();
    const int limit = m_settings->effectiveValue(QStringLiteral("playback/maxStreamingHeight"), account).toInt();
    // The film that stalled has measured the line by now: go below that,
    // not merely below the film. If it stopped three times without ever
    // waiting at a steady rate, go below the best that arrived: half the film
    // can still be more than the line carries.
    const auto lower = lowerRung(m_quality->ladder(source.bitrate, source.qualityHeight), source.bitrate, limit,
        m_provider->linkCarried(account));
    if (!lower)
        return false;
    setBufferingPrompt({});
    selectStreamingQuality(lower->bitrate, lower->height);
    m_loweredForBuffering = true;
    return true;
}

void AppController::offerBetterSource(const QString& itemId)
{
    const QStringList alternates = playbackAlternates();
    if (alternates.size() < 2 || m_offeredSourcePrompts.contains(alternates.constFirst()))
        return;
    qInfo() << "app: heavy buffering; looking for a better source";
    m_provider->noteHeavyBuffering(itemId);
    Async::runLatest(
        this, m_provider->sourceChoices(itemId), m_playbackLoadGeneration, m_playbackLoadGeneration.current(),
        [this, itemId, alternates](const std::vector<RankedSource>& ranked) {
            if (m_activePlaybackItem.id != itemId || playbackAlternates() != alternates)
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
            // Once for this title, whichever copy plays next.
            m_offeredSourcePrompts.insert(alternates.constFirst());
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
    setBufferingPrompt({});
}

bool AppController::noteBrokenCopy(const QString& itemId, qint64 positionTicks, bool paused)
{
    if (!m_attempt || !m_attempt->switchingFrom || m_attempt->switchingFrom->itemId != itemId)
        return false;
    m_attempt->switchingFrom = PlayAttempt::SourceSwitch { itemId, positionTicks, paused };
    return true;
}

void AppController::switchPlaybackSource(const QString& itemId)
{
    const QString current = m_activePlaybackItem.id;
    if (itemId.isEmpty() || itemId == current)
        return;
    if (inGroup()) {
        showErrorToast(tr("Leave Watch together to play this from another account."));
        return;
    }
    if (!m_player->sessionActive() || m_player->playbackItemId() != current || !playbackAlternates().contains(itemId))
        return;
    setBufferingPrompt({});
    if (!beginAttempt({ .asker = PlayAttempt::Asker::Queue, .itemId = itemId, .local = true }))
        return;
    // The copy that plays now is not let go before the other one is known.
    m_attempt->playedId = current;
    m_attempt->switchingFrom = PlayAttempt::SourceSwitch { current, playbackPositionTicks(m_player->positionSeconds()),
        m_player->pauseRequested() };
    const auto generation = lookUp(tr("Looking on the other account…"));
    setStage(PlayAttempt::Stage::Starting);
    Async::runLatest(
        this, m_catalog->fetchItemDetails(itemId), m_playbackLoadGeneration, generation,
        [this, current](const MovieItem& details) {
            if (!playbackStarting() || m_activePlaybackItem.id != current || !m_attempt->switchingFrom) {
                endAttempt();
                return;
            }
            const MovieItem previous = m_activePlaybackItem;
            const auto position = m_player->sessionActive() ? playbackPositionTicks(m_player->positionSeconds())
                                                            : m_attempt->switchingFrom->positionTicks;
            const MovieItem next = PlaybackFailurePolicy::retryItem(
                details, SourceRanking::mapPosition(position, previous.runtimeTicks, details.runtimeTicks));
            const bool queued = m_playQueue->currentItem().id == current;
            if (queued)
                m_playQueue->replaceCurrent(next);
            m_activePlaybackItem = next;
            m_attempt->playedId = next.id;
            m_upNextPolicy = {};
            Async::runScoped(
                this,
                startPlayback(next, false, false, PlayStart::Fresh, {}, m_player->selectedTrackPreferences(), false,
                    false, previous.runtimeTicks),
                []() {},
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
