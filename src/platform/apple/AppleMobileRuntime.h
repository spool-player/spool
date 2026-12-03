#pragma once

class QString;

namespace Spool {
// Render-thread-safe gate: Apple forbids GPU work after backgrounding.
bool appleMobileRenderingAllowed();
// Types into the first responder through UIKeyInput, the way the system
// keyboard does; "\n" is its Return key. False when no text input is first
// responder. Main thread only.
bool appleKeyboardInsertText(const QString& text);
} // namespace Spool
