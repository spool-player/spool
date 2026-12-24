#include "ItemStateLedger.h"

#include "../provider/SourceHub.h"

#include <algorithm>
#include <tuple>
#include <utility>

namespace Spool {

ItemStateFollower::ItemStateFollower(ItemStateLedger *ledger)
    : m_ledger(ledger)
{
    if (m_ledger)
        m_ledger->m_followers.append(this);
}

ItemStateFollower::~ItemStateFollower()
{
    if (m_ledger)
        m_ledger->m_followers.removeOne(this);
}

bool setItemUserState(MovieItem& item, const QString& itemId, const UserState& state)
{
    if (itemId.isEmpty() || !itemCoversId(item, itemId))
        return false;
    const auto held
        = [&item] { return std::tuple(item.played, item.playedCoveredItemIds, item.resumeTicks, item.favorite); };
    const auto before = held();
    // Marking an item either way clears its position, so that comes first.
    if (state.played)
        setItemPlayedState(item, itemId, *state.played);
    if (state.resumeTicks)
        item.resumeTicks = normalizedResumeTicks(*state.resumeTicks, item.runtimeTicks);
    if (state.favorite)
        item.favorite = *state.favorite;
    return held() != before;
}

void ItemStateLedger::publish(const QString& itemId, const UserState& state, bool local)
{
    if (itemId.isEmpty())
        return;
    if (local) {
        UserState& kept = m_local[itemId];
        // Marking an item either way clears its position.
        if (state.played) {
            kept.played = state.played;
            kept.resumeTicks = 0;
        }
        if (state.resumeTicks)
            kept.resumeTicks = state.resumeTicks;
        if (state.favorite)
            kept.favorite = state.favorite;
    }
    // A row that changes can make its page build or drop another list, or end
    // the session.
    const QPointer<ItemStateLedger> guard(this);
    const auto followers = m_followers;
    for (ItemStateFollower *follower : followers) {
        if (!m_followers.contains(follower))
            continue;
        follower->applyUserState(itemId, state);
        if (!guard)
            return;
    }
    emit changed(itemId, state);
}

bool ItemStateLedger::overlay(MovieItem& item) const
{
    if (item.coveredItemIds.size() > 1) {
        bool applied = false;
        std::optional<bool> favorite;
        qint64 maxResume = item.resumeTicks;
        for (const QString& coveredId : itemCoveredIds(item)) {
            const auto kept = m_local.constFind(coveredId);
            if (kept == m_local.cend())
                continue;
            if (kept->favorite)
                favorite = favorite.value_or(false) || *kept->favorite;
            if (!kept->played && !kept->resumeTicks)
                continue;
            applied = true;
            if (kept->played)
                setItemPlayedState(item, coveredId, *kept->played);
            else
                maxResume
                    = std::max(maxResume, normalizedResumeTicks(kept->resumeTicks.value_or(0), item.runtimeTicks));
        }
        if (applied && !item.played)
            item.resumeTicks = normalizedResumeTicks(maxResume, item.runtimeTicks);
        item.favorite = favorite.value_or(item.favorite);
        return applied;
    }
    const auto kept = m_local.constFind(item.id);
    if (kept == m_local.cend())
        return false;
    item.favorite = kept->favorite.value_or(item.favorite);
    if (!kept->played && !kept->resumeTicks)
        return false;
    item.resumeTicks = normalizedResumeTicks(kept->resumeTicks.value_or(0), item.runtimeTicks);
    if (kept->played)
        item.played = *kept->played;
    return true;
}

bool ItemStateLedger::finished(const MovieItem& item) const
{
    const UserState kept = m_local.value(item.id);
    return kept.played.value_or(false) && !isMeaningfulResumePosition(kept.resumeTicks.value_or(0), item.runtimeTicks);
}

void ItemStateLedger::release(const ItemFilter& items)
{
    m_local.removeIf([&items](const auto& entry) { return items(entry.key()); });
    emit released(items);
}

void ItemStateLedger::clear()
{
    release([](const QString&) { return true; });
}

void ItemStateLedger::forgetAccount(const QString& accountId)
{
    release([&](const QString& itemId) {
        if (!SourceHub::belongsTo(itemId, accountId))
            return false;
        const QString running = m_accountOf ? m_accountOf(itemId) : QString();
        return running.isEmpty() || running == accountId;
    });
}

void ItemStateLedger::setAccountLookup(std::function<QString(const QString& itemId)> accountOf)
{
    m_accountOf = std::move(accountOf);
}

} // namespace Spool
