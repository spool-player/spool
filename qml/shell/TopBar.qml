pragma ComponentBehavior: Bound

import QtQuick
import QtQuick.Layouts
import "../theme"
import "../primitives"
import "../pages"
import "../pages/SourceActions.js" as SourceActions

// Horizontal navigation bar: primary routes on the left, watching together on
// the right when an account supports it. D-pad:
// Left/Right move between bar items, Down enters the content area, and pages
// return focus here by pressing Up at their top edge.
FocusScope {
    id: root
    property string currentRoute: "home"
    // Which edge of the shell the rail is fixed to. It moves to the bottom
    // where the viewport is narrow enough that the top of it is out of reach
    // of a thumb, and its vertical keys follow it.
    property string edge: "top"
    signal navigate(string route)
    property var shell
    property bool remoteMenuOpen: false
    readonly property bool menuOpen: groupMenuOpen || remoteMenuOpen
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

    // A rail cell is never narrower than the button inside it, so hit areas
    // tile with nothing dead between them on any pointer.
    readonly property int railCellWidth: Math.max(Metrics.scaled(50), Metrics.touchTargetPx)
    // A cell held empty at the trailing end for a control the shell places
    // itself (Open files), so it keeps the rail's spacing and background.
    property int trailingCells: 0
    readonly property real trailingCellCenterX: width - Metrics.scaled(14) - trailingCells * railCellWidth / 2

    // Index space: the rail's buttons, then the group button when shown.
    function lastIndex() {
        return railRepeater.count + (remoteVisible ? 1 : 0) + (groupVisible ? 1 : 0) - 1
    }

    function focusedIndex() {
        for (let i = 0; i < railRepeater.count; ++i) {
            const item = railRepeater.itemAt(i)
            if (item && item.hasButtonFocus())
                return i
        }
        return remoteButton.activeFocus ? railRepeater.count : groupButton.activeFocus ? lastIndex() : 0
    }

    function focusIndex(index) {
        const clamped = Math.max(0, Math.min(lastIndex(), index))
        if (remoteVisible && clamped === railRepeater.count) {
            InputKeys.focus(remoteButton)
            return
        }
        if (groupVisible && clamped === lastIndex()) {
            InputKeys.focus(groupButton)
            return
        }
        const item = railRepeater.itemAt(clamped)
        if (item)
            item.forceButtonFocus()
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

    function openGroupMenu() {
        if (!groupVisible)
            return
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
        if (restoreFocus !== false && groupVisible)
            InputKeys.focus(groupButton)
    }

    function containsGroupPoint(item, x, y) {
        if (groupButton.contains(groupButton.mapFromItem(item, x, y)))
            return true
        const menu = groupMenuLoader.item
        return Boolean(menu && menu.menuOpen && menu.contains(menu.mapFromItem(item, x, y)))
    }

    function activate() {
        const menu = groupMenuLoader.item
        if (menu && menu.menuOpen) {
            menu.activate()
            return
        }
        const index = focusedIndex()
        if (remoteMenuOpen && remoteMenuLoader.item) {
            remoteMenuLoader.item.activate()
            return
        }
        if (remoteVisible && index === railRepeater.count) {
            openRemoteMenu()
            return
        }
        if (groupVisible && index === lastIndex()) {
            openGroupMenu()
            return
        }
        const item = railRepeater.itemAt(index)
        if (item)
            navigate(item.route)
    }

    function back() {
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
                              closeGroupMenu(false)
                              closeRemoteMenu(false)
                          }

    function routeKey(key, phase, repeat) {
        if (remoteMenuOpen && remoteMenuLoader.item)
            return remoteMenuLoader.item.routeKey(key, phase, repeat)
        const menu = groupMenuLoader.item
        if (menu && menu.menuOpen)
            return menu.routeKey(key, phase, repeat)
        // The rail leaves towards wherever the content is, which is below it
        // on a page and above it once it has moved down within thumb reach.
        const towardsContent = root.edge === "bottom" ? Qt.Key_Up : Qt.Key_Down
        if (key === towardsContent) {
            contentRequested()
            return true
        }
        if (key === Qt.Key_Right) {
            focusIndex(focusedIndex() + 1)
            return true
        }
        if (key === Qt.Key_Left) {
            focusIndex(focusedIndex() - 1)
            return true
        }
        return InputKeys.isVertical(key)
    }

    TapHandler {
        acceptedButtons: Qt.LeftButton
        onTapped: eventPoint => {
            if (!root.containsGroupPoint(root, eventPoint.position.x, eventPoint.position.y))
                root.closeGroupMenu(false)
            if (root.remoteMenuOpen && !root.containsRemotePoint(root, eventPoint.position.x, eventPoint.position.y))
                root.closeRemoteMenu(false)
        }
    }

    Rectangle {
        anchors.fill: parent
        color: Theme.bgRaised
    }
    Rectangle {
        anchors.bottom: parent.bottom
        width: parent.width
        height: Theme.hoverBorderWidth
        color: Theme.border
    }

    RowLayout {
        anchors.fill: parent
        anchors.leftMargin: Metrics.scaled(14)
        anchors.rightMargin: Metrics.scaled(14)
        // Butted together, so the hit areas tile with nothing between them.
        // The separation the eye sees is padding inside each button, which
        // does not shrink what can be pressed.
        spacing: 0

        Repeater {
            id: railRepeater
            model: [
                {
                    label: "My Media",
                    route: "home",
                    icon: "home"
                },
                {
                    label: "Search",
                    route: "search",
                    icon: "search"
                },
                {
                    label: "Accounts",
                    route: "accounts",
                    icon: "switch_account"
                },
                {
                    label: "Settings",
                    route: "settings",
                    icon: "settings"
                }
            ]

            delegate: Item {
                id: railDelegate
                required property var modelData
                readonly property string route: modelData.route
                function forceButtonFocus() {
                    InputKeys.focus(button)
                }
                function hasButtonFocus() {
                    return button.activeFocus
                }
                Layout.preferredWidth: root.railCellWidth
                Layout.fillHeight: true

                IconButton {
                    id: button
                    readonly property bool attention: railDelegate.route === "accounts" && root.accountsNeedAttention
                    anchors.centerIn: parent
                    iconName: modelData.icon
                    accessibleName: attention ? modelData.label + ", needs attention" : modelData.label
                    railStyle: true
                    // The rail changes pages; the selection goes with them.
                    focusOnClick: false
                    selected: root.selectedRoute === modelData.route
                    onClicked: {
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
                        anchors.rightMargin: Metrics.scaled(7)
                        anchors.topMargin: Metrics.scaled(7)
                        color: Theme.pending
                        border.width: Theme.focusBorderWidth
                        border.color: Theme.bgRaised
                    }
                }
            }
        }

        Item {
            Layout.fillWidth: true
        }

        Item {
            visible: root.remoteVisible
            Layout.preferredWidth: visible ? root.railCellWidth : 0
            Layout.fillHeight: true
            IconButton {
                id: remoteButton
                anchors.centerIn: parent
                iconName: "cast"
                accessibleName: "Playback devices"
                railStyle: true
                selected: root.remoteMenuOpen || RemoteTargets.selectedTargetId.length > 0
                onClicked: root.remoteMenuOpen ? root.closeRemoteMenu(true) : root.openRemoteMenu()
            }
        }

        Item {
            visible: root.groupVisible
            Layout.alignment: Qt.AlignVCenter
            Layout.preferredWidth: visible ? root.railCellWidth : 0
            Layout.fillHeight: true

            IconButton {
                id: groupButton
                anchors.centerIn: parent
                iconName: "groups"
                accessibleName: "Watch together"
                railStyle: true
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
                    anchors.rightMargin: Metrics.scaled(7)
                    anchors.topMargin: Metrics.scaled(7)
                    color: Theme.accent
                    border.width: Theme.focusBorderWidth
                    border.color: Theme.bgRaised
                }
            }
        }

        Item {
            visible: root.trailingCells > 0
            Layout.preferredWidth: root.trailingCells * root.railCellWidth
            Layout.fillHeight: true
        }
    }

    Loader {
        id: groupMenuLoader
        objectName: "groupMenuLoader"
        width: Math.min(root.width - Metrics.scaled(28), Metrics.scaled(340))
        height: item ? item.preferredMenuHeight : 0
        // Avoid mutually exclusive anchors: cached QML can retain both during
        // edge changes and calculate a negative menu height.
        x: root.width - width - Metrics.scaled(14)
        y: root.edge === "bottom" ? -height - Metrics.scaled(6) : root.height + Metrics.scaled(6)
        z: 50
        active: root.groupVisible && root.groupMenuLoaded
        sourceComponent: GroupMenu {
            maximumHeight: root.parent ? Math.max(Metrics.scaled(160), root.parent.height - root.height - Metrics.scaled(
                                                      20)) : 0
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
        if (restoreFocus)
            InputKeys.focus(remoteButton)
    }
    function containsRemotePoint(item, x, y) {
        if (remoteButton.contains(remoteButton.mapFromItem(item, x, y)))
            return true
        const menu = remoteMenuLoader.item
        return Boolean(menu && menu.contains(menu.mapFromItem(item, x, y)))
    }
    Loader {
        id: remoteMenuLoader
        objectName: "remoteMenuLoader"
        active: root.remoteMenuOpen
        width: Math.min(root.width - Metrics.scaled(28), Metrics.scaled(560))
        height: Math.min(item ? item.preferredMenuHeight : Metrics.scaled(360), Math.max(Metrics.scaled(200), (root.parent
                                                                                                               ? root.parent.height :
                                                                                                                 Metrics.scaled(
                                                                                                                     720)) - root.height
                                                                                         - Metrics.scaled(20)))
        // Avoid mutually exclusive anchors: cached QML can retain both during
        // edge changes and calculate a negative menu height.
        x: root.width - width - Metrics.scaled(10)
        y: root.edge === "bottom" ? -height - Metrics.scaled(10) : root.height + Metrics.scaled(10)
        z: 50
        sourceComponent: RemoteControlPage {
            compact: true
            shell: root.shell
        }
        onLoaded: InputKeys.focus(item)
    }
}
