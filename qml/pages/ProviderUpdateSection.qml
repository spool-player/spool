pragma ComponentBehavior: Bound
import QtQuick
import QtQuick.Layouts
import "../theme"
import "../primitives"

// One provider's version, update state, update policy and provenance, for the
// source page. The page owns focus: it moves between controls(), and while a
// dialog of this section is open it forwards routeKey / activate / back here.
ColumnLayout {
    id: root

    property string moduleId: ""
    // The page root. Dialogs opened here are parented to it.
    property Item overlayParent: null
    property var store: Store
    property var providers: Providers
    property var settings: Settings
    // "Checked 2 h ago" moves on while the page is open.
    property double now: Date.now()

    readonly property var module: (providers.modules || []).find(entry => entry.id === moduleId) || null
    readonly property var info: (store.updateInfo || ({}))[moduleId] || null
    readonly property string updateState: info ? String(info.state || "current") : "current"
    readonly property string offered: info ? String(info.version || "") : ""
    readonly property string provenance: ((store.installedProviders || []).find(entry => entry.id === moduleId) || (
                                              {})).provenance || ""
    // Native providers, a bundled build and local files never update from a
    // store; they say what runs and where it came from.
    readonly property bool updatable: Boolean(module && store.storeAvailable && ["bundled", "official", "community",
                                                                                 "url"].indexOf(provenance) >= 0)
    readonly property string policy: {
        root.settings.values
        return String(root.settings.value("providers/updates") || "auto")
    }
    readonly property var policies: [
        {
            "key": "auto",
            "label": qsTr("Automatic")
        },
        {
            "key": "ask",
            "label": qsTr("Ask first")
        },
        {
            "key": "manual",
            "label": qsTr("Only when I check")
        }
    ]
    // Why the latest check of this provider failed. An update on offer says
    // so first; the failure only shows while the provider looks current.
    readonly property string checkError: info ? String(info.checkError || "") : ""
    readonly property bool checkFailed: checkError.length > 0 && !store.checking && updateState === "current"
    readonly property bool modalVisible: pickerDialog !== null
    property Item pickerDialog: null
    property Item returnFocus: null

    spacing: Metrics.scaled(10)

    function controls() {
        return [primaryButton, checkButton, policyRow].filter(item => item.visible && item.enabled)
    }

    function routeKey(key, phase, repeat) {
        const dialog = pickerDialog
        return Boolean(dialog && dialog.routeKey(key, phase, repeat))
    }

    function activate() {
        const dialog = pickerDialog
        if (dialog)
            dialog.activate()
    }

    function back() {
        const dialog = pickerDialog
        return Boolean(dialog && dialog.back())
    }

    function ago(milliseconds) {
        const minutes = Math.max(0, Math.floor((now - milliseconds) / 60000))
        if (minutes < 1)
            return qsTr("just now")
        if (minutes < 60)
            return qsTr("%n min ago", "", minutes)
        const hours = Math.floor(minutes / 60)
        if (hours < 24)
            return qsTr("%n h ago", "", hours)
        const days = Math.floor(hours / 24)
        return days === 1 ? qsTr("yesterday") : qsTr("%n days ago", "", days)
    }

    function updatedText(milliseconds) {
        const then = new Date(milliseconds)
        const today = new Date(now)
        today.setHours(0, 0, 0, 0)
        const day = new Date(then.getTime())
        day.setHours(0, 0, 0, 0)
        const days = Math.round((today - day) / 86400000)
        if (days <= 0)
            return qsTr("Updated today")
        if (days === 1)
            return qsTr("Updated yesterday")
        return qsTr("Updated on %1").arg(then.toLocaleDateString(Qt.locale(), "d MMM"))
    }

    // The line under the version: what is happening, in order of urgency.
    function statusText() {
        if (!updatable)
            return ""
        if (updateState === "installing")
            return qsTr("Installing…")
        if (updateState === "review")
            return qsTr("Update to %1 needs your OK").arg(offered)
        if (updateState === "waiting")
            return qsTr("Update to %1 · Waiting for playback to finish").arg(offered)
        if (updateState === "failed")
            return qsTr("Couldn’t install %1").arg(offered)
        if (store.checking)
            return qsTr("Checking…")
        if (updateState === "available")
            return qsTr("Update to %1 available").arg(offered)
        if (checkFailed)
            return checkError
        const parts = []
        if (info && Number(info.installedAt) > 0 && info.previousVersion)
            parts.push(updatedText(Number(info.installedAt)))
        if (info && Number(info.checkedAt) > 0)
            parts.push(qsTr("Up to date, checked %1").arg(ago(Number(info.checkedAt))))
        return parts.join(" · ")
    }

    function openPicker() {
        if (pickerDialog)
            return
        returnFocus = policyRow
        pickerDialog = pickerComponent.createObject(overlayParent || root, {
                                                        "anchorItem": policyRow,
                                                        "currentIndex": Math.max(0, policies.findIndex(entry
                                                                                                       => entry.key
                                                                                                          === policy))
                                                    })
    }

    function closePicker() {
        if (pickerDialog)
            pickerDialog.destroy()
        pickerDialog = null
        restoreFocus()
    }

    function restoreFocus() {
        const target = returnFocus && returnFocus.visible && returnFocus.enabled ? returnFocus : controls()[0]
        returnFocus = null
        if (target && Metrics.keyboardFocusActive)
            InputKeys.focus(target)
    }

    property Flickable viewport
    property string seenVersion: ""
    function leave() {
        if (seenVersion && store) {
            store.acknowledgeChanges(moduleId, seenVersion)
            seenVersion = ""
        }
    }
    onVisibleChanged: if (!visible)
                          leave()
    Component.onDestruction: {
        leave()
        if (pickerDialog)
            pickerDialog.destroy()
    }

    Timer {
        interval: 60000
        repeat: true
        running: root.visible && root.updatable
        onTriggered: root.now = Date.now()
    }

    GroupHeader {
        objectName: "updateSectionHeader"
        Layout.fillWidth: true
        title: qsTr("%1 provider").arg(root.module ? root.module.name : qsTr("Provider"))
    }

    AppText {
        objectName: "updateVersion"
        Layout.fillWidth: true
        text: root.module ? qsTr("Version %1").arg(root.module.version) : qsTr("Not installed")
        font.pixelSize: Metrics.bodySizePx
        font.weight: Font.Medium
        wrapMode: Text.Wrap
    }

    RowLayout {
        Layout.fillWidth: true
        visible: statusLabel.text.length > 0
        spacing: Metrics.scaled(8)
        BusySpinner {
            visible: root.updatable && (root.updateState === "installing" || (root.store.checking && ["current",
                                                                                                      "available"].indexOf(
                                                                                  root.updateState) >= 0))
            running: visible
            Layout.preferredWidth: Metrics.scaled(18)
            Layout.preferredHeight: Metrics.scaled(18)
        }
        SecondaryText {
            id: statusLabel
            objectName: "updateStatus"
            Layout.fillWidth: true
            text: root.statusText()
            color: root.updateState === "failed" || root.checkFailed ? Theme.errorText : Theme.textSecondary
            wrapMode: Text.Wrap
        }
    }

    SecondaryText {
        objectName: "updateNotes"
        Layout.fillWidth: true
        visible: root.updatable && text.length > 0
        text: root.info && root.info.notes ? qsTr("What’s new: %1").arg(root.info.notes) : ""
        wrapMode: Text.Wrap
    }

    Repeater {
        model: root.updatable && root.info ? (root.info.changes || []) : []
        delegate: SecondaryText {
            required property string modelData
            objectName: "updateChange"
            required property int index
            readonly property bool seen: {
                const view = root.viewport
                if (!visible || root.updateState !== "current" || index !== root.info.changes.length - 1)
                    return false
                if (!view)
                    return true
                const top = root.parent.mapToItem(view.contentItem, 0, root.y + y).y - view.contentY
                return height > 0 && top >= 0 && top + height <= view.height
            }
            onSeenChanged: if (seen)
                               Qt.callLater(remember)
            function remember() {
                if (seen)
                    root.seenVersion = root.info.installedVersion
            }
            Layout.fillWidth: true
            text: "• " + modelData
            wrapMode: Text.Wrap
        }
    }

    Flow {
        Layout.fillWidth: true
        Layout.topMargin: Metrics.scaled(4)
        visible: primaryButton.visible || checkButton.visible
        spacing: Metrics.scaled(12)

        ActionButton {
            id: primaryButton
            objectName: "updatePrimary"
            readonly property string focusKey: "update:primary"
            visible: root.updatable && ["available", "review", "failed"].indexOf(root.updateState) >= 0
            kind: "primary"
            iconName: "system_update"
            text: root.updateState === "review" ? qsTr("Review update") : root.updateState === "failed" ? qsTr(
                                                                                                              "Try again") :
                                                                                                          qsTr("Update to %1").arg(
                                                                                                              root.offered)
            // A release that waits for review makes the store ask for it;
            // the shell opens the review dialog.
            onClicked: root.store.update(root.moduleId)
        }
        ActionButton {
            id: checkButton
            objectName: "updateCheck"
            readonly property string focusKey: "update:check"
            visible: root.updatable
            text: root.checkError && !root.store.checking ? qsTr("Check again") : qsTr("Check for updates")
            onClicked: root.store.checkNow()
        }
    }

    SettingRow {
        id: policyRow
        objectName: "updatePolicy"
        readonly property string focusKey: "update:policy"
        Layout.fillWidth: true
        implicitHeight: Math.max(Metrics.touchTargetPx, Metrics.scaled(68), implicitContentHeight + Metrics.scaled(28))
        visible: root.updatable
        focusPolicy: Metrics.keyboardFocusActive ? Qt.StrongFocus : Qt.NoFocus
        title: qsTr("Updates")
        description: qsTr("For every provider")
        valueText: (root.policies.find(entry => entry.key === root.policy) || root.policies[0]).label
        onClicked: root.openPicker()
    }

    SecondaryText {
        objectName: "updateProvenance"
        Layout.fillWidth: true
        visible: Boolean(root.module)
        text: {
            if (!root.module)
                return ""
            const sourceLabel = ({
                                     "native": qsTr("Built into Spool"),
                                     "bundled": qsTr("Bundled with Spool"),
                                     "official": qsTr("Spool provider store"),
                                     "community": qsTr("Community provider store"),
                                     "url": qsTr("Installed from a provider link"),
                                     "file": qsTr("Installed from a local file (unverified publisher)")
                                 })[root.provenance] || qsTr("Installation source not recorded")
            return root.module.publisher ? qsTr("%1 · by %2").arg(sourceLabel).arg(root.module.publisher) : sourceLabel
        }
        color: Theme.textMuted
        font.pixelSize: Metrics.metaSizePx
        wrapMode: Text.Wrap
    }

    SecondaryText {
        readonly property var names: root.module?.unknownCapabilities ?? []
        objectName: "unknownCapabilities"
        Layout.fillWidth: true
        visible: names.length > 0
        text: qsTr("Asks for features this version of Spool does not have: %1").arg(names.join(", "))
        color: Theme.textMuted
        font.pixelSize: Metrics.metaSizePx
        wrapMode: Text.Wrap
    }

    Component {
        id: pickerComponent
        OptionPickerDialog {
            title: qsTr("Provider updates")
            options: root.policies.map(entry => entry.label)
            onDismissed: root.closePicker()
            onSelected: index => {
                root.settings.setValue("providers/updates", root.policies[index].key)
                root.closePicker()
            }
        }
    }
}
