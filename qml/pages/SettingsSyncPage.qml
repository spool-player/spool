pragma ComponentBehavior: Bound

import QtQuick
import QtQuick.Layouts
import "../theme"
import "../primitives"

FocusScope {
    id: root
    property var shell
    property var syncController: SettingsSync
    property var settingsController: Settings
    property var accountController: Providers
    readonly property bool contentReady: true
    property bool choosingAccount: false
    property bool advancedExpanded: false
    property bool libraryChoiceDismissed: false
    // A choice that removes chains waits here for confirmation.
    property string pendingLibraryChoice: ""
    readonly property var libraryChoiceCounts: syncController.audioLibraryChoiceCounts || ({})
    readonly property var account: syncController.accounts.find(candidate => candidate.id === syncController.accountId)
                                   || null
    readonly property var accounts: syncController.accounts.filter(candidate => candidate.syncSupported)
    readonly property string accountLabel: account ? String(account.syncLabel) : syncController.accountId.length ? qsTr(
                                                                                                                       "Account unavailable") :
                                                                                                                   qsTr("Choose an account")
    readonly property string status: syncController.status
    readonly property bool failing: ["failed", "error", "saveFailed"].includes(status)
    readonly property string recoveryLabel: ({
                                                 off: qsTr("Turn on sync"),
                                                 noAccount: accounts.length ? qsTr("Choose account") : qsTr(
                                                                                  "Add account"),
                                                 removed: accounts.length ? qsTr("Choose account") : qsTr("Add account"),
                                                 signedOut: qsTr("Sign in again"),
                                                 inactive: qsTr("Switch to this profile"),
                                                 failed: qsTr("Reconnect"),
                                                 unsupported: qsTr("Choose account"),
                                                 offline: qsTr("Try again"),
                                                 error: qsTr("Try again"),
                                                 saveFailed: qsTr("Try saving again"),
                                                 conflict: qsTr("Review changes")
                                             })[status] || ""
    readonly property var categories: {
        const groups = []
        for (const spec of settingsController.settingsSchema) {
            const state = syncController.states[spec.key]
            if (!state || !state.eligible)
                continue
            const device = spec.syncPolicy === "device" || spec.key === "subtitles/font" && String(
                      settingsController.values[spec.key]).startsWith("system:")
            const name = device ? qsTr("Device-specific") : spec.group === "Appearance" ? qsTr("Interface") : (
                                                                                              spec.groupLabel
                                                                                              || spec.group)
            let group = groups.find(candidate => candidate.title === name)
            if (!group) {
                group = {
                    title: name,
                    keys: [],
                    enabled: 0,
                    device: device
                }
                groups.push(group)
            }
            group.keys.push(spec.key)
            if (state.enabled)
                ++group.enabled
        }
        return groups
    }
    readonly property var rows: {
        const result = ["enabled", "account", "preset"]
        if (syncController.audioLibraryChoicePending)
            result.splice(2, 0, "libraryChoice")
        if (syncController.audioLibraryNotice.length)
            result.splice(2, 0, "libraryNotice")
        if (advancedExpanded && account)
            for (let index = 0; index < categories.length; ++index)
                result.push("category/" + index)
        if (syncController.audioFilterRecoveryAvailable)
            result.push("audioFilterRecovery")
        result.push("syncNow")
        return result
    }

    readonly property var modal: confirmation.item || libraryConfirmation.item || libraryPicker.item || picker.item
    readonly property bool modalVisible: Boolean(modal)

    // Focus may have moved on by the time this runs.
    function focusEntry() {
        if (!modal && activeFocus)
            InputKeys.focus(recovery.visible ? recovery : list)
    }
    function openAccountPicker() {
        if (accounts.length)
            choosingAccount = true
        else if (shell)
            shell.pushRoute("addProvider")
    }
    function recover() {
        if (status === "off")
            syncController.setEnabled(true)
        else if (status === "signedOut" && account && shell) {
            const context = accountController.beginSetup(account.moduleId, account.id, "reconnect")
            if (context)
                shell.openProviderScreen(context)
        } else if ((status === "inactive" || status === "failed") && account)
            accountController.useAccount(account.id)
        else if (status === "offline" || status === "error" || status === "saveFailed" || status === "conflict")
            syncController.retry()
        else
            openAccountPicker()
    }
    function activateRow(index) {
        const key = rows[index]
        if (key === "enabled")
            syncController.setEnabled(!syncController.enabled)
        else if (key === "account")
            openAccountPicker()
        else if (key === "libraryChoice")
            libraryChoiceDismissed = false
        else if (key === "audioFilterRecovery")
            syncController.setAudioFilterRecoveryEnabled(!syncController.audioFilterRecoveryEnabled)
        else if (key === "preset") {
            const folded = list.count
            advancedExpanded = !advancedExpanded
            list.currentIndex = index
            list.revealUnfolded(index, list.count - folded)
        } else if (key === "syncNow" && syncController.enabled && status !== "syncing" && account
                   && account.connectionState === "active")
            syncController.retry()
        else if (key && key.startsWith("category/")) {
            const category = categories[Number(key.substring(9))]
            syncController.setSettingsEnabled(category.keys, category.enabled !== category.keys.length)
        }
    }
    function back() {
        if (modal)
            return modal.back()
        if (advancedExpanded) {
            advancedExpanded = false
            list.currentIndex = rows.indexOf("preset")
            InputKeys.focus(list)
            return true
        }
        return false
    }
    function activate() {
        if (modal)
            modal.activate()
        else if (header.backButton.activeFocus)
            header.backRequested()
        else if (recovery.activeFocus)
            recover()
        else if (chooseAnother.activeFocus)
            openAccountPicker()
        else if (recommended.activeFocus)
            syncController.resetSettingOverrides()
        else
            activateRow(list.currentIndex)
    }
    function routeKey(key, phase, repeat) {
        if (modal)
            return modal.routeKey(key, phase, repeat)
        if (phase !== "press")
            return InputKeys.isDirection(key)
        const back = header.backButton
        const buttons = [recovery, chooseAnother, recommended].filter(button => button.visible)
        if (back.activeFocus) {
            if (key === Qt.Key_Up && shell)
                shell.focusNavBar()
            else if (key === Qt.Key_Down)
                InputKeys.focus(buttons.length ? buttons[0] : list)
            return InputKeys.isDirection(key)
        }
        const focusedButton = buttons.findIndex(button => button.activeFocus)
        if (focusedButton >= 0) {
            if (key === Qt.Key_Down)
                InputKeys.focus(list)
            else if (key === Qt.Key_Up)
                InputKeys.focus(back)
            else if (key === Qt.Key_Right)
                InputKeys.focus(buttons[Math.min(buttons.length - 1, focusedButton + 1)])
            else if (key === Qt.Key_Left)
                InputKeys.focus(buttons[Math.max(0, focusedButton - 1)])
            return InputKeys.isDirection(key)
        }
        if (key === Qt.Key_Up && list.currentIndex === 0) {
            InputKeys.focus(buttons.length ? buttons[0] : back)
            return true
        }
        if (key === Qt.Key_Up || key === Qt.Key_Down)
            return list.moveSelection(key === Qt.Key_Up ? -1 : 1)
        return InputKeys.isDirection(key)
    }
    focus: true
    onActiveFocusChanged: if (activeFocus)
                              Qt.callLater(focusEntry)
    Component.onCompleted: if (activeFocus)
                               Qt.callLater(focusEntry)

    ColumnLayout {
        anchors.top: parent.top
        anchors.bottom: parent.bottom
        anchors.horizontalCenter: parent.horizontalCenter
        anchors.topMargin: Metrics.pageMarginPx
        anchors.bottomMargin: Metrics.pageMarginPx
        width: Metrics.formColumnWidth(root.width)
        spacing: Metrics.scaled(12)
        PageHeader {
            id: header
            Layout.fillWidth: true
            title: qsTr("Settings sync")
            onBackRequested: {
                if (!root.back() && root.shell)
                    root.shell.back()
            }
        }
        Surface {
            Layout.fillWidth: true
            implicitHeight: statusContent.implicitHeight + Metrics.scaled(32)
            baseColor: root.failing ? Theme.errorPanel : Theme.bgPanel
            border.color: root.failing ? Qt.alpha(Theme.errorText, 0.35) : Theme.border
            ColumnLayout {
                id: statusContent
                anchors.fill: parent
                anchors.margins: Metrics.scaled(16)
                spacing: Metrics.scaled(10)
                AppText {
                    objectName: "syncSummary"
                    Layout.fillWidth: true
                    text: root.syncController.summary
                    color: root.failing ? Theme.errorText : Theme.textPrimary
                    font.pixelSize: Metrics.bodySizePx
                    wrapMode: Text.Wrap
                    Accessible.role: Accessible.StaticText
                    Accessible.name: text
                }
                SecondaryText {
                    Layout.fillWidth: true
                    visible: Boolean(root.account)
                    text: root.accountLabel
                    font.pixelSize: Metrics.metaSizePx
                    wrapMode: Text.Wrap
                }
                SecondaryText {
                    Layout.fillWidth: true
                    visible: root.status === "inactive"
                    text: qsTr(
                              "Switching resumes sync and changes who is watching on this server. You can choose a different sync account instead.")
                    font.pixelSize: Metrics.metaSizePx
                    wrapMode: Text.Wrap
                }
                Flow {
                    Layout.fillWidth: true
                    Layout.preferredHeight: implicitHeight
                    visible: root.recoveryLabel.length > 0 || root.syncController.customized
                    spacing: Metrics.scaled(12)
                    ActionButton {
                        id: recovery
                        objectName: "syncRecovery"
                        width: Math.min(implicitWidth, parent.width)
                        text: root.recoveryLabel
                        visible: text.length > 0
                        kind: "primary"
                        onClicked: root.recover()
                    }
                    ActionButton {
                        id: chooseAnother
                        width: Math.min(implicitWidth, parent.width)
                        text: qsTr("Choose another account")
                        kind: "secondary"
                        visible: Boolean(root.account) && root.accounts.length > 1 && root.recoveryLabel.length > 0
                        onClicked: root.openAccountPicker()
                    }
                    ActionButton {
                        id: recommended
                        width: Math.min(implicitWidth, parent.width)
                        objectName: "syncRecommended"
                        text: qsTr("Use recommended settings")
                        kind: "secondary"
                        visible: root.syncController.customized
                        onClicked: root.syncController.resetSettingOverrides()
                    }
                }
                SecondaryText {
                    Layout.fillWidth: true
                    visible: root.advancedExpanded && root.syncController.problemDetail.length > 0
                    text: root.syncController.problemDetail
                    font.pixelSize: Metrics.metaSizePx
                    wrapMode: Text.Wrap
                }
            }
        }
        MenuListView {
            id: list
            objectName: "syncSettingsList"
            Layout.fillWidth: true
            Layout.fillHeight: true
            model: root.rows
            dismissOnBack: false
            dismissOnHorizontal: false
            spacing: Metrics.scaled(10)
            onAccepted: index => root.activateRow(index)
            delegate: Loader {
                id: rowLoader
                required property int index
                required property string modelData
                readonly property bool rowCurrent: ListView.isCurrentItem && list.activeFocus
                readonly property var category: modelData.startsWith("category/") ? root.categories[Number(modelData.substring(
                                                                                                               9))] : null
                width: list.width
                sourceComponent: modelData === "audioFilterRecovery" ? audioFilterRecoveryRow : modelData === "enabled"
                                                                       || category ? toggleRow : settingRow
                Component {
                    id: audioFilterRecoveryRow
                    ToggleRow {
                        width: rowLoader.width
                        focus: false
                        focusPolicy: Qt.NoFocus
                        rowFocus: rowLoader.rowCurrent
                        title: qsTr("Keep this device’s output chains in the account")
                        description: root.syncController.deviceDocumentProblem.length
                                     ? root.syncController.deviceDocumentProblem : qsTr(
                                           "Uploads which chains each output plays, in order. Each output is filed under a code worked out on this device rather than its name, which makes the account copy harder to link to a particular device. The chains come back after reinstalling Spool on this device.")
                        checked: root.syncController.audioFilterRecoveryEnabled
                        onToggled: root.activateRow(rowLoader.index)
                    }
                }
                Component {
                    id: toggleRow
                    ToggleRow {
                        width: rowLoader.width
                        focus: false
                        focusPolicy: Qt.NoFocus
                        rowFocus: rowLoader.rowCurrent
                        title: rowLoader.category ? rowLoader.category.title : qsTr("Sync settings")
                        description: rowLoader.category ? rowLoader.category.device ? qsTr(
                                                                                          "Usually differs between devices. Off in the recommended preset.") :
                                                                                      rowLoader.category.enabled > 0
                                                                                      && rowLoader.category.enabled
                                                                                      < rowLoader.category.keys.length
                                                                                      ? qsTr("Some settings included. Turn on to include this whole category.") :
                                                                                        qsTr("Include this category between devices") :
                                                                                        qsTr("Uses one account, independent of playback")
                        checked: rowLoader.category ? rowLoader.category.enabled === rowLoader.category.keys.length :
                                                      root.syncController.enabled
                        onToggled: root.activateRow(rowLoader.index)
                    }
                }
                Component {
                    id: settingRow
                    SettingRow {
                        width: rowLoader.width
                        focus: false
                        focusPolicy: Qt.NoFocus
                        rowFocus: rowLoader.rowCurrent
                        readonly property string key: rowLoader.modelData
                        title: ({
                                    libraryNotice: qsTr("Audio chains adjusted to fit"),
                                    libraryChoice: qsTr("Audio chains differ"),
                                    account: qsTr("Account"),
                                    preset: qsTr("What syncs"),
                                    syncNow: qsTr("Sync now")
                                })[key] || ""
                        description: ({
                                          libraryNotice: root.syncController.audioLibraryNotice,
                                          libraryChoice: qsTr(
                                                             "This device and the account have different audio chains. Audio chains sync once you choose."),
                                          account: root.accountLabel,
                                          preset: root.syncController.customized ? qsTr(
                                                                                       "Recommended: language, look, audio and subtitle preferences. Device-specific settings stay local.") :
                                                                                   qsTr("Language, look, audio and subtitle preferences. Device-specific settings stay local."),
                                          syncNow: qsTr("Changes are saved locally even while sync is paused")
                                      })[key] || ""
                        valueText: {
                            if (key === "preset")
                                return root.syncController.customized ? qsTr("Custom") : qsTr("Recommended")
                            if (key !== "syncNow")
                                return ""
                            if (root.status === "syncing")
                                return qsTr("Syncing…")
                            return root.status === "synced" ? qsTr("Up to date") : qsTr("Sync")
                        }
                        indicatorName: {
                            if (key === "preset")
                                return root.advancedExpanded ? "expand_less" : "expand_more"
                            return key === "account" || key === "libraryChoice" ? "chevron_right" : ""
                        }
                        enabled: rowLoader.modelData !== "syncNow" || root.syncController.enabled && root.status !== "syncing"
                                 && Boolean(root.account && root.account.connectionState === "active")
                        onClicked: root.activateRow(rowLoader.index)
                    }
                }
            }
        }
    }
    Loader {
        id: picker
        anchors.fill: parent
        active: root.choosingAccount
        z: 200
        sourceComponent: OptionPickerDialog {
            visible: true
            anchorItem: list
            title: qsTr("Choose sync account")
            options: root.accounts.map(account => String(account.syncLabel) + (account.connectionState === "active"
                                                                               ? "" : account.needsSignIn ? qsTr(
                                                                                                                " · sign in needed") :
                                                                                                            qsTr(" · not active")))
            currentIndex: Math.max(0, root.accounts.findIndex(account => account.id === root.syncController.accountId))
            onSelected: index => {
                root.choosingAccount = false
                root.syncController.setAccountId(String(root.accounts[index].id))
                InputKeys.focus(list)
            }
            onDismissed: {
                root.choosingAccount = false
                InputKeys.focus(list)
            }
        }
    }
    Loader {
        id: libraryPicker
        objectName: "libraryPicker"
        anchors.fill: parent
        active: root.syncController.audioLibraryChoicePending && !root.libraryChoiceDismissed &&
                !root.pendingLibraryChoice.length
        z: 205
        sourceComponent: OptionPickerDialog {
            visible: true
            anchorItem: list
            title: root.syncController.audioLibraryChoiceProblem.length ? root.syncController.audioLibraryChoiceProblem :
                                                                          qsTr("This account already has audio chains")
            options: [root.libraryChoiceCounts.account > 0 ? qsTr(
                                                                 "Use the account’s chains (removes %n from this device)",
                                                                 "", root.libraryChoiceCounts.account) : qsTr(
                                                                 "Use the account’s chains"),
                root.libraryChoiceCounts.device > 0 ? qsTr(
                                                          "Replace them with this device’s chains (removes %n from all your devices)",
                                                          "", root.libraryChoiceCounts.device) : qsTr(
                                                          "Replace them with this device’s chains"), qsTr("Merge both")]
            currentIndex: 2
            onSelected: index => {
                const choice = ["account", "device", "merge"][index]
                if (choice !== "merge" && root.libraryChoiceCounts[choice] > 0) {
                    root.pendingLibraryChoice = choice
                    return
                }
                root.syncController.resolveAudioLibraryChoice(choice)
                InputKeys.focus(list)
            }
            onDismissed: {
                root.libraryChoiceDismissed = true
                InputKeys.focus(list)
            }
        }
    }
    Loader {
        id: libraryConfirmation
        objectName: "libraryConfirmation"
        anchors.fill: parent
        active: root.pendingLibraryChoice.length > 0
        z: 206
        sourceComponent: ConfirmationDialog {
            readonly property int removed: root.libraryChoiceCounts[root.pendingLibraryChoice] || 0
            title: root.pendingLibraryChoice === "account" ? qsTr("Use the account’s chains?") : qsTr(
                                                                 "Replace the account’s chains?")
            message: root.pendingLibraryChoice === "account" ? qsTr("This removes %n chains from this device.", "",
                                                                    removed) : qsTr(
                                                                   "This removes %n chains from all your devices.", "",
                                                                   removed)
            confirmText: root.pendingLibraryChoice === "account" ? qsTr("Use the account’s") : qsTr("Replace")
            destructive: true
            onAccepted: {
                const choice = root.pendingLibraryChoice
                root.pendingLibraryChoice = ""
                root.syncController.resolveAudioLibraryChoice(choice)
                InputKeys.focus(list)
            }
            onDismissed: root.pendingLibraryChoice = ""
        }
    }
    Loader {
        id: confirmation
        anchors.fill: parent
        active: root.syncController.accountChangePending
        z: 210
        sourceComponent: ConfirmationDialog {
            title: qsTr("Change settings sync account?")
            message: root.syncController.accountChangeWarning
            confirmText: qsTr("Change account")
            onAccepted: {
                root.syncController.confirmAccountChange(true)
                InputKeys.focus(list)
            }
            onDismissed: {
                root.syncController.confirmAccountChange(false)
                InputKeys.focus(list)
            }
        }
    }
}
