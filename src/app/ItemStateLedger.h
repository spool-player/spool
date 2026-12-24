#pragma once

#include "../media/MediaTypes.h"
#include "../provider/PlaybackReply.h"

#include <QHash>
#include <QObject>
#include <QString>

#include <functional>

namespace Spool {

// The one owner of what the viewer did with an item in this session: whether
// it is played and where it resumes. A change is published here once.
//
// What the session did itself outranks what sources deliver until the source
// reports a change to the item, the app returns after a while away, or the
// account goes. A position does not change whether an item is played: a short
// replay of a watched item leaves it watched.
class ItemStateLedger final : public QObject {
    Q_OBJECT

public:
    using ItemFilter = std::function<bool(const QString& itemId)>;

    using QObject::QObject;

    // `local`: this session did it, so it is kept for overlay().
    void publish(const QString& itemId, const UserState& state, bool local);
    // Gives an item from a source, or from a copy made earlier, what is kept
    // for it. False when nothing is.
    bool overlay(MovieItem& item) const;
    // The source's own state counts again for these items.
    void release(const ItemFilter& released);
    void clear();

    // What is kept for an account whose data goes.
    void forgetAccount(const QString& accountId);
    // The running account an item belongs to. An item ID starts with only
    // eight digits of its account's, which an earlier sign-in can share.
    void setAccountLookup(std::function<QString(const QString& itemId)> accountOf);

signals:
    void changed(const QString& itemId, const Spool::UserState& state);

private:
    QHash<QString, UserState> m_local;
    std::function<QString(const QString&)> m_accountOf;
};

} // namespace Spool
