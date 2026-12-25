#include "ItemStateLedger.h"

#include "SourceHub.h"

#include <algorithm>
#include <limits>
#include <tuple>
#include <utility>

namespace Spool {
namespace {

    bool isContainerType(const QString& type)
    {
        return type == u"Series" || type == u"Season" || type == u"BoxSet";
    }

    bool itemIdPlayed(const MovieItem& item, const QString& itemId)
    {
        const QStringList covered = itemCoveredIds(item);
        if (covered.size() <= 1)
            return item.played;
        return (item.played && item.playedCoveredItemIds.isEmpty()) || item.playedCoveredItemIds.contains(itemId);
    }

    template <typename Match>
    std::optional<MovieItem> findLoaded(const QSet<ItemStateFollower *>& followers, Match&& match)
    {
        std::optional<MovieItem> best;
        for (const ItemStateFollower *follower : followers) {
            follower->visitItems([&](const MovieItem& item) {
                if (match(item)
                    && (!best || (best->unplayedCount < 0 && item.unplayedCount >= 0)
                        || (best->recursiveItemCount <= 0 && item.recursiveItemCount > 0)))
                    best = item;
            });
        }
        return best;
    }

} // namespace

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
    const auto held = [&item] {
        return std::tuple(item.played, item.playedCoveredItemIds, item.resumeTicks, item.favorite, item.unplayedCount);
    };
    const auto before = held();
    // Marking an item either way clears its position, so that comes first.
    if (state.played) {
        setItemPlayedState(item, itemId, *state.played);
        if (isContainerType(item.itemType) && item.id == itemId && !state.unplayedCount)
            item.unplayedCount = *state.played ? 0 : (item.recursiveItemCount > 0 ? item.recursiveItemCount : -1);
    }
    if (state.resumeTicks)
        item.resumeTicks = normalizedResumeTicks(*state.resumeTicks, item.runtimeTicks);
    if (state.favorite && item.id == itemId)
        item.favorite = *state.favorite;
    if (state.unplayedCount && item.id == itemId) {
        item.unplayedCount = *state.unplayedCount;
        if (!state.played && isContainerType(item.itemType)) {
            if (*state.unplayedCount > 0)
                item.played = false;
            else if (*state.unplayedCount == 0 && item.recursiveItemCount > 0)
                item.played = true;
        }
    }
    return held() != before;
}

ItemStateRead::ItemStateRead(ItemStateLedger *ledger)
    : m_ledger(ledger)
{
    if (!m_ledger)
        return;
    m_since = m_ledger->m_order;
    ++m_ledger->m_openReads;
}

ItemStateRead::~ItemStateRead()
{
    if (m_ledger && --m_ledger->m_openReads == 0)
        m_ledger->endReads();
}

void ItemStateLedger::publish(const QString& itemId, const UserState& state, bool local)
{
    if (itemId.isEmpty())
        return;
    const auto parents = local && state.played ? parentAdjustments(itemId, *state.played)
                                               : std::vector<std::pair<QString, UserState>> {};
    const QPointer<ItemStateLedger> guard(this);
    publishOne(itemId, state, local);
    for (const auto& [parentId, parentState] : parents) {
        if (!guard)
            return;
        publishOne(parentId, parentState, local);
    }
}

