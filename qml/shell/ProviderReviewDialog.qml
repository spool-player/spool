import QtQuick
import "../primitives"

// An update from a community or linked provider that can do more than the
// version installed waits for the viewer's OK; this asks for it.
ConfirmationDialog {
    property string providerName: ""
    property string version: ""
    property var changes: []
    property string notes: ""

    title: qsTr("Update %1 to %2?").arg(providerName).arg(version)
    message: {
        const list = (changes || []).map(change => "• " + change).join("\n")
        const base = qsTr("This update can do more than the version you have:\n%1").arg(list)
        return notes.length > 0 ? base + "\n\n" + qsTr("What’s new: %1").arg(notes) : base
    }
    confirmText: qsTr("Update")
    cancelText: qsTr("Cancel")
    focusConfirm: false
}
