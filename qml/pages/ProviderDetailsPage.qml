pragma ComponentBehavior: Bound

import QtQuick
import QtQuick.Layouts
import "../theme"
import "../primitives"
import "SourceActions.js" as SourceActions

// Everything about one source as a single column of plain rows: what needs
// doing, who's watching, its settings, its provider, and last and apart,
// removing it. Opened without a source (route args without `set`), it is the
// provider's own page: adding an account, the provider group, and removal.
FocusScope {
    id: root

    property var shell
    readonly property var routeArgs: shell ? shell.routeArgs : ({})
    readonly property string moduleId: String(routeArgs.moduleId || "")
    readonly property string setKey: String(routeArgs.set || "")
    readonly property var installedModule: Providers.modules.find(module => module.id === moduleId) || null
    readonly property var moduleAccounts: Providers.accounts.filter(account => account.moduleId === moduleId)
    readonly property var source: setKey.length > 0 ? SourceActions.buildSources(moduleAccounts).find(entry => entry.key
                                                                                                               === setKey)
                                                      || null : null
    readonly property var account: source ? SourceActions.settingsAccount(source) : null
    readonly property bool showPeople: Boolean(source && (source.kind === "server" || source.people.length > 1))
    readonly property bool showStartup: Boolean(source && (source.people.length > 1 || source.startupMode === "ask"))
    readonly property string providerName: installedModule ? installedModule.name : source ? source.providerName : ""

    property string lastFocus: ""
    property var removingPerson: null
    property bool removingModule: false
    property bool startupMenuOpen: false
    property string notice: ""
    readonly property bool modalVisible: confirmation.active || startupMenu.active || updateSection.modalVisible
    focus: true

    // Focusable controls, top to bottom: one column, Up and Down only.
    function controls() {
        const items = [backButton]
        for (let i = 0; i < issueRepeater.count; ++i) {
            const row = issueRepeater.itemAt(i)
            if (row && row.button.visible)
                items.push(row.button)
        }
        for (let i = 0; i < personRepeater.count; ++i) {
            const row = personRepeater.itemAt(i)
            if (row)
                items.push(row)
        }
        items.push(addProfileRow, addAccountRow, accountSettingsRow, playbackRow, homeRow, startupRow)
        items.push(...updateSection.controls())
        for (let i = 0; i < removePersonRepeater.count; ++i) {
            const row = removePersonRepeater.itemAt(i)
            if (row)
                items.push(row)
        }
        items.push(removeProviderRow)
        return items.filter(item => item && item.visible && item.enabled)
    }
    function candidate(items) {
        return InputKeys.topLeftVisibleCandidate({
                                                     count: items.length,
                                                     width: flick.width,
                                                     height: flick.height,
                                                     itemAtIndex: index => items[index],
                                                     mapToItem: (item, x, y, width, height) => flick.mapToItem(item, x,
                                                                                                               y, width, height)
                                                 }, flick)
    }
    function usable(item) {
        if (!item || !item.visible || !item.enabled)
            return false
        const visible = candidate([item])
        return visible && (visible.fullyVisible || visible.visibleFraction >= InputKeys.focusRecoveryVisibleThreshold)
    }
    function recover() {
        const items = controls()
        const visible = candidate(items)
        if (!visible)
            return false
        items[visible.index].forceActiveFocus()
        lastFocus = items[visible.index].focusKey
        return true
    }
    function focusControl(item) {
        if (!item)
            return
        item.forceActiveFocus()
        lastFocus = item.focusKey
        const bounds = item.mapToItem(flick.contentItem, 0, 0, item.width, item.height)
        const margin = Metrics.scaled(12)
        if (bounds.y < flick.contentY + margin)
            flick.contentY = Math.max(0, bounds.y - margin)
        else if (bounds.y + bounds.height > flick.contentY + flick.height - margin)
            flick.contentY = Math.min(Math.max(0, flick.contentHeight - flick.height), bounds.y + bounds.height + margin
                                      - flick.height)
    }
    function restoreFocus() {
        if (!activeFocus || modalVisible || controls().some(item => item.activeFocus))
            return
        const item = controls().find(item => item.focusKey === lastFocus)
        if (usable(item))
            item.forceActiveFocus()
        else
            recover()
    }
    function focusFirst() {
        const items = controls()
        focusControl(items.length > 1 ? items[1] : items[0])
    }
    onSourceChanged: Qt.callLater(restoreFocus)
    onInstalledModuleChanged: Qt.callLater(restoreFocus)

    function routeKey(key, phase, repeat) {
        if (updateSection.modalVisible)
            return updateSection.routeKey(key, phase, repeat)
        if (confirmation.item)
            return confirmation.item.routeKey(key, phase, repeat)
        if (startupMenu.item)
            return startupMenu.item.routeKey(key, phase, repeat)
        if (!InputKeys.isDirection(key))
            return false
        if (phase !== "press")
            return true
        if (key === Qt.Key_Left || key === Qt.Key_Right)
            return true
        const items = controls()
        const index = items.findIndex(item => item.activeFocus)
        if (index < 0 || !usable(items[index])) {
            recover()
            return true
        }
        const next = index + (key === Qt.Key_Up ? -1 : 1)
        if (next >= 0 && next < items.length)
            focusControl(items[next])
        return true
    }
    function activate() {
        if (updateSection.modalVisible)
            return updateSection.activate()
        if (confirmation.item)
            return confirmation.item.activate()
        if (startupMenu.item)
            return startupMenu.item.activate()
        const item = controls().find(item => item.activeFocus)
        if (!usable(item)) {
            recover()
            return
        }
        item.clicked()
    }
    function back() {
        if (updateSection.modalVisible)
            return updateSection.back()
        if (startupMenu.active) {
            startupMenuOpen = false
            Qt.callLater(restoreFocus)
            return true
        }
        if (confirmation.active) {
            removingPerson = null
            removingModule = false
            Qt.callLater(restoreFocus)
            return true
        }
        return false
    }

    function openSettings() {
        const context = account ? Providers.openSettings(account.id) : null
        if (context)
            shell.openProviderScreen(context)
        else
            notice = "This account's settings aren't available until it's open."
    }
    function reconnect(entry) {
        const context = Providers.beginSetup(moduleId, entry.accounts[0].id, "reconnect")
        if (context)
            shell.openProviderScreen(context)
    }
    function runIssue(issue) {
        if (issue.action === "settings")
            openSettings()
        else if (issue.action === "signIn")
            reconnect(source.current || source.people[0])
        else if (issue.action === "retry" && account)
            Providers.retryAccount(account.id)
    }
    function openPerson(entry) {
        notice = ""
        if (entry.state === "signIn") {
            reconnect(entry)
            return
        }
        if (entry.state === "watching" || entry.state === "opening" || entry.state === "removing")
            return
        const row = entry.accounts.find(candidate => !candidate.needsSignIn) || entry.accounts[0]
        Providers.useAccount(row.id)
    }
    function personDescription(entry) {
        if (entry.state === "locked")
            return "PIN needed. Open this profile to change its settings."
        if (entry.state === "watching" && source.current === entry)
            return "Watching"
        return SourceActions.personStateLabel(entry.state)
    }

    readonly property var startupOptions: {
        if (!source)
            return []
        const watching = source.current && source.current.state === "watching" ? source.current : null
        const options = []
        if (watching)
            options.push({
                             label: "Always " + watching.label,
                             mode: "always",
                             account: watching.accounts.find(row => row.running).id
                         })
        options.push({
                         label: "Ask who's watching",
                         mode: "ask",
                         account: source.people[0].accounts[0].id
                     })
        return options
    }
    readonly property string startupText: {
        if (!source)
            return ""
        if (source.startupMode === "ask")
            return "Ask who's watching"
        const pinned = source.people.find(entry => entry.accounts.some(row => row.startupDefault))
        if (source.startupMode === "always" && pinned)
            return "Always " + pinned.label
        return "Whoever watched last"
    }

    Component.onCompleted: {
        Store.refresh(true)
        Qt.callLater(focusFirst)
    }

    Rectangle {
        anchors.fill: parent
        color: Theme.bg
    }
    Flickable {
        id: flick
        objectName: "detailsList"
        anchors.fill: parent
        clip: true
        contentWidth: width
        contentHeight: content.implicitHeight + Metrics.pageMarginPx * 2
        boundsBehavior: Flickable.StopAtBounds
        flickDeceleration: Metrics.flickDecelerationPx
        maximumFlickVelocity: Metrics.maximumFlickVelocityPx
        ColumnLayout {
            id: content
            width: Math.max(0, Math.min(flick.width - Metrics.pageMarginPx * 2 - scrollBar.width, Metrics.scaled(Metrics.laneAtLeast(
                                                                                                                     root.width,
                                                                                                                     "wide") ? 1080 :
                                                                                                                               900)))
            x: (flick.width - width) / 2
            y: Metrics.pageMarginPx
            spacing: Metrics.scaled(10)

            RowLayout {
                Layout.fillWidth: true
                Layout.bottomMargin: Metrics.scaled(8)
                spacing: Metrics.scaled(14)
                IconButton {
                    id: backButton
                    objectName: "detailsBack"
                    readonly property string focusKey: "back"
                    Layout.alignment: Qt.AlignTop
                    iconName: "arrow_back"
                    accessibleName: "Back to Accounts"
                    onClicked: {
                        root.focusControl(backButton)
                        Router.pop("accounts")
                    }
                }
                ProviderIcon {
                    Layout.alignment: Qt.AlignTop
                    Layout.topMargin: Math.max(0, (backButton.height - height) / 2)
                    Layout.preferredWidth: Metrics.scaled(44)
                    Layout.preferredHeight: width
                    source: root.installedModule ? root.installedModule.iconUrl : root.source ? root.source.iconUrl : ""
                    name: root.providerName
                    seed: root.moduleId
                }
                ColumnLayout {
                    Layout.fillWidth: true
                    spacing: Metrics.scaled(2)
                    AppText {
                        objectName: "detailsTitle"
                        Layout.fillWidth: true
                        text: root.source ? root.source.title : root.installedModule ? root.installedModule.name :
                                                                                       "Provider no longer installed"

                        font.pixelSize: Metrics.titleSizePx
                        font.weight: Font.DemiBold
                        wrapMode: Text.Wrap
                        maximumLineCount: 2
                        elide: Text.ElideRight
                        Accessible.role: Accessible.Heading
                        Accessible.name: text
                    }
                    SecondaryText {
                        objectName: "detailsSubtitle"
                        Layout.fillWidth: true
                        visible: text.length > 0
                        text: root.source ? root.source.subtitle : root.installedModule ? String(
                                                                                              root.installedModule.summary
                                                                                              || "") : ""
                        wrapMode: Text.Wrap
                    }
                }
            }

            AppText {
                objectName: "detailsNotice"
                Layout.fillWidth: true
                visible: root.notice.length > 0
                text: root.notice
                wrapMode: Text.WordWrap
                Accessible.role: Accessible.AlertMessage
                Accessible.name: text
            }

            // 1. Status, only when something is reported.
            GroupHeader {
                objectName: "statusGroup"
                Layout.fillWidth: true
                Layout.topMargin: Metrics.scaled(14)
                visible: Boolean(root.source && root.source.issues.length > 0)
                title: "Status"
            }
            Repeater {
                id: issueRepeater
                model: root.source ? root.source.issues : []
                delegate: ColumnLayout {
                    id: issueRow
                    required property var modelData
                    readonly property alias button: issueButton
                    Layout.fillWidth: true
                    Layout.topMargin: Metrics.scaled(4)
                    spacing: Metrics.scaled(8)
                    IssueLine {
                        Layout.fillWidth: true
                        issue: issueRow.modelData
                        inline: false
                    }
                    ActionButton {
                        id: issueButton
                        objectName: "issueAction:" + issueRow.modelData.code
                        readonly property string focusKey: "issue:" + issueRow.modelData.code
                        Layout.leftMargin: Metrics.scaled(26)
                        visible: String(issueRow.modelData.action || "").length > 0
                        text: String(issueRow.modelData.actionLabel || "")
                        onClicked: {
                            root.focusControl(issueButton)
                            root.runIssue(issueRow.modelData)
                        }
                    }
                }
            }

            // 2. Who's watching.
            GroupHeader {
                objectName: "peopleGroup"
                Layout.fillWidth: true
                Layout.topMargin: Metrics.scaled(14)
                visible: root.showPeople
                title: "Who's watching"
            }
            Repeater {
                id: personRepeater
                model: root.showPeople ? root.source.people : []
                delegate: SettingRow {
                    id: personRow
                    required property var modelData
                    objectName: "personRow:" + modelData.key
                    readonly property string focusKey: "person:" + modelData.key
                    Layout.fillWidth: true
                    title: modelData.label
                    description: root.personDescription(modelData)
                    valueTextVisible: false
                    enabled: modelData.state !== "removing"
                    onClicked: {
                        root.focusControl(personRow)
                        root.openPerson(personRow.modelData)
                    }
                }
            }
            SettingRow {
                id: addProfileRow
                objectName: "addProfileRow"
                readonly property string focusKey: "addProfile"
                Layout.fillWidth: true
                visible: Boolean(root.source && root.source.profiles)
                title: root.source ? SourceActions.addLabel(root.source) : ""
                valueText: "›"
                onClicked: {
                    root.focusControl(addProfileRow)
                    const context = root.source.kind === "server" ? Providers.beginSetup(root.moduleId,
                                                                                         root.source.people[0].accounts[0].id) :
                                                                    Providers.beginSetup(root.moduleId)
                    if (context)
                        root.shell.openProviderScreen(context)
                }
            }

            // Provider-only view: no source to show, so offer a new one.
            SettingRow {
                id: addAccountRow
                objectName: "addAccountRow"
                readonly property string focusKey: "addAccount"
                Layout.fillWidth: true
                Layout.topMargin: Metrics.scaled(14)
                visible: !root.source && Boolean(root.installedModule && root.installedModule.needsAccount)
                title: "Add an account"
                valueText: "›"
                onClicked: {
                    root.focusControl(addAccountRow)
                    const context = Providers.beginSetup(root.moduleId)
                    if (context)
                        root.shell.openProviderScreen(context)
                }
            }

            // 3. Settings.
            GroupHeader {
                objectName: "settingsGroup"
                Layout.fillWidth: true
                Layout.topMargin: Metrics.scaled(14)
                visible: Boolean(root.source)
                title: "Settings"
            }
            SettingRow {
                id: accountSettingsRow
                objectName: "accountSettingsRow"
                readonly property string focusKey: "accountSettings"
                Layout.fillWidth: true
                visible: Boolean(root.account && root.account.hasSettings)
                enabled: Boolean(root.account && root.account.running && !root.account.pending)
                title: "Account settings"
                description: enabled ? "" : "Open this account first"
                valueText: "›"
                onClicked: {
                    root.focusControl(accountSettingsRow)
                    root.openSettings()
                }
            }
            SettingRow {
                id: playbackRow
                objectName: "playbackRow"
                readonly property string focusKey: "playback"
                Layout.fillWidth: true
                visible: Boolean(root.account)
                title: "Playback settings"
                description: {
                    const overrides = Settings.serverOverrides
                    return root.account ? Settings.serverPlaybackSummary(root.account.id) || "Using your defaults" : ""
                }
                valueText: "›"
                onClicked: {
                    root.focusControl(playbackRow)
                    root.shell.pushRoute("settings", {
                                             "sourceId": root.account.id
                                         })
                }
            }
            ToggleRow {
                id: homeRow
                objectName: "showOnHomeRow"
                readonly property string focusKey: "home"
                Layout.fillWidth: true
                visible: Boolean(root.account && root.account.running)
                title: "Show on Home"
                checked: Boolean(root.account && root.account.enabled)
                onToggled: value => {
                    root.focusControl(homeRow)
                    for (const row of root.source.current.accounts)
                        Providers.setAccountEnabled(row.id, value)
                }
            }
            SettingRow {
                id: startupRow
                objectName: "startupRow"
                readonly property string focusKey: "startup"
                Layout.fillWidth: true
                visible: root.showStartup
                title: "When Spool starts"
                valueText: root.startupText
                onClicked: {
                    root.focusControl(startupRow)
                    root.startupMenuOpen = true
                }
            }

            // 4. The provider: version, updates, where it came from.
            ProviderUpdateSection {
                id: updateSection
                objectName: "updateSection"
                Layout.fillWidth: true
                Layout.topMargin: Metrics.scaled(14)
                moduleId: root.moduleId
                overlayParent: root
            }

            // 5. Remove, last and apart.
            GroupHeader {
                objectName: "removeGroup"
                Layout.fillWidth: true
                Layout.topMargin: Metrics.scaled(28)
                visible: removeProviderRow.visible || removePersonRepeater.count > 0
                title: "Remove"
            }
            Repeater {
                id: removePersonRepeater
                model: root.source ? root.source.people : []
                delegate: SettingRow {
                    id: removePersonRow
                    required property var modelData
                    objectName: "removePersonRow:" + modelData.key
                    readonly property string focusKey: "remove:" + modelData.key
                    Layout.fillWidth: true
                    enabled: modelData.state !== "removing" && modelData.state !== "opening"
                    title: "Remove " + SourceActions.personName(root.source, modelData) + " from this device…"
                    valueTextVisible: false
                    onClicked: {
                        root.focusControl(removePersonRow)
                        root.removingPerson = removePersonRow.modelData
                    }
                }
            }
            SettingRow {
                id: removeProviderRow
                objectName: "removeProviderRow"
                readonly property string focusKey: "removeProvider"
                Layout.fillWidth: true
                visible: Boolean(root.installedModule && root.installedModule.removable)
                enabled: !Store.busy[root.moduleId]
                title: "Remove " + root.providerName + " from Spool…"
                valueTextVisible: false
                onClicked: {
                    root.focusControl(removeProviderRow)
                    root.removingModule = true
                }
            }
        }
    }

    ListScrollBar {
        id: scrollBar
        width: visible ? implicitWidth : 0
        anchors.top: flick.top
        anchors.bottom: flick.bottom
        anchors.right: flick.right
        flickable: flick
    }

    Loader {
        id: startupMenu
        anchors.fill: parent
        z: 200
        active: root.startupMenuOpen && Boolean(root.source)
        sourceComponent: OptionPickerDialog {
            objectName: "startupMenu"
            readonly property var choices: root.startupOptions
            visible: true
            anchorItem: startupRow
            title: "When Spool starts"
            options: choices.map(choice => choice.label)
            currentIndex: Math.max(0, choices.findIndex(choice => choice.mode === (root.source.startupMode
                                                                                   || "always")))
            onSelected: index => {
                const choice = choices[index]
                root.startupMenuOpen = false
                Providers.setStartupChoice(choice.account, choice.mode)
                Qt.callLater(root.restoreFocus)
            }
            onDismissed: {
                root.startupMenuOpen = false
                Qt.callLater(root.restoreFocus)
            }
        }
    }

    Loader {
        id: confirmation
        anchors.fill: parent
        z: 200
        active: root.removingModule || root.removingPerson !== null
        sourceComponent: ConfirmationDialog {
            objectName: "removeConfirmation"
            readonly property int accountCount: root.moduleAccounts.length
            readonly property bool syncAccount: typeof SettingsSync !== "undefined" && root.removingPerson
                                                && root.removingPerson.accounts.some(account => account.id
                                                                                                === SettingsSync.accountId)
            title: "Remove from this device?"
            message: root.removingModule ? "Remove " + root.providerName + " from Spool on this device?" + (
                                               accountCount > 0 ? " This signs out " + (accountCount === 1
                                                                                        ? "1 account" : accountCount
                                                                                          + " accounts") + "." : "")
                                           + " Nothing is deleted from the server." : root.removingPerson ? "Remove "
                                                                                                            + SourceActions.personName(
                                                                                                                root.source,
                                                                                                                root.removingPerson)
                                                                                                            + " from Spool on this device? Nothing is deleted from the server."
                                                                                                            + (syncAccount
                                                                                                               ? " This is your settings sync account. Sync will pause until you choose another account." :
                                                                                                                 "") : ""
            confirmText: "Remove"
            destructive: true
            onAccepted: {
                if (root.removingModule) {
                    Store.uninstall(root.moduleId)
                } else {
                    for (const row of root.removingPerson.accounts)
                        Providers.removeAccount(row.id)
                }
                root.removingPerson = null
                root.removingModule = false
                Qt.callLater(root.restoreFocus)
            }
            onDismissed: {
                root.removingPerson = null
                root.removingModule = false
                Qt.callLater(root.restoreFocus)
            }
        }
    }
}
