#pragma once

#include <QMetaType>
#include <QObject>
#include <QString>

namespace Spool {

// Where one account stands, for whoever shows or follows it. Worked out by
// ProviderRegistry::phase() and never stored: a source can stay attached in any
// of these but Waiting, and what the registry tracks for an account overlaps.
enum class AccountPhase {
    // Saved, but its source did not load in this session.
    Waiting,
    // Set aside, or turned off by the viewer.
    Off,
    // Its profile set asks who is watching before anybody starts.
    Choosing,
    // Needs its PIN or another proof before it opens.
    Locked,
    // Opening, or about to. A source being replaced keeps serving meanwhile.
    Starting,
    Running,
    // Did not open, or its server stopped answering a source that still runs.
    Failed,
    NeedsSignIn,
    // Hidden while its removal is being saved.
    Removing,
    // Not an account, or no longer one.
    Gone,
};

// What a listener does with what it holds for the account. Each asks for more
// than the one before.
enum class AccountData {
    Keep,
    // The source is away for a moment and nobody else is watching: hold
    // unanswered writes for its replacement, and leave the queue, playback, the
    // group and the pages alone.
    Hold,
    // Being removed, which may still fail: also take the queue and the pages off
    // the screen, but let playback and the group run on.
    Hide,
    // Someone else may be watching: also stop playback and leave the group. Keep
    // the rest for the account's return.
    Suspend,
    // The account is gone, and so is what was held for it.
    Forget,
};

// An account that leaves Removing for anything but Gone was given back, because
// its removal could not be saved: show again what was hidden.
struct AccountTransition {
    Q_GADGET

public:
    QString accountId;
    AccountPhase from = AccountPhase::Gone;
    AccountPhase to = AccountPhase::Gone;
    AccountData data = AccountData::Keep;
};

} // namespace Spool
