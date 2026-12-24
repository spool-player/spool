#include "ItemStateLedger.h"

#include <algorithm>
#include <tuple>
#include <utility>

namespace Spool {

ItemStateFollower::ItemStateFollower(ItemStateLedger *ledger)
    : m_ledger(ledger)
{
    if (m_ledger)
        m_ledger->m_followers.insert(this);
}

ItemStateFollower::~ItemStateFollower()
{
    if (m_ledger)
        m_ledger->m_followers.remove(this);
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
    if (state.favorite && item.id == itemId)
        item.favorite = *state.favorite;
    return held() != before;
}

void ItemStateLedger::publish(const QString& itemId, const UserState& state, bool local)
{
    if (itemId.isEmpty())
        return;
    const QString account = ownerOf(itemId);
    if (!local) {
        if (kept(itemId))
            m_kept.remove(itemId);
    } else if (!m_ownerOf || !account.isEmpty()) {
        Kept& entry = m_kept[itemId];
        // Another account can have used the ID only while this one was away.
        if (entry.account != account)
            entry = {};
        entry.account = account;
        // Marking an item either way clears its position.
        if (state.played) {
            entry.state.played = state.played;
            entry.state.resumeTicks.reset();
        }
        if (state.resumeTicks)
            entry.state.resumeTicks = state.resumeTicks;
        if (state.favorite)
            entry.state.favorite = state.favorite;
        if (state.played || state.resumeTicks)
            entry.order = ++m_order;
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
    emit changed(itemId, state, local);
}

bool ItemStateLedger::overlay(MovieItem& item) const
{
    if (m_kept.isEmpty())
        return false;
    std::vector<std::pair<QString, const Kept *>> parts;
    for (const QString& id : itemCoveredIds(item)) {
        if (const Kept *part = kept(id))
            parts.emplace_back(id, part);
    }
    // In the order it happened, so that a copy made now ends up like one that
    // was on screen throughout.
    std::sort(parts.begin(), parts.end(),
        [](const auto& left, const auto& right) { return left.second->order < right.second->order; });
    bool playback = false;
    for (const auto& [id, part] : parts) {
        setItemUserState(item, id, part->state);
        playback = playback || part->order > 0;
    }
    return playback;
}

std::vector<MovieItem> ItemStateLedger::joinEpisodes(std::vector<MovieItem> items) const
{
    items = collapseMultiEpisodeItems(std::move(items));
    for (MovieItem& item : items)
        overlay(item);
    return items;
}

bool ItemStateLedger::finished(const MovieItem& item) const
{
    const QStringList ids = itemCoveredIds(item);
    if (std::none_of(ids.cbegin(), ids.cend(), [this](const QString& id) {
            const Kept *part = kept(id);
            return part && part->state.played.value_or(false);
        }))
        return false;
    MovieItem now = item;
    overlay(now);
    return now.played && !isMeaningfulResumePosition(now.resumeTicks, now.runtimeTicks);
}

QStringList ItemStateLedger::keptItems() const
{
    QStringList ids = m_kept.keys();
    ids.removeIf([this](const QString& id) { return !kept(id); });
    return ids;
}

QStringList ItemStateLedger::copies(const QSet<QString>& named, const ItemFilter& stale) const
{
    const ItemFilter isNamed = [&](const QString& id) { return named.contains(id); };
    const ItemFilter wanted = [&](const QString& id) { return named.contains(id) || stale(id); };
    QStringList ids = keptItems();
    ids.removeIf([&](const QString& id) { return !wanted(id); });
    std::vector<QStringList> lists;
    for (const ItemStateFollower *follower : m_followers) {
        QStringList& list = lists.emplace_back();
        const ItemFilter& asked = follower->m_fetchedAgain ? isNamed : wanted;
        follower->visitItems([&](const MovieItem& item) {
            if (item.id.isEmpty())
                return;
            const QStringList covered = itemCoveredIds(item);
            if (std::any_of(covered.cbegin(), covered.cend(), asked))
                list.append(covered);
        });
    }
    std::sort(lists.begin(), lists.end(),
        [](const QStringList& left, const QStringList& right) { return left.size() < right.size(); });
    for (const QStringList& list : lists)
        ids.append(list);
    ids.removeDuplicates();
    return ids;
}

void ItemStateLedger::forgetAccount(const QString& accountId)
{
    m_kept.removeIf([&](const auto& entry) { return entry.value().account == accountId; });
}

void ItemStateLedger::setOwnerLookup(std::function<QString(const QString&)> ownerOf)
{
    m_ownerOf = std::move(ownerOf);
}

const ItemStateLedger::Kept *ItemStateLedger::kept(const QString& itemId) const
{
    const auto entry = m_kept.constFind(itemId);
    if (entry == m_kept.cend() || entry->account != ownerOf(itemId))
        return nullptr;
    return &entry.value();
}

} // namespace Spool
