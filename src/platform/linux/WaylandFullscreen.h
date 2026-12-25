#pragma once

class QWindow;

namespace Spool {

// Qt asks the compositor only for what differs from the last state it
// confirmed. A second press before the first is answered therefore sends
// nothing, and the answer to the first then turns the window round for good.
// Sends the request itself; the last answer is then always to the last press.
void requestWaylandFullscreen(QWindow *window, bool fullscreen);

} // namespace Spool
