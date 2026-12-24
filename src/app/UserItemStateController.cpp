#include "UserItemStateController.h"

#include "../common/AsyncTask.h"
#include "../player/PlaybackReporter.h"
#include "../provider/Catalog.h"
#include "../provider/SourceHub.h"

#include "BrowseSessionController.h"
#include "ContentModelController.h"
#include "HomeModelController.h"
#include "ItemStateLedger.h"
#include "SearchController.h"

namespace Spool {

UserItemStateController::UserItemStateController(UserItemStateSink *sink, ItemStateLedger *ledger,
    BrowseSessionController *currentItems, HomeModelController *home, ContentModelController *content,
    SearchController *search, Catalog *episodes, QObject *parent, PlaybackReporter *reporter)
    : QObject(parent)
    , m_reporter(reporter)
    , m_api(sink)
    , m_ledger(ledger)
    , m_browse(currentItems)
    , m_home(home)
    , m_content(content)
    , m_search(search)
    , m_episodes(episodes)
{
    // Sources report a change once per item; one refresh covers a burst.
    m_refreshTimer.setSingleShot(true);
    m_refreshTimer.setInterval(500);
    connect(&m_refreshTimer, &QTimer::timeout, this, &UserItemStateController::refreshChanged);
    m_staleTimer.setSingleShot(true);
    m_staleTimer.setInterval(5000);
    connect(&m_staleTimer, &QTimer::timeout, this, &UserItemStateController::startAccountRefresh);
    if (m_reporter)
        connect(m_reporter, &PlaybackReporter::userStateReceived, this, &UserItemStateController::applySourceState);
}

void UserItemStateController::applyResumeTicks(const QString& itemId, qint64 positionTicks)
{
    if (itemId.isEmpty() || positionTicks < 0)
        return;

    if (m_content)
        m_content->updateResumeTicks(itemId, positionTicks);
    if (m_browse)
        m_browse->updateResumeTicks(itemId, positionTicks);
    if (m_home)
        m_home->updateResumeTicks(itemId, positionTicks);
    if (m_search)
        m_search->updateResumeTicks(itemId, positionTicks);
}

void UserItemStateController::applyFavorite(const QString& itemId, bool favorite)
{
    if (itemId.isEmpty())
        return;

    if (m_browse)
        m_browse->updateFavorite(itemId, favorite);
    if (m_home)
        m_home->updateFavorite(itemId, favorite);
    if (m_content)
        m_content->updateFavorite(itemId, favorite);
    if (m_search)
        m_search->updateFavorite(itemId, favorite);
    emit favoriteChanged(itemId, favorite);
}

void UserItemStateController::applyPlayed(const QString& itemId, bool played)
{
    if (itemId.isEmpty())
        return;

    if (m_content)
        m_content->updatePlayed(itemId, played);
    if (m_browse)
        m_browse->updatePlayed(itemId, played);
    if (m_home)
        m_home->updatePlayed(itemId, played);
    if (m_search)
        m_search->updatePlayed(itemId, played);
    emit playedChanged(itemId, played);
}

namespace {

    // A source can announce our own write, and accept it, before its lists
    // show it.
    constexpr int kSourceSettleMs = 2000;

