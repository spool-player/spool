pragma ComponentBehavior: Bound

import QtQuick
import QtQuick.Layouts
import "../theme"
import "../primitives"
import "../pages"
import "../pages/SourceActions.js" as SourceActions

// Horizontal navigation bar: primary routes on the left, optional utilities
// (Cast, Watch together, Open files) on the right. When even cells would fall
// below the touch floor, the optional utilities fold into one "More" cell.
FocusScope {
    id: root
    property string currentRoute: "home"
    // Which edge of the shell the rail is fixed to. It moves to the bottom
    // where the viewport is narrow enough that the top of it is out of reach
    // of a thumb, and its vertical keys follow it.
    property string edge: "top"
    // Down the left side of a tablet or an unfolded phone, where both thumbs
    // rest, rather than across it.
    readonly property bool sideways: edge === "left"
    readonly property bool atBottom: edge === "bottom"
    readonly property int labelSize: Math.max(11, Metrics.metaSizePx - Metrics.scaled(2))
    implicitHeight: atBottom ? Math.max(Metrics.touchTargetPx, Metrics.scaled(52) + Math.ceil(labelSize * 1.5)) :
                               Metrics.topBarHeightPx
    signal navigate(string route)
    property var shell
    property bool remoteMenuOpen: false
    property bool moreMenuOpen: false
    // Something is on this device or on its way here.
    property bool downloadsAvailable: false
    signal downloadsRequested
    property bool openFilesAvailable: false
    property bool openFilesEnabled: true
    signal openFilesRequested
    // What a menu for the entry above points at.
    readonly property Item openFilesAnchor: overflowToMore ? moreButton : openFilesButton
    readonly property real moreMenuHeight: moreMenuOpen ? moreMenuPanel.openHeight + Metrics.scaled(8) : 0
    readonly property bool menuOpen: groupMenuOpen || remoteMenuOpen || moreMenuOpen
    readonly property bool remoteVisible: RemoteTargets.available
    signal contentRequested

    readonly property bool groupMenuOpen: groupMenuLoader.item ? groupMenuLoader.item.menuOpen : false
    property bool groupMenuLoaded: false
    property bool groupMenuOpenPending: false
    readonly property bool groupVisible: ProviderCapabilities.groupPlayback
    onGroupVisibleChanged: if (!groupVisible) {
                               groupMenuOpenPending = false
                               groupMenuLoaded = false
                           }
    readonly property string selectedRoute: currentRoute === "libraryGrid" ? "home" : currentRoute
    // A source needs sign-in, reports a problem, or has an update waiting for
    // the viewer: the Accounts item wears a dot until that is dealt with.
    readonly property bool accountsNeedAttention: typeof Providers !== "undefined" && typeof Store !== "undefined"
                                                  && typeof Settings !== "undefined" && SourceActions.needsAttention(
                                                      Providers.accounts, Store.updates, Settings.value(
                                                          "providers/updates"))

    // A rail cell is never narrower than the button inside it on wide bars,
    // and shrinks evenly on narrow bars before folding trailing actions into
    // a single "More" cell once cells would fall below the touch floor.
    readonly property int railCellWidth: Math.max(Metrics.scaled(50), Metrics.touchTargetPx)
    readonly property int sideMargin: {
        const margin = Metrics.scaled(14)
        if (!atBottom)
            return margin
        const requiredCells = railRepeater.count + (secondaryCount > 0 ? 1 : 0)
        return Math.max(0, Math.min(margin, Math.floor((width - requiredCells * minCellWidth) / 2)))
    }
    readonly property real availableBarWidth: Math.max(0, (sideways ? height : width) - sideMargin * 2)
    readonly property int secondaryCount: [remoteVisible, groupVisible, downloadsAvailable, openFilesAvailable].filter(
        Boolean).length
    readonly property int allCellCount: railRepeater.count + secondaryCount
    readonly property int minCellWidth: Math.max(44, Metrics.touchTargetPx)
    readonly property bool overflowToMore: secondaryCount > 1 && availableBarWidth > 0 && availableBarWidth
                                           < allCellCount * minCellWidth
    // Downloads keep a button of their own beside More while one more fits.
    readonly property bool downloadsInBar: downloadsAvailable && (!overflowToMore || availableBarWidth >= (
                                                                      railRepeater.count + 2) * minCellWidth)
    readonly property int visibleCellCount: railRepeater.count + (!overflowToMore ? secondaryCount : downloadsInBar ? 2 :
                                                                                                                      1)
    readonly property int cellWidth: visibleCellCount > 0 && availableBarWidth > 0 ? Math.max(1, Math.min(railCellWidth,
                                                                                                          Math.floor(
                                                                                                              availableBarWidth
                                                                                                              / visibleCellCount))) :
                                                                                     railCellWidth
    readonly property int buttonSize: Math.min(cellWidth, Math.max(Metrics.touchTargetPx, Metrics.scaled(44)))

    // What the bar takes from the height a menu can have, and where a menu of
    // a given size opens beside it.
    readonly property real barDepth: sideways ? 0 : height
    readonly property real menuSpan: sideways && parent ? parent.width - width : width

    function menuX(menuWidth, margin) {
        return sideways ? width + Metrics.scaled(6) : width - menuWidth - margin
    }
    function menuY(menuHeight, gap) {
        return sideways ? Math.max(gap, height - menuHeight - gap) : edge === "bottom" ? -menuHeight - gap : height
                                                                                         + gap
    }

    readonly property var moreEntries: {
        const list = []
        if (remoteVisible)
            list.push({
                          "id": "remote",
                          "label": qsTr("Playback devices"),
                          "detail": RemoteTargets.selectedTargetId.length > 0 ? qsTr("Connected") : "",
                          "enabled": true
                      })
        if (groupVisible)
            list.push({
                          "id": "group",
                          "label": qsTr("Watch together"),
                          "detail": Group.enabled ? qsTr("Active") : "",
                          "enabled": true
                      })
        if (downloadsAvailable && !downloadsInBar)
            list.push({
                          "id": "downloads",
                          "label": qsTr("Downloads"),
                          "detail": "",
                          "enabled": true
                      })
        if (openFilesAvailable)
            list.push({
                          "id": "openFiles",
                          "label": qsTr("Open…"),
                          "detail": "",
                          "enabled": openFilesEnabled
                      })
        return list
    }

    onOverflowToMoreChanged: if (!overflowToMore && moreMenuOpen)
                                 closeMoreMenu(false)

    function trailingControls() {
        if (overflowToMore)
            return downloadsInBar ? [downloadsButton, moreButton] : [moreButton]
        const controls = []
        if (remoteVisible)
            controls.push(remoteButton)
        if (groupVisible)
            controls.push(groupButton)
        if (downloadsAvailable)
            controls.push(downloadsButton)
        if (openFilesAvailable)
            controls.push(openFilesButton)
        return controls
    }

    function lastIndex() {
        return railRepeater.count + trailingControls().length - 1
    }

    function focusedIndex() {
        for (let i = 0; i < railRepeater.count; ++i) {
            const item = railRepeater.itemAt(i)
            if (item && item.hasButtonFocus())
                return i
        }
        const trailing = trailingControls()
        for (let j = 0; j < trailing.length; ++j) {
            if (trailing[j].activeFocus)
                return railRepeater.count + j
        }
        return 0
    }

    function focusIndex(index) {
        const clamped = Math.max(0, Math.min(lastIndex(), index))
        if (clamped < railRepeater.count) {
            const item = railRepeater.itemAt(clamped)
            if (item)
                item.forceButtonFocus()
            return
        }
        const trailing = trailingControls()
        const target = trailing[clamped - railRepeater.count]
        if (target)
            InputKeys.focus(target)
    }

    function focusCurrent() {
        for (let i = 0; i < railRepeater.count; ++i) {
            const item = railRepeater.itemAt(i)
            if (item && item.route === selectedRoute) {
                item.forceButtonFocus()
                return
            }
        }
        focusIndex(0)
    }

    function openMoreMenu() {
        if (!overflowToMore || moreEntries.length === 0)
            return
        closeGroupMenu(false)
        closeRemoteMenu(false)
        moreMenuOpen = true
        moreMenuList.currentIndex = 0
        moreMenuList.clampEnabled()
        Qt.callLater(() => {
            if (moreMenuOpen)
                InputKeys.focus(moreMenuList)
        })
    }

    function closeMoreMenu(restoreFocus) {
        if (!moreMenuOpen)
            return
        moreMenuOpen = false
        if (restoreFocus !== false && overflowToMore)
            InputKeys.focus(moreButton)
    }

    function activateMoreEntry(index) {
        const entry = moreEntries[index]
        if (!entry || entry.enabled === false)
            return
        // Open returns to the bar when it closes; the list it hides cannot take that.
        closeMoreMenu(entry.id === "openFiles")
        if (entry.id === "remote")
            openRemoteMenu()
        else if (entry.id === "group")
            openGroupMenu()
        else if (entry.id === "downloads")
            downloadsRequested()
        else if (entry.id === "openFiles")
            openFilesRequested()
    }

    function containsMorePoint(item, x, y) {
        if (moreButton.visible && moreButton.contains(moreButton.mapFromItem(item, x, y)))
            return true
        return Boolean(moreMenuOpen && moreMenuPanel.contains(moreMenuPanel.mapFromItem(item, x, y)))
    }

    function openGroupMenu() {
        if (!groupVisible)
            return
        moreMenuOpen = false
        remoteMenuOpen = false
        if (!groupMenuLoader.item) {
            groupMenuOpenPending = true
            groupMenuLoaded = true
            return
        }
        groupMenuLoader.item.openMenu()
    }

    function closeGroupMenu(restoreFocus) {
        groupMenuOpenPending = false
        if (groupMenuLoader.item)
            groupMenuLoader.item.closeMenu()
        if (restoreFocus !== false) {
            if (overflowToMore)
                InputKeys.focus(moreButton)
            else if (groupVisible)
                InputKeys.focus(groupButton)
        }
    }

    function containsGroupPoint(item, x, y) {
        if (groupButton.visible && groupButton.contains(groupButton.mapFromItem(item, x, y)))
            return true
        const menu = groupMenuLoader.item
        return Boolean(menu && menu.menuOpen && menu.contains(menu.mapFromItem(item, x, y)))
    }

    function activate() {
        if (moreMenuOpen) {
            moreMenuList.activate()
            return
        }
        const menu = groupMenuLoader.item
        if (menu && menu.menuOpen) {
            menu.activate()
            return
        }
        if (remoteMenuOpen && remoteMenuLoader.item) {
            remoteMenuLoader.item.activate()
            return
        }
        const index = focusedIndex()
        if (index < railRepeater.count) {
            const item = railRepeater.itemAt(index)
            if (item)
                navigate(item.route)
            return
        }
        const target = trailingControls()[index - railRepeater.count]
        if (target === moreButton)
            openMoreMenu()
        else if (target === remoteButton)
            openRemoteMenu()
        else if (target === groupButton)
            openGroupMenu()
        else if (target === downloadsButton)
            downloadsRequested()
        else if (target === openFilesButton && openFilesEnabled)
            openFilesRequested()
    }

    function back() {
        if (moreMenuOpen) {
            closeMoreMenu(true)
            return true
        }
        if (remoteMenuOpen) {
            if (remoteMenuLoader.item && remoteMenuLoader.item.back())
                return true
            closeRemoteMenu(true)
            return true
        }
        if (!groupMenuOpen)
            return false
        closeGroupMenu()
        return true
    }

    onActiveFocusChanged: if (!activeFocus) {
                              closeMoreMenu(false)
                              closeGroupMenu(false)
                              closeRemoteMenu(false)
                          }

    function routeKey(key, phase, repeat) {
        if (moreMenuOpen)
            return moreMenuList.routeKey(key, phase, repeat)
        if (remoteMenuOpen && remoteMenuLoader.item)
            return remoteMenuLoader.item.routeKey(key, phase, repeat)
        const menu = groupMenuLoader.item
        if (menu && menu.menuOpen)
            return menu.routeKey(key, phase, repeat)
        // The rail leaves towards wherever the content is, which is below it
        // on a page and above it once it has moved down within thumb reach.
        const towardsContent = sideways ? Qt.Key_Right : root.edge === "bottom" ? Qt.Key_Up : Qt.Key_Down
        if (key === towardsContent) {
            contentRequested()
            return true
        }
        if (key === (sideways ? Qt.Key_Down : Qt.Key_Right)) {
            focusIndex(focusedIndex() + 1)
            return true
        }
        if (key === (sideways ? Qt.Key_Up : Qt.Key_Left)) {
            focusIndex(focusedIndex() - 1)
            return true
        }
        return sideways ? InputKeys.isHorizontal(key) : InputKeys.isVertical(key)
    }

    TapHandler {
        acceptedButtons: Qt.LeftButton
        onTapped: eventPoint => {
            if (root.moreMenuOpen && !root.containsMorePoint(root, eventPoint.position.x, eventPoint.position.y))
                root.closeMoreMenu(false)
            if (!root.containsGroupPoint(root, eventPoint.position.x, eventPoint.position.y))
                root.closeGroupMenu(false)
            if (root.remoteMenuOpen && !root.containsRemotePoint(root, eventPoint.position.x, eventPoint.position.y))
                root.closeRemoteMenu(false)
        }
    }

    // With a menu open, a finger anywhere else puts it away and does nothing
    // more, as on any handset. The handler takes a touch before the area does.
    MouseArea {
        objectName: "menuShield"
        x: -root.x
        y: -root.y
        width: root.parent ? root.parent.width : 0
        height: root.parent ? root.parent.height : 0
        z: 20
        visible: root.menuOpen && Metrics.coarsePointer
        onClicked: root.closeMenus()

        TapHandler {
            acceptedDevices: PointerDevice.TouchScreen
            gesturePolicy: TapHandler.ReleaseWithinBounds
            onTapped: root.closeMenus()
        }
    }

    function closeMenus() {
        closeMoreMenu(false)
        closeGroupMenu(false)
        closeRemoteMenu(false)
    }

    Rectangle {
        anchors.fill: parent
        color: Theme.bgRaised
    }
    Rectangle {
        anchors.bottom: parent.bottom
        anchors.right: parent.right
        width: root.sideways ? Theme.hoverBorderWidth : parent.width
        height: root.sideways ? parent.height : Theme.hoverBorderWidth
        color: Theme.border
    }

    component Cell: Item {
        property bool shown: true
        visible: shown
        Layout.fillWidth: root.atBottom
        Layout.preferredWidth: root.sideways ? root.width : shown ? root.cellWidth : 0
        Layout.preferredHeight: root.sideways ? root.cellWidth : -1
        Layout.fillHeight: !root.sideways
        Layout.minimumHeight: 0
        Layout.maximumHeight: root.sideways ? root.cellWidth : root.height
    }

    component RailButton: IconButton {
        id: control
        property string caption: accessibleName
        anchors.centerIn: parent
        width: root.atBottom ? parent.width : root.buttonSize
        height: root.atBottom ? parent.height : Math.min(parent.height, root.buttonSize)
        railStyle: true
        // Keep the pill around the glyph while the entire cell takes taps.
        bottomPadding: root.atBottom ? label.implicitHeight + Metrics.scaled(5) : 0
        bottomInset: bottomPadding
        // Room for the keyboard's ring, which is drawn outside the pill.
        topPadding: root.atBottom ? Metrics.scaled(4) + 1 : 0
        topInset: topPadding
        leftInset: root.atBottom ? Math.max(0, (width - Metrics.scaled(56)) / 2) : 0
        rightInset: leftInset

        AppText {
            id: label
            visible: root.atBottom
            anchors.bottom: parent.bottom
            anchors.bottomMargin: Metrics.scaled(5)
            width: parent.width
            text: root.atBottom ? control.caption : ""
            font.pixelSize: root.labelSize
            horizontalAlignment: Text.AlignHCenter
            maximumLineCount: 1
            elide: Text.ElideRight
            color: control.iconColor
            Accessible.ignored: true
        }
    }

    GridLayout {
        anchors.fill: parent
        anchors.leftMargin: root.sideways ? 0 : root.sideMargin
        anchors.rightMargin: anchors.leftMargin
        anchors.topMargin: root.sideways ? root.sideMargin : 0
        anchors.bottomMargin: anchors.topMargin
        columns: root.sideways ? 1 : -1
        // Butted together, so the hit areas tile with nothing between them.
        // The separation the eye sees is padding inside each button, which
        // does not shrink what can be pressed.
        columnSpacing: 0
        rowSpacing: 0

        Repeater {
            id: railRepeater
            model: [
                {
                    label: qsTr("Home"),
                    route: "home",
                    icon: "home"
                },
                {
                    label: qsTr("Search"),
                    route: "search",
                    icon: "search"
                },
                {
                    label: qsTr("Accounts"),
                    route: "accounts",
                    icon: "switch_account"
                },
                {
                    label: qsTr("Settings"),
                    route: "settings",
                    icon: "settings"
                }
            ]

            delegate: Cell {
                id: railDelegate
                required property var modelData
                readonly property string route: modelData.route
                function forceButtonFocus() {
                    InputKeys.focus(button)
                }
                function hasButtonFocus() {
                    return button.activeFocus
                }

                RailButton {
                    id: button
                    readonly property bool attention: railDelegate.route === "accounts" && root.accountsNeedAttention
                    caption: modelData.label
                    iconName: modelData.icon
                    accessibleName: attention ? qsTr("%1, needs attention").arg(modelData.label) : modelData.label
                    // The rail changes pages; the selection goes with them.
                    focusOnClick: false
                    selected: root.selectedRoute === modelData.route
                    onClicked: {
                        root.closeMoreMenu(false)
                        root.closeGroupMenu(false)
                        root.closeRemoteMenu(false)
                        root.navigate(modelData.route)
                    }

                    Rectangle {
                        objectName: "attentionDot"
                        visible: button.attention
                        width: Metrics.scaled(9)
                        height: width
                        radius: width / 2
                        anchors.right: parent.right
                        anchors.top: parent.top
                        anchors.rightMargin: parent.rightInset + Metrics.scaled(7)
                        anchors.topMargin: Metrics.scaled(7)
                        color: Theme.pending
                        border.width: Metrics.scaled(2)
                        border.color: Theme.bgRaised
                    }
                }
            }
        }

        Item {
            visible: !root.atBottom
            Layout.fillWidth: !root.sideways
            Layout.fillHeight: root.sideways
            Layout.minimumWidth: 0
        }

        Cell {
            shown: !root.overflowToMore && root.remoteVisible
            RailButton {
                id: remoteButton
                caption: qsTr("Cast")
                iconName: "cast"
                accessibleName: qsTr("Playback devices")
                selected: root.remoteMenuOpen || RemoteTargets.selectedTargetId.length > 0
                onClicked: root.remoteMenuOpen ? root.closeRemoteMenu(true) : root.openRemoteMenu()
            }
        }

        Cell {
            shown: !root.overflowToMore && root.groupVisible

            RailButton {
                id: groupButton
                iconName: "groups"
                accessibleName: qsTr("Watch together")
                // The glyph's figures sit inside a wide, short box, so at the
                // rail's ratio it read smaller than its neighbours.
                iconRatio: 0.62
                selected: root.groupMenuOpen
                onClicked: root.groupMenuOpen ? root.closeGroupMenu(false) : root.openGroupMenu()

                Rectangle {
                    visible: Group.enabled
                    width: Metrics.scaled(9)
                    height: width
                    radius: width / 2
                    anchors.right: parent.right
                    anchors.top: parent.top
                    anchors.rightMargin: parent.rightInset + Metrics.scaled(7)
                    anchors.topMargin: Metrics.scaled(7)
                    color: Theme.accent
                    border.width: Metrics.scaled(2)
                    border.color: Theme.bgRaised
                }
            }
        }

        Cell {
            shown: root.downloadsInBar

            RailButton {
                id: downloadsButton
                objectName: "shellDownloads"
                iconName: "download"
                accessibleName: qsTr("Downloads")
                onClicked: root.downloadsRequested()
            }
        }

        Cell {
            shown: !root.overflowToMore && root.openFilesAvailable

            RailButton {
                id: openFilesButton
                objectName: "shellOpenFiles"
                iconName: "folder_open"
                accessibleName: qsTr("Open…")
                enabled: root.openFilesEnabled
                onClicked: root.openFilesRequested()
            }
        }

        Cell {
            shown: root.overflowToMore

            RailButton {
                id: moreButton
                objectName: "navMoreButton"
                iconName: "more_horiz"
                accessibleName: qsTr("More")
                selected: root.moreMenuOpen || root.groupMenuOpen || root.remoteMenuOpen
                onClicked: root.moreMenuOpen ? root.closeMoreMenu(false) : root.openMoreMenu()

                Rectangle {
                    visible: Group.enabled || RemoteTargets.selectedTargetId.length > 0
                    width: Metrics.scaled(9)
                    height: width
                    radius: width / 2
                    anchors.right: parent.right
                    anchors.top: parent.top
                    anchors.rightMargin: parent.rightInset + Metrics.scaled(7)
                    anchors.topMargin: Metrics.scaled(7)
                    color: Theme.accent
                    border.width: Metrics.scaled(2)
                    border.color: Theme.bgRaised
                }
            }
        }
    }

    PopupMenuPanel {
        id: moreMenuPanel
        objectName: "navMoreMenuPanel"
        open: root.moreMenuOpen
        width: Math.min(root.menuSpan - root.sideMargin * 2, Metrics.scaled(280))
        openHeight: Math.min(moreMenuList.contentHeight + Metrics.scaled(16), root.parent ? Math.max(Metrics.scaled(120),
                                                                                                     root.parent.height
                                                                                                     - root.barDepth
                                                                                                     - Metrics.scaled(
                                                                                                         20)) : Metrics.scaled(
                                                                                                280))
        x: Math.max(root.sideMargin, root.menuX(width, root.sideMargin))
        y: root.menuY(height, Metrics.scaled(6))
        z: 50
        scroller: moreMenuList
        onSheetDismissed: root.closeMoreMenu(true)

        MenuListView {
            id: moreMenuList
            objectName: "navMoreMenuList"
            anchors.fill: parent
            anchors.margins: Metrics.scaled(8)
            entries: root.moreEntries
            entryKey: entry => entry.id
            onDismissed: root.closeMoreMenu(true)
            onAccepted: index => root.activateMoreEntry(index)

            delegate: MenuRow {
                required property int index
                required property var modelData
                width: moreMenuList.width
                label: String(modelData.label || "")
                detail: String(modelData.detail || "")
                enabled: modelData.enabled !== false
                compact: true
                highlighted: moreMenuList.currentIndex === index
                onHovered: moreMenuList.currentIndex = index
                onActivated: {
                    moreMenuList.currentIndex = index
                    root.activateMoreEntry(index)
                }
            }
        }
    }

    Loader {
        id: groupMenuLoader
        objectName: "groupMenuLoader"
        visible: active
        width: Math.min(root.menuSpan - Metrics.scaled(28), Metrics.scaled(340))
        height: item ? item.preferredMenuHeight : 0
        // Avoid mutually exclusive anchors: cached QML can retain both during
        // edge changes and calculate a negative menu height.
        x: root.menuX(width, Metrics.scaled(14))
        y: root.menuY(height, Metrics.scaled(6))
        z: 50
        active: root.groupVisible && root.groupMenuLoaded
        sourceComponent: GroupMenu {
            maximumHeight: root.parent ? Math.max(Metrics.scaled(160), root.parent.height - root.barDepth
                                                  - Metrics.scaled(20)) : 0
            onRequestClose: root.closeGroupMenu()
        }
        onLoaded: {
            if (root.groupMenuOpenPending) {
                root.groupMenuOpenPending = false
                item.openMenu()
            }
        }
    }
    function openRemoteMenu() {
        moreMenuOpen = false
        closeGroupMenu(false)
        remoteMenuOpen = true
        Qt.callLater(() => {
            if (remoteMenuLoader.item)
                InputKeys.focus(remoteMenuLoader.item)
        })
    }
    function closeRemoteMenu(restoreFocus) {
        if (!remoteMenuOpen)
            return
        remoteMenuOpen = false
        if (restoreFocus) {
            if (overflowToMore)
                InputKeys.focus(moreButton)
            else if (remoteVisible)
                InputKeys.focus(remoteButton)
        }
    }
    function containsRemotePoint(item, x, y) {
        if (remoteButton.visible && remoteButton.contains(remoteButton.mapFromItem(item, x, y)))
            return true
        const menu = remoteMenuLoader.item
        return Boolean(menu && menu.contains(menu.mapFromItem(item, x, y)))
    }
    Loader {
        id: remoteMenuLoader
        objectName: "remoteMenuLoader"
        active: root.remoteMenuOpen
        visible: active
        width: Math.min(root.menuSpan - Metrics.scaled(28), Metrics.scaled(560))
        height: Math.min(item ? item.preferredMenuHeight : Metrics.scaled(360), Math.max(Metrics.scaled(200), (root.parent
                                                                                                               ? root.parent.height :
                                                                                                                 Metrics.scaled(
                                                                                                                     720)) - root.barDepth
                                                                                         - Metrics.scaled(20)))
        // Avoid mutually exclusive anchors: cached QML can retain both during
        // edge changes and calculate a negative menu height.
        x: root.menuX(width, Metrics.scaled(10))
        y: root.menuY(height, Metrics.scaled(10))
        z: 50
        sourceComponent: RemoteControlPage {
            compact: true
            shell: root.shell
        }
        onLoaded: InputKeys.focus(item)
    }
}
