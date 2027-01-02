#include "UserItemStateController.h"

#include "../common/AsyncTask.h"
#include "../common/UserErrorFormatter.h"
#include "../player/PlaybackReporter.h"
#include "../provider/Catalog.h"
#include "DownloadManager.h"
#include "PlayOutbox.h"

#include <QDateTime>

#include <algorithm>

namespace Spool {

UserItemStateController::UserItemStateController(
    UserItemStateSink *sink, ItemStateLedger *ledger, Catalog *catalog, QObject *parent, PlaybackReporter *reporter)
    : QObject(parent)
    , m_reporter(reporter)
    , m_api(sink)
    , m_ledger(ledger)
    , m_menuItem(ledger)
    , m_catalog(catalog)
{
    connect(&m_menuItem, &MovieGridModel::dataChanged, this, &UserItemStateController::menuItemChanged);
    // Sources report a change once per item; one refresh covers a burst.
    m_refreshTimer.setSingleShot(true);
    m_refreshTimer.setInterval(500);
    connect(&m_refreshTimer, &QTimer::timeout, this, &UserItemStateController::refreshChanged);
    m_staleTimer.setSingleShot(true);
    connect(&m_staleTimer, &QTimer::timeout, this, &UserItemStateController::startAccountRefresh);
    if (m_reporter) {
        connect(m_reporter, &PlaybackReporter::userStateReceived, this, &UserItemStateController::applySourceState);
        connect(m_reporter, &PlaybackReporter::stopLost, this, &UserItemStateController::playbackStopLost);
        connect(m_reporter, &PlaybackReporter::started, this, [this](const QString& id) { m_lostStops.remove(id); });
    }
}

void UserItemStateController::setOutbox(PlayOutbox *outbox)
{
    m_outbox = outbox;
}

void UserItemStateController::attachDownloads(DownloadManager *downloads)
{
    m_downloads = downloads;
}

void UserItemStateController::keep(const QString& itemId, const UserState& state)
{
    askAgain(itemId);
    if (state.played) {
        for (const QString& parentId : m_ledger->parentContainers(itemId))
            askAgain(parentId);
    }
    m_ledger->publish(itemId, state, true);
}

void UserItemStateController::askAgain(const QString& itemId)
{
    if (m_asked.remove(itemId))
        m_waitingChanges.insert(itemId);
}

namespace {

    PlayOutbox::Mark markOf(bool favorite)
    {
        return favorite ? PlayOutbox::Mark::Favorite : PlayOutbox::Mark::Played;
    }

    // A source can announce our own write, and accept it, before its lists
    // show it.
    constexpr int kSourceSettleMs = 2000;
    // Accounts that reconnect within this time are asked together.
    constexpr int kGatherAccountsMs = 2000;

    // The rest of a larger change goes with the next one. The page that lists
    // that many fetches itself again.
    constexpr qsizetype kItemsPerNotice = 200;

