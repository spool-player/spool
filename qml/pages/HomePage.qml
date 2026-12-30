pragma ComponentBehavior: Bound

import QtQuick
import QtQuick.Layouts
import "../theme"
import "../browse"
import "../primitives"
import "../shell/ItemActivation.js" as ItemActivation

FocusScope {
    id: root

    property var shell
    property var uiTransitionToken: 0
    readonly property bool directionRelease: rows.directionRelease
    readonly property bool downloadsOnly: Providers.offline || Sources.serversUnavailable
    readonly property bool pendingContent: {
        if (downloadsOnly)
            return false
        return !Providers.restored || Home.loading || (Providers.accounts || []).some(account => {
            return account.enabled && !account.removing && !account.needsSignIn && account.connectionState
                    === "starting"
        })
    }
    readonly property bool emptyOffline: Providers.offline && !hasHomeContent
    readonly property bool hasHomeContent: {
        if (downloadsOnly)
            return homeRows.sections.some(row => row.model && row.model.count > 0)
        return Home.libraries.count > 0 || Home.resumeItems.count > 0 || Home.nextUpItems.count > 0 || latestRows.some(
                    row => row.model && row.model.count > 0)
    }
    readonly property bool initialLoading: pendingContent && !hasHomeContent && !hasRetry
    readonly property var homeRows: buildSections()
    readonly property bool hasRetry: homeRows.retryAccounts.size > 0
    readonly property bool noLibraries: !downloadsOnly && Providers.hasAccounts && !pendingContent && !hasHomeContent
                                        && !hasHiddenLibraries && !hasRetry && !LiveTv.onNow.count
    readonly property string connectionWarning: downloadsOnly ? "" : (Providers.accounts || []).filter(account => {
        return account.enabled && (account.needsSignIn || (!pendingContent && account.connectionState === "failed" &&
                                                           !homeRows.retryAccounts.has(account.id)))
    }).map(account => {
        const problem = account.errorText || (account.needsSignIn ? qsTr("Sign in again to use this profile.") : qsTr(
                                                                        "Couldn’t reach this server."))
        return String(account.detail || account.providerName) + ": " + problem
    }).join("\n")
    // An all-hidden library row has management controls instead of cards.
    readonly property bool contentReady: downloadsOnly || initialLoading || rows.firstRowReady || !Providers.hasAccounts
                                         || (Home.libraries.count === 0 && !pendingContent)

    readonly property var latestRows: Home.latestLibraryRows
    readonly property var hiddenLibraryIds: new Set(Libraries.hiddenLibraryIds)
    readonly property bool hasHiddenLibraries: Home.libraries.hasHiddenLibraries
    readonly property var librarySection: {
        const multiple = Sources.multipleSources
        // Account names and badges can change without changing the library model.
        if (multiple)
            Providers.accounts
        return {
            "key": "libraries",
            "title": qsTr("Libraries"),
            "model": Home.libraries,
            "kind": "library",
            "moveItem": (from, to) => Home.libraries.moveLibrary(from, to),
            "contextMenu": (library, anchor, context) => root.shell ? root.shell.openLibraryMenu(library, anchor,
                                                                                                 context) : false,
            "reserveWhenEmpty": hasHiddenLibraries,
            "headerActionText": qsTr("Show hidden libraries"),
            "headerAction": hasHiddenLibraries ? (() => root.shell ? root.shell.openLibraryMenu(null, null, {
                                                                                                    "showHidden": true
                                                                                                }) : false) : null,
            "cardBadge": multiple ? (library => root.sourceBadge(library.libraryId, true)) : null
        }
    }
    readonly property var resumeSection: ({
                                              "key": "resumeItems",
                                              "title": qsTr("Continue watching"),
                                              "model": Home.resumeItems,
                                              "kind": "landscape",
                                              "reserveWhileLoading": true
                                          })
    readonly property var nextUpSection: ({
                                              "key": "nextUpItems",
                                              "title": qsTr("Next Up"),
                                              "model": Home.nextUpItems,
                                              "kind": "landscape",
                                              "reserveWhileLoading": latestRows.some(row => row.collectionType
                                                                                            === "tvshows")
                                          })

    // What is airing now across every account with Live TV.
    readonly property var onNowSection: ({
                                             "key": "onNow",
                                             "title": qsTr("On now"),
                                             "model": LiveTv.onNow,
                                             "kind": "landscape",
                                             "enabled": ProviderCapabilities.liveTv
                                         })

    focus: true

    // With one server every library is obviously its; with several, each
    // says whose it is: the provider's mark, the server, and where it is.
    function sourceBadge(scopedId, withDetail) {
        const origin = Sources.originOf(String(scopedId || ""))
        if (!origin || !origin.serverName)
            return null
        return {
            "iconUrl": origin.iconUrl,
            "text": origin.serverName,
            "detail": withDetail ? (origin.address || origin.providerName) : ""
        }
    }

    function buildSections() {
        const multiple = Sources.multipleSources
        const sections = downloadsOnly ? [] : [librarySection, resumeSection, nextUpSection, onNowSection]
        if (downloadsOnly && Home.resumeItems.count)
            sections.push(resumeSection)
        for (const row of latestRows) {
            if (downloadsOnly && !row.downloads)
                continue
            sections.push({
                              "key": "latestLibrary:" + String(row.libraryId),
                              "title": downloadsOnly ? qsTr("Downloads") : row && row.title ? row.title : qsTr(
                                                                                                  "Recently added"),
                              "model": row && row.model ? row.model : null,
                              "kind": row && row.kind ? row.kind : "poster",
                              "enabled": downloadsOnly || !hiddenLibraryIds.has(row.libraryId),
                              "reserveWhileLoading": true,
                              "headerBadge": !downloadsOnly && multiple ? root.sourceBadge(row.libraryId, false) : null,
                              "useSeriesPoster": true,
                              "preferEpisodeTitle": true,
                              // A Home-only library has no card in Libraries:
                              // its header and every card's menu open or hide it.
                              "headerAction": row.homeOnly ? (() => root.openLibrary(String(row.libraryId))) : null,
                              "headerActionText": qsTr("See all"),
                              "headerActionIcon": "chevron_right",
                              "itemContextActions": row.homeOnly ? root.homeOnlyRowActions(row) : null,
                              // The row's position is part of its identity for
                              // route restoration, so it rides in the context.
                              "contextSource": "latestLibrary:" + row.rowIndex
                          })
        }
        const retryAccounts = new Set()
        const failed = downloadsOnly ? {} : Home.failedRows
        const eligible = new Set((Providers.accounts || []).filter(a => a.enabled && !a.needsSignIn).map(a => a.id))
        sections.forEach((section, index) => {
            if (!failed[section.key] || section.enabled === false || section.model.count || section.reserveWhenEmpty)
                return
            const ids = failed[section.key].filter(id => eligible.has(id))
            if (!ids.length)
                return
            ids.forEach(id => retryAccounts.add(id))
            sections[index] = Object.assign({}, section, {
                                                reserveWhenEmpty: true,
                                                loading: true,
                                                headerActionText: qsTr("Could not load. Try again"),
                                                headerActionIcon: "refresh",
                                                headerAction: () => {
                                                    if (!Home.loading)
                                                        App.refreshHome()
                                                }
                                            })
        })
        return {
            sections,
            retryAccounts
        }
    }

    function homeOnlyRowActions(row) {
        const libraryId = String(row.libraryId)
        return [
                    {
                        "icon": "chevron_right",
                        "label": qsTr("See all"),
                        "run": () => root.openLibrary(libraryId)
                    },
                    {
                        "icon": "visibility_off",
                        "label": qsTr("Hide row"),
                        "run": () => Libraries.hideLibrary(libraryId)
                    }
                ]
    }

    readonly property bool holdsBack: rows.holdsBack

    function openLibrary(libraryId) {
        if (!App.openLibraryById(libraryId))
            return false
        if (shell)
            shell.replaceRoute("libraryGrid", {
                                   "libraryId": libraryId,
                                   "focusIndex": 0
                               })
        return true
    }

    // The two rows that are not simply "open this item": resuming plays
    // straight away, and a library is a place rather than a thing.
    function activateAt(section, index, item) {
        const key = String((section && section.key) || "")
        if (key === "resumeItems" || key === "onNow") {
            App.playFromModel(section.model, index)
            return
        }
        if (key === "libraries") {
            if (!ItemActivation.openLiveTvLibrary(item, LiveTv, Sources, shell))
                openLibrary(String(item.libraryId || ""))
            return
        }
        ItemActivation.open(item, {
                                "source": String((section && section.contextSource) || "nextup"),
                                "returnRoute": "home",
                                "browseRoute": "libraryGrid"
                            }, App, shell, section ? section.model : null, index)
    }

    readonly property Item headerAction: emptyOffline ? emptyState.actionButton : accountsButton.visible
                                                        ? accountsButton : allProvidersButton.visible
                                                          ? allProvidersButton : null

    function focusInitial() {
        if (initialLoading || !rows.focusPreferred("libraries")) {
            // A row arriving after the empty state takes focus when its loader finishes.
            if (downloadsOnly && hasHomeContent)
                InputKeys.focus(rows)
            else
                InputKeys.focus(headerAction || (initialLoading ? loading : null))
        }
    }

    // Controls above the rows remain reachable even while the first load is pending.
    function edgeUp() {
        if (headerAction)
            InputKeys.focus(headerAction)
        else if (root.shell)
            root.shell.focusNavBar()
    }

    // The update prompt sits below the last row.
    function edgeDown(repeat) {
        return repeat || Boolean(root.shell && root.shell.focusUpdatePrompt && root.shell.focusUpdatePrompt())
    }

    function routeKey(key, phase, repeat) {
        if (headerAction && headerAction.activeFocus || allProvidersButton.activeFocus) {
            // Show all sits above the warning's button; move between them first.
            const both = allProvidersButton.visible && accountsButton.visible
            if (phase === "press" && both && key === Qt.Key_Down && allProvidersButton.activeFocus) {
                InputKeys.focus(accountsButton)
                return true
            }
            if (phase === "press" && both && key === Qt.Key_Up && accountsButton.activeFocus) {
                InputKeys.focus(allProvidersButton)
                return true
            }
            if (phase === "press" && key === Qt.Key_Down)
                return (!initialLoading && rows.focusPreferred("libraries")) || edgeDown(repeat) || initialLoading
            if (phase === "press" && key === Qt.Key_Up) {
                if (root.shell)
                    root.shell.focusNavBar()
                return true
            }
            return InputKeys.isDirection(key) || InputKeys.isAccept(key)
        }
        if (initialLoading && InputKeys.isDirection(key)) {
            if (phase === "press") {
                if (key === Qt.Key_Up && root.shell)
                    root.shell.focusNavBar()
                else if (key === Qt.Key_Down && !edgeDown(repeat))
                    edgeUp()
            }
            return true
        }
        const empty = !hasRetry && !hasHomeContent && !hasHiddenLibraries && !LiveTv.onNow.count
        if (phase === "press" && InputKeys.isDirection(key) && (!rows.activeFocus || empty)) {
            if (key !== Qt.Key_Down || !empty || !edgeDown(repeat))
                edgeUp()
            return true
        }
        return rows.routeKey(key, phase, repeat)
    }

    function headerClicked() {
        if (Providers.offline)
            Providers.tryToConnect()
        else if (Sources.serversUnavailable)
            Sources.retryServers()
        else if (shell)
            shell.pushRoute("accounts")
    }

    function activate() {
        if (accountsButton.activeFocus || emptyState.actionButton.activeFocus) {
            headerClicked()
            return
        }
        if (allProvidersButton.activeFocus) {
            Home.showAllProviders()
            return
        }
        if (initialLoading)
            return
        if (!rows.activeFocus) {
            edgeUp()
            return
        }
        rows.activate()
    }

    function longPress() {
        return rows.activeFocus && rows.longPress()
    }

    function currentMediaItem() {
        return rows.activeFocus ? rows.currentItem() : ({})
    }
    Component.onCompleted: rows.reset()

    function repairFocus() {
        if (activeFocus && (!rows.activeFocus || !rows.repair()) && !(headerAction && headerAction.activeFocus))
            focusInitial()
    }
    onHeaderActionChanged: Qt.callLater(repairFocus)
    onHasHomeContentChanged: Qt.callLater(repairFocus)
    onDownloadsOnlyChanged: Qt.callLater(repairFocus)
    onInitialLoadingChanged: Qt.callLater(repairFocus)

    function refreshOnNow() {
        if (ProviderCapabilities.liveTv)
            LiveTv.refreshOnNow()
    }

    Connections {
        target: ProviderCapabilities
        function onChanged() {
            root.refreshOnNow()
        }
    }

    Connections {
        target: Home
        function onLoadingChanged() {
            if (!Home.loading)
                root.refreshOnNow()
        }
        function onLatestLibraryRowsChanged() {
            Qt.callLater(rows.repair)
        }
        function onProviderScopeChanged() {
            Qt.callLater(rows.repair)
        }
    }

    EmptyPlaceholder {
        id: emptyState
        visible: root.emptyOffline
        anchors.centerIn: parent
        width: Math.min(implicitWidth, parent.width - 2 * Metrics.pageMarginPx)
        title: qsTr("You are offline")
        detail: qsTr("Nothing is downloaded yet.")
        actionText: qsTr("Try to connect")
        onActionTriggered: root.headerClicked()
    }

    ColumnLayout {
        id: homeHeader
        visible: !root.emptyOffline
        anchors.top: parent.top
        anchors.left: parent.left
        anchors.right: parent.right
        anchors.margins: Metrics.pageMarginPx
        spacing: Metrics.scaled(8)

        RowLayout {
            Layout.fillWidth: true
            AppText {
                text: Providers.offline ? qsTr("You are offline") : qsTr("Home")
                Accessible.role: Accessible.Heading
                Accessible.name: text
                wrapMode: Text.WordWrap
                font.pixelSize: Metrics.titleSizePx
                Layout.fillWidth: true
            }
            RowLayout {
                visible: root.pendingContent && root.hasHomeContent
                spacing: Metrics.scaled(8)
                BusySpinner {
                    Layout.preferredWidth: Metrics.scaled(18)
                    Layout.preferredHeight: width
                    running: parent.visible
                    color: Theme.textMuted
                }
                SecondaryText {
                    text: qsTr("Loading more…")
                    color: Theme.textMuted
                    font.pixelSize: Metrics.metaSizePx
                }
            }
            ActionButton {
                id: allProvidersButton
                visible: !root.downloadsOnly && Home.providerScopeMessage.length > 0
                text: qsTr("See all")
                onClicked: Home.showAllProviders()
            }
        }
        SecondaryText {
            Layout.fillWidth: true
            visible: !root.downloadsOnly && Home.providerScopeMessage.length > 0
            text: Home.providerScopeMessage
            wrapMode: Text.WordWrap
            maximumLineCount: 4
            Accessible.role: Accessible.StaticText
            Accessible.name: text
        }
        GridLayout {
            id: notice
            columns: root.downloadsOnly && Metrics.sheetMenus ? 1 : 2
            Layout.fillWidth: true
            visible: root.downloadsOnly || root.connectionWarning.length > 0 || root.noLibraries
            columnSpacing: Metrics.gapPx
            rowSpacing: Metrics.scaled(12)
            SecondaryText {
                Layout.fillWidth: true
                Layout.maximumWidth: root.downloadsOnly && notice.columns === 2 ? implicitWidth : Infinity
                Accessible.role: Accessible.StaticText
                Accessible.name: text
                text: Providers.offline ? qsTr("Showing only what you have downloaded.") : Sources.serversUnavailable
                                          ? qsTr("None of your servers is answering. Here is what you have downloaded.") :
                                            root.connectionWarning || qsTr(
                                                "No libraries available. Check library access on your server or add a source in Accounts.")
                font.pixelSize: notice.columns === 1 ? Math.max(16, Metrics.bodySizePx) : Metrics.bodySizePx
                color: root.connectionWarning ? Theme.errorText : Theme.textSecondary
                wrapMode: Text.WordWrap
            }
            ActionButton {
                id: accountsButton
                Layout.fillWidth: notice.columns === 1
                Layout.alignment: Qt.AlignLeft
                text: Providers.offline ? qsTr("Try to connect") : Sources.serversUnavailable ? qsTr("Try again") : qsTr(
                                                                                                    "Accounts")
                onClicked: root.headerClicked()
            }
        }
    }

    Column {
        id: loading
        anchors.centerIn: parent
        visible: root.initialLoading
        spacing: Metrics.scaled(16)
        BusySpinner {
            anchors.horizontalCenter: parent.horizontalCenter
            width: Metrics.scaled(40)
            height: width
            running: root.initialLoading
            color: Theme.textMuted
        }
        SecondaryText {
            text: qsTr("Loading your libraries…")
            color: Theme.textMuted
            font.pixelSize: Metrics.bodySizePx
        }
    }

    RowStackView {
        id: rows

        visible: !root.initialLoading && !root.emptyOffline
        anchors.left: parent.left
        anchors.right: parent.right
        anchors.top: homeHeader.bottom
        anchors.bottom: parent.bottom
        anchors.leftMargin: Metrics.pageMarginPx
        anchors.rightMargin: Metrics.pageMarginPx
        anchors.topMargin: Metrics.scaled(8)
        shell: root.shell
        sections: root.homeRows.sections
        loading: !root.downloadsOnly && Home.loading
        reserveRows: loading && !Home.settled
        refreshable: true
        onRefreshRequested: App.refreshHome()
        contextReturnRoute: "home"
        measureFirstRow: !root.downloadsOnly
        focus: true

        onEdgeUp: root.edgeUp()
        onEdgeDown: root.edgeDown()
        onActivated: (section, index, item) => root.activateAt(section, index, item)
        onFirstRowReadyChanged: if (firstRowReady)
                                    InputLatency.mark(root.uiTransitionToken, "first_delegate")
    }
}
