#pragma once

#include <functional>

class QWindow;

namespace Spool {

// Qt asks the compositor only for what differs from the last state it
// confirmed. A second press before the first is answered therefore sends
// nothing, and the answer to the first then turns the window round for good.
// Sends the request itself; the last answer is then always to the last press.
// Calls answered once the window shows it. False when this is not Wayland.
bool requestWaylandFullscreen(QWindow *window, bool fullscreen, std::function<void()> answered);

} // namespace Spool
