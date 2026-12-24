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
    readonly property var keys: Object.keys(conflicts)
    readonly property string settingKey: keys[0] || ""
    readonly property var pair: conflicts[settingKey] || ({})
    signal finished

    anchors.fill: parent
    active: available && settingKey.length > 0
    focus: active

    sourceComponent: ConfirmationDialog {
        property int answered: 0
        readonly property bool multiple: root.keys.length > 1
        readonly property int total: answered + root.keys.length
        readonly property string progress: total > 1 ? qsTr("%1 of %2").arg(answered + 1).arg(total) + " · " : ""
        title: qsTr("Which value should sync?")
        message: progress + root.pair.title + "\n\n" + qsTr("This device · %1").arg(root.pair.device) + "\n" + qsTr(
                     "Account · %1").arg(root.pair.account)
        cancelText: qsTr("Decide later")
        alternativeText: qsTr("Keep this device’s value")
        confirmText: qsTr("Keep the account’s value")
        extraChoices: multiple ? [qsTr("Keep this device’s for all"), qsTr("Use the account’s for all")] : []

        Accessible.role: Accessible.Dialog
        Accessible.name: title
        Accessible.description: message
        onMessageChanged: Qt.callLater(announceChoice)
        function choose(keepDevice, all = false) {
            if (!all && multiple)
                ++answered
            root.syncController.resolveSettingConflicts(all ? root.keys : [root.settingKey], keepDevice)
            if (!root.active)
                root.finished()
        }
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
        onAlternativeChosen: choose(true)
        onAccepted: choose(false)
        onExtraChosen: index => choose(index === 0, true)
    }
}
