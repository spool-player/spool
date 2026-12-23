#pragma once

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

} // namespace Spool