    QStringList uniqueTargetIds(const QString& primaryId, const QStringList& extraIds)
    {
        QStringList ids;
        const auto add = [&ids](const QString& candidate) {
            if (!candidate.isEmpty() && !ids.contains(candidate))
                ids.append(candidate);
        };
        add(primaryId);
        for (const QString& extra : extraIds)
            add(extra);
        return ids;
    }

} // namespace

void UserItemStateController::recordPlaybackStopped(const MovieItem& item, const QString& itemId, qint64 positionTicks,
    bool watched, const MovieItem& successor, quint64 reportId)
{
    const QStringList coveredIds = item.id == itemId ? itemCoveredIds(item) : uniqueTargetIds(itemId, {});
    // An older manual write may still finish, but its acknowledgement must
    // not erase progress or completion observed after the user requested it.
    for (const QString& id : coveredIds) {
        const auto pending = m_pendingWrites.find(id);
        if (pending != m_pendingWrites.end())
            pending->playbackRevision.invalidate();
        if (reportId != 0)
            m_unacceptedStops.insert(id, reportId);
    }
    if (!watched) {
        for (const QString& id : coveredIds)
            applyResumeTicks(id, positionTicks);
        if (m_home && item.id == itemId)
            m_home->upsertResumeItem(item, positionTicks);
        return;
    }
    if (itemId.isEmpty())
        return;
    if (reportId != 0)
        m_pendingPlaybackWatched.insert(itemId, { reportId, coveredIds });
    if (m_home && item.id == itemId)
        m_home->advanceNextUp(item, successor);
    for (const QString& id : coveredIds)
        applyPlayed(id, true);
    if (reportId != 0 && item.id == itemId && coveredIds.size() == 1)
        resolveCoveredIds(item, reportId);
}

void UserItemStateController::resolveCoveredIds(const MovieItem& item, quint64 reportId)
{
    // Search, details and group playback hand over a split file's item
    // alone. Its season listing joins it with the rest of the file.
    if (!m_episodes || item.itemType != QStringLiteral("Episode") || item.mediaFileId.isEmpty()
        || item.seriesId.isEmpty())
        return;
    const auto entry = m_pendingPlaybackWatched.find(item.id);
    if (entry == m_pendingPlaybackWatched.end() || entry->reportId != reportId)
        return;
    entry->resolving = true;
    const QString itemId = item.id;
    const auto settle = [this, itemId, reportId](const QStringList& ids) {
        const auto pending = m_pendingPlaybackWatched.find(itemId);
        if (pending == m_pendingPlaybackWatched.end() || pending->reportId != reportId)
            return;
        QStringList added;
        for (const QString& id : ids) {
            if (!pending->coveredIds.contains(id))
                added.append(id);
        }
        pending->coveredIds.append(added);
        pending->resolving = false;
        const bool persist = pending->persistRequested;
        QPointer<UserItemStateController> guard(this);
        for (const QString& id : added) {
            if (!guard)
                return;
            applyPlayed(id, true);
        }
        if (guard && persist)
            persistPlaybackWatched(itemId, reportId);
    };
    Async::runScoped(
        this, m_episodes->fetchEpisodes(item.seriesId, item.seasonId),
        [settle, item](const std::vector<MovieItem>& episodes) {
            const auto file = std::find_if(episodes.cbegin(), episodes.cend(), [&item](const MovieItem& episode) {
                return episode.seasonNumber == item.seasonNumber && itemsShareMediaFile(episode, item)
                    && itemCoversId(episode, item.id);
            });
            settle(file == episodes.cend() ? QStringList {} : itemCoveredIds(*file));
        },
        [settle](const std::exception_ptr&) { settle({}); }, "covered episode lookup");
}

void UserItemStateController::persistPlaybackWatched(const QString& itemId, quint64 reportId)
{
    const auto pending = m_pendingPlaybackWatched.constFind(itemId);
    if (pending == m_pendingPlaybackWatched.cend() || pending->reportId != reportId)
        return;
    if (pending->resolving) {
        m_pendingPlaybackWatched[itemId].persistRequested = true;
        return;
    }
    const QStringList coveredIds = pending->coveredIds;
    m_pendingPlaybackWatched.remove(itemId);
    // Models already reflect the observed completion; only the server write
    // remains, serialized behind any earlier manual writes for each item.
    for (const QString& id : coveredIds)
        enqueueWrite(id, WriteKind::Played, true, false);
}

bool UserItemStateController::suspended(const QString& id) const
{
    return std::ranges::any_of(m_restarting, [&](const auto& account) { return SourceHub::belongsTo(id, account); });
}

void UserItemStateController::suspendAccount(const QString& accountId)
{
    m_restarting.insert(accountId);
    // The old instance can finish after its replacement. Only the new
    // attempt may acknowledge the write at the head of an item's queue.
    for (auto it = m_pendingWrites.begin(); it != m_pendingWrites.end(); ++it) {
        if (SourceHub::belongsTo(it.key(), accountId))
            it->attempt = 0;
    }
}

void UserItemStateController::resumeAccount(const QString& accountId)
{
    if (!m_restarting.remove(accountId))
        return;
    const auto ids = m_pendingWrites.keys();
    for (const auto& id : ids) {
        if (SourceHub::belongsTo(id, accountId))
            startNextWrite(id);
    }
}

void UserItemStateController::forgetAccount(const QString& accountId)
{
    m_restarting.remove(accountId);
    const auto owned = [&](const auto& entry) { return SourceHub::belongsTo(entry.key(), accountId); };
    m_pendingWrites.removeIf(owned);
    m_pendingPlaybackWatched.removeIf(owned);
    m_unacceptedStops.removeIf(owned);
    m_settling.removeIf(owned);
    m_waitingChanges.removeIf([&](const auto& id) { return SourceHub::belongsTo(id, accountId); });
    m_changedAccounts.remove(accountId);
    m_staleAccounts.remove(accountId);
    m_refreshGeneration.invalidate();
}

void UserItemStateController::noteSourceChange(const QString& itemId)
{
    if (itemId.isEmpty())
        return;
    m_waitingChanges.insert(itemId);
    scheduleRefresh();
}

void UserItemStateController::refreshFromSource()
{
    m_allChanged = true;
    scheduleRefresh();
}

void UserItemStateController::refreshAccount(const QString& accountId)
{
    m_staleAccounts.insert(accountId);
    if (!m_staleTimer.isActive())
        startAccountRefresh();
}

void UserItemStateController::startAccountRefresh()
{
    if (m_staleAccounts.isEmpty())
        return;
    m_changedAccounts.unite(std::exchange(m_staleAccounts, {}));
    m_staleTimer.start();
    scheduleRefresh();
}

bool UserItemStateController::applySourceState(const QString& itemId, const UserState& state, quint64 acceptedStop)
{
    if (itemId.isEmpty() || unsaved(itemId, acceptedStop))
        return false;
    const QPointer<UserItemStateController> guard(this);
    if (state.favorite)
        applyFavorite(itemId, *state.favorite);
    // Marking either way clears the position and takes the item out of
    // Continue Watching, so "not watched, at 12:00" is only the position.
    const bool partway = !state.played.value_or(false) && state.resumeTicks.value_or(0) > 0;
    if (guard && state.played && !partway)
        applyPlayed(itemId, *state.played);
    if (guard && state.resumeTicks)
        applyResumeTicks(itemId, *state.resumeTicks);
    if (!guard)
        return false;
    // The source's word, not this session's: a later listing may correct it.
    release([&itemId](const QString& id) { return id == itemId; });
    // Applying it retired a refresh already on its way.
    scheduleRefresh();
    return true;
}

bool UserItemStateController::noteSourceState(const QString& itemId, const UserState& state)
{
    const QPointer<UserItemStateController> guard(this);
    const bool applied = applySourceState(itemId, state);
    if (!guard)
        return false;
    const bool rowsKept = (!state.played && !state.resumeTicks)
        || (!state.played.value_or(false) && state.resumeTicks.value_or(0) > 0 && m_home
            && m_home->showsResumeItem(itemId));
    if (applied && rowsKept)
        return true;
    noteSourceChange(itemId);
    return false;
}

void UserItemStateController::setRefreshHeld(bool held)
{
    m_refreshHeld = held;
    scheduleRefresh();
}

void UserItemStateController::playbackStopAccepted(quint64 reportId)
{
    const QStringList ids = m_unacceptedStops.keys(reportId);
    for (const auto& id : ids) {
        m_unacceptedStops.remove(id);
        m_waitingChanges.insert(id);
    }
    settle(ids);
}

void UserItemStateController::settle(const QStringList& ids)
{
    if (ids.isEmpty())
        return;
    const quint64 token = ++m_settleToken;
    for (const QString& id : ids)
        m_settling.insert(id, token);
    QTimer::singleShot(kSourceSettleMs, this, [this, token] {
        m_settling.removeIf([token](const auto& entry) { return entry.value() == token; });
        scheduleRefresh();
    });
}

bool UserItemStateController::writesPending() const
{
    const auto visible = [this](const auto& pending) {
        return std::any_of(pending.keyBegin(), pending.keyEnd(), [this](const auto& id) { return !suspended(id); });
    };
    return visible(m_pendingWrites) || visible(m_pendingPlaybackWatched);
}

bool UserItemStateController::unsaved(const QString& itemId, quint64 acceptedStop) const
{
    return m_pendingWrites.contains(itemId) || m_settling.contains(itemId)
        || std::any_of(m_pendingPlaybackWatched.cbegin(), m_pendingPlaybackWatched.cend(),
            [&itemId](const PendingPlaybackWatched& pending) { return pending.coveredIds.contains(itemId); })
        || m_unacceptedStops.value(itemId, acceptedStop) != acceptedStop;
}

void UserItemStateController::release(const std::function<bool(const QString&)>& released)
{
    m_ledger->release(released);
    if (m_home)
        m_home->releaseLocalState(released);
}

void UserItemStateController::scheduleRefresh()
{
    if (!m_refreshHeld && !m_refreshTimer.isActive()
        && (m_allChanged || !m_changedAccounts.isEmpty() || !m_waitingChanges.isEmpty()))
        m_refreshTimer.start();
}

void UserItemStateController::refreshChanged()
{
    if (m_refreshHeld)
        return;
    const bool all = std::exchange(m_allChanged, false);
    const auto accounts = std::exchange(m_changedAccounts, {});
    auto changed = m_waitingChanges;
    changed.removeIf([this](const QString& id) { return unsaved(id); });
    if (!all && accounts.isEmpty() && changed.isEmpty())
        return;
    const auto refresh = [guard = QPointer(this), all, accounts, changed, generation = m_refreshGeneration.current()](
                             const auto& received) {
        if (!guard || !guard->m_refreshGeneration.isCurrent(generation))
            return;
        const auto ready = [&](const QString& id) {
            return (all || changed.contains(id)
                       || std::ranges::any_of(
                           accounts, [&](const QString& account) { return SourceHub::belongsTo(id, account); }))
                && received(id) && !guard->unsaved(id);
        };
        guard->release(ready);
        guard->m_waitingChanges.removeIf(ready);
        if (guard->m_content)
            guard->m_content->refreshItems(ready);
    };
    if (m_home)
        m_home->refreshPlaybackRows(refresh);
    else
        refresh([](const QString&) { return true; });
}

void UserItemStateController::setFavorite(const QString& itemId, bool favorite)
{
    enqueueWrite(itemId, WriteKind::Favorite, favorite);
}

void UserItemStateController::setPlayed(const QString& itemId, bool played, const QStringList& coveredItemIds)
{
    const QStringList targetIds = uniqueTargetIds(itemId, coveredItemIds);
    for (const QString& id : targetIds) {
        m_pendingPlaybackWatched.remove(id);
        enqueueWrite(id, WriteKind::Played, played);
    }
}

void UserItemStateController::clearProgress(const QString& itemId, const QStringList& coveredItemIds)
{
    const QStringList targetIds = uniqueTargetIds(itemId, coveredItemIds);
    for (const QString& id : targetIds) {
        m_pendingPlaybackWatched.remove(id);
        enqueueWrite(id, WriteKind::ClearProgress, false);
    }
}

void UserItemStateController::enqueueWrite(const QString& itemId, WriteKind kind, bool value, bool publish)
{
    if (itemId.isEmpty() || !m_api || (!m_api->signedIn() && !suspended(itemId)))
        return;

    // Serialize writes for an item so the server sees the same order as the
    // client. Manual edits become visible only after the server accepts them;
    // a failed edit therefore cannot lose resume rows or invent a prior value.
    auto& pending = m_pendingWrites[itemId];
    pending.requests.enqueue({ kind, value, publish, pending.playbackRevision.current() });
    if (pending.requests.size() == 1)
        startNextWrite(itemId);
}

void UserItemStateController::startNextWrite(const QString& itemId)
{
    auto pending = m_pendingWrites.find(itemId);
    if (pending == m_pendingWrites.end() || pending->requests.isEmpty() || suspended(itemId))
        return;
    const PendingWrite write = pending->requests.head();
    const auto generation = ++m_attempt;
    pending->attempt = generation;
    if (m_reporter && write.kind != WriteKind::Favorite
        && m_reporter->deferUntilStopped(itemId, [guard = QPointer(this), itemId, generation] {
               if (guard && guard->m_pendingWrites.value(itemId).attempt == generation)
                   guard->startNextWrite(itemId);
           }))
        return;
    QCoro::Task<void> task = write.kind == WriteKind::Favorite ? m_api->setItemFavorite(itemId, write.value)
        : write.kind == WriteKind::Played                      ? m_api->setItemPlayed(itemId, write.value)
                                                               : m_api->setItemPlaybackPosition(itemId, 0);
    Async::runScoped(
        this, std::move(task), [this, itemId, write, generation]() { finishWrite(itemId, write, generation); },
        [this, itemId, write, generation](
            const std::exception_ptr& error) { finishWrite(itemId, write, generation, error); },
        "item state write");
}

void UserItemStateController::finishWrite(const QString& itemId, const PendingWrite& write,
    RequestGeneration::Token generation, const std::exception_ptr& error)
{
    auto pending = m_pendingWrites.find(itemId);
    if (pending == m_pendingWrites.end() || pending->attempt != generation)
        return;
    const bool revisionCurrent = pending->playbackRevision.isCurrent(write.playbackRevision);
    const bool publish = write.publish && (write.kind == WriteKind::Favorite || revisionCurrent);
    pending->requests.dequeue();
    const bool more = !pending->requests.isEmpty();
    if (!more)
        m_pendingWrites.erase(pending);

    QPointer<UserItemStateController> guard(this);
    if (error) {
        // Roll back an optimistic completion write that the server rejected so a
        // collapsed multi-episode row never claims every covered item is watched.
        if (!write.publish && write.kind == WriteKind::Played && write.value && revisionCurrent)
            applyPlayed(itemId, false);
        emit errorOccurred(exceptionMessage(error));
    } else if (publish) {
        if (write.kind != WriteKind::Favorite)
            m_unacceptedStops.remove(itemId);
        if (write.kind == WriteKind::Favorite) {
            applyFavorite(itemId, write.value);
        } else if (write.kind == WriteKind::ClearProgress) {
            applyResumeTicks(itemId, 0);
            applyPlayed(itemId, false);
        } else {
            applyPlayed(itemId, write.value);
        }
    }
    if (!error && m_home && write.kind != WriteKind::Favorite)
        m_home->refreshPlaybackRows();
    // Model and error signals can reset the account or destroy the controller.
    if (!guard || (more && m_pendingWrites.value(itemId).attempt != generation))
        return;
    if (more)
        startNextWrite(itemId);
    else
        settle({ itemId });
}

} // namespace Spool
