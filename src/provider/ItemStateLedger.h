#pragma once

#include "../media/MediaTypes.h"
#include "PlaybackReply.h"

#include <QHash>
#include <QObject>
#include <QPointer>
#include <QSet>
#include <QString>
#include <QStringList>

#include <functional>
#include <optional>
#include <utility>
#include <vector>

namespace Spool {

class ItemStateLedger;

using ItemFilter = std::function<bool(const QString& itemId)>;
using ItemVisitor = std::function<void(const MovieItem& item)>;

// Holds copies of items and is told of every change to one, for as long as it
// lives. A list that is built without a follower goes stale.
class ItemStateFollower {
public:
    explicit ItemStateFollower(ItemStateLedger *ledger);
    virtual ~ItemStateFollower();
    Q_DISABLE_COPY_MOVE(ItemStateFollower)

    virtual void applyUserState(const QString& itemId, const UserState& state) = 0;
    virtual void visitItems(const ItemVisitor& visit) const = 0;

    // Its owner fetches this list again when anything may have changed, so
    // that only a change to a named item is asked for on its behalf.
    void setFetchedAgain()
    {
        m_fetchedAgain = true;
    }

protected:
    ItemStateLedger *ledger() const
    {
        return m_ledger;
    }

private:
    friend class ItemStateLedger;

    QPointer<ItemStateLedger> m_ledger;
    bool m_fetchedAgain = false;
};

// A request for items, from before it is sent until its answer is shown. What a
// source says of an item meanwhile is newer than that answer, and is kept until
// then so that overlay() can lay it over it.
class ItemStateRead {
public:
    explicit ItemStateRead(ItemStateLedger *ledger);
    ~ItemStateRead();
    Q_DISABLE_COPY_MOVE(ItemStateRead)

private:
    friend class ItemStateLedger;

    QPointer<ItemStateLedger> m_ledger;
    quint64 m_since = 0;
};

// Gives `item` the state published for `itemId`, one of the IDs it covers.
// False when that changes nothing.
//
// A row for one file with several episodes is watched once each of them is,
// and has the one position of its file: the latest word on any of them. Its
// heart is that of the ID it carries, which is the one its button changes.
bool setItemUserState(MovieItem& item, const QString& itemId, const UserState& state);

// The one owner of what the viewer did with an item in this session: whether
// it is played, where it resumes and whether it is a favourite. A change is
// published here once and reaches every copy.
//
// What the session did itself outranks what sources deliver until the item's
// own source is asked again and answers for it. A source that restarts and a
// viewer who steps aside change nothing about that: each entry names its
// account in full, and shows on that account's own items only. A position does
// not change whether an item is played: a short replay of a watched item
// leaves it watched.
class ItemStateLedger final : public QObject {
    Q_OBJECT

public:
    using QObject::QObject;

    // Tells every follower, then `changed`. `local`: this session did it, so
    // it is kept for overlay(). Otherwise it is the word of the item's source,
    // and what was kept for the item ends; only answers to requests that are
    // older than either still get them.
    void publish(const QString& itemId, const UserState& state, bool local);
    // Gives an item what is kept for it, as every loaded copy got it, and what
    // was said of it since `read` began. SourceHub does so to everything a
    // source delivers; anyone else only to a copy that predates the latest
    // change. False when that says neither played nor a position.
    bool overlay(MovieItem& item, const ItemStateRead *read = nullptr) const;
    // One row for each file, with the same for its episodes.
    std::vector<MovieItem> joinEpisodes(std::vector<MovieItem> items, const ItemStateRead *read = nullptr) const;
    // Watched to the end by the same account, and not begun again since.
    bool finished(const MovieItem& item, const ItemStateRead *read = nullptr) const;
    // Loaded season/series IDs that hold `itemId` (and `itemId` itself if `includeSelf` and it is a container).
    QStringList parentContainers(const QString& itemId, bool includeSelf = false) const;
    // The items something is kept for.
    QStringList keptItems() const;
    // What to ask sources about once the `named` items have changed, and those
    // that are `stale` may have: what something is kept for, and then what a
    // follower holds a copy of, with the rest of its file. Short lists come
    // before long ones. While a request is open, a named item may be on its way
    // to a follower as well.
    QStringList copies(const QSet<QString>& named, const ItemFilter& stale) const;

    // The account is gone, and with it what was kept for it.
    void forgetAccount(const QString& accountId);
    // The account an item belongs to, in full: an item ID starts with only
    // eight digits of it, which another sign-in can share. Empty when that
    // leaves it open, and then nothing is kept for the item.
    QString ownerOf(const QString& itemId) const
    {
        return m_ownerOf ? m_ownerOf(itemId) : QString();
    }
    // The digits have to do once neither a source nor a saved account is left
    // to name the owner.
    bool owns(const QString& accountId, const QString& itemId) const;
    // A play recovered on startup may be ahead of a freshly read item.
    void setPendingResume(std::function<bool(MovieItem&)> resume)
    {
        m_pendingResume = std::move(resume);
    }
    void setOwnerLookup(std::function<QString(const QString& itemId)> ownerOf);

signals:
    void itemRead(const Spool::MovieItem& item) const;
    // Every follower already shows it.
    void changed(const QString& itemId, const Spool::UserState& state, bool local);

private:
    friend class ItemStateFollower;
    friend class ItemStateRead;

    template <typename T> struct Word {
        T value;
        quint64 order;
        // Requests that began before this get it. What this session did has no
        // end until the item's source answers for it.
        quint64 until;
    };
    struct Words {
        std::optional<Word<bool>> played;
        std::optional<Word<bool>> favorite;
        std::optional<Word<qint64>> resumeTicks;
        std::optional<Word<int>> unplayedCount;
    };
    // An item ID says too little about its account, so that comes in full.
    using Key = std::pair<QString, QString>;
    struct Said {
        QString itemId;
        UserState state;
        // Which of a file's episodes had the last word on its position.
        quint64 order = 0;
    };
    void publishOne(const QString& itemId, const UserState& state, bool local);
    std::vector<std::pair<QString, UserState>> parentAdjustments(const QString& itemId, bool played) const;
    std::vector<Said> said(const MovieItem& item, const ItemStateRead *read) const;
    // No request is open, so nothing can be older than what sources said.
    void endReads();

    QSet<ItemStateFollower *> m_followers;
    QHash<Key, Words> m_words;
    quint64 m_order = 0;
    int m_openReads = 0;
    std::function<QString(const QString&)> m_ownerOf;
    std::function<bool(MovieItem&)> m_pendingResume;
};

} // namespace Spool
