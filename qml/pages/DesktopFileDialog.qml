import QtQuick
import QtQuick.Controls
import QtQuick.Dialogs

// Qt draws the dialog itself where the desktop offers none. In a window of its
// own that would take the keyboard away for good on compositors that do not
// hand it back, so it opens inside Spool's window.
FileDialog {
    id: root

    popupType: Popup.Item

    // Qt closes it with Escape alone.
    readonly property Shortcut backKey: Shortcut {
        sequences: ["Back"]
        context: Qt.ApplicationShortcut
        enabled: root.visible
        onActivated: root.reject()
    }
}
