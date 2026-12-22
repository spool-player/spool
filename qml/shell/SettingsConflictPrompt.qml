pragma ComponentBehavior: Bound

import QtQuick
import "../primitives"

// Sync may resume after the viewer has already left Settings. Keep each
// question here until answered, or let the viewer return via Settings sync.
Loader {
    id: root

    required property var syncController
    property bool available: true
    readonly property var conflicts: syncController.settingConflicts
    readonly property string settingKey: Object.keys(conflicts)[0] || ""
    readonly property var pair: conflicts[settingKey] || ({})
    signal finished

    anchors.fill: parent
    active: available && settingKey.length > 0
    focus: active

    function choose(keepDevice) {
        syncController.resolveSettingConflict(settingKey, keepDevice)
        if (!active)
            finished()
    }

    sourceComponent: ConfirmationDialog {
        title: qsTr("Which value should sync?")
        message: qsTr("%1 changed in both places.").arg(root.pair.title) + "\n\n" + qsTr("This device · %1").arg(
                     root.pair.device) + "\n" + qsTr("Account · %1").arg(root.pair.account)
        cancelText: qsTr("Decide later")
        alternativeText: qsTr("Keep this device’s value")
        confirmText: qsTr("Keep the account’s value")
        Accessible.role: Accessible.Dialog
        Accessible.name: title
        Accessible.description: message
        onMessageChanged: Qt.callLater(announceChoice)
        function announceChoice() {
            if (root.active) {
                InputKeys.focus(buttons[0])
                Accessible.announce(title + " " + message, Accessible.Assertive)
            }
        }
        onDismissed: {
            root.syncController.deferSettingConflicts()
            root.finished()
        }
        onAlternativeChosen: root.choose(true)
        onAccepted: root.choose(false)
    }
}
