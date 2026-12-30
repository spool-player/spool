pragma ComponentBehavior: Bound

import QtQuick
import QtQuick.Layouts
import "../theme"
import "../primitives"
import "SourceActions.js" as SourceActions

// Every connected source in one list: what is connected, who is watching, and
// whether anything needs the viewer. One card per source (a server and its
// people, or one account of an account-type provider) with one labelled action
// and a More menu; rare actions live on the source's own page.
//
// Opened at launch it asks who's watching for the sources that wait for a
// choice; opened after a sign-in it asks how that source should start.
FocusScope {
    id: root

    property var shell
    readonly property var routeArgs: shell ? shell.routeArgs : ({})
    // Opened at launch because a set asks who is watching.
    readonly property bool startupMode: Boolean(routeArgs.startup)
    // Opened after signing in, to ask how that set should start.
    readonly property string onboardingId: String(routeArgs.onboarding || "")

    property string pendingAccountId: ""
    property string notice: ""
    property var menuSource: null
    property var menuPerson: null
    property var removingSource: null
    property var removingPerson: null
    property bool onboardingAsked: false
    property string onboardingViewerId: ""
    // File admission waits even while a modal loader is still creating its item.
    readonly property bool modalVisible: menuLoader.active || removeConfirmation.active || onboardingDialog.active
    onOnboardingIdChanged: {
        onboardingViewerId = ""
        onboardingAsked = false
    }

    readonly property string updatePolicy: String(Settings.value("providers/updates") || "")
    readonly property bool compact: !Metrics.laneAtLeast(root.width, "regular")

    readonly property var sources: {
        const all = SourceActions.buildSources(Providers.accounts)
        if (!startupMode)
            return all
        // Sources waiting for a choice come first.
        return all.filter(source => source.waiting).concat(all.filter(source => !source.waiting))
    }

    function updateFor(source) {
        const entry = SourceActions.updateFor(Store.updates, source.moduleId)
        return SourceActions.updateNeedsViewer(entry, updatePolicy) ? entry : null
    }

    function sourceByKey(key) {
        return sources.find(source => source.key === key) || null
    }

    function person(key) {
        for (const source of sources) {
            const found = source.people.find(entry => entry.key === key)
            if (found)
                return found
        }
        return null
    }

    function personOf(accountId) {
        for (const source of sources) {
            for (const entry of source.people) {
                if (entry.accounts.some(account => account.id === accountId))
                    return entry
            }
        }
        return null
    }

    function errorOf(entry) {
        const failing = entry ? entry.accounts.find(account => String(account.errorText || "").length > 0) : null
        return failing ? String(failing.errorText) : ""
    }

    Connections {
        target: Providers
        function onAccountSelectionFinished(accountId, selected) {
            if (accountId !== root.pendingAccountId)
                return
            root.pendingAccountId = ""
            const entry = root.personOf(accountId)
            if (selected) {
                if (root.onboardingActive) {
                    if (root.onboardingViewerId.length > 0)
                        root.onboardingAsked = true
                    return
                }
                if (root.startupMode && Providers.startupChoicePending) {
                    root.notice = qsTr("Now choose who’s watching on the next server.")
                    return
                }
                root.shell.goHome()
                return
            }
            // A removed profile needs no explanation; a cancelled one does.
            if (entry && root.errorOf(entry).length === 0) {
                const source = root.sourceByKey(entry.set)
                const active = source ? source.people.find(person => person.state === "watching") : null
                root.notice = active ? qsTr("Nothing changed. %1 is still watching.").arg(active.label) : qsTr(
                                           "Nothing changed.")
            }
        }
    }

    function reconnect(entry) {
        const context = Providers.beginSetup(entry.moduleId, entry.accounts[0].id, "reconnect")
        if (context)
            shell.openProviderScreen(context)
    }

    function openPerson(entry) {
        if (!entry || pendingAccountId.length > 0)
            return
        notice = ""
        const state = entry.state
        if (state === "removing" || state === "opening")
            return
        if (onboardingActive)
            onboardingViewerId = entry.accounts[0].id
        if (state === "signIn") {
            reconnect(entry)
            return
        }
        if (state === "watching") {
            if (onboardingActive) {
                onboardingAsked = true
                return
            }
            shell.goHome()
            return
        }
        // Any of the person's servers will do: activation brings the rest along.
        const account = entry.accounts.find(row => row.connectionState === "failed" && !row.needsSignIn)
              || entry.accounts.find(row => !row.needsSignIn) || entry.accounts[0]
        pendingAccountId = account.id
        Providers.useAccount(account.id)
    }

    function cancelSource(source) {
        for (const account of source.accounts) {
            if (account.pending)
                Providers.cancelActivation(account.id)
        }
    }

    function cancelPending() {
        const entry = pendingAccountId.length > 0 ? personOf(pendingAccountId) : null
        for (const account of entry ? entry.accounts : [])
            Providers.cancelActivation(account.id)
        return Boolean(entry)
    }

    function openDetails(source) {
        // Back from the details page returns to this card.
        if (typeof Router !== "undefined" && Router.checkpoint)
            Router.checkpoint({
                                  rowKey: "card:" + source.key
                              })
        shell.pushRoute("providerDetails", {
                            moduleId: source.moduleId,
                            set: source.key
                        })
    }

    function openAccountSettings(source) {
        const account = SourceActions.settingsAccount(source)
        const context = account ? Providers.openSettings(account.id) : null
        if (context)
            shell.openProviderScreen(context)
        else
            notice = qsTr("This account’s settings aren’t available until it’s open.")
    }

    function addTo(source) {
        const context = source.kind === "server" ? Providers.beginSetup(source.moduleId, source.people[0].accounts[0].id) : Providers.beginSetup(
                                                       source.moduleId)
        if (context)
            shell.openProviderScreen(context)
    }

    function runIssue(source, issue) {
        const account = SourceActions.settingsAccount(source)
        if (!account)
            return
        if (issue.action === "settings")
            openAccountSettings(source)
        else if (issue.action === "signIn")
            reconnect(source.current || source.people[0])
        else if (issue.action === "retry")
            Providers.retryAccount(account.id)
    }

    function runPrimary(source) {
        if (!source)
            return
        notice = ""
        const primary = SourceActions.primaryAction(source, updateFor(source))
        switch (primary.action) {
        case "cancel":
            cancelSource(source)
            break
        case "signIn":
            reconnect(source.current)
            break
        case "retry":
            Providers.retryAccount(SourceActions.settingsAccount(source).id)
            break
        case "issue":
            runIssue(source, primary.issue)
            break
        case "update":
            Store.update(source.moduleId)
            break
        case "watch":
            openPerson(primary.person)
            break
        default:
            openDetails(source)
        }
    }

    function runMore(source, action) {
        const account = SourceActions.settingsAccount(source)
        const people = source.current ? source.current.accounts : []
        if (action === "manage")
            openDetails(source)
        else if (action === "reconnect")
            reconnect(source.current)
        else if (action === "settings")
            openAccountSettings(source)
        else if (action === "playback")
            shell.pushRoute("settings", {
                                "sourceId": account.id
                            })
        else if (action === "hide" || action === "show")
            people.forEach(row => Providers.setAccountEnabled(row.id, action === "show"))
        else if (action === "add")
            addTo(source)
        else if (action === "remove")
            removingSource = source
    }

    function runPersonAction(entry, action) {
        if (action === "signIn" || action === "reconnect")
            reconnect(entry)
        else if (action === "remove")
            removingPerson = entry
    }

    // Focus moves between real items, row by row: each card and its More
    // button, then its strip of people, and the page ends with Add an account.
    function cards() {
        const result = []
        for (let i = 0; i < sourceRepeater.count; ++i) {
            const card = sourceRepeater.itemAt(i)
            if (card)
                result.push(card)
        }
        return result
    }

    function focusRows() {
        const rows = []
        for (let i = 0; i < waitingRepeater.count; ++i) {
            const button = waitingRepeater.itemAt(i)
            if (button)
                rows.push([button])
        }
        for (const card of cards())
            rows.push(...card.stopRows())
        rows.push([addAccountButton])
        return rows
    }

    function cardOf(item) {
        return cards().find(card => card.stopRows().some(row => row.indexOf(item) >= 0)) || null
    }

    function focusPosition() {
        const rows = focusRows()
        for (let r = 0; r < rows.length; ++r) {
            const c = rows[r].findIndex(item => item.activeFocus)
            if (c >= 0)
                return {
                    rows: rows,
                    row: r,
                    column: c
                }
        }
        return {
            rows: rows,
            row: -1,
            column: 0
        }
    }

    function focusedStop() {
        const position = focusPosition()
        return position.row >= 0 ? position.rows[position.row][position.column] : null
    }

    function visibleCandidate(items) {
        return InputKeys.topLeftVisibleCandidate({
                                                     count: items.length,
                                                     width: flick.width,
                                                     height: flick.height,
                                                     itemAtIndex: index => items[index],
                                                     mapToItem: (item, x, y, width, height) => flick.mapToItem(item, x,
                                                                                                               y, width, height)
                                                 }, flick)
    }

    function usableStop(item) {
        if (!item || !item.visible || !item.enabled)
            return false
        const candidate = visibleCandidate([item])
        return candidate && (candidate.fullyVisible || candidate.visibleFraction
                             >= InputKeys.focusRecoveryVisibleThreshold)
    }

    function recoverVisibleFocus() {
        const items = focusRows().flat().filter(item => item.visible && item.enabled)
        const candidate = visibleCandidate(items)
        if (!candidate)
            return false
        const item = items[candidate.index]
        item.forceActiveFocus()
        lastFocus = item.focusKey
        return true
    }

    function focusStop(item) {
        if (!item)
            return
        item.forceActiveFocus()
        lastFocus = item.focusKey
        // A card's strip of people scrolls into view with the card.
        const card = cardOf(item)
        const top = item.mapToItem(flick.contentItem, 0, 0).y
        const bottom = card && item.focusKey.startsWith("card:") ? card.mapToItem(flick.contentItem, 0, card.height).y :
                                                                   top + item.height
        const margin = Metrics.scaled(24)
        if (top - margin < flick.contentY)
            flick.contentY = Math.max(0, top - margin)
        else if (bottom + margin > flick.contentY + flick.height)
            flick.contentY = Math.max(0, Math.min(Math.max(0, flick.contentHeight - flick.height), Math.min(top - margin,
                                                                                                            bottom + margin
                                                                                                            - flick.height)))
    }

    function stopFor(key) {
        for (const row of focusRows()) {
            const found = row.find(item => item.focusKey === key)
            if (found)
                return found
        }
        return null
    }

    function tileFor(personKey) {
        return stopFor("person:" + personKey)
    }

    // Account updates rebuild the cards; keep the remote on what it was on.
    property string lastFocus: String(routeArgs.rowKey || "")
    onSourcesChanged: Qt.callLater(restoreFocus)
    function restoreFocus() {
        if (!root.activeFocus || modalVisible || focusPosition().row >= 0)
            return
        const target = stopFor(lastFocus)
        if (target && target.visible)
            focusStop(target)
        else
            focusInitial()
    }

    function needsAttention(source) {
        return source.state === "signIn" || source.state === "failed" || source.issues.some(issue => issue.severity !== "info")
                || Boolean(updateFor(source))
    }

    function focusInitial() {
        let target = null
        if (onboardingId.length > 0) {
            const entry = personOf(onboardingViewerId || onboardingId)
            target = entry ? (tileFor(entry.key) || stopFor("card:" + entry.set)) : null
        }
        if (!target && startupMode) {
            const waiting = sources.find(source => source.waiting)
            if (waiting) {
                const person = waiting.people.find(entry => entry.state === "choose") || waiting.people[0]
                target = tileFor(person.key) || stopFor("card:" + waiting.key)
            }
        }
        if (!target && lastFocus.length > 0)
            target = stopFor(lastFocus)
        if (!target) {
            const attention = sources.find(source => needsAttention(source))
            target = stopFor("card:" + (attention || sources[0] || {}).key)
        }
        focusStop(target || addAccountButton)
    }

    function routeKey(key, phase, repeat) {
        // Back belongs to back(): the router claims it on press, so a dialog
        // waiting for the release would never hear it.
        if (InputKeys.isBack(key, false, false))
            return false
        if (onboardingDialog.item)
            return onboardingDialog.item.routeKey(key, phase, repeat)
        if (removeConfirmation.item)
            return removeConfirmation.item.routeKey(key, phase, repeat)
        if (menuLoader.item)
            return menuLoader.item.routeKey(key, phase, repeat)
        if (phase !== "press")
            return InputKeys.isDirection(key)
        if (key === Qt.Key_Menu || key === Qt.Key_M)
            return longPress()
        if (!InputKeys.isDirection(key))
            return false
        const position = focusPosition()
        if (position.row < 0 || !usableStop(position.rows[position.row][position.column])) {
            recoverVisibleFocus()
            return true
        }
        const rows = position.rows
        if (key === Qt.Key_Left || key === Qt.Key_Right) {
            const row = rows[position.row]
            const next = position.column + (key === Qt.Key_Left ? -1 : 1)
            if (next >= 0 && next < row.length)
                focusStop(row[next])
            return true
        }
        let nextRow = position.row + (key === Qt.Key_Up ? -1 : 1)
        while (nextRow >= 0 && nextRow < rows.length && !rows[nextRow].some(item => item.visible && item.enabled))
            nextRow += key === Qt.Key_Up ? -1 : 1
        if (nextRow < 0) {
            if (shell && !startupMode && !Providers.startupChoicePending)
                shell.focusNavBar()
            return true
        }
        if (nextRow < rows.length)
            focusStop(rows[nextRow][Math.min(position.column, rows[nextRow].length - 1)])
        return true
    }

    function activate() {
        if (onboardingDialog.item)
            return onboardingDialog.item.activate()
        if (removeConfirmation.item)
            return removeConfirmation.item.activate()
        if (menuLoader.item)
            return menuLoader.item.activate()
        const item = focusedStop()
        if (!usableStop(item))
            return recoverVisibleFocus()
        if (item.personKey !== undefined)
            openPerson(person(item.personKey))
        else if (item.focusKey.startsWith("card:"))
            runPrimary(cardOf(item).source)
        else
            item.clicked()
    }

    // Menu, or a long OK press: the focused card's More menu, or the focused
    // person's menu.
    function longPress() {
        if (modalVisible)
            return false
        const item = focusedStop()
        if (!usableStop(item))
            return recoverVisibleFocus()
        if (item.personKey !== undefined) {
            openPersonMenu(person(item.personKey), item)
            return true
        }
        const card = cardOf(item)
        if (!card)
            return false
        openMore(card.source, card.stopRows()[0][1])
        return true
    }

    function back() {
        if (onboardingDialog.item)
            return onboardingDialog.item.back()
        if (removeConfirmation.item)
            return removeConfirmation.item.back()
        if (menuLoader.item) {
            menuLoader.item.dismissed()
            return true
        }
        if (cancelPending())
            return true
        if (startupMode && Providers.startupChoicePending) {
            notice = qsTr("Choose a profile before opening Home.")
            focusInitial()
            return true
        }
        if (startupMode || onboardingId.length > 0) {
            if (onboardingId.length > 0)
                Providers.finishOnboarding(onboardingId)
            shell.goHome()
            return true
        }
        return false
    }

    property Item menuAnchor: null
    readonly property var menuActions: menuPerson ? SourceActions.personActions(menuPerson) : menuSource
                                                    ? SourceActions.moreActions(menuSource) : []

    function openMore(source, anchor) {
        menuPerson = null
        menuSource = source
        menuAnchor = anchor
        menuLoader.active = true
    }

    function openPersonMenu(entry, anchor) {
        if (!entry)
            return
        menuSource = null
        menuPerson = entry
        menuAnchor = anchor
        menuLoader.active = true
    }

    function closeMenu(focusTarget) {
        menuLoader.active = false
        menuPerson = null
        menuSource = null
        if (focusTarget && focusTarget.visible)
            focusStop(focusTarget)
        if (focusPosition().row < 0)
            focusInitial()
    }

    readonly property var admittedPerson: onboardingId.length > 0 ? personOf(onboardingId) : null
    readonly property bool onboardingActive: Boolean(admittedPerson && admittedPerson.accounts.some(account
                                                                                                    => account.onboarding))
    readonly property var onboardingPerson: personOf(onboardingViewerId || onboardingId)
    readonly property bool onboardingReady: Boolean(onboardingPerson && onboardingPerson.state === "watching")
    readonly property bool onboardingPending: Boolean(admittedPerson && admittedPerson.state === "opening")
    onOnboardingPendingChanged: {
        if (onboardingPending && pendingAccountId.length === 0)
            pendingAccountId = admittedPerson.accounts.find(account => account.pending).id
    }

    onOnboardingReadyChanged: if (onboardingReady)
                                  Qt.callLater(focusInitial)
    Component.onCompleted: {
        Qt.callLater(focusInitial)
    }

    function answerOnboarding(mode) {
        const account = onboardingPerson ? onboardingPerson.accounts.find(row => row.running && row.enabled) : null
        if (mode.length > 0 && (!account || !Providers.setStartupChoice(account.id, mode))) {
            onboardingAsked = false
            notice = qsTr("Choose an available profile before setting its startup preference.")
            return
        }
        Providers.finishOnboarding(onboardingId)
        shell.goHome()
    }

    Rectangle {
        anchors.fill: parent
        color: Theme.bg
    }

    Flickable {
        id: flick
        objectName: "accountsList"
        anchors.fill: parent
        contentWidth: width
        contentHeight: content.implicitHeight + Metrics.pageMarginPx * 2
        boundsBehavior: Flickable.StopAtBounds
        flickDeceleration: Metrics.flickDecelerationPx
        maximumFlickVelocity: Metrics.maximumFlickVelocityPx
        clip: true

        ColumnLayout {
            id: content
            width: Math.max(0, Math.min(flick.width - Metrics.pageMarginPx * 2 - scrollBar.width, Metrics.scaled(Metrics.laneAtLeast(
                                                                                                                     root.width,
                                                                                                                     "wide") ? 1080 :
                                                                                                                               900)))
            x: (flick.width - width) / 2
            y: Metrics.pageMarginPx
            spacing: Metrics.scaled(root.compact ? 14 : 18)

            AppText {
                objectName: "accountsTitle"
                Layout.fillWidth: true
                Layout.topMargin: Metrics.scaled(8)
                text: root.onboardingId.length > 0 ? qsTr("Signing in…") : root.startupMode ? qsTr("Who’s watching?") :
                                                                                              qsTr("Accounts")
                font.pixelSize: Metrics.titleSizePx
                font.weight: Font.DemiBold
                horizontalAlignment: Text.AlignHCenter
                Accessible.role: Accessible.Heading
                Accessible.name: text
            }

            AppText {
                Layout.fillWidth: true
                visible: text.length > 0
                text: root.onboardingId.length > 0 ? qsTr("Your library opens as soon as the server answers.") :
                                                     root.startupMode ? qsTr(
                                                                            "Choose a profile for each server that asks. Other servers are already open.") :
                                                                        ""
                horizontalAlignment: Text.AlignHCenter
                wrapMode: Text.WordWrap
                color: Theme.textSecondary
            }

            AppText {
                objectName: "keptAccountsNotice"
                Layout.fillWidth: true
                visible: text.length > 0 && !root.onboardingId.length
                text: Providers.keptAccountsNotice || ""
                wrapMode: Text.WordWrap
                horizontalAlignment: Text.AlignHCenter
                color: Theme.textSecondary
            }

            Repeater {
                id: waitingRepeater
                model: root.onboardingId.length ? [] : Providers.waitingAccounts
                delegate: ActionButton {
                    required property var modelData
                    readonly property string focusKey: "person:" + modelData.id
                    objectName: "removeWaiting:" + modelData.id
                    Layout.alignment: Qt.AlignHCenter
                    Layout.maximumWidth: content.width
                    kind: "secondary"
                    text: qsTr("Remove %1…").arg(modelData.label)
                    onActiveFocusChanged: if (activeFocus)
                                              root.lastFocus = focusKey
                    onClicked: root.removingPerson = {
                                   key: modelData.id,
                                   label: modelData.label,
                                   accounts: [modelData]
                               }
                }
            }

            AppText {
                id: status
                objectName: "accountsNotice"
                Layout.fillWidth: true
                visible: text.length > 0
                text: root.notice
                wrapMode: Text.WordWrap
                horizontalAlignment: Text.AlignHCenter
                color: Theme.textSecondary
                Accessible.role: Accessible.AlertMessage
                Accessible.name: text
            }

            Repeater {
                id: sourceRepeater
                model: root.sources

                delegate: SourceCard {
                    id: card
                    required property var modelData
                    source: modelData
                    Layout.fillWidth: true
                    compact: root.compact
                    startup: root.startupMode
                    update: root.updateFor(modelData)
                    onStopFocused: item => root.lastFocus = item.focusKey
                    onPrimaryRequested: root.runPrimary(card.source)
                    onMoreRequested: anchor => root.openMore(card.source, anchor)
                    onPersonRequested: entry => root.openPerson(entry)
                    onPersonMenuRequested: (entry, tile) => root.openPersonMenu(entry, tile)
                    onAddRequested: root.addTo(card.source)
                }
            }

            ActionButton {
                id: addAccountButton
                objectName: "addAccountButton"
                readonly property string focusKey: "addAccount"
                onActiveFocusChanged: if (activeFocus)
                                          root.lastFocus = focusKey
                Layout.alignment: Qt.AlignHCenter
                Layout.topMargin: Metrics.scaled(6)
                kind: "secondary"
                iconName: "add"
                text: qsTr("Add an account")
                onClicked: root.shell.pushRoute("addProvider")
            }
        }

        TouchScroll {
            view: flick
        }
    }

    ListScrollBar {
        id: scrollBar
        objectName: "accountsScrollBar"
        width: visible ? implicitWidth : 0
        anchors.top: flick.top
        anchors.bottom: flick.bottom
        anchors.right: flick.right
        flickable: flick
    }

    Loader {
        id: menuLoader
        anchors.fill: parent
        active: false
        z: 200
        sourceComponent: OptionPickerDialog {
            objectName: "accountsMenu"
            readonly property var actions: root.menuActions
            visible: true
            anchorItem: root.menuAnchor
            title: root.menuPerson ? root.menuPerson.label : root.menuSource ? root.menuSource.title : ""
            options: actions.map(action => action.label)
            currentIndex: 0
            onSelected: index => {
                const action = actions[index]
                const anchor = root.menuAnchor
                const entry = root.menuPerson
                const source = root.menuSource
                root.closeMenu(anchor)
                if (entry)
                    root.runPersonAction(entry, action.value)
                else if (source)
                    root.runMore(source, action.value)
            }
            onDismissed: root.closeMenu(root.menuAnchor)
        }
    }

    Loader {
        id: onboardingDialog
        anchors.fill: parent
        active: root.onboardingActive && root.onboardingReady && root.onboardingAsked

        z: 210
        sourceComponent: ConfirmationDialog {
            readonly property var source: root.sourceByKey(root.onboardingPerson.set)
            title: qsTr("When Spool starts")
            message: source && source.title !== root.onboardingPerson.label ? qsTr(
                                                                                  "Use %1 on %2 every time, or choose a profile at startup? You can change this here later.").arg(
                                                                                  root.onboardingPerson.label).arg(
                                                                                  source.title) : qsTr(
                                                                                  "Use %1 every time, or choose a profile at startup? You can change this here later.").arg(
                                                                                  root.onboardingPerson.label)
            cancelText: qsTr("Not now")
            alternativeText: qsTr("Choose a profile at startup")
            confirmText: qsTr("Always use %1").arg(root.onboardingPerson.label)
            focusConfirm: true
            onAccepted: root.answerOnboarding("always")
            onAlternativeChosen: root.answerOnboarding("ask")
            onDismissed: root.answerOnboarding("")
        }
    }

    Loader {
        id: removeConfirmation
        anchors.fill: parent
        active: Boolean(root.removingSource || root.removingPerson)
        z: 210
        sourceComponent: ConfirmationDialog {
            objectName: "removeConfirmation"
            readonly property var rows: root.removingSource ? root.removingSource.accounts : root.removingPerson
                                                              ? root.removingPerson.accounts : []
            readonly property bool syncAccount: typeof SettingsSync !== "undefined" && rows.some(account => account.id
                                                                                                            === SettingsSync.accountId)
            title: qsTr("Remove from this device?")
            message: {
                const base = root.removingSource ? SourceActions.removeSourceMessage(root.removingSource) :
                                                   root.removingPerson ? SourceActions.removePersonMessage(
                                                                             root.sourceByKey(root.removingPerson.set),
                                                                             root.removingPerson) : ""
                return syncAccount ? qsTr(
                                         "%1 This is your settings sync account. Sync will pause until you choose another account.").arg(
                                         base) : base
            }
            confirmText: qsTr("Remove")
            destructive: true
            onAccepted: {
                for (const account of rows)
                    Providers.removeAccount(account.id)
                root.removingSource = null
                root.removingPerson = null
                Qt.callLater(root.focusInitial)
            }
            onDismissed: {
                const key = root.removingSource ? "card:" + root.removingSource.key : "person:"
                                                  + root.removingPerson.key

                root.removingSource = null
                root.removingPerson = null
                root.focusStop(root.stopFor(key))
            }
        }
    }
}
