#pragma once

class QString;

namespace Spool {
// Types text the way UIKit's keyboard does: through insertText: on the first
// responder, which for a focused Qt field is the plugin's text responder. "\n"
// is the Return key. False when no text responder holds the keyboard.
bool typeThroughIOSKeyboard(const QString& text);
}
