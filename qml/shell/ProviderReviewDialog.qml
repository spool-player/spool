import QtQuick
import "../primitives"

// An update from a community or linked provider that can do more than the
// version installed waits for the viewer's OK; this asks for it.
ConfirmationDialog {
    property string providerName: ""
    property string version: ""
    property var changes: []
    property string notes: ""

    title: "Update " + providerName + " to " + version + "?"
    message: "This update can do more than the version you have:\n" + (changes || []).map(change => "• " + change).join(
                 "\n") + (notes.length > 0 ? "\n\nWhat's new: " + notes : "")
    confirmText: "Update"
    cancelText: "Cancel"
    focusConfirm: false
}
