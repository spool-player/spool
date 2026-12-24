#include "ItemStateLedger.h"

#include "../provider/SourceHub.h"

#include <algorithm>
#include <utility>

namespace Spool {

void ItemStateLedger::publish(const QString& itemId, const UserState& state, bool local)
{
    if (itemId.isEmpty())
        return;
    if (local && (state.played || state.resumeTicks)) {
        UserState& kept = m_local[itemId];
        // Marking an item either way clears its position.
        if (state.played) {
            kept.played = state.played;
            kept.resumeTicks = 0;
        }
        if (state.resumeTicks)
            kept.resumeTicks = state.resumeTicks;
    }
    emit changed(itemId, state);
}

bool ItemStateLedger::overlay(MovieItem& item) const
{
    if (item.coveredItemIds.size() > 1) {
        bool applied = false;
        qint64 maxResume = item.resumeTicks;
        for (const QString& coveredId : itemCoveredIds(item)) {
            const auto kept = m_local.constFind(coveredId);
            if (kept == m_local.cend())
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
        return applied;
    }
    const auto kept = m_local.constFind(item.id);
    if (kept == m_local.cend())
        return false;
    item.resumeTicks = normalizedResumeTicks(kept->resumeTicks.value_or(0), item.runtimeTicks);
    if (kept->played)
        item.played = *kept->played;
    return true;
}

void ItemStateLedger::release(const ItemFilter& released)
{
    m_local.removeIf([&released](const auto& entry) { return released(entry.key()); });
}

void ItemStateLedger::clear()
{
    m_local.clear();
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
