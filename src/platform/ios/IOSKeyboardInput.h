#pragma once

class QString;
class QWindow;

namespace Spool {
// Where UIKit's keyboard would type for a window. UIKit attaches its keyboard
// only to the first responder of the key window, which for a focused Qt field
// is the plugin's text responder.
enum class IOSKeyboardTarget {
    Ready,
    WindowNotKey,
    NoTextResponder,
};
IOSKeyboardTarget iosKeyboardTarget(QWindow *window);

// Types text the way UIKit's keyboard does: through insertText: on that text
// responder. "\n" is the Return key. False when the window has none.
bool typeThroughIOSKeyboard(QWindow *window, const QString& text);
}
