#pragma once

#include "../media/MediaTypes.h"
#include "../provider/PlaybackReply.h"

#include <QHash>
#include <QObject>
#include <QPointer>
#include <QSet>
#include <QString>
#include <QStringList>

#include <functional>
#include <optional>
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

protected:
    ItemStateLedger *ledger() const
    {
        return m_ledger;
    }

private:
    QPointer<ItemStateLedger> m_ledger;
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
// account in full, and a hidden account's entries wait for its return. A
// position does not change whether an item is played: a short replay of a
// watched item leaves it watched.
class ItemStateLedger final : public QObject {
    Q_OBJECT

public:
    using QObject::QObject;

    // Tells every follower, then `changed`. `local`: this session did it, so
    // it is kept for overlay(). Otherwise it is the word of the item's source,
    // and what was kept for the item ends.
    void publish(const QString& itemId, const UserState& state, bool local);
    // Gives an item what is kept for it, as every loaded copy got it. SourceHub
    // does so to everything a source delivers; anyone else only to a copy that
    // predates the latest change. False when neither played nor a position is
    // kept.
    bool overlay(MovieItem& item) const;
    // One row for each file, with what is kept for its episodes.
    std::vector<MovieItem> joinEpisodes(std::vector<MovieItem> items) const;
    // Watched to the end here, and not begun again since.
    bool finished(const MovieItem& item) const;
    // The items something is kept for, but for hidden accounts.
    QStringList keptItems() const;
    // Those of them that `wanted` names, and then every such item a follower
    // holds a copy of, with the rest of its file. Short lists come before long
    // ones, which their own page reads again.
    QStringList copies(const ItemFilter& wanted) const;

    // Nothing kept for the account shows while it is hidden.
    void setAccountHidden(const QString& accountId, bool hidden);
    // The account is gone, and with it what was kept for it.
    void forgetAccount(const QString& accountId);
    // The account an item belongs to, in full: an item ID starts with only
    // eight digits of it, which another sign-in can share. Empty when that
    // leaves it open, and then nothing is kept for the item.
    QString ownerOf(const QString& itemId) const
    {
        return m_ownerOf ? m_ownerOf(itemId) : QString();
    }
    void setOwnerLookup(std::function<QString(const QString& itemId)> ownerOf);

signals:
    // Every follower already shows it.
    void changed(const QString& itemId, const Spool::UserState& state, bool local);

private:
    friend class ItemStateFollower;

    struct Kept {
        UserState state;
        QString account;
        // Which of a file's episodes had the last word on its position.
        quint64 order = 0;
    };
    const Kept *kept(const QString& itemId) const;

    QSet<ItemStateFollower *> m_followers;
    QHash<QString, Kept> m_kept;
    quint64 m_order = 0;
    QSet<QString> m_hidden;
    std::function<QString(const QString&)> m_ownerOf;
};

} // namespace Spool
