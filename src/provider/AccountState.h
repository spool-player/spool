#pragma once

#include <QMetaType>
#include <QObject>
#include <QString>

namespace Spool {

// Where one account stands; ProviderRegistry::phase() decides it.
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

// Why an account changed phase.
enum class AccountCause {
    // Opened without being chosen: at launch, once its source is back, or
    // along with the same person's account on another server.
    Startup,
    Added,
    // A viewer was chosen in its profile set, or the choice was given up.
    Selected,
    // Another viewer of its profile set was chosen.
    SetAside,
    TurnedOff,
    // Its source was installed, updated, or given other capabilities.
    SourceUpdated,
    // Its source stopped responding and was turned off.
    SourceInterrupted,
    // Restarted, with new configuration or to try again.
    ConfigurationChanged,
    SignInExpired,
    // A source that keeps running lost its server, or reached it again.
    ConnectionLost,
    ConnectionRestored,
    SourceMissing,
    Removed,
    SourceUninstalled,
};

// What a listener does with what it holds for the account.
enum class AccountData {
    Keep,
    // The source is away for a moment and nobody else is watching: hold
    // unanswered writes for its replacement, and leave the queue, playback, the
    // group and the pages alone.
    Hold,
    // Someone else may be watching: take everything off the screen, and keep it
    // for the account's return.
    Suspend,
    Forget,
};

// The running source a transition takes away, if any.
enum class AccountSource {
    None,
    Open,
    // One whose viewer may have to prove who they are (an activation family).
    Protected,
};

// What listeners do for each cause. They still work it out from the older
// signals of ProviderRegistry; AccountTransitionsTest checks that both agree.
constexpr AccountData accountDataPolicy(AccountPhase to, AccountCause cause, AccountSource stopped)
{
    switch (cause) {
    case AccountCause::Startup:
    case AccountCause::Added:
    case AccountCause::Selected:
    case AccountCause::ConfigurationChanged:
    case AccountCause::SignInExpired:
    case AccountCause::ConnectionLost:
    case AccountCause::ConnectionRestored:
    case AccountCause::SourceMissing:
        return AccountData::Keep;
    case AccountCause::SetAside:
    case AccountCause::TurnedOff:
        return AccountData::Suspend;
    case AccountCause::SourceUpdated:
    case AccountCause::SourceInterrupted:
        return stopped == AccountSource::Protected ? AccountData::Suspend
            : stopped == AccountSource::Open       ? AccountData::Hold
                                                   : AccountData::Keep;
    case AccountCause::Removed:
    case AccountCause::SourceUninstalled:
        // A removal that could not be saved gives the account back.
        return to == AccountPhase::Gone    ? AccountData::Forget
            : to == AccountPhase::Removing ? AccountData::Suspend
                                           : AccountData::Keep;
    }
    Q_UNREACHABLE_RETURN(AccountData::Keep);
}

struct AccountTransition {
    Q_GADGET

public:
    QString accountId;
    AccountPhase from = AccountPhase::Gone;
    AccountPhase to = AccountPhase::Gone;
    AccountCause cause = AccountCause::Startup;
    AccountData data = AccountData::Keep;
};

} // namespace Spool