    // A file starts over once it is finished, also where only some of the
    // episodes in it are known.
    constexpr UserState kWatchedToTheEnd { .played = true, .favorite = std::nullopt, .resumeTicks = 0 };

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
    if (!keepsPlace(item.itemType, item.runtimeTicks, positionTicks))
        positionTicks = 0;
    if (item.id == itemId)
        emit playbackStopped(item, positionTicks, watched, successor);
    if (!watched) {
        for (const QString& id : coveredIds)
            keep(id, { .resumeTicks = positionTicks });
        return;
    }
    if (itemId.isEmpty())
        return;
    if (reportId != 0)
        m_pendingPlaybackWatched.insert(itemId, { m_ledger->ownerOf(itemId), reportId, coveredIds });
    for (const QString& id : coveredIds)
        keep(id, kWatchedToTheEnd);
    if (reportId != 0 && item.id == itemId && coveredIds.size() == 1)
        resolveCoveredIds(item, reportId);
}

void UserItemStateController::resolveCoveredIds(const MovieItem& item, quint64 reportId)
{
    // Search, details and group playback hand over a split file's item
    // alone. Its season listing joins it with the rest of the file.
    if (!m_catalog || item.itemType != QStringLiteral("Episode") || item.mediaFileId.isEmpty()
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
        const qint64 deviceAtMs = pending->deviceAtMs;
        const bool startReported = pending->startReported;
        QPointer<UserItemStateController> guard(this);
        for (const QString& id : added) {
            if (!guard)
                return;
            keep(id, kWatchedToTheEnd);
        }
        if (guard && persist)
            persistPlaybackWatched(itemId, reportId, deviceAtMs, startReported);
    };
    Async::runScoped(
        this, m_catalog->fetchEpisodes(item.seriesId, item.seasonId),
        [settle, item](const std::vector<MovieItem>& episodes) {
            const auto file = std::find_if(episodes.cbegin(), episodes.cend(), [&item](const MovieItem& episode) {
                return episode.seasonNumber == item.seasonNumber && itemsShareMediaFile(episode, item)
                    && itemCoversId(episode, item.id);
            });
            settle(file == episodes.cend() ? QStringList {} : itemCoveredIds(*file));
        },
        [settle](const std::exception_ptr&) { settle({}); }, "covered episode lookup");
}

void UserItemStateController::persistPlaybackWatched(
    const QString& itemId, quint64 reportId, qint64 deviceAtMs, bool startReported)
{
    const auto pending = m_pendingPlaybackWatched.find(itemId);
    if (pending == m_pendingPlaybackWatched.end() || pending->reportId != reportId)
        return;
    if (pending->resolving) {
        pending->persistRequested = true;
        pending->deviceAtMs = deviceAtMs;
        pending->startReported = startReported;
        return;
    }
    const QStringList coveredIds = pending->coveredIds;
    m_pendingPlaybackWatched.remove(itemId);
    // Models already reflect the observed completion; only the server write
    // remains, serialized behind any earlier manual writes for each item.
    for (const QString& id : coveredIds) {
        // The reporter has said so of the item itself, with what it knows. The
        // source was told no start for the others in its file.
        if (id != itemId)
            emit playUnsent({ id, deviceAtMs, 0, 0, true }, reportId);
        enqueueWrite(
            id, WriteKind::Played, true, false, false, reportId, startReported && id == itemId ? 0 : deviceAtMs);
    }
}

void UserItemStateController::keepAccount(const QString& accountId)
{
    m_awayAccounts.remove(accountId);
    const auto ids = m_pendingWrites.keys();
    for (const auto& id : ids) {
        if (const auto pending = m_pendingWrites.constFind(id);
            pending != m_pendingWrites.cend() && pending->account == accountId && pending->attempt == 0)
            startNextWrite(id);
    }
    const auto stops = m_lostStops.keys();
    for (const auto& id : stops) {
        if (m_lostStops.value(id).account == accountId)
            rescueStop(id);
    }
    for (const QString& id : m_ledger->keptItems()) {
        if (m_ledger->owns(accountId, id))
            m_waitingChanges.insert(id);
    }
    scheduleRefresh();
}

void UserItemStateController::holdAccount(const QString& accountId)
{
    m_awayAccounts.insert(accountId);
    // The old instance can finish after its replacement. Only the new
    // attempt may acknowledge the write at the head of an item's queue. What a
    // lost stop left is not sent again: something newer may be known by then.
    QHash<QString, QList<PendingWrite>> interrupted;
    m_pendingWrites.removeIf([&](const auto& entry) {
        ItemWrites& writes = entry.value();
        if (writes.account != accountId)
            return false;
        writes.attempt = 0;
        writes.requests.removeIf([&](const PendingWrite& write) {
            if (write.rescued)
                return true;
            if (!m_outbox || !write.publish || write.kind == WriteKind::Position)
                return false;
            if (write.kind == WriteKind::Favorite || writes.playbackRevision.isCurrent(write.playbackRevision))
                interrupted[entry.key()].append(write);
            else
                m_outbox->clearMark(entry.key(), PlayOutbox::Mark::Played);
            return true;
        });
        return writes.requests.isEmpty();
    });
    for (auto it = interrupted.cbegin(); it != interrupted.cend(); ++it) {
        for (const auto& write : it.value())
            m_outbox->keepMark(it.key(), markOf(write.kind == WriteKind::Favorite), write.value != 0, write.deviceAtMs);
    }
    const auto asked = m_asked.keys();
    for (const QString& id : asked) {
        if (m_ledger->owns(accountId, id))
            askAgain(id);
    }
}

void UserItemStateController::hideAccount(const QString& accountId)
{
    holdAccount(accountId);
    if (m_ledger->owns(accountId, menuItem().id))
        setMenuItem({});
}

void UserItemStateController::forgetAccount(const QString& accountId)
{
    hideAccount(accountId);
    m_awayAccounts.remove(accountId);
    m_pendingWrites.removeIf([&](const auto& entry) { return entry.value().account == accountId; });
    m_pendingPlaybackWatched.removeIf([&](const auto& entry) { return entry.value().account == accountId; });
    const auto owned = [&](const auto& entry) { return m_ledger->owns(accountId, entry.key()); };
    for (const QString& id : m_lostStops.keys()) {
        if (m_ledger->owns(accountId, id))
            emit playSuperseded(id);
    }
    m_unacceptedStops.removeIf(owned);
    m_lostStops.removeIf(owned);
    m_settling.removeIf(owned);
    m_waitingChanges.removeIf([&](const QString& id) { return m_ledger->owns(accountId, id); });
    m_changedAccounts.remove(accountId);
    m_staleAccounts.remove(accountId);
    m_ledger->forgetAccount(accountId);
}

void UserItemStateController::noteSourceChange(const QString& itemId)
{
    if (itemId.isEmpty())
        return;
    m_lostStops.remove(itemId);
    m_waitingChanges.insert(itemId);
    for (const QString& parentId : m_ledger->parentContainers(itemId))
        m_waitingChanges.insert(parentId);
    scheduleRefresh();
}

void UserItemStateController::noteSourceChanges(const QStringList& itemIds)
{
    for (const QString& id : itemIds)
        noteSourceChange(id);
}

void UserItemStateController::refreshFromSource()
{
    m_allChanged = true;
    scheduleRefresh();
}

void UserItemStateController::refreshAccount(const QString& accountId)
{
    m_staleAccounts.insert(accountId);
    // Sources come back together once the network does, and lose it again
    // together. The next accounts wait longer each time, until it is quiet.
    if (!m_staleTimer.isActive())
        m_staleTimer.start(kGatherAccountsMs);
}

void UserItemStateController::notePlaybackRowsChanged()
{
    m_rowsChanged = true;
    scheduleRefresh();
}

void UserItemStateController::startAccountRefresh()
{
    if (m_staleAccounts.isEmpty()) {
        m_stalePauseMs = kStalePauseMs;
        return;
    }
    m_changedAccounts.unite(std::exchange(m_staleAccounts, {}));
    m_staleTimer.start(m_stalePauseMs);
    m_stalePauseMs = std::min(m_stalePauseMs * 2, 60'000);
    scheduleRefresh();
}

bool UserItemStateController::applySourceState(const QString& itemId, const UserState& state, quint64 acceptedStop)
{
    if (itemId.isEmpty() || unsaved(itemId, acceptedStop))
        return false;
    askAgain(itemId);
    const QStringList parents = state.played ? m_ledger->parentContainers(itemId) : QStringList {};
    const QPointer<UserItemStateController> guard(this);
    m_ledger->publish(itemId, state, false);
    if (guard) {
        for (const QString& parentId : parents)
            m_waitingChanges.insert(parentId);
        scheduleRefresh();
    }
    return guard;
}

void UserItemStateController::setRefreshHeld(bool held)
{
    m_refreshHeld = held;
    scheduleRefresh();
}

void UserItemStateController::playbackStopAccepted(quint64 reportId)
{
    // One watched to the end has that still to be written.
    const bool watched = std::any_of(m_pendingPlaybackWatched.cbegin(), m_pendingPlaybackWatched.cend(),
        [reportId](const PendingPlaybackWatched& pending) { return pending.reportId == reportId; });
    if (!watched) {
        for (const QString& id : m_unacceptedStops.keys(reportId))
            emit playSuperseded(id);
    }
    releaseStop(reportId);
}

void UserItemStateController::releaseStop(quint64 reportId)
{
    const QStringList ids = m_unacceptedStops.keys(reportId);
    for (const auto& id : ids) {
        m_unacceptedStops.remove(id);
        m_waitingChanges.insert(id);
    }
    settle(ids);
}

void UserItemStateController::playDelivered(const QString& itemId, quint64 reportId)
{
    // The other items of its file have plays of their own.
    if (m_unacceptedStops.value(itemId) == reportId)
        m_unacceptedStops.remove(itemId);
    noteSourceChange(itemId);
    settle({ itemId });
}

void UserItemStateController::playbackStopLost(
    const QString& itemId, quint64 reportId, const UserState& known, const UserState& ended, qint64 deviceAtMs)
{
    // An edit still on its way counts as newer.
    if (m_catalog && (ended.played || ended.resumeTicks) && !m_pendingWrites.contains(itemId))
        m_lostStops.insert(itemId, { m_ledger->ownerOf(itemId), reportId, known, ended, deviceAtMs });
    // The player has yet to say that it stopped.
    QTimer::singleShot(0, this, [this, itemId, reportId] {
        m_pendingPlaybackWatched.removeIf([&](const auto& entry) { return entry.value().reportId == reportId; });
        releaseStop(reportId);
        rescueStop(itemId);
    });
}

void UserItemStateController::rescueStop(const QString& itemId)
{
    const LostStop stop = m_lostStops.value(itemId);
    if (!stop.reportId || m_awayAccounts.contains(stop.account))
        return;
    const auto answered = [this, itemId, stop](const std::vector<MovieItem>& items) {
        if (m_lostStops.value(itemId).reportId != stop.reportId)
            return;
        m_lostStops.remove(itemId);
        scheduleRefresh();
        if (items.empty() || m_awayAccounts.contains(stop.account)) {
            emit writesSettled();
            return;
        }
        const qint64 now = placeOf(items[0]);
        const auto holds = [now](const std::optional<qint64>& ticks) { return ticks && isSamePosition(now, *ticks); };
        if (!holds(stop.known.resumeTicks) || holds(stop.ended.resumeTicks)
            || stop.known.played.value_or(items[0].played) != items[0].played) {
            emit playSuperseded(itemId);
            return;
        }
        enqueueWrite(itemId, stop.ended.played ? WriteKind::Played : WriteKind::Position,
            stop.ended.played ? 1 : *stop.ended.resumeTicks, false, true, 0, stop.deviceAtMs);
    };
    Async::runScoped(
        this, m_catalog->fetchSourceItems({ itemId }), answered,
        [answered](const std::exception_ptr&) { answered({}); }, "lost stop");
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
    emit writesSettled();
}

bool UserItemStateController::writesPending() const
{
    const auto visible = [this](const auto& pending) {
        return std::any_of(pending.cbegin(), pending.cend(),
            [this](const auto& entry) { return !m_awayAccounts.contains(entry.account); });
    };
    return visible(m_pendingWrites) || visible(m_pendingPlaybackWatched) || visible(m_lostStops);
}

bool UserItemStateController::unsaved(const QString& itemId, quint64 acceptedStop) const
{
    return writing(itemId) || (m_outbox && m_outbox->hasMark(itemId)) || m_settling.contains(itemId)
        || m_unacceptedStops.value(itemId, acceptedStop) != acceptedStop;
}

bool UserItemStateController::writing(const QString& itemId) const
{
    return m_datedWrites.contains(itemId) || m_pendingWrites.contains(itemId) || m_lostStops.contains(itemId)
        || std::any_of(m_pendingPlaybackWatched.cbegin(), m_pendingPlaybackWatched.cend(),
            [&itemId](const PendingPlaybackWatched& pending) { return pending.coveredIds.contains(itemId); });
}

bool UserItemStateController::mayWritePlay(const QString& itemId) const
{
    // What its source holds now can change before it is back.
    return !m_awayAccounts.contains(m_ledger->ownerOf(itemId)) && !writing(itemId)
        && !(m_reporter && m_reporter->holdsStop(itemId));
}

void UserItemStateController::scheduleRefresh()
{
    if (!m_refreshHeld && !m_refreshTimer.isActive()
        && (m_allChanged || m_rowsChanged || !m_changedAccounts.isEmpty() || !m_waitingChanges.isEmpty()))
        m_refreshTimer.start();
}

void UserItemStateController::refreshChanged()
{
    if (m_refreshHeld)
        return;
    const bool all = std::exchange(m_allChanged, false);
    const bool rows = std::exchange(m_rowsChanged, false);
    if (all)
        m_staleAccounts.clear(); // This asks them as well.
    const auto accounts = std::exchange(m_changedAccounts, {});
    const auto changed = std::exchange(m_waitingChanges, {});
    const auto mustWait
        = [&](const QString& id) { return unsaved(id) || m_awayAccounts.contains(m_ledger->ownerOf(id)); };
    bool news = all || !accounts.isEmpty();
    for (const QString& id : changed) {
        if (mustWait(id))
            m_waitingChanges.insert(id);
        else
            news = true;
    }
    if (!news) {
        if (rows)
            emit playbackRowsStale();
        return;
    }
    // One request answers for every copy of an item there is. An item nobody
    // holds is up to date whenever a list next asks for it.
    QHash<QString, QStringList> questions;
    QStringList asked;
    const auto stale = [&](const QString& id) { return all || accounts.contains(m_ledger->ownerOf(id)); };
    for (const QString& id : m_ledger->copies(changed, stale)) {
        if (asked.size() == kItemsPerNotice || mustWait(id)) {
            m_waitingChanges.insert(id);
            continue;
        }
        asked.append(id);
        questions[m_ledger->ownerOf(id)].append(id);
    }
    // The items come first. A row fetched while something is still kept for it
    // would show that instead of what its source says.
    const auto left = std::make_shared<qsizetype>(m_catalog ? questions.size() : 0);
    const QPointer<UserItemStateController> guard(this);
    const auto answered = [this, guard, left, asked] {
        if (--*left > 0)
            return;
        emit playbackRowsStale();
        if (guard)
            emit itemsRead(asked);
    };
    if (*left == 0) {
        *left = 1;
        answered();
        return;
    }
    for (const QStringList& ids : std::as_const(questions)) {
        if (!guard)
            return;
        Async::runScoped(
            this, readItems(ids), [answered](bool) { answered(); },
            [answered](const std::exception_ptr&) { answered(); }, "changed items");
    }
}

bool UserItemStateController::awaitsSource(const MovieItem& item) const
{
    const QStringList ids = itemCoveredIds(item);
    return std::any_of(ids.cbegin(), ids.cend(), [this](const QString& id) {
        const QString account = m_ledger->ownerOf(id);
        return !unsaved(id)
            && (m_allChanged || m_waitingChanges.contains(id) || m_asked.contains(id)
                || m_changedAccounts.contains(account) || m_staleAccounts.contains(account));
    });
}

QCoro::Task<void> UserItemStateController::readNow(QStringList itemIds)
{
    for (const QString& id : std::as_const(itemIds))
        m_waitingChanges.remove(id);
    const bool found = m_catalog && co_await readItems(std::move(itemIds));
    if (!found)
        throw std::runtime_error("source_unavailable");
}

QCoro::Task<bool> UserItemStateController::readItems(QStringList itemIds)
{
    const quint64 request = ++m_request;
    for (const QString& id : std::as_const(itemIds))
        m_asked.insert(id, request);
    const QPointer<UserItemStateController> guard(this);
    std::vector<MovieItem> items;
    std::exception_ptr failure;
    try {
        items = co_await m_catalog->fetchSourceItems(itemIds);
    } catch (const std::exception&) {
        failure = std::current_exception();
    }
    if (!guard)
        co_return false;
    const bool found = !items.empty();
    itemIds.removeIf([&](const QString& id) { return m_asked.value(id) != request; });
    for (const QString& id : std::as_const(itemIds))
        m_asked.remove(id);
    if (failure) {
        for (const QString& id : std::as_const(itemIds))
            m_waitingChanges.insert(id);
        std::rethrow_exception(failure);
    }
    // An item the source no longer has says nothing, but ends what was kept.
    QHash<QString, UserState> states;
    for (const MovieItem& item : items) {
        UserState& state = states[item.id];
        state.favorite = item.favorite;
        if (item.unplayedCount >= 0 || item.itemType == u"Series" || item.itemType == u"Season"
            || item.itemType == u"BoxSet")
            state.unplayedCount = item.unplayedCount;
    }
    for (const MovieItem& file : collapseMultiEpisodeItems(std::move(items))) {
        for (const QString& id : itemCoveredIds(file)) {
            UserState& state = states[id];
            state.played = file.played || file.playedCoveredItemIds.contains(id);
            state.resumeTicks = file.resumeTicks;
        }
    }
    for (const QString& id : std::as_const(itemIds)) {
        if (unsaved(id)) {
            m_waitingChanges.insert(id);
            continue;
        }
        m_ledger->publish(id, states.value(id), false);
        if (!guard)
            co_return false;
    }
    co_return found;
}

void UserItemStateController::setMenuItem(const QVariant& item)
{
    const auto held = item.value<MovieItem>();
    if (held.id.isEmpty())
        m_menuItem.clear();
    else
        m_menuItem.setMovies({ held });
    emit menuItemChanged();

    // On now can supply just the channel ID and name before its lineup has
    // loaded. The programme's own heart says nothing about the channel.
    if (m_catalog && held.itemType == QStringLiteral("TvChannel") && held.channelNumber.isEmpty() && !held.id.isEmpty()
        && !unsaved(held.id)) {
        Async::runScoped(
            this, m_catalog->fetchItemDetails(held.id, QStringLiteral("live-tv-menu")),
            [this, id = held.id](const MovieItem& channel) {
                if (channel.id == id && menuItem().id == id && !unsaved(id))
                    m_menuItem.setMovies({ channel });
            },
            [](const std::exception_ptr&) {}, "channel menu");
    }
}

QStringList UserItemStateController::markTargets(const QString& itemId, const QStringList& coveredItemIds) const
{
    const auto items = uniqueTargetIds(itemId, coveredItemIds);
    if (!m_downloads)
        return items;
    // Keep the edit on the copy even after its account has gone.
    auto targets = items;
    for (const auto& id : items) {
        for (const auto& origin : m_downloads->originItemIds(id)) {
            if (!m_ledger->ownerOf(origin).isEmpty() && !targets.contains(origin))
                targets.append(origin);
        }
    }
    return targets;
}

void UserItemStateController::setFavorite(const QString& itemId, bool favorite)
{
    for (const auto& id : markTargets(itemId))
        enqueueWrite(id, WriteKind::Favorite, favorite);
}

void UserItemStateController::setPlayed(const QString& itemId, bool played, const QStringList& coveredItemIds)
{
    for (const auto& id : markTargets(itemId, coveredItemIds)) {
        cancelPlaybackWatched(id);
        enqueueWrite(id, WriteKind::Played, played);
    }
}

void UserItemStateController::clearProgress(const QString& itemId, const QStringList& coveredItemIds)
{
    const QStringList targetIds = uniqueTargetIds(itemId, coveredItemIds);
    for (const QString& id : targetIds) {
        cancelPlaybackWatched(id);
        enqueueWrite(id, WriteKind::Position, 0);
    }
}

void UserItemStateController::cancelPlaybackWatched(const QString& itemId)
{
    if (m_pendingPlaybackWatched.remove(itemId))
        emit playSuperseded(itemId);
}

QFuture<void> UserItemStateController::writePlay(const PastPlay& play)
{
    const auto told = std::make_shared<QPromise<void>>();
    told->start();
    enqueueWrite(play.itemId, play.played ? WriteKind::Played : WriteKind::Position,
        play.played ? 1 : play.positionTicks, false, true, 0, play.startReported ? 0 : play.deviceAtMs, told);
    return told->future();
}

void UserItemStateController::enqueueWrite(const QString& itemId, WriteKind kind, qint64 value, bool publish,
    bool rescued, quint64 reportId, qint64 deviceAtMs, std::shared_ptr<QPromise<void>> told)
{
    const QString account = m_ledger->ownerOf(itemId);
    if (itemId.isEmpty() || !m_api)
        return;
    if (publish)
        m_lostStops.remove(itemId);
    std::shared_ptr<FileLock> markLock;
    if (publish && kind != WriteKind::Position && m_outbox && !account.isEmpty()) {
        deviceAtMs = QDateTime::currentMSecsSinceEpoch();
        if (m_outbox->disconnected(account) || m_awayAccounts.contains(account)
            || !(markLock = m_outbox->lockMark(itemId))) {
            if (kind == WriteKind::Played)
                m_unacceptedStops.remove(itemId);
            m_outbox->keepMark(itemId, markOf(kind == WriteKind::Favorite), value != 0, deviceAtMs);
            return;
        }
    }
    if (!m_api->signedIn() && !m_awayAccounts.contains(account))
        return;
    // Spool may end before the source answers.
    if (publish && kind != WriteKind::Position && m_outbox && !account.isEmpty())
        m_outbox->saveMark(itemId, markOf(kind == WriteKind::Favorite), value != 0, deviceAtMs);

    // Serialize writes for an item so the server sees the same order as the
    // client. A channel menu has the old heart to restore on refusal. Keep
    // the last confirmed value even across several presses before an answer.
    auto& pending = m_pendingWrites[itemId];
    if (pending.account != account) {
        pending = {};
        pending.account = account;
    }
    pending.requests.enqueue({ kind, value, publish, rescued, pending.playbackRevision.current(), reportId, deviceAtMs,
        std::move(told), std::move(markLock) });
    const bool first = pending.requests.size() == 1;
    if (kind == WriteKind::Favorite && menuItem().id == itemId && menuItem().itemType == QStringLiteral("TvChannel")) {
        if (!pending.confirmedChannelFavorite)
            pending.confirmedChannelFavorite = menuItem().favorite;
        keep(itemId, { .favorite = value != 0 });
    }
    if (first)
        startNextWrite(itemId);
}

void UserItemStateController::holdPlayWrite(const QString& itemId, bool hold)
{
    if (hold)
        m_datedWrites.insert(itemId);
    else if (m_datedWrites.remove(itemId))
        startNextWrite(itemId);
}

void UserItemStateController::startNextWrite(const QString& itemId)
{
    if (m_datedWrites.contains(itemId))
        return;
    auto pending = m_pendingWrites.find(itemId);
    if (pending == m_pendingWrites.end() || pending->requests.isEmpty() || m_awayAccounts.contains(pending->account))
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
    QCoro::Task<void> task = write.kind == WriteKind::Favorite ? m_api->setItemFavorite(itemId, write.value != 0)
        : write.kind == WriteKind::Played
        ? m_api->setItemPlayed(itemId, write.value != 0, write.publish ? 0 : write.deviceAtMs)
        : m_api->setItemPlaybackPosition(itemId, write.value);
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
    const bool channel = write.kind == WriteKind::Favorite && pending->confirmedChannelFavorite.has_value();
    std::optional<bool> restore;
    if (channel) {
        if (!error)
            pending->confirmedChannelFavorite = write.value != 0;
        if (std::none_of(pending->requests.cbegin(), pending->requests.cend(),
                [](const PendingWrite& next) { return next.kind == WriteKind::Favorite; })) {
            if (error)
                restore = pending->confirmedChannelFavorite;
            pending->confirmedChannelFavorite.reset();
        }
    }
    const bool edited = std::any_of(pending->requests.cbegin(), pending->requests.cend(),
        [](const PendingWrite& next) { return next.kind != WriteKind::Favorite; });
    const bool saved = write.publish && write.kind != WriteKind::Position && m_outbox
        && std::ranges::none_of(pending->requests, [&](const PendingWrite& next) { return next.kind == write.kind; });
    const bool lastMark = saved && publish;
    if (!more)
        m_pendingWrites.erase(pending);

    QPointer<UserItemStateController> guard(this);
    const auto mark = markOf(write.kind == WriteKind::Favorite);
    const auto transient = [](const QString& detail) {
        using Family = UserErrorFormatter::Family;
        const auto family = UserErrorFormatter::classify(detail);
        return family == Family::Timeout || family == Family::Unreachable || family == Family::RateLimited
            || detail.startsWith(QStringLiteral("http_5"));
    };
    const bool defer
        = error && publish && write.kind != WriteKind::Position && m_outbox && transient(exceptionMessage(error));
    if (saved && !defer)
        m_outbox->clearMark(itemId, mark);
    if (write.told) {
        if (error)
            write.told->setException(error);
        write.told->finish();
    } else if (defer) {
        if (lastMark) {
            if (mark == PlayOutbox::Mark::Played)
                m_unacceptedStops.remove(itemId);
            m_outbox->keepMark(itemId, mark, write.value != 0, write.deviceAtMs);
        }
    } else if (error && write.reportId && revisionCurrent && !edited
        && UserErrorFormatter::mayPass(UserErrorFormatter::classify(exceptionMessage(error)))) {
        // The play is kept, to be told later.
        m_unacceptedStops.insert(itemId, write.reportId);
    } else if (error) {
        if (lastMark)
            noteSourceChange(itemId);
        if (restore)
            keep(itemId, { .favorite = restore });
        if (write.reportId && revisionCurrent)
            emit playSuperseded(itemId);
        // Roll back an optimistic completion write that the server rejected so a
        // collapsed multi-episode row never claims every covered item is watched.
        if (!write.publish && write.kind == WriteKind::Played && write.value && revisionCurrent)
            keep(itemId, { .played = false });
        if (!write.rescued)
            emit errorOccurred(exceptionMessage(error));
    } else if (publish && !channel) {
        if (write.kind == WriteKind::Favorite) {
            keep(itemId, { .favorite = write.value != 0 });
        } else {
            m_unacceptedStops.remove(itemId);
            // Marking either way clears the position.
            keep(itemId, { .played = write.value != 0 });
        }
    }
    if (!error && write.kind != WriteKind::Favorite) {
        if (revisionCurrent && !write.told)
            emit playSuperseded(itemId);
        emit playbackRowsStale();
    }
    // Model and error signals can reset the account or destroy the controller.
    if (!guard || (more && m_pendingWrites.value(itemId).attempt != generation))
        return;
    if (more)
        startNextWrite(itemId);
    else {
        QStringList settleIds { itemId };
        if (!error && write.kind == WriteKind::Played) {
            for (const QString& id : m_ledger->parentContainers(itemId, !write.value)) {
                m_waitingChanges.insert(id);
                if (id != itemId)
                    settleIds.append(id);
            }
        }
        settle(settleIds);
    }
}

} // namespace Spool
