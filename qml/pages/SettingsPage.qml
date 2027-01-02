pragma ComponentBehavior: Bound

import QtQuick
import Spool
import "../theme"
import "../primitives"
import "SettingsNavigation.js" as SettingsNavigation

FocusScope {
    id: root

    property string sourceId: ""
    readonly property bool serverSettings: sourceId.length > 0
    property var shell
    property var uiTransitionToken: 0
    property int currentIndex: -1
    property string selectedRowKey: ""
    property var rowsByKey: ({})
    property var allSettingsRows: []
    property var expandedGroups: ({})
    property bool reconcilingSettingsRows: false
    property int rowFocusRevision: 0
    readonly property bool directionRelease: true
    property var recoveryGesture: ({
                                       "key": 0
                                   })
    property string pageMode: "index"
    property string categoryId: ""
    readonly property bool twoPanes: !serverSettings && Metrics.laneAtLeast(width, "regular")
    readonly property real groupSpace: twoPanes ? groups.width + Metrics.scaled(24) : 0
    onTwoPanesChanged: {
        if (!rowsBuilt || serverSettings)
            return
        if (twoPanes && pageMode === "index") {
            showInitialGroup()
            if (!searchField.activeFocus)
                groups.focus = true
        } else if (!twoPanes && groups.focus) {
            settingsList.focus = true
        }
    }
    readonly property int groupIndex: Math.max(0, SettingsNavigation.categories.findIndex(c => c.id === categoryId))
    onGroupIndexChanged: if (twoPanes)
                             groups.currentIndex = groupIndex

    function showInitialGroup() {
        const selected = rowsByKey[selectedRowKey]
        categoryId = selected?.categoryId || SettingsNavigation.categories[0].id
        pageMode = "category"
        refreshSettingsFilter(true)
    }

    function chooseGroup(index) {
        const id = SettingsNavigation.categories[index].id
        if (searchField.editing)
            Qt.inputMethod.hide()
        priorSearchLocation = null
        searchResultLocation = null
        searchQuery = ""
        if (pageMode !== "category" || categoryId !== id)
            openCategory(id, "", false)
        groups.currentIndex = index
        groups.forceActiveFocus()
        groups.positionViewAtIndex(index, ListView.Contain)
    }

    property string searchQuery: ""
    property var priorSearchLocation: null
    property var searchResultLocation: null
    property var categoryLocations: ({})
    property string revealedRowKey: ""
    readonly property string pageTitle: {
        if (serverSettings)
            return qsTr("Playback settings")
        if (pageMode === "search")
            return qsTr("Search settings")
        return pageMode === "category" ? SettingsNavigation.categoryTitle(categoryId) : qsTr("Settings")
    }
    readonly property bool modalVisible: certificateManagerVisible || choiceDialogVisible || diagnosticsExportVisible
                                         || mpvFolderDialogVisible || homeProvidersVisible
    property bool homeProvidersVisible: false
    property Item homeProvidersAnchor: null
    property bool mpvFolderDialogVisible: false
    onModalVisibleChanged: if (!modalVisible && rowsBuilt)
                               Qt.callLater(function () {
                                   refreshSettingsFilter(false)
                               })

    function configureServer(id) {
        finishRowEdit()
        const changed = sourceId !== id
        sourceId = id
        if (changed) {
            ++rowFocusRevision
            pageMode = id.length ? "category" : "index"
            categoryId = id.length ? "streaming" : ""
            searchQuery = ""
            priorSearchLocation = null
            searchResultLocation = null
            expandedGroups = ({})
            buildSettingsRowsSource()
        }
        openTarget()
    }

    // The group or setting the way here names. It can come while the page is
    // already open, which the page host does not notice.
    function openTarget() {
        const args = Router.args
        if (serverSettings || Router.route !== "settings" || !(args.categoryId || args.rowKey))
            return
        ensureRowsBuilt()
        const row = rowsByKey[args.rowKey]
        const id = row?.categoryId || args.categoryId
        if (SettingsNavigation.categories.some(c => c.id === id)) {
            priorSearchLocation = null
            searchResultLocation = null
            searchQuery = ""
            openCategory(id, row ? row.key : "", !twoPanes || Boolean(row))
            if (twoPanes && !row)
                groups.focus = true
        }
        // Back from a page opened here returns to where the viewer was by then.
        Router.checkpoint({
                              "categoryId": "",
                              "rowKey": ""
                          })
    }
    Connections {
        target: Router
        function onRouteChanged() {
            Qt.callLater(root.openTarget)
        }
    }

    function inputCompositionActive() {
        const focused = root.Window.window ? root.Window.window.activeFocusItem : null
        return Boolean(focused && focused.inputMethodComposing)
    }

    function location() {
        return {
            "mode": pageMode,
            "categoryId": categoryId,
            "rowKey": selectedRowKey,
            "scrollOffset": settingsList.contentY - settingsList.originY,
            "query": searchQuery,
            "expanded": expandedGroups,
            "revealedRowKey": revealedRowKey
        }
    }

    function restoreLocation(saved, takeFocus) {
        if (!saved)
            return
        finishRowEdit()
        navigationMode = "row"
        if (twoPanes && saved.mode === "index") {
            searchQuery = ""
            selectedRowKey = saved.rowKey
            showInitialGroup()
            return
        }
        pageMode = saved.mode
        categoryId = saved.categoryId
        searchQuery = saved.query
        expandedGroups = saved.expanded
        revealedRowKey = saved.revealedRowKey
        reconcileSettingsRows(rebuildVisibleRows(), saved.rowKey, takeFocus !== false)
        // Incremental reconciliation can move ListView's content origin while
        // retaining the result delegate. Raw contentY belongs to the old model.
        settingsList.contentY = settingsList.originY + saved.scrollOffset
    }

    function openSearch() {
        if (modalVisible || editingKey.length || inputCompositionActive())
            return false
        ++rowFocusRevision
        searchField.focusField()
        return true
    }

    // The field is always on screen; what it holds decides the mode. The
    // first character leaves the page it was typed over for results, and
    // emptying it puts that page back without taking the caret away.
    function setSearchQuery(text) {
        if (!text.length) {
            if (pageMode !== "search")
                return
            const saved = priorSearchLocation
            priorSearchLocation = null
            searchResultLocation = null
            restoreLocation(saved, false)
            return
        }
        if (pageMode !== "search") {
            finishRowEdit()
            navigationMode = "row"
            priorSearchLocation = location()
            pageMode = "search"
        }
        searchResultLocation = null
        searchQuery = text
        refreshSettingsFilter(true)
    }

    function openCategory(id, rowKey, takeFocus = true) {
        finishRowEdit()
        navigationMode = "row"
        if (pageMode === "category")
            categoryLocations[categoryId] = location()
        if (!rowKey && categoryLocations[id]) {
            restoreLocation(categoryLocations[id], takeFocus)
            return
        }
        categoryId = id
        pageMode = "category"
        revealedRowKey = rowKey || ""
        const row = rowsByKey[rowKey]
        if (row && SettingsNavigation.detailLevel(row) > 0) {
            const next = Object.assign({}, expandedGroups)
            next[id] = true
            expandedGroups = next
        }
        const nextRows = rebuildVisibleRows()
        reconcileSettingsRows(nextRows, rowKey || (nextRows.length ? nextRows[0].rowKey : ""), takeFocus)
        if (rowKey) {
            const index = SettingsNavigation.indexForRowKey(settingsRows, rowKey)
            // Put the preceding neighbour on screen before containing the target.
            if (index > 0)
                settingsList.positionViewAtIndex(index - 1, ListView.Beginning)
            if (index >= 0)
                settingsList.positionViewAtIndex(index, ListView.Contain)
        } else {
            settingsList.positionViewAtBeginning()
        }
    }

    function availabilityReason(row) {
        if (!SettingsNavigation.platformSupported(row, Platform))
            return qsTr("Available on %1").arg(SettingsNavigation.platformLabel(row.platform))
        if (row.key === "action/checkUpdates") {
            if (Providers.offline)
                return qsTr("Go online to check for updates.")
            if (Player.sessionActive)
                return qsTr("Stop playback to check for updates.")
        }
        if (row.requiresHdrPlayback && !Player.hdrPlayback)
            return qsTr("Available during HDR playback")
        if (row.destination === "player" && !Player.sessionActive)
            return qsTr("Available in the player during playback")
        if (row.dependsOnKey && String(settingsValue(rowsByKey[row.dependsOnKey] || {
                                                         "key": row.dependsOnKey
                                                     })) !== String(row.dependsOnValue)) {
            const prerequisite = rowsByKey[row.dependsOnKey]
            if (!prerequisite)
                return qsTr("This setting is unavailable.")
            const label = SettingsNavigation.dependencyLabel(prerequisite, row.dependsOnValue)
            if (!label)
                return qsTr("Change %1 to use this option.").arg(prerequisite.title)
            return qsTr("Set %1 to %2 to use this option.").arg(prerequisite.title).arg(label)
        }
        if (!rowAvailable(row))
            return row.categoryId === "downloads" ? qsTr(
                                                        "Available when downloads and folder selection are supported and enabled") :
                                                    qsTr("Not supported by the active providers")
        return ""
    }

    function openSearchResult(row) {
        searchResultLocation = location()
        openCategory(row.categoryId, row.key)
    }

    function unhandledKey(key, phase, repeat, modifiers) {
        const focused = root.Window.window ? root.Window.window.activeFocusItem : null
        if (Shortcuts.action(Shortcuts.InSettings, key, modifiers) !== Shortcuts.SearchSettings
                || InputKeys.isTextInputItem(focused) || modalVisible || editingKey.length || inputCompositionActive())
            return false
        return phase !== "press" || repeat || openSearch()
    }
    property bool choiceDialogVisible: false
    property var choiceDialogRow: null
    property Item choiceDialogAnchor: null
    readonly property var choiceDialog: choiceDialogLoader.item
    readonly property var mpvFolderDialog: mpvFolderDialogLoader.item
    // Rows are rebuilt whenever the settings tree changes -- a disclosure
    // opens, the advanced filter flips -- and readiness used to be unset on
    // every rebuild, then set again only by a row delegate being constructed.
    // On a warm revisit the delegates already existed, so nothing set it
    // again and the page never reported itself settled: the route host waited
    // out its timeout on every visit here. Derived from the view now, so a
    // rebuild cannot strand it. No rows is a settled answer; rows are settled
    // once the first one is laid out.
    readonly property bool contentReady: settingsRows.count === 0 || settingsReveal.firstDelegateReady
    property bool certificateManagerVisible: false
    property bool diagnosticsExportVisible: false
    property string diagnosticsExportPreview: ""
    property bool pendingCustomMpvMode: false
    property string navigationMode: "row"
    property string editingKey: ""
    property var editingInitialValue
    onEditingKeyChanged: if (!editingKey.length && rowsBuilt)
                             Qt.callLater(function () {
                                 refreshSettingsFilter(false)
                             })
    function beginRowEdit(row) {
        if (!row || editingKey === row.key)
            return
        finishRowEdit()
        editingKey = row.key
        editingInitialValue = Settings.values[row.key]
        if (!serverSettings)
            SettingsSync.beginEdit(row.key)
    }

    function finishRowEdit() {
        if (!editingKey.length)
            return
        const key = editingKey
        editingKey = ""
        if (!serverSettings)
            SettingsSync.endEdit(key, Settings.values[key] !== editingInitialValue)
    }

    ListModel {
        id: settingsRows
    }

    readonly property bool downloadsAvailable: Downloads.supported && (Downloads.enabled || Downloads.jobs.length > 0)
    onDownloadsAvailableChanged: refreshSettingsFilter(false)
    Connections {
        target: Downloads
        function onDrivesChanged() {
            root.refreshSettingsFilter(false)
        }
    }

    function rowAvailable(row) {
        if (row.resetKey)
            return Settings.hasServerOverride(row.resetKey, sourceId)
        if (row.key === "providers/updates" && !Store.storeAvailable)
            return false
        if (row.key === "action/connectionSpeed" && !ProviderCapabilities.speedTest)
            return false
        if (row.key === "downloads/enabled" && !Downloads.supported)
            return false
        if (row.key === "action/downloads")
            return downloadsAvailable
        if (row.key === "downloads/onMobileData")
            return Downloads.supported && Downloads.enabled && Platform.monitorsDataCost
        if (row.key === "action/downloadDestination")
            return Downloads.supported && Downloads.enabled && !Downloads.mobile && Downloads.canChooseFolder
        if (row.key === "action/mobileDownloadDestination")
            return Downloads.supported && Downloads.enabled && Downloads.mobile && Downloads.canChooseFolder
        return SettingsNavigation.rowAvailable(row, Platform, Player.hdrPlayback, function (key) {
            return settingsValue({
                                     "key": key,
                                     "defaultValue": ""
                                 })
        })
    }

    function disclosureKey(group) {
        return "action/toggleAdvanced/" + group
    }

    function groupExpanded(group) {
        return Boolean(expandedGroups[group])
    }

    function appendVisibleGroup(target, group, entries) {
        const essential = []
        const additional = []
        for (let index = 0; index < entries.length; ++index) {
            const entry = entries[index]
            const row = rowsByKey[entry.rowKey]
            if (!rowAvailable(row) && entry.rowKey !== revealedRowKey)
                continue
            if (entry.detailLevel === 0)
                essential.push(entry)
            else
                additional.push(entry)
        }
        if (essential.length === 0 && additional.length === 0)
            return
        let first = true
        for (let index = 0; index < essential.length; ++index) {
            const entry = essential[index]
            target.push({
                            "rowKey": entry.rowKey,
                            "showHeader": first,
                            "advanced": false,
                            "sourceIndex": entry.sourceIndex
                        })
            first = false
        }
        if (additional.length === 0)
            return
        const key = disclosureKey(group)
        target.push({
                        "rowKey": key,
                        "showHeader": first,
                        "advanced": false,
                        "sourceIndex": additional[0].sourceIndex - 1
                    })
        if (!groupExpanded(group))
            return
        for (let index = 0; index < additional.length; ++index)
            target.push({
                            "rowKey": additional[index].rowKey,
                            "advanced": true,
                            "showHeader": false,
                            "sourceIndex": additional[index].sourceIndex
                        })
    }

    function rebuildVisibleRows() {
        const visibleRows = []
        function descriptor(key, sourceIndex, header, advanced) {
            return {
                "rowKey": key,
                "sourceIndex": sourceIndex,
                "showHeader": Boolean(header),
                "advanced": Boolean(advanced)
            }
        }
        if (pageMode === "index") {
            visibleRows.push(descriptor("action/zoom", -1, false, false))
            for (let index = 0; index < SettingsNavigation.categories.length; ++index)
                visibleRows.push(descriptor("action/category/" + SettingsNavigation.categories[index].id, index, false,
                                            false))
            return visibleRows
        }
        const entries = []
        for (let index = 0; index < allSettingsRows.length; ++index) {
            const entry = allSettingsRows[index]
            const row = rowsByKey[entry.rowKey]
            if (row.resetKey && !rowAvailable(row))
                continue
            if (pageMode === "search") {
                if (SettingsNavigation.matchesSearch(row, searchQuery, rowOptions(row)))
                    visibleRows.push(descriptor(row.key, entry.sourceIndex, false, false))
            } else if (entry.group === categoryId && (!row.destination || row.destination === "category" || row.key
                                                      === revealedRowKey)) {
                entries.push(entry)
            }
        }
        if (pageMode === "category")
            appendVisibleGroup(visibleRows, categoryId, entries)
        return visibleRows
    }

    // Search includes panel/player destinations, but category browsing retains
    // their existing editor entry points rather than duplicating controls.
    function buildSettingsRowsSource() {
        const schema = Settings.settingsSchema
        const rowMap = {}
        const sourceRows = []
        rowMap["action/settingsSync"] = {
            "key": "action/settingsSync",
            "categoryId": "sources",
            "group": "Accounts",
            "groupLabel": qsTr("Accounts"),
            "title": qsTr("Settings sync"),
            "description": "",
            "type": "action",
            "destination": "category"
        }
        rowMap["action/zoom"] = {
            "key": "action/zoom",
            "title": qsTr("Interface scale (Zoom)"),
            "description": qsTr("Appearance · Change text and control size"),
            "type": "index"
        }
        for (let index = 0; index < SettingsNavigation.categories.length; ++index) {
            const category = SettingsNavigation.categories[index]
            const categoryTitle = SettingsNavigation.categoryTitle(category.id)
            rowMap["action/category/" + category.id] = {
                "key": "action/category/" + category.id,
                "title": categoryTitle,
                "categoryId": category.id,
                "description": "",
                "type": "index"
            }
            rowMap[disclosureKey(category.id)] = {
                "key": disclosureKey(category.id),
                "group": categoryTitle,
                "categoryId": category.id,
                "title": qsTr("Advanced"),
                "description": qsTr("More %1 settings").arg(categoryTitle.toLocaleLowerCase()),
                "type": "submenu"
            }
        }
        for (let index = 0; index < schema.length; ++index) {
            const original = schema[index]
            if (serverSettings && !original.perServer)
                continue
            const row = serverSettings ? Object.assign({}, original) : original
            if (serverSettings && row.type === "toggle") {
                row.type = "select"
                row.serverToggle = true
            }
            rowMap[row.key] = row
            sourceRows.push({
                                "rowKey": row.key,
                                "detailLevel": SettingsNavigation.detailLevel(row),
                                "group": row.categoryId,
                                "sourceIndex": index * 2
                            })
            if (serverSettings && row.type === "slider") {
                const resetKey = "action/useDefault/" + row.key
                rowMap[resetKey] = {
                    "key": resetKey,
                    "resetKey": row.key,
                    "title": qsTr("Use default"),
                    "description": row.title,
                    "categoryId": row.categoryId,
                    "group": row.group,
                    "groupLabel": row.groupLabel || row.group,
                    "level": row.level,
                    "type": "action"
                }
                sourceRows.push({
                                    "rowKey": resetKey,
                                    "detailLevel": SettingsNavigation.detailLevel(row),
                                    "group": row.categoryId,
                                    "sourceIndex": index * 2 + 1
                                })
            }
            if (row.key === "action/accounts")
                sourceRows.push({
                                    "rowKey": "action/settingsSync",
                                    "detailLevel": 0,
                                    "group": "sources",
                                    "sourceIndex": index * 2 + 1
                                })
        }
        rowsByKey = rowMap
        allSettingsRows = sourceRows
        if (twoPanes && pageMode === "index") {
            showInitialGroup()
            groups.focus = true
        } else {
            refreshSettingsFilter(true)
        }
    }

    function reconcileSettingsRows(nextRows, targetKey, takeFocus) {
        const previousY = settingsList.contentY
        const selectionRetained = selectedRowKey === targetKey
        settingsList.autoPositionCurrentItem = false
        reconcilingSettingsRows = true
        SettingsNavigation.reconcileRows(settingsRows, nextRows)
        const target = SettingsNavigation.indexForRowKey(settingsRows, targetKey)
        if (selectedRowKey !== targetKey) {
            finishRowEdit()
            navigationMode = "row"
        }
        currentIndex = target
        selectedRowKey = target >= 0 ? targetKey : ""
        settingsList.currentIndex = target
        settingsList.forceLayout()
        reconcilingSettingsRows = false
        settingsList.autoPositionCurrentItem = true
        if (takeFocus === false && selectionRetained)
            settingsList.contentY = previousY
        else if (target >= 0)
            settingsList.positionViewAtIndex(target, ListView.Contain)
        if (takeFocus !== false)
            InputKeys.focus(settingsList)
        return target
    }

    function refreshSettingsFilter(resetSelection) {
        if (!resetSelection && (modalVisible || editingKey.length))
            return
        const selectedDescriptorIndex = SettingsNavigation.indexForRowKey(settingsRows, selectedRowKey)
        const selectedDescriptor = selectedDescriptorIndex >= 0 ? settingsRows.get(selectedDescriptorIndex) : null
        const selectedSourceIndex = selectedDescriptor ? Number(selectedDescriptor.sourceIndex) : 0
        const selectedRow = rowsByKey[selectedRowKey]
        const nextRows = rebuildVisibleRows()
        let targetKey = resetSelection ? "" : selectedRowKey
        if (SettingsNavigation.indexForRowKey(nextRows, targetKey) < 0 && !resetSelection && selectedRow) {
            const groupDisclosure = disclosureKey(selectedRow.categoryId)
            if (SettingsNavigation.indexForRowKey(nextRows, groupDisclosure) >= 0)
                targetKey = groupDisclosure
        }
        if (SettingsNavigation.indexForRowKey(nextRows, targetKey) < 0)
            targetKey = SettingsNavigation.nearestRowKey(nextRows, selectedSourceIndex)
        if (SettingsNavigation.indexForRowKey(nextRows, targetKey) < 0 && nextRows.length > 0)
            targetKey = nextRows[0].rowKey
        reconcileSettingsRows(nextRows, targetKey, false)
    }

    function currentRow() {
        return rowAtVisibleIndex(currentIndex)
    }

    function rowAtVisibleIndex(index) {
        if (index < 0 || index >= settingsRows.count)
            return null
        return rowsByKey[settingsRows.get(index).rowKey] || null
    }

    function selectRow(index, takeFocus) {
        if (index !== currentIndex) {
            const focused = root.Window.window ? root.Window.window.activeFocusItem : null
            if (editingKey.length && InputKeys.isTextInputItem(focused))
                InputKeys.focus(settingsList)
            finishRowEdit()
            navigationMode = "row"
        }
        const target = SettingsNavigation.clampIndex(index, settingsRows.count)
        if (target < 0) {
            currentIndex = -1
            selectedRowKey = ""
            settingsList.currentIndex = -1
            InputKeys.focus(settingsList)
            return
        }
        const changed = settingsList.currentIndex !== target
        currentIndex = target
        selectedRowKey = settingsRows.get(target).rowKey
        settingsList.currentIndex = target
        if (!changed && settingsList.autoPositionCurrentItem)
            settingsList.positionViewAtIndex(target, ListView.Contain)
        if (takeFocus !== false)
            InputKeys.focus(settingsList)
    }

    function focusEntry() {
        if (modalVisible || editingKey.length || searchField.editing)
            return
        // The pane that had it, as after a page opened from a row.
        if (twoPanes && groups.focus) {
            InputKeys.focus(groups)
            return
        }
        if (settingsRows.count <= 0) {
            selectRow(-1, true)
            return
        }
        const selectedIndex = SettingsNavigation.indexForRowKey(settingsRows, selectedRowKey)
        const previousY = settingsList.contentY
        settingsList.autoPositionCurrentItem = false
        selectRow(selectedIndex >= 0 ? selectedIndex : Math.max(0, currentIndex), false)
        settingsList.autoPositionCurrentItem = true
        InputKeys.focus(settingsList)
        settingsList.contentY = previousY
    }

    function rowControlAt(index) {
        const delegate = settingsList.itemAtIndex(index)
        return delegate ? delegate.controlItem : null
    }

    function settingsValue(row) {
        if (serverSettings) {
            const defaults = Settings.values
            const overrides = Settings.serverOverrides
            return Settings.effectiveValue(row.key, sourceId)
        }
        switch (row.key) {
        case "subtitles/language":
            return Settings.subtitleLanguageIndex
        case "audio/language":
            return Settings.audioLanguageIndex
        default:
            const value = Settings.values[row.key]
            return value === undefined ? row.defaultValue : value
        }
    }

    function rowDescription(row) {
        let capability = ""
        const description = row.key === "playback/manualStreamingMemory" ? SettingsNavigation.cacheDescription(
                                                                               Player.cacheAheadMiB,
                                                                               Player.cacheBehindMiB) : row.description
        if (row.key === "playback/streamingHttpVersion") {
            const capabilities = Player.transportCapabilities
            if (String(settingsValue(row)) === "http3" && capabilities && (capabilities.http3 === false
                                                                           || capabilities["quic-batching"] === false))
                capability = qsTr(" · This build uses HTTP/2 with HTTP/1.1 fallback")
            if (capabilities && capabilities.http2 === false && String(settingsValue(row)) !== "http1")
                capability = qsTr(" · This build uses HTTP/1.1")
        }
        if (serverSettings && row.perServer) {
            const overrides = Settings.serverOverrides
            const reason = availabilityReason(row)
            return (Settings.hasServerOverride(row.key, sourceId) ? qsTr("Custom") : qsTr(
                                                                        "Default · Follows your settings")) + (
                        description ? " · " + description : "") + (reason.length ? " · " + reason : "") + capability
        }
        if (pageMode === "search")
            return SettingsNavigation.categoryTitle(row.categoryId) + " · " + (row.groupLabel || row.group) + (
                        availabilityReason(row).length ? " · " + availabilityReason(row) : "")
        const reason = availabilityReason(row)
        if (reason.length)
            return (description ? description + " · " : "") + reason
        if (row.destination === "subtitleSettings")
            return description ? qsTr("Open in Subtitle appearance · %1").arg(description) : qsTr(
                                     "Open in Subtitle appearance")
        if (row.destination === "player")
            return qsTr("Open in the playback audio sync panel")
        if (row.key === "action/checkUpdates" && Platform.updateController)
            return Platform.updateController.checkResult
        if (row.key === "action/settingsSync")
            return SettingsSync.summary
        if (row.key === "action/connectionSpeed")
            return App.connectionSpeedDescription
        if (row.key === "artwork/downloads" && Art.downloadStatus.length > 0)
            return description + qsTr(" · Now ") + Art.downloadStatus
        if (row.key === "action/downloads")
            return Downloads.jobs.length ? qsTr("%n downloads · Play downloads offline", "", Downloads.jobs.length) :
                                           qsTr("Manage downloads and play them offline")
        if (row.key === "action/mobileDownloadDestination")
            return qsTr("Where new downloads are saved. Downloads kept in Spool are removed with the app.")
        if (row.key === "action/downloadDestination")
            return Downloads.destination + qsTr(" · Applies only to new downloads")
        if (row.key === "home/hiddenProviderIds")
            return qsTr("Choose which providers fill Home")
        if (row.key === "action/accounts")
            return qsTr("%n accounts", "", Providers.accounts.length)
        if (row.key === "action/providers" && Store.updates.length > 0)
            return qsTr("%n updates", "", Store.updates.length)
        return (description || "") + capability
    }

    // Another page or dialog lies behind the row.
    function opensPage(row) {
        return row.type === "index" || ["action/downloadDestination", "action/mobileDownloadDestination",
                                        "action/settingsSync", "action/watchHistory", "settings/audioFilters",
                                        "action/downloads", "action/accounts", "action/providers",
                                        "action/openSourceNotices", "action/exportDiagnostics",
                                        "action/subtitleSettings", "action/manageCertificates"].includes(row.key)
    }

    // Choice labels may carry a "%1" placeholder for the user's preferred
    // language, e.g. "Smart (English when available)".
    function preferredLanguageWord(audio) {
        const labels = Settings.subtitleLanguageOptions
        const index = audio ? Settings.audioLanguageIndex : Settings.subtitleLanguageIndex
        if (index <= 0 || index >= labels.length)
            return qsTr("your language")
        return String(labels[index])
    }

    function substitutedLabels(labels, audio) {
        const word = preferredLanguageWord(audio)
        const result = []
        for (let index = 0; index < labels.length; ++index)
            result.push(String(labels[index]).replace("%1", word))
        return result
    }

    function rowValueText(row) {
        if (row.key === SettingsNavigation.subtitlePresetKey) {
            const index = row.choiceValues.indexOf(Settings.subtitleAppearancePreset)
            return index < 0 ? qsTr("Custom") : row.choiceLabels[index]
        }
        if (row.type === "toggle")
            return Boolean(settingsValue(row)) ? qsTr("On") : qsTr("Off")
        if (row.type === "slider")
            return String(settingsValue(row)) + (row.unitText || "")
        if (row.type === "select") {
            const labels = rowOptions(row)
            const index = rowCurrentIndex(row)
            return index >= 0 && index < labels.length ? labels[index] : String(settingsValue(row) || "")
        }
        if (row.type === "text")
            return String(settingsValue(row) || "")
        if (row.key === "action/connectionSpeed")
            return qsTr("Measure again")
        if (row.key === "action/mobileDownloadDestination")
            return Downloads.folderLabel
        if (row.key === "action/downloadDestination")
            return qsTr("Change…")
        if (row.key === "action/clearLatencyStatistics" || row.key === "action/clearLogs")
            return qsTr("Clear")

        if (row.key === "home/hiddenProviderIds") {
            const choices = Home.providerChoices
            const shown = choices.filter(choice => choice.shown).length
            return !Home.providerFilterActive || shown === choices.length ? qsTr("All") : qsTr("%1 of %2").arg(shown).arg(
                                                                                choices.length)
        }

        if (row.key === "about/version")
            return "v" + Qt.application.version
        if (row.key === "about/locale")
            return I18n.currentLocale
        return ""
    }

    function rowOptions(row) {
        if (serverSettings && row.perServer && row.type === "select") {
            const defaults = Settings.values
            const defaultValue = Settings.value(row.key)
            const labels = row.serverToggle ? [qsTr("On"), qsTr("Off")] : (row.choiceLabels || [])
            const values = row.serverToggle ? [true, false] : (row.choiceValues || [])
            const label = labels[valueIndex(values, defaultValue)] || String(defaultValue)
            return [qsTr("Default (%1)").arg(label)].concat(labels)
        }
        if (row.key === "i18n/locale") {
            const result = []
            for (let index = 0; index < I18n.availableLocales.length; ++index)
                result.push(I18n.displayNameFor(I18n.availableLocales[index]))
            return result
        }
        if (row.key === "subtitles/language" || row.key === "audio/language")
            return Settings.subtitleLanguageOptions
        if (row.key === "subtitles/mode" || row.key === "audio/trackMode")
            return substitutedLabels(row.choiceLabels || [], row.key === "audio/trackMode")
        return row.choiceLabels || []
    }

    function rowChoiceValues(row) {
        if (serverSettings && row.perServer && row.type === "select")
            return [null].concat(row.serverToggle ? [true, false] : (row.choiceValues || []))
        if (row.key === "i18n/locale")
            return I18n.availableLocales
        if (row.key === "subtitles/language" || row.key === "audio/language")
            return Settings.subtitleLanguageOptions
        return row.choiceValues || []
    }

    function valueIndex(values, value) {
        for (let index = 0; index < values.length; ++index)
            if (String(values[index]) === String(value))
                return index
        return 0
    }

    function rowCurrentIndex(row) {
        if (serverSettings && row.perServer && row.type === "select") {
            const overrides = Settings.serverOverrides
            return Settings.hasServerOverride(row.key, sourceId) ? valueIndex(rowChoiceValues(row), settingsValue(row)) :
                                                                   0
        }
        if (row.key === "subtitles/language")
            return Settings.subtitleLanguageIndex
        if (row.key === "audio/language")
            return Settings.audioLanguageIndex
        return valueIndex(rowChoiceValues(row), settingsValue(row))
    }

    function setRowValue(row, value, index) {
        if (serverSettings) {
            if (value === null)
                Settings.resetServerValue(row.key, sourceId)
            else
                Settings.setServerValue(row.key, value, sourceId)
            return
        }
        switch (row.key) {
        case "subtitles/language":
            Settings.setSubtitleLanguageIndex(index)
            break
        case "audio/language":
            Settings.setAudioLanguageIndex(index)
            break
        default:
            Settings.setValue(row.key, value)
        }
    }

    function setRowChoice(row, index) {
        const values = rowChoiceValues(row)
        if (index < 0 || index >= values.length)
            return
        if (row.key === "playback/mpvConfigMode" && values[index] === "custom" && !String(
                    Settings.values["playback/mpvConfigDirectory"] || "").length && !Platform.isTV) {
            pendingCustomMpvMode = true
            openMpvFolderDialog()
            return
        }
        setRowValue(row, values[index], index)
    }

    function toggleAdvancedGroup(group, index) {
        const key = disclosureKey(group)
        const disclosureIndex = SettingsNavigation.indexForRowKey(settingsRows, key)
        if (disclosureIndex < 0)
            return
        settingsList.autoPositionCurrentItem = false
        reconcilingSettingsRows = true
        const folded = settingsList.count
        currentIndex = disclosureIndex
        selectedRowKey = key
        settingsList.currentIndex = disclosureIndex
        InputKeys.focus(settingsList)

        const next = Object.assign({}, expandedGroups)
        next[group] = !Boolean(next[group])
        expandedGroups = next
        SettingsNavigation.reconcileRows(settingsRows, rebuildVisibleRows())
        const settledIndex = SettingsNavigation.indexForRowKey(settingsRows, key)
        currentIndex = settledIndex
        selectedRowKey = settledIndex >= 0 ? key : ""
        settingsList.currentIndex = settledIndex
        settingsList.forceLayout()
        reconcilingSettingsRows = false
        settingsList.autoPositionCurrentItem = true
        if (settledIndex >= 0) {
            settingsList.positionViewAtIndex(settledIndex, ListView.Contain)
            settingsList.revealUnfolded(settledIndex, settingsList.count - folded)
        }
    }

    function activateRow(row, index) {
        if (!row)
            return
        selectRow(index, false)
        if (row.type === "index") {
            if (row.key === "action/zoom")
                openCategory("appearance", "appearance/uiScalePercent")
            else
                openCategory(row.categoryId, "")
            return
        }
        if (pageMode === "search") {
            openSearchResult(row)
            return
        }
        if (availabilityReason(row).length) {
            if (row.dependsOnKey) {
                const prerequisite = rowsByKey[row.dependsOnKey]
                if (prerequisite)
                    openCategory(prerequisite.categoryId, prerequisite.key)
            }
            return
        }
        if (row.destination === "subtitleSettings" && shell) {
            shell.pushRoute("subtitleSettings", {
                                "rowKey": row.destinationKey,
                                "advanced": SettingsNavigation.detailLevel(row) > 0
                            })
            return
        }
        if (row.destination === "player" && shell) {
            shell.openPlaybackSetting(row.destinationKey)
            return
        }
        if (row.type === "submenu") {
            toggleAdvancedGroup(row.categoryId, index)
            return
        }
        if (row.type === "action") {
            if (row.resetKey)
                Settings.resetServerValue(row.resetKey, sourceId)
            else if (row.key === "action/checkUpdates" && Platform.updateController)
                Platform.updateController.checkNow()
            else if (row.key === "action/settingsSync" && shell)
                shell.pushRoute("settingsSync")
            else if (row.key === "settings/audioFilters" && shell)
                shell.pushRoute("audioFilters")
            else if (row.key === "action/watchHistory" && shell)
                shell.pushRoute("watchHistory")
            else if (row.key === "action/accounts" && shell)
                shell.pushRoute("accounts")
            else if (row.key === "action/providers" && shell)
                shell.pushRoute("addProvider")
            else if (row.key === "action/downloads" && shell)
                shell.openDownloads("", settingsList)
            else if ((row.key === "action/downloadDestination" || row.key === "action/mobileDownloadDestination")
                     && shell)

                shell.openDownloads("", settingsList, true)
            else if (row.key === "action/manageCertificates")
                certificateManagerVisible = true
            else if (row.key === "home/hiddenProviderIds") {
                homeProvidersAnchor = rowControlAt(index)
                homeProvidersVisible = true
            } else if (row.key === "action/clearLatencyStatistics")
                InputLatency.clearStatistics()
            else if (row.key === "action/clearLogs")
                App.clearLogs()
            else if (row.key === "action/connectionSpeed")
                App.refreshConnectionSpeed()
            else if (row.key === "action/exportDiagnostics") {
                diagnosticsExportPreview = App.diagnosticsPreview()
                diagnosticsExportVisible = true
            } else if (row.key === "action/subtitleSettings" && shell)
                shell.pushRoute("subtitleSettings")
            else if (row.key === "action/openSourceNotices" && shell)
                shell.pushRoute("openSourceNotices")
        } else if (row.type === "toggle") {
            setRowValue(row, !Boolean(settingsValue(row)), -1)
        } else if (row.type === "select") {
            if (!rowOptions(row).length)
                return
            beginRowEdit(row)
            settingsList.positionViewAtIndex(index, ListView.Contain)
            Qt.callLater(function () {
                const anchor = rowControlAt(index)
                if (!anchor)
                    return
                navigationMode = "row"
                choiceDialogRow = row
                choiceDialogAnchor = anchor
                choiceDialogVisible = true
            })
        } else if (row.type === "text") {
            const control = rowControlAt(index)
            if (control && control.activate)
                control.activate()
        }
    }

    function adjustRow(row, direction) {
        if (!row)
            return false
        if (row.type === "select") {
            const control = rowControlAt(settingsList.currentIndex)
            if (control && control.move)
                return control.move(direction)
            return true
        }
        if (row.type === "slider") {
            const from = Number(row.from || 0)
            const to = Number(row.to || 100)
            const current = Number(settingsValue(row))
            const next = row.key === "playback/forwardCacheSizeMiB" ? current * (direction > 0 ? 2 : 0.5) : current
                                                                      + Number(row.step || 1) * direction
            setRowValue(row, Math.max(from, Math.min(to, next)), -1)
            return true
        }
        if (row.type === "text") {
            const control = rowControlAt(settingsList.currentIndex)
            return control && control.move ? control.move(direction) : true
        }
        return false
    }

    function closeChoiceDialog() {
        choiceDialogVisible = false
        finishRowEdit()
        choiceDialogAnchor = null
        choiceDialogRow = null
        const revision = rowFocusRevision
        Qt.callLater(function () {
            // Closing a popup must not steal a newer search/edit or another
            // route's focus while its deferred layout work finishes.
            if (revision === rowFocusRevision && visible && activeFocus && !searchField.editing)
                selectRow(currentIndex, true)
        })
    }

    function makeChoiceSpace(pixels) {
        const maximum = Math.max(0, settingsList.contentHeight + settingsList.bottomMargin - settingsList.height)
        settingsList.contentY = Math.min(maximum, Math.max(0, settingsList.contentY + pixels))
        if (choiceDialog)
            Qt.callLater(choiceDialog.completePresentation)
    }

    function closeHomeProviders() {
        homeProvidersVisible = false
        homeProvidersAnchor = null
        const revision = rowFocusRevision
        Qt.callLater(function () {
            // Closing a popup must not steal a newer search/edit or another
            // route's focus while its deferred layout work finishes.
            if (revision === rowFocusRevision && visible && activeFocus && !searchField.editing)
                selectRow(currentIndex, true)
        })
    }

    function back() {
        if (homeProvidersVisible) {
            closeHomeProviders()
            return true
        }
        if (diagnosticsExportVisible) {
            if (diagnosticsExportLoader.item)
                diagnosticsExportLoader.item.back()
            else {
                diagnosticsExportVisible = false
                InputKeys.focus(settingsList)
            }
            return true
        }
        if (certificateManagerVisible) {
            certificateManagerLoader.item.back()
            return true
        }
        if (choiceDialogVisible) {
            closeChoiceDialog()
            return true
        }
        if (mpvFolderDialogVisible)
            return true
        if (navigationMode !== "row")
            return routeAction("back")
        if (searchField.editing) {
            Qt.inputMethod.hide()
            InputKeys.focus(settingsList)
            return true
        }
        if (inputCompositionActive())
            return true
        if (searchResultLocation) {
            const saved = searchResultLocation
            searchResultLocation = null
            restoreLocation(saved)
            return true
        }
        if (pageMode === "search") {
            const saved = priorSearchLocation
            priorSearchLocation = null
            restoreLocation(saved)
            return true
        }
        if (twoPanes) {
            // A finger sees no selection move: its Back leaves at once.
            if (groups.activeFocus || !Metrics.keyboardFocusActive)
                return false
            chooseGroup(groups.currentIndex)
            return true
        }
        if (pageMode === "category" && !serverSettings) {
            categoryLocations[categoryId] = location()
            const previousCategory = categoryId
            pageMode = "index"
            revealedRowKey = ""
            reconcileSettingsRows(rebuildVisibleRows(), "action/category/" + previousCategory, true)
            return true
        }
        return false
    }

    function routeAction(action, key, phase, repeat) {
        const focused = root.Window.window ? root.Window.window.activeFocusItem : null
        if (inputCompositionActive())
            return false
        if (twoPanes && groups.activeFocus) {
            if (action === "right" || action === "activate") {
                if (settingsRows.count) {
                    selectRow(Math.max(0, currentIndex), true)
                    // Held on, the key must not change the setting it reached.
                    recoveryGesture.key = key ?? 0
                } else {
                    searchField.focusRow()
                }
            } else if (action === "up" || action === "down") {
                groups.moveSelection(action === "up" ? -1 : 1, repeat)
                if (groups.activeFocus)
                    chooseGroup(groups.currentIndex)
            }
            return true
        }
        if (header.backButton.activeFocus) {
            if (action === "activate")
                return back()
            if (action === "down") {
                searchField.focusRow()
                return true
            }
            if (action === "up" && shell) {
                shell.focusNavBar()
                return true
            }
            return action === "left" || action === "right"
        }
        if (searchField.activeFocus || searchField.editing) {
            if (twoPanes && action === "left" && !searchField.editing) {
                chooseGroup(groups.currentIndex)
                return true
            }
            // Resting on the row (TV): Select opens the keyboard. Typing in
            // it: Select or Down hands the results to the D-pad.
            if (action === "activate" && !searchField.editing) {
                searchField.focusField()
                return true
            }
            if (action === "down" || action === "activate") {
                Qt.inputMethod.hide()
                InputKeys.focus(settingsList)
                return true
            }
            if (action === "up") {
                Qt.inputMethod.hide()
                if (header.backVisible)
                    InputKeys.focus(header.backButton)
                else if (shell)
                    shell.focusNavBar()
                return true
            }
            return false
        }
        if (InputKeys.isTextInputItem(focused) && navigationMode !== "value-editing")
            return false
        if (navigationMode === "row") {
            if (key !== undefined && SettingsNavigation.consumeRecoveryGesture(settingsList, root, InputKeys,
                                                                               recoveryGesture, key, phase, repeat))
                return true
            if (action === "activate" && SettingsNavigation.recoverVisibleSelection(settingsList, root, InputKeys))
                return true
        }
        const row = currentRow()
        const previousMode = navigationMode
        const route = SettingsNavigation.valueRoute(navigationMode, action, Boolean(pageMode === "category" && row && !availabilityReason(
                                                                                        row).length && (
                                                                                        !row.destination
                                                                                        || row.destination
                                                                                        === "category") && (row.type
                                                                                                            === "slider"
                                                                                                            || row.type
                                                                                                            === "text")))
        navigationMode = route.mode
        if (previousMode === "value-editing" && route.mode !== "value-editing") {
            const control = rowControlAt(currentIndex)
            if (row && row.type === "text" && control && control.finishEditing)
                control.finishEditing(action === "activate")
            // Numeric fields commit on blur. End the sync edit only after that
            // commit, so a deferred remote value cannot replace typed intent.
            InputKeys.focus(settingsList)
            finishRowEdit()
        }
        switch (route.effect) {
        case "begin-edit":
            beginRowEdit(row)
            if (row && row.type === "text") {
                const control = rowControlAt(currentIndex)
                if (control && control.activate)
                    control.activate()
            }
            return true
        case "end-edit":
            return true
        case "activate":
            activateRow(row, currentIndex)
            return true
        case "value":
            // A focused text field owns its caret; the page must not turn a
            // horizontal key into a sync action or another focus target.
            const focused = root.Window.window ? root.Window.window.activeFocusItem : null
            if (previousMode === "value-editing" && (InputKeys.isTextInputItem(focused) || (row && row.type
                                                                                            === "text")))
                return false
            const adjustable = pageMode === "category" && row && !availabilityReason(row).length && (!row.destination
                                                                                                     || row.destination
                                                                                                     === "category")
            if (adjustable && adjustRow(row, action === "right" ? 1 : -1))
                return true
            if (twoPanes && action === "left") {
                const index = pageMode === "search" && row ? SettingsNavigation.categories.findIndex(c => c.id === row.categoryId) :
                                                             groupIndex

                chooseGroup(Math.max(0, index))
                return true
            }
            return !adjustable
        case "move-up":
        case "move-down":
            InputKeys.focus(settingsList)
            return settingsList.moveSelection(route.effect === "move-up" ? -1 : 1, repeat)
        case "back":
            return false
        default:
            return true
        }
    }

    function routeKey(key, phase, repeat) {
        if (settingsList.activeFocus && phase === "release" && InputKeys.isDirection(key))
            SettingsNavigation.consumeRecoveryGesture(settingsList, root, InputKeys, recoveryGesture, key, phase,
                                                      repeat)
        if (certificateManagerVisible)
            return certificateManagerLoader.item.routeKey(key, phase, repeat)
        if (homeProvidersVisible) {
            if (InputKeys.isBack(key, false, false))
                return false
            return homeProvidersLoader.item ? homeProvidersLoader.item.routeKey(key, phase, repeat) : true
        }
        if (diagnosticsExportVisible)
            return diagnosticsExportLoader.item.routeKey(key, phase, repeat)
        if (mpvFolderDialogVisible)
            return true
        if (choiceDialogVisible)
            return choiceDialog ? choiceDialog.routeKey(key, phase, repeat) : true
        if (inputCompositionActive())
            return false
        if (phase === "release" && InputKeys.isDirection(key))
            return true
        if (key === Qt.Key_Right)
            return routeAction("right", key, phase, repeat)
        if (key === Qt.Key_Left)
            return routeAction("left", key, phase, repeat)
        if (key === Qt.Key_Up)
            return routeAction("up", key, phase, repeat)
        if (key === Qt.Key_Down)
            return routeAction("down", key, phase, repeat)
        return false
    }

    function activate() {
        if (homeProvidersVisible) {
            if (homeProvidersLoader.item)
                homeProvidersLoader.item.activate()
            return
        }
        if (diagnosticsExportVisible) {
            if (diagnosticsExportLoader.item)
                diagnosticsExportLoader.item.activate()
            return
        }
        if (mpvFolderDialogVisible)
            return
        if (certificateManagerVisible) {
            certificateManagerLoader.item.activate()
            return
        }
        if (choiceDialogVisible)
            choiceDialog.activate()
        else
            routeAction("activate")
    }

    focus: true
    onActiveFocusChanged: if (activeFocus)
                              focusEntry()
    onVisibleChanged: {
        if (visible) {
            ensureRowsBuilt()
            SettingsSync.refresh()
        } else {
            recoveryGesture.key = 0
            finishRowEdit()
            navigationMode = "row"
        }
        if (visible && activeFocus)
            Qt.callLater(focusEntry)
    }

    property bool rowsBuilt: false

    function ensureRowsBuilt() {
        if (rowsBuilt)
            return
        rowsBuilt = true
        buildSettingsRowsSource()
    }

    // Only take focus if the page is actually active: the route host
    // prewarms an invisible instance, which must not steal focus.
    Component.onCompleted: Qt.callLater(function () {
        ensureRowsBuilt()
        if (visible)
            SettingsSync.refresh()
        if (activeFocus)
            focusEntry()
    })
    // The same primitive the library grid uses to decide when its view has
    // actually put something on screen. It drives itself: rows appearing
    // flips `enabled`, which schedules the check, which keeps retrying until
    // the first delegate exists. Only the first one is looked at -- that is
    // what readiness turns on, and walking the rest would cost more than it
    // could tell us.
    AtomicViewReveal {
        id: settingsReveal

        view: settingsList
        latencyMonitor: InputLatency
        transitionToken: root.uiTransitionToken
        enabled: settingsRows.count > 0
        firstIndex: 0
        lastIndex: 0
    }

    Connections {
        target: Settings

        function onServerOverridesChanged() {
            root.refreshSettingsFilter(false)
        }
        function onSettingChanged(key) {
            // Value bindings update independently. Only availability changes
            // need to reconcile the rows and force another list layout.
            if (SettingsNavigation.rowsDependOnSetting(root.rowsByKey, key))
                root.refreshSettingsFilter(false)
        }
    }
    Connections {
        target: ProviderCapabilities
        function onChanged() {
            root.refreshSettingsFilter(false)
        }
    }
    Connections {
        target: Downloads
        function onEnabledChanged() {
            root.refreshSettingsFilter(false)
        }
    }
    Connections {
        target: Player
        function onHdrPlaybackChanged() {
            root.refreshSettingsFilter(false)
        }
    }

    PageHeader {
        id: groupsHeader
        visible: root.twoPanes
        x: groups.x
        y: settingsHeader.y
        width: groups.width
        title: qsTr("Settings")
        backVisible: false
    }

    MenuListView {
        id: groups
        objectName: "settingsGroups"
        visible: root.twoPanes
        focus: false
        x: settingsList.x - root.groupSpace
        width: Math.max(Metrics.scaled(260), Math.min(Metrics.scaled(320), root.width * 0.26))
        anchors.top: groupsHeader.bottom
        anchors.topMargin: settingsHeader.spacing
        anchors.bottom: settingsList.bottom
        spacing: Metrics.scaled(6)
        model: root.twoPanes ? SettingsNavigation.categories : null
        onCountChanged: if (count)
                            currentIndex = root.groupIndex
        dismissOnBack: false
        dismissOnHorizontal: false
        Accessible.role: Accessible.List
        Accessible.name: groupsHeader.title
        onEdgeUp: if (root.shell)
                      root.shell.focusNavBar()
        delegate: Rectangle {
            id: groupRow
            required property int index
            required property var modelData
            readonly property bool selected: root.pageMode === "category" && root.categoryId === modelData.id
            readonly property bool highlighted: ListView.isCurrentItem && groups.activeFocus
                                                && Metrics.keyboardFocusActive
            width: groups.width
            height: Math.max(Metrics.controlHeightPx, Metrics.touchTargetPx, label.implicitHeight + Metrics.scaled(16))
            radius: Theme.radiusMedium
            color: selected ? Theme.accentPanel : hover.hovered || tap.showPressed ? Theme.bgHover : "transparent"
            border.width: highlighted ? Theme.focusBorderWidth : 0
            border.color: Theme.accent
            Accessible.role: Accessible.ListItem
            Accessible.name: label.text
            Accessible.selected: selected
            Accessible.focusable: true
            Accessible.focused: highlighted
            Accessible.onPressAction: root.chooseGroup(index)
            AppText {
                id: label
                anchors.centerIn: parent
                width: parent.width - Metrics.scaled(28)
                text: SettingsNavigation.categoryTitle(groupRow.modelData.id)
                color: groupRow.selected ? Theme.accent : Theme.textPrimary
                font.pixelSize: Metrics.bodySizePx
                font.weight: Font.DemiBold
                wrapMode: Text.Wrap
                Accessible.ignored: true
            }
            HoverHandler {
                id: hover
            }
            TouchTapHandler {
                id: tap
                onActivated: root.chooseGroup(groupRow.index)
            }
        }
    }

    Column {
        id: settingsHeader
        anchors.top: parent.top
        anchors.topMargin: Metrics.pageMarginPx
        anchors.horizontalCenter: settingsList.horizontalCenter
        width: settingsList.width
        spacing: Metrics.scaled(10)
        PageHeader {
            id: header
            width: parent.width
            title: root.pageTitle
            backVisible: root.pageMode !== "index" && (!root.twoPanes || root.pageMode === "search"
                                                       || root.searchResultLocation !== null)
            onBackRequested: root.back()
        }
        TextFieldRow {
            id: searchField
            objectName: "settingsSearch"
            width: parent.width
            implicitHeight: Math.max(Metrics.touchTargetPx, Metrics.scaled(56))
            iconName: "search"
            accessibleName: qsTr("Search settings")
            placeholderText: accessibleName
            inputMethodHints: Qt.ImhNoPredictiveText | Qt.ImhNoAutoUppercase
            enterKeyType: Qt.EnterKeySearch
            // A search result opened in context is not a search page; the
            // query comes back with the results on Back.
            text: root.pageMode === "search" ? root.searchQuery : ""
            onTextEdited: text => root.setSearchQuery(text)
            onAccepted: {
                Qt.inputMethod.hide()
                InputKeys.focus(settingsList)
            }
        }
        SecondaryText {
            visible: root.pageMode === "search"
            width: parent.width
            text: settingsRows.count ? qsTr("%n results · Open a result to see it in context", "", settingsRows.count) :
                                       qsTr("No matching settings")
            wrapMode: Text.Wrap
            Accessible.name: text
        }
    }

    MenuListView {
        id: settingsList
        objectName: "settingsRows"
        readonly property real pageInset: Metrics.pageMarginPx
        width: Metrics.formColumnWidth(parent.width - root.groupSpace)
        anchors.horizontalCenterOffset: root.groupSpace / 2
        anchors.top: settingsHeader.bottom
        anchors.bottom: parent.bottom
        anchors.horizontalCenter: parent.horizontalCenter
        anchors.topMargin: Metrics.scaled(12)
        anchors.bottomMargin: pageInset
        bottomMargin: root.choiceDialogVisible && root.choiceDialog ? root.choiceDialog.panelHeight + Metrics.scaled(16) :
                                                                      0
        model: settingsRows
        dismissOnBack: false
        dismissOnHorizontal: false
        spacing: Metrics.scaled(10)
        // Settings rows are costly composites. Do not construct an extra
        // viewport of hidden controls while opening the page.
        cacheBuffer: 0
        onCurrentIndexChanged: {
            if (root.reconcilingSettingsRows)
                return
            if (root.currentIndex !== currentIndex) {
                root.finishRowEdit()
                root.navigationMode = "row"
            }
            root.currentIndex = currentIndex
            root.selectedRowKey = currentIndex >= 0 && currentIndex < settingsRows.count ? settingsRows.get(
                                                                                               currentIndex).rowKey : ""
        }
        onAccepted: index => root.routeAction("activate")
        onEdgeUp: searchField.focusRow()
        delegate: Column {
            id: settingsDelegate
            required property int index
            required property string rowKey
            required property bool showHeader
            required property bool advanced
            required property real sourceIndex
            readonly property var rowData: root.rowsByKey[rowKey]
            // The view marks exactly one delegate as current, so the highlight
            // cannot land on two rows at once. Comparing a per-row copy of the
            // index against currentIndex could: rows the model inserts or
            // removes shift every delegate below them, and any copy taken
            // before the shift then matches a row it no longer belongs to.
            readonly property bool rowCurrent: ListView.isCurrentItem && settingsList.activeFocus
            width: settingsList.width
            Component.onCompleted: InputLatency.noteDelegate("settings_row", 1)
            Component.onDestruction: InputLatency.noteDelegate("settings_row", -1)
            readonly property var controlItem: rowLoader.item
            spacing: Metrics.scaled(10)

            GroupHeader {
                width: parent.width
                visible: parent.showHeader && !root.twoPanes
                title: SettingsNavigation.categoryTitle(root.categoryId)
            }
            Item {
                width: Math.max(0, parent.width - (settingsDelegate.advanced ? Metrics.scaled(24) : 0))
                x: settingsDelegate.advanced ? Metrics.scaled(24) : 0
                height: rowLoader.height
                // TODO(ui): SubtitleSettingsPanel.qml chooses its row components with a near copy of this Loader and
                // its toggle, select and slider components; one shared settings row would serve both.
                Loader {
                    id: rowLoader
                    width: parent.width
                    readonly property var row: settingsDelegate.rowData
                    readonly property int rowIndex: settingsDelegate.index
                    readonly property bool rowCurrent: settingsDelegate.rowCurrent
                    sourceComponent: root.pageMode !== "category" || root.availabilityReason(row).length || (row.destination
                                                                                                             && row.destination
                                                                                                             !== "category")
                                     ? settingComponent : row.type === "toggle" ? toggleComponent : row.type
                                                                                  === "select" ? selectComponent :
                                                                                                 row.type === "slider"
                                                                                                 ? sliderComponent :
                                                                                                   row.type === "text"
                                                                                                   ? textComponent :
                                                                                                     settingComponent
                }
            }
        }
    }

    Component {
        id: settingComponent
        SettingRow {
            id: settingRow
            readonly property var row: parent ? parent.row : null
            readonly property int rowIndex: parent ? parent.rowIndex : -1
            readonly property bool isSubmenu: Boolean(row && row.type === "submenu")
            width: parent ? parent.width : settingsList.width
            focus: false
            focusPolicy: Qt.NoFocus
            rowFocus: parent ? parent.rowCurrent : false
            title: row ? row.title : ""
            description: row ? root.rowDescription(row) : ""
            valueText: row ? root.rowValueText(row) : ""
            valueTextVisible: !isSubmenu
            pointerActivationEnabled: Boolean(row && (root.pageMode !== "category" || row.type === "action" || row.type
                                                      === "index" || isSubmenu || row.dependsOnKey || (row.destination
                                                                                                       && row.destination
                                                                                                       !== "category")))
            indicatorName: {
                if (isSubmenu)
                    return root.groupExpanded(row.categoryId) ? "expand_less" : "expand_more"
                return row && root.opensPage(row) ? "chevron_right" : ""
            }
            onClicked: {
                root.selectRow(rowIndex, true)
                root.activateRow(row, rowIndex)
            }
        }
    }

    Component {
        id: toggleComponent
        ToggleRow {
            readonly property var row: parent ? parent.row : null
            readonly property int rowIndex: parent ? parent.rowIndex : -1
            width: parent ? parent.width : settingsList.width
            focus: false
            focusPolicy: Qt.NoFocus
            rowFocus: parent ? parent.rowCurrent : false
            title: row ? row.title : ""
            description: row ? root.rowDescription(row) : ""
            checked: row ? Boolean(root.settingsValue(row)) : false
            onToggled: checked => {
                root.selectRow(rowIndex, true)
                root.navigationMode = "row"
                root.setRowValue(row, checked, -1)
            }
        }
    }

    Component {
        id: selectComponent
        SelectRow {
            readonly property var row: parent ? parent.row : null
            readonly property int rowIndex: parent ? parent.rowIndex : -1
            width: parent ? parent.width : settingsList.width
            focus: false
            focusPolicy: Qt.NoFocus
            rowFocus: parent ? parent.rowCurrent : false
            title: row ? row.title : ""
            description: row ? root.rowDescription(row) : ""
            onOpened: {
                root.selectRow(rowIndex, true)
                root.navigationMode = "row"
                root.activateRow(row, rowIndex)
            }
            options: row ? root.rowOptions(row) : []
            currentIndex: row ? root.rowCurrentIndex(row) : 0
            expanded: root.choiceDialogVisible && root.choiceDialogRow === row
            onSelected: (index, value) => root.setRowChoice(row, index)
        }
    }

    Component {
        id: sliderComponent
        SliderRow {
            readonly property var row: parent ? parent.row : null
            readonly property int rowIndex: parent ? parent.rowIndex : -1
            width: parent ? parent.width : settingsList.width
            selected: parent ? parent.rowCurrent : false
            title: row ? row.title : ""
            description: row ? root.rowDescription(row) : ""
            from: row ? Number(row.from) : 0
            to: row ? Number(row.to) : 100
            step: row ? Number(row.step || 1) : 1
            logarithmic: Boolean(row && row.key === "playback/forwardCacheSizeMiB")
            unitText: row ? String(row.unitText || "") : ""
            value: row ? Number(root.settingsValue(row)) : 0
            onValueEdited: value => {
                root.setRowValue(row, value, -1)
                root.finishRowEdit()
                root.navigationMode = "row"
                InputKeys.focus(settingsList)
            }
            onInteractionStarted: {
                root.selectRow(rowIndex, false)
                root.beginRowEdit(row)
                root.navigationMode = "value-editing"
            }
        }
    }
    Component {
        id: textComponent

        Surface {
            id: textRow
            readonly property var row: parent ? parent.row : null
            readonly property int rowIndex: parent ? parent.rowIndex : -1
            width: parent ? parent.width : settingsList.width
            implicitHeight: textContent.implicitHeight + Metrics.scaled(28)
            elevated: true
            focused: parent ? parent.rowCurrent : false

            function activate() {
                if (browseButton.visible && browseButton.activeFocus)
                    root.openMpvFolderDialog()
                else
                    pathField.focusField()
            }

            function move(direction) {
                if (direction > 0 && browseButton.visible)
                    InputKeys.focus(browseButton)
                else
                    pathField.focusField()
                return true
            }
            function finishEditing(commitValue) {
                if (commitValue)
                    root.setRowValue(row, pathField.text, -1)
                else
                    pathField.text = String(root.settingsValue(row) || "")
                Qt.inputMethod.hide()
            }

            Column {
                id: textContent
                anchors.left: parent.left
                anchors.right: parent.right
                anchors.verticalCenter: parent.verticalCenter
                anchors.margins: Metrics.scaled(18)
                spacing: Metrics.scaled(8)

                AppText {
                    width: parent.width
                    text: row ? row.title : ""
                    color: Theme.textPrimary
                    font.pixelSize: Metrics.bodySizePx
                    font.weight: Font.DemiBold
                }

                AppText {
                    width: parent.width
                    text: row ? root.rowDescription(row) : ""
                    color: Theme.textSecondary
                    font.pixelSize: Metrics.metaSizePx
                    wrapMode: Text.Wrap
                }

                Row {
                    width: parent.width
                    spacing: Metrics.scaled(10)

                    TextFieldRow {
                        id: pathField
                        width: browseButton.visible ? Math.max(0, parent.width - browseButton.width - parent.spacing) :
                                                      parent.width
                        label: qsTr("Directory")
                        text: row ? String(root.settingsValue(row) || "") : ""
                        placeholderText: "/absolute/path/to/mpv"
                        inputMethodHints: Qt.ImhNoPredictiveText
                        onEditingChanged: {
                            if (editing) {
                                root.selectRow(rowIndex, false)
                                root.beginRowEdit(row)
                                root.navigationMode = "value-editing"
                            }
                        }
                        onAccepted: {
                            textRow.finishEditing(true)
                            root.finishRowEdit()
                            root.navigationMode = "row"
                            Qt.callLater(function () {
                                root.selectRow(rowIndex, true)
                            })
                        }
                    }

                    ActionButton {
                        id: browseButton
                        visible: !Platform.isTV
                        width: visible ? Metrics.scaled(132) : 0
                        height: pathField.height
                        text: qsTr("Browse")
                        iconName: "folder"
                        onClicked: {
                            root.selectRow(textRow.rowIndex, false)
                            root.beginRowEdit(textRow.row)
                            root.openMpvFolderDialog()
                        }
                    }
                }
            }
        }
    }

    function openMpvFolderDialog() {
        if (Platform.isTV)
            return
        mpvFolderDialogVisible = true
        if (mpvFolderDialog)
            mpvFolderDialog.open()
        else
            mpvFolderDialogLoader.active = true
    }

    Loader {
        id: mpvFolderDialogLoader
        active: false
        source: active ? Qt.resolvedUrl("DesktopFolderDialog.qml") : ""
        onLoaded: item.open()
    }

    Connections {
        target: root.mpvFolderDialog

        function onFolderSelected(folder) {
            Settings.setValue("playback/mpvConfigDirectory", folder)
            if (root.pendingCustomMpvMode)
                Settings.setValue("playback/mpvConfigMode", "custom")
            root.pendingCustomMpvMode = false
            root.mpvFolderDialogVisible = false
            root.finishRowEdit()
            Qt.callLater(root.focusEntry)
        }

        function onDismissed() {
            root.pendingCustomMpvMode = false
            root.mpvFolderDialogVisible = false
            root.finishRowEdit()
            Qt.callLater(root.focusEntry)
        }
    }

    Loader {
        id: diagnosticsExportLoader
        anchors.fill: parent
        active: root.diagnosticsExportVisible
        z: 200
        sourceComponent: DiagnosticsExportDialog {
            title: Platform.isTVOS ? qsTr("Diagnostics") : Platform.isMobile ? qsTr("Share diagnostics?") : qsTr(
                                                                                   "Save diagnostics report?")
            intro: Platform.isAndroid ? qsTr(
                                            "Spool puts this report in a ZIP and opens Android’s share menu. This is everything it contains.") :
                                        qsTr("This is everything the report contains.")
            report: root.diagnosticsExportPreview
            cancelText: Platform.isTVOS ? qsTr("Close") : qsTr("Cancel")
            confirmText: Platform.isTVOS ? "" : Platform.isMobile ? qsTr("Share") : qsTr("Save")
            onAccepted: {
                App.saveDiagnosticsReport()
                root.diagnosticsExportVisible = false
                InputKeys.focus(settingsList)
            }
            onDismissed: {
                root.diagnosticsExportVisible = false
                InputKeys.focus(settingsList)
            }
        }
    }

    Loader {
        id: certificateManagerLoader
        anchors.fill: parent
        active: root.certificateManagerVisible
        z: 200
        sourceComponent: RememberedCertificatesDialog {
            trustController: TlsTrust
            inputKeys: InputKeys
            onDismissed: {
                root.certificateManagerVisible = false
                InputKeys.focus(settingsList)
            }
        }
    }

    Loader {
        id: homeProvidersLoader
        anchors.fill: parent
        active: root.homeProvidersVisible
        z: 200
        sourceComponent: HomeProviderPicker {
            anchorItem: root.homeProvidersAnchor
            onDismissed: root.closeHomeProviders()
        }
    }

    Loader {
        id: choiceDialogLoader
        anchors.fill: parent
        active: root.choiceDialogVisible
        sourceComponent: OptionPickerDialog {
            visible: true
            anchorItem: root.choiceDialogAnchor
            title: root.choiceDialogRow ? root.choiceDialogRow.title : qsTr("Choose an option")
            options: root.choiceDialogRow ? root.rowOptions(root.choiceDialogRow) : []
            currentIndex: root.choiceDialogRow ? root.rowCurrentIndex(root.choiceDialogRow) : 0
            onSelected: index => {
                if (root.choiceDialogRow)
                    root.setRowChoice(root.choiceDialogRow, index)
                root.closeChoiceDialog()
            }
            onDismissed: root.closeChoiceDialog()
            onSpaceBelowRequired: pixels => root.makeChoiceSpace(pixels)
        }
    }
}
