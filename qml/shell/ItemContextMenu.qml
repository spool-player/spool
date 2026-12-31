pragma ComponentBehavior: Bound

import QtQuick
import "../theme"
import "../primitives"
import "../primitives/ItemTypes.js" as ItemTypes
import "ItemActivation.js" as ItemActivation
import "RoutePolicy.js" as RoutePolicy

FocusScope {
    id: root
    objectName: libraryContext ? "libraryContextMenu" : "itemContextMenu"

    // The opened item as it is now, or what the caller had where that is no item yet.
    readonly property var item: ItemState.menuItem.movieId ? ItemState.menuItem : openedItem
    property var openedItem: ({})
    property var anchorItem: null
    property var context: ({})
    property var shell
    property alias menuIndex: menuList.currentIndex
    property var menuOptions: []
    readonly property bool favoriteState: Boolean(item.favorite)
    property bool opened: false
    property bool backdropDismissArmed: false
    property int actionsRequest: -1
    property var providerActions: []
    property bool actionsLoading: false
    property string actionsProblem: ""
    readonly property string containerId: String(context && context.containerId || "")
    readonly property bool channelContext: context.source === "liveChannels" || context.source === "onNow"
    readonly property bool libraryContext: Boolean(context.library)
    property bool showingHiddenLibraries: false
    readonly property string entryId: String(context && context.entryId || RoutePolicy.entryIdFor(item))
    readonly property string editorContainerId: itemType === "Playlist" || itemType === "BoxSet" ? itemId : containerId
    signal closed
    readonly property int windowWidth: root.Window.window ? root.Window.window.width : 1920
    readonly property int menuEdgeMargin: Math.max(12, Metrics.gapPx)
    readonly property int menuRowHeight: Math.max(Metrics.touchTargetPx, Metrics.scaled(menuOptions.some(option => Boolean(
                                                                                                                       option.reason))
                                                                                        ? 54 : 36))
    readonly property int menuPanelWidth: Math.min(windowWidth - menuEdgeMargin * 2, Math.max(280, Math.min(320,
                                                                                                            Math.round(
                                                                                                                windowWidth
                                                                                                                * 0.18))))
    readonly property int menuPanelHeight: menuOptions.length <= 0 ? 0 : Math.min(Math.max(0, height - menuEdgeMargin
                                                                                           * 2), menuOptions.length
                                                                                  * menuRowHeight + 12)
    readonly property string itemId: item && item.movieId ? String(item.movieId) : ""
    readonly property string itemType: item && item.itemType ? String(item.itemType) : ""
    readonly property bool continueWatchingContext: String(context && context.source ? context.source : "")
                                                    === "resumeItems"
    readonly property bool actionable: itemId.length > 0
    readonly property bool queueable: actionable && (ItemTypes.isPlayable(item) || itemType === "MusicAlbum"
                                                     || itemType === "Playlist")
    readonly property bool inPlaylist: containerId.length > 0 && Browse.viewKind === "playlist"
    readonly property bool inCollection: containerId.length > 0 && Browse.viewKind === "boxset"
    readonly property bool collectionEligible: actionable && (itemType === "Movie" || itemType === "Series" || itemType
                                                              === "Episode")

    visible: opened
    focus: opened

    // Later in the turn, once everything that is worked out from the item is.
    onItemChanged: Qt.callLater(refreshMenu)

    Connections {
        target: ItemState
        enabled: root.opened && !root.libraryContext
        function onMenuItemChanged() {
            if (!ItemState.menuItem.movieId)
                root.closeMenu()
        }
    }

    Connections {
        target: Sources
        function onItemActionsReady(requestId, actions, problem) {
            if (!root.opened || requestId !== root.actionsRequest)
                return
            root.providerActions = actions
            root.actionsLoading = false
            root.actionsProblem = problem
            root.refreshMenu()
        }
        function onDownloadSupportReady(id) {
            if (root.opened && id === root.itemId)
                root.refreshMenu()
        }
        function onCapabilitySupportChanged(accountId) {
            if (root.opened && !root.libraryContext)
                root.loadProviderActions()
        }
    }

    Connections {
        target: Libraries
        enabled: root.opened && root.libraryContext
        function onHiddenLibrariesChanged() {
            root.rebuildMenu()
            root.menuIndex = Math.max(0, Math.min(root.menuIndex, root.menuOptions.length - 1))
            Qt.callLater(root.positionMenu)
        }
        function onModelReset() {
            if (!root.showingHiddenLibraries)
                root.closeMenu()
        }
    }

    function loadProviderActions() {
        if (channelContext) {
            refreshMenu()
            return
        }
        providerActions = []
        actionsProblem = ""
        actionsLoading = true
        actionsRequest = Sources.requestItemActions(itemId, itemType, containerId, entryId)
        refreshMenu()
    }

    // The highlight stays on its action, wherever that is now.
    function refreshMenu() {
        if (!opened)
            return
        const row = menuIndex
        const action = menuOptions[row] ? menuOptions[row].action : ""
        rebuildMenu()
        const index = menuOptions.findIndex(option => option.action === action)
        menuIndex = index >= 0 ? index : clamp(row, 0, menuOptions.length - 1)
        Qt.callLater(positionMenu)
    }

    function clamp(value, minimum, maximum) {
        return Math.max(minimum, Math.min(maximum, value))
    }

    function seasonTitle() {
        return item && item.seasonNumber > 0 ? qsTr("Season %1").arg(item.seasonNumber) : qsTr("Season")
    }

    function favoriteOption() {
        return {
            action: "favorite",
            icon: favoriteState ? "favorite" : "favorite_border",
            label: favoriteState ? qsTr("Remove favourite") : qsTr("Add favourite"),
            checkable: true,
            checked: favoriteState
        }
    }

    function rebuildMenu() {
        const options = []
        // Under a thumb, what cannot be taken back goes to the end by itself.
        const last = []
        if (libraryContext) {
            if (showingHiddenLibraries) {
                for (const library of Libraries.hiddenLibraries) {
                    const origin = Sources.originOf(String(library.libraryId))
                    options.push({
                                     action: "unhide",
                                     libraryId: String(library.libraryId),
                                     icon: "visibility",
                                     label: qsTr("Show %1").arg(String(library.name || qsTr("library"))),
                                     reason: Sources.multipleSources && origin ? String(origin.serverName
                                                                                        || origin.providerName || "") :
                                                                                 ""
                                 })
                }
                if (options.length === 0)
                    options.push({
                                     action: "empty",
                                     icon: "check",
                                     label: qsTr("No hidden libraries"),
                                     enabled: false
                                 })
                options.push({
                                 action: "done",
                                 icon: "check",
                                 label: qsTr("Done")
                             })
            } else {
                if (context.row)
                    options.push({
                                     action: "moveLibrary",
                                     icon: "swap_horiz",
                                     label: qsTr("Move")
                                 })
                options.push({
                                 action: "hideLibrary",
                                 icon: "visibility_off",
                                 label: qsTr("Hide library")
                             })
                options.push({
                                 action: "hiddenLibraries",
                                 icon: "visibility",
                                 label: qsTr("Show hidden libraries")
                             })
            }
            menuOptions = options
            return true
        }
        if (channelContext) {
            if (item.playable)
                options.push({
                                 action: "play",
                                 icon: "play_arrow",
                                 label: qsTr("Play")
                             })
            if (actionable && Sources.userItemStateAvailable(itemId))
                options.push(favoriteOption())
            menuOptions = options
            return options.length > 0
        }
        const playKind = ItemActivation.playKind(item)
        if (playKind) {
            const resumable = ItemTypes.canResume(item)
            options.push({
                             action: "play",
                             icon: "play_arrow",
                             label: resumable ? qsTr("Resume") : qsTr("Play"),
                             checked: false
                         })
            // A show or season plays whichever episode is next.
            if (resumable && playKind === "item")
                options.push({
                                 action: "playFromStart",
                                 icon: "replay",
                                 label: qsTr("Play from beginning"),
                                 checked: false
                             })
        }
        if (continueWatchingContext && actionable)
            options.push({
                             action: "details",
                             icon: "description",
                             label: qsTr("Go to details"),
                             checked: false
                         })
        if (actionable) {
            const severalEpisodes = itemType === "Season" || itemType === "Series"
            if (queueable || itemType === "Series" || (itemType === "Season" && item.seriesId)) {
                options.push({
                                 action: "playNext",
                                 icon: "playlist_play",
                                 label: qsTr("Play next"),
                                 checked: false
                             })
                options.push({
                                 action: "addQueue",
                                 icon: "queue_music",
                                 label: qsTr("Add to queue"),
                                 checked: false
                             })
            }
            options.push(...ItemActivation.watchActions(item))
            if (item.seriesId && (itemType === "Season" || (itemType === "Episode" && item.seasonId)))
                options.push({
                                 action: "season",
                                 icon: "video_library",
                                 label: qsTr("Go to season"),
                                 checked: false
                             })
            options.push(favoriteOption())
            const fileItems = item && item.coveredItemIds ? item.coveredItemIds : []
            if (Downloads.supported && (queueable || severalEpisodes) && (Downloads.statusFor(itemId, fileItems).id || (
                                                                              Downloads.enabled
                                                                              && Sources.downloadOptions(itemId,
                                                                                                         itemType).length
                                                                              > 0)))
                options.push({
                                 action: "download",
                                 icon: "download",
                                 label: itemType === "Season" ? qsTr("Download season…") : itemType === "Series" ? qsTr(
                                                                                                                       "Download all episodes…") :
                                                                                                                   qsTr("Download…"),
                                 checked: false
                             })
            if (queueable && ["Movie", "Episode", "Audio", "AudioBook"].includes(itemType) && Sources.canDownloadInBrowser(
                        itemId))
                options.push({
                                 action: "browserDownload",
                                 icon: "open_in_new",
                                 label: qsTr("Download in browser"),
                                 checked: false
                             })
            if (editorContainerId && Sources.collectionEditingAvailable(editorContainerId))
                options.push({
                                 action: "collectionEditor",
                                 icon: "edit",
                                 label: qsTr("Manage items"),
                                 checked: false
                             })
            for (const action of providerActions) {
                const destructive = Metrics.mobileLayout && action.id === "delete"
                const list = destructive ? last : options
                list.push({
                              action: "provider:" + action.id,
                              destructive: destructive,
                              icon: action.icon || "more_horiz",
                              label: action.label,
                              enabled: action.enabled !== false,
                              reason: action.reason || "",
                              checked: false
                          })
            }
            if (actionsLoading || actionsProblem)
                options.push({
                                 action: "providerStatus",
                                 icon: "more_horiz",
                                 label: actionsLoading ? qsTr("Loading provider actions…") : actionsProblem,
                                 enabled: false
                             })
        }
        // Entries the row adds for its own place, such as a Home-only row's
        // See all and Hide: a remote or touch screen reaches them here.
        const rowActions = context && context.rowActions ? context.rowActions : []
        for (let index = 0; index < rowActions.length; ++index)
            options.push({
                             action: "row:" + index,
                             icon: String(rowActions[index].icon || "more_horiz"),
                             label: String(rowActions[index].label || ""),
                             checked: false
                         })
        // It cannot be undone, so it sits apart from the common entries.
        if (actionable && (inPlaylist || inCollection) && Sources.collectionEditingAvailable(containerId))
            (Metrics.mobileLayout ? last : options).push({
                                                             action: "removeEntry",
                                                             destructive: Metrics.mobileLayout,
                                                             icon: "remove_circle_outline",
                                                             label: inPlaylist ? qsTr("Remove from playlist") : qsTr(
                                                                                     "Remove from collection"),
                                                             checked: false
                                                         })
        if (itemType !== "Series" && itemType !== "Season" && item && (item.movieId || item.id || item.title || item.displayTitle
                                                                       || item.seriesName))
            options.push({
                             action: "info",
                             icon: "info",
                             label: qsTr("Media info"),
                             checked: false
                         })
        menuOptions = options.concat(last)
        return menuOptions.length > 0
    }

    function positionMenu() {
        if (menuPanel.sheet)
            return
        const edge = menuEdgeMargin
        let desiredX = Math.round((width - menuPanel.width) / 2)
        let desiredY = Math.round((height - menuPanel.height) / 2)
        if (anchorItem) {
            const anchor = anchorItem.mapToItem(root, 0, 0)
            desiredX = anchor.x + anchorItem.width - menuPanel.width
            let below = anchor.y + Math.min(anchorItem.height, menuRowHeight) + 8
            if (context.source === "liveChannels") {
                // A channel row can be as wide as the screen: start at its name.
                desiredX = anchor.x
                below = anchor.y + anchorItem.height + 8
            }
            desiredY = below + menuPanel.height <= height - edge ? below : anchor.y - menuPanel.height - 8
        }
        menuPanel.x = clamp(desiredX, edge, Math.max(edge, width - menuPanel.width - edge))
        menuPanel.y = clamp(desiredY, edge, Math.max(edge, height - menuPanel.height - edge))
    }

    function openForItem(nextItem, anchor, nextContext) {
        openedItem = nextItem || ({})
        context = nextContext || ({})
        ItemState.setMenuItem(context.source === "onNow" ? LiveTv.channelForProgramme(openedItem) : openedItem)
        anchorItem = anchor || null
        showingHiddenLibraries = Boolean(context.showHidden)
        providerActions = []
        actionsProblem = ""
        actionsLoading = true
        if (!rebuildMenu()) {
            ItemState.setMenuItem({})
            return false
        }
        menuIndex = 0
        backdropArmTimer.stop()
        backdropDismissArmed = !Boolean(context.deferBackdropDismissal)
        if (!backdropDismissArmed) {
            backdropArmTimer.interval = 450
            backdropArmTimer.restart()
        }
        opened = true
        if (!libraryContext)
            loadProviderActions()
        InputKeys.focus(menuList)
        Qt.callLater(positionMenu)
        return true
    }

    function finishOpeningGesture() {
        if (opened && !backdropDismissArmed) {
            backdropArmTimer.interval = 150
            backdropArmTimer.restart()
        }
    }

    function closeMenu() {
        if (!opened)
            return
        backdropArmTimer.stop()
        backdropDismissArmed = false
        opened = false
        if (!libraryContext && !channelContext)
            Sources.cancelItemActions()
        actionsRequest = -1
        providerActions = []
        openedItem = ({})
        ItemState.setMenuItem(openedItem)
        anchorItem = null
        context = ({})
        menuOptions = []
        closed()
    }

    function activateMenuIndex(index) {
        if (index < 0 || index >= menuOptions.length)
            return
        if (menuOptions[index].enabled === false)
            return
        const action = menuOptions[index].action
        if (libraryContext) {
            const libraryId = String(item.libraryId || "")
            if (action === "hiddenLibraries") {
                showingHiddenLibraries = true
                rebuildMenu()
                menuIndex = 0
                Qt.callLater(positionMenu)
                return
            }
            if (action === "unhide") {
                Libraries.showLibrary(String(menuOptions[index].libraryId))
                return
            }
            if (action === "moveLibrary") {
                const row = context.row
                closeMenu()
                Qt.callLater(() => {
                    if (row)
                        row.beginMoveById(libraryId)
                })
                return
            }
            if (action === "hideLibrary")
                Libraries.hideLibrary(libraryId)
            closeMenu()
            return
        }
        if (action === "play" || action === "playFromStart") {
            const target = channelContext ? openedItem : item
            ItemActivation.play(target, channelContext ? RoutePolicy.entryIdFor(target) : entryId, App, context.model,
                                Number(context.index || 0), action === "playFromStart")
        } else if (action === "details") {
            const index = RoutePolicy.modelIndexForItemId(context.model, itemId, context.index, entryId)
            const returnRoute = String(context.returnRoute || "home")
            if (index >= 0)
                shell.openDetailsAt(context.model, index, "resume", returnRoute)
            else
                shell.openDetailsRoute({
                                           model: context.model,
                                           itemId,
                                           itemType,
                                           title: item.title,
                                           seriesId: item.seriesId,
                                           seriesName: item.seriesName,
                                           seasonId: item.seasonId,
                                           source: "resume",
                                           returnRoute
                                       })
        } else if (action === "series") {
            const seriesId = String(item.seriesId || "")
            if (seriesId.length > 0)
                shell.openSeriesDetails(seriesId, String(item.seriesName || ""), String(context.returnRoute || "home"))
        } else if (action === "season") {
            const seasonId = itemType === "Season" ? itemId : String(item.seasonId || "")
            if (item.seriesId && seasonId)
                shell.openSeasonDetails(String(item.seriesId), seasonId, itemType === "Season" ? String(item.title
                                                                                                        || seasonTitle(
                                                                                                            )) : seasonTitle(
                                                                                                     ), String(
                                            item.seriesName || ""), String(context.returnRoute || "home"))
        } else if (action === "playNext") {
            ItemActivation.queue(App, item, true)
        } else if (action === "addQueue") {
            ItemActivation.queue(App, item, false)
        } else if (action === "played" || action === "clear") {
            ItemActivation.mark(item, action, ItemState)
        } else if (action === "favorite") {
            ItemState.setFavorite(itemId, !favoriteState)
        } else if (action === "browserDownload") {
            Sources.downloadInBrowser(itemId)
        } else if (action === "download") {
            shell.openDownloads(itemId, anchorItem, false, item)
        } else if (action === "removeEntry") {
            CollectionEditing.removeItem(containerId, itemId, entryId)
        } else if (action === "collectionEditor") {
            shell.openCollectionEditor(editorContainerId, itemType === "Playlist" || itemType === "BoxSet" ? String(
                                                                                                                 item.title
                                                                                                                 || "") : String(
                                                                                                                 context.containerTitle
                                                                                                                 || Browse.title
                                                                                                                 || ""))
        } else if (action.startsWith("provider:")) {
            Sources.runItemAction(action.slice(9), itemId, itemType, containerId, entryId)
        } else if (action === "info") {
            shell.openMediaInfo(item)
        } else if (action.startsWith("row:")) {
            const rowAction = (context.rowActions || [])[Number(action.slice(4))]
            closeMenu()
            if (rowAction && typeof rowAction.run === "function")
                rowAction.run()
            return
        }
        closeMenu()
    }

    function routeKey(key, phase, repeat) {
        return opened && menuList.routeKey(key, phase, repeat)
    }

    function activate() {
        if (opened)
            menuList.activate()
    }

    function back() {
        if (!opened)
            return false
        closeMenu()
        return true
    }

    MouseArea {
        anchors.fill: parent
        onClicked: if (root.backdropDismissArmed)
                       root.closeMenu()
    }

    Timer {
        id: backdropArmTimer
        repeat: false
        onTriggered: if (root.opened)
                         root.backdropDismissArmed = true
    }

    // A cheap lift off the page; a blurred shadow costs too much on a TV.
    Rectangle {
        x: menuPanel.x - Metrics.scaled(2)
        y: menuPanel.y + Metrics.scaled(6)
        width: menuPanel.width + Metrics.scaled(4)
        height: menuPanel.height
        radius: menuPanel.radius + Metrics.scaled(2)
        color: "#66000000"
        visible: menuPanel.visible && !menuPanel.sheet
    }

    PopupMenuPanel {
        id: menuPanel
        objectName: root.libraryContext ? "libraryContextMenuPanel" : "itemContextMenuPanel"
        width: root.menuPanelWidth
        open: root.opened
        openHeight: root.menuPanelHeight + sheetTitle.height
        border.color: Theme.borderStrong
        scroller: menuList
        dismissArmed: root.backdropDismissArmed
        onSheetDismissed: root.closeMenu()

        // A sheet has left what it is about behind, so it says it.
        AppText {
            id: sheetTitle
            objectName: "contextMenuTitle"
            anchors.left: parent.left
            anchors.right: parent.right
            anchors.leftMargin: Metrics.scaled(20)
            anchors.rightMargin: Metrics.scaled(20)
            visible: menuPanel.sheet && text.length > 0
            height: visible ? implicitHeight : 0
            bottomPadding: Metrics.scaled(12)
            color: Theme.textSecondary
            text: root.libraryContext ? String(root.item.name || "") : String(root.item.displayTitle || root.item.title
                                                                              || "")

            font.pixelSize: Metrics.bodySizePx + Metrics.scaled(1)
            font.weight: Font.DemiBold
            maximumLineCount: 1
            elide: Text.ElideRight

            Rectangle {
                anchors.left: parent.left
                anchors.right: parent.right
                anchors.bottom: parent.bottom
                height: 1
                color: Theme.border
            }
        }

        MenuListView {
            id: menuList
            objectName: "contextMenuList"
            anchors.fill: parent
            anchors.margins: 6
            anchors.topMargin: 6 + sheetTitle.height
            // A count, not the array: rows then outlive a rebuild, and none is
            // new under a resting pointer to take the highlight.
            model: root.menuOptions.length
            onDismissed: root.closeMenu()
            onAccepted: index => root.activateMenuIndex(index)

            delegate: MenuRow {
                required property int index
                readonly property var modelData: root.menuOptions[index] || ({})
                width: menuList.width
                label: modelData.label || ""
                iconName: modelData.icon || "more_horiz"
                checkable: Boolean(modelData.checkable)
                checked: Boolean(modelData.checked)
                destructive: Boolean(modelData.destructive)
                actionable: modelData.enabled !== false
                detail: modelData.reason || ""
                highlighted: ListView.isCurrentItem
                rowHeight: root.menuRowHeight
                compact: true
                onHovered: menuList.currentIndex = index
                onActivated: root.activateMenuIndex(index)
            }
        }
    }
}