void ItemStateLedger::publishOne(const QString& itemId, const UserState& state, bool local)
{
    const quint64 order = ++m_order;
    const QString account = ownerOf(itemId);
    if (!m_ownerOf || !account.isEmpty()) {
        const Key key(account, itemId);
        Words& words = m_words[key];
        const quint64 until = local ? std::numeric_limits<quint64>::max() : order;
        const auto end = [until](auto& word) {
            if (word)
                word->until = std::min(word->until, until);
        };
        end(words.played);
        end(words.favorite);
        end(words.resumeTicks);
        end(words.unplayedCount);
        // Marking an item either way clears its position and any prior count estimate.
        if (state.played) {
            words.played = { *state.played, order, until };
            words.resumeTicks.reset();
            if (!state.unplayedCount)
                words.unplayedCount.reset();
        }
        if (state.resumeTicks)
            words.resumeTicks = { *state.resumeTicks, order, until };
        if (state.favorite)
            words.favorite = { *state.favorite, order, until };
        if (state.unplayedCount)
            words.unplayedCount = { *state.unplayedCount, order, until };
        if (!local && m_openReads == 0)
            m_words.remove(key);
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

QStringList ItemStateLedger::parentContainers(const QString& itemId) const
{
    QStringList ids;
    QString seriesId;
    const auto add = [&](const QString& id) {
        if (!id.isEmpty() && id != itemId && !ids.contains(id))
            ids.append(id);
    };
    for (const ItemStateFollower *follower : m_followers) {
        follower->visitItems([&](const MovieItem& item) {
            if (!itemCoversId(item, itemId))
                return;
            if (item.itemType == u"Episode")
                add(item.seasonId);
            if (item.itemType == u"Episode" || item.itemType == u"Season")
                add(item.seriesId);
            if (seriesId.isEmpty())
                seriesId = item.seriesId;
            add(follower->parentContainerId());
        });
    }
    if (!seriesId.isEmpty()) {
        for (const ItemStateFollower *follower : m_followers) {
            if (const QString box = follower->parentContainerId(); !box.isEmpty() && !ids.contains(box)) {
                follower->visitItems([&](const MovieItem& item) {
                    if (item.id == seriesId)
                        add(box);
                });
            }
        }
    }
    return ids;
}

std::vector<std::pair<QString, UserState>> ItemStateLedger::parentAdjustments(const QString& itemId, bool played) const
{
    const auto child = findLoaded(m_followers, [&itemId](const MovieItem& item) { return itemCoversId(item, itemId); });
    if (!child)
        return {};
    const bool wasPlayed = itemIdPlayed(*child, itemId);
    std::optional<int> delta;
    if (child->itemType == u"Season") {
        if (played && child->unplayedCount > 0)
            delta = -child->unplayedCount;
        else if (!played && child->recursiveItemCount > 0 && (child->unplayedCount >= 0 || wasPlayed))
            delta = std::max(0, child->recursiveItemCount - std::max(0, child->unplayedCount));
        if ((delta == 0 && wasPlayed == played) || (!delta && (played || !wasPlayed)))
            return {};
    } else if (wasPlayed == played) {
        return {};
    } else {
        delta = played ? -1 : 1;
    }

    std::vector<std::pair<QString, UserState>> result;
    for (const QString& parentId : parentContainers(itemId)) {
        const auto parent = findLoaded(m_followers,
            [&parentId](const MovieItem& item) { return item.id == parentId && isContainerType(item.itemType); });
        if (!parent)
            continue;
        if (parent->unplayedCount >= 0 && delta) {
            const int upper = parent->recursiveItemCount > 0
                ? std::max(parent->recursiveItemCount, parent->unplayedCount)
                : std::numeric_limits<int>::max();
            const int count = std::clamp(parent->unplayedCount + *delta, 0, upper);
            const bool done = count == 0 && parent->recursiveItemCount > 0;
            if (count != parent->unplayedCount || done != parent->played)
                result.emplace_back(parentId, UserState { .played = done, .unplayedCount = count });
        } else if (!played && (parent->played || parent->unplayedCount >= 0)) {
            result.emplace_back(parentId, UserState { .played = false, .unplayedCount = -1 });
        }
    }
    return result;
}

std::vector<ItemStateLedger::Said> ItemStateLedger::said(const MovieItem& item, const ItemStateRead *read) const
{
    std::vector<Said> parts;
    if (m_words.isEmpty())
        return parts;
    const quint64 since = read ? read->m_since : m_order;
    for (const QString& id : itemCoveredIds(item)) {
        const auto words = m_words.constFind({ ownerOf(id), id });
        if (words == m_words.cend())
            continue;
        Said& part = parts.emplace_back();
        part.itemId = id;
        const auto take = [since](const auto& word, auto& field) {
            if (!word || since >= word->until)
                return quint64(0);
            field = word->value;
            return word->order;
        };
        take(words->favorite, part.state.favorite);
        take(words->unplayedCount, part.state.unplayedCount);
        part.order = std::max(take(words->played, part.state.played), take(words->resumeTicks, part.state.resumeTicks));
    }
    // In the order it happened, so that a copy made now ends up like one that
    // was on screen throughout.
    std::sort(parts.begin(), parts.end(), [](const Said& left, const Said& right) { return left.order < right.order; });
    return parts;
}

bool ItemStateLedger::overlay(MovieItem& item, const ItemStateRead *read) const
{
    bool playback = false;
    for (const auto& [id, state, order] : said(item, read)) {
        setItemUserState(item, id, state);
        playback = playback || order > 0;
    }
    return playback;
}

std::vector<MovieItem> ItemStateLedger::joinEpisodes(std::vector<MovieItem> items, const ItemStateRead *read) const
{
    items = collapseMultiEpisodeItems(std::move(items));
    for (MovieItem& item : items)
        overlay(item, read);
    return items;
}

bool ItemStateLedger::finished(const MovieItem& item, const ItemStateRead *read) const
{
    const auto parts = said(item, read);
    if (std::none_of(parts.cbegin(), parts.cend(), [](const Said& part) { return part.state.played.value_or(false); }))
        return false;
    MovieItem now = item;
    overlay(now, read);
    return now.played && !isMeaningfulResumePosition(now.resumeTicks, now.runtimeTicks);
}

QStringList ItemStateLedger::keptItems() const
{
    QStringList ids;
    for (auto entry = m_words.cbegin(); entry != m_words.cend(); ++entry) {
        const auto& [account, id] = entry.key();
        const auto kept = [this](const auto& word) { return word && m_order < word->until; };
        if (account == ownerOf(id)
            && (kept(entry->played) || kept(entry->favorite) || kept(entry->resumeTicks) || kept(entry->unplayedCount)))
            ids.append(id);
    }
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
    if (m_openReads > 0)
        ids.append(named.values());
    ids.removeDuplicates();
    return ids;
}

void ItemStateLedger::forgetAccount(const QString& accountId)
{
    m_words.removeIf([&](const auto& entry) { return entry.key().first == accountId; });
}

bool ItemStateLedger::owns(const QString& accountId, const QString& itemId) const
{
    const QString owner = ownerOf(itemId);
    return owner.isEmpty() ? SourceHub::belongsTo(itemId, accountId) : owner == accountId;
}

void ItemStateLedger::setOwnerLookup(std::function<QString(const QString&)> ownerOf)
{
    m_ownerOf = std::move(ownerOf);
}

void ItemStateLedger::endReads()
{
    m_words.removeIf([this](const auto& entry) {
        const auto drop = [this](auto& word) {
            if (word && word->until <= m_order)
                word.reset();
            return !word;
        };
        Words& words = entry.value();
        const bool played = drop(words.played);
        const bool favorite = drop(words.favorite);
        const bool unplayed = drop(words.unplayedCount);
        return drop(words.resumeTicks) && played && favorite && unplayed;
    });
}

} // namespace Spool
