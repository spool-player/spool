#pragma once

#include "../media/MediaTypes.h"
#include "../provider/PlaybackReply.h"

#include <QHash>
#include <QList>
#include <QObject>
#include <QPointer>
#include <QString>

#include <functional>

namespace Spool {

class ItemStateLedger;

using ItemFilter = std::function<bool(const QString& itemId)>;

// Holds copies of items and is told of every change to one, for as long as it
// lives. A list that is built without a follower goes stale.
class ItemStateFollower {
public:
    explicit ItemStateFollower(ItemStateLedger *ledger);
    virtual ~ItemStateFollower();
    Q_DISABLE_COPY_MOVE(ItemStateFollower)

    virtual void applyUserState(const QString& itemId, const UserState& state) = 0;

private:
    QPointer<ItemStateLedger> m_ledger;
};

// Gives `item` the state published for `itemId`, one of the IDs it covers.
// False when that changes nothing.
bool setItemUserState(MovieItem& item, const QString& itemId, const UserState& state);

// The one owner of what the viewer did with an item in this session: whether
// it is played, where it resumes and whether it is a favourite. A change is
// published here once and reaches every copy.
//
// What the session did itself outranks what sources deliver until the source
// reports a change to the item, the app returns after a while away, or the
// account goes. A position does not change whether an item is played: a short
// replay of a watched item leaves it watched.
class ItemStateLedger final : public QObject {
    Q_OBJECT

public:
    using QObject::QObject;

    // Tells every follower, then `changed`. `local`: this session did it, so
    // it is kept for overlay().
    void publish(const QString& itemId, const UserState& state, bool local);
    // Gives an item what is kept for it. SourceHub does so to everything a
    // source delivers; anyone else only to a copy that predates the latest
    // change. False when neither played nor a position is kept.
    bool overlay(MovieItem& item) const;
    // Watched to the end here, and not begun again since.
    bool finished(const MovieItem& item) const;
    // The source's own state counts again for these items.
    void release(const ItemFilter& items);
    void clear();

    // What is kept for an account whose data goes.
    void forgetAccount(const QString& accountId);
    // The running account an item belongs to. An item ID starts with only
    // eight digits of its account's, which an earlier sign-in can share.
    void setAccountLookup(std::function<QString(const QString& itemId)> accountOf);

signals:
    // Every follower already shows it.
    void changed(const QString& itemId, const Spool::UserState& state);
    void released(const Spool::ItemFilter& items);

private:
    friend class ItemStateFollower;

    QList<ItemStateFollower *> m_followers;
    QHash<QString, UserState> m_local;
    std::function<QString(const QString&)> m_accountOf;
};

} // namespace Spool
