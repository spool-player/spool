pragma ComponentBehavior: Bound

import QtQuick
import QtQuick.Layouts
import Spool
import "../theme"
import "../primitives"
import "../shell" as Shell

Item {
    id: root

    required property var overlay
    readonly property bool syncPlayMenuOpen: syncPlayMenu.item ? syncPlayMenu.item.menuOpen : false
    readonly property var overflowUtilityActions: actionRow.overflowActions
    readonly property var overflowTransportActions: actionRow.overflowTransportActions
    readonly property real hudReservedHeight: hud.visible ? hud.height + hud.anchors.bottomMargin + root.dp(16) : 0
    property alias upNext: upNextCard
    property int lastPointerX: -1
    property int lastPointerY: -1

    function containsControl(control, position) {
        return control.visible && control.contains(control.mapFromItem(root, position.x, position.y))
    }

    function dp(value) {
        return overlay ? overlay.dp(value) : Math.round(value)
    }
    // Where the pointer was last seen, so movement can be told from mere
    // presence. Seeding it without acting is what makes a pointer that is
    // simply already there -- because the chrome appeared underneath it, or
    // because it was left on the seek bar -- count as nothing.
    function notePointer(position) {
        lastPointerX = Math.round(position.x)
        lastPointerY = Math.round(position.y)
    }

    // A person using the controls moves the pointer. A pointer resting on
    // them does not, and must not renew the hide timer: an overlay raised by
    // somebody scrubbing on another device would otherwise stay up for as
    // long as the pointer happened to be sitting over it. The threshold
    // absorbs the sub-pixel jitter a still hand and a scaled surface produce.
    function pointerMoved(position) {
        const x = Math.round(position.x)
        const y = Math.round(position.y)
        if (lastPointerX < 0 || lastPointerY < 0) {
            notePointer(position)
            return false
        }
        if (Math.abs(x - lastPointerX) < 2 && Math.abs(y - lastPointerY) < 2)
            return false
        lastPointerX = x
        lastPointerY = y
        return true
    }

    function handlePointerMove(position) {
        if (pointerMoved(position))
            overlay.showControlsFromPointer()
    }

    // The row a deferred resetMenu() is about to highlight. Until it lands,
    // that row is the menu's current one, not whatever the list shows.
    property int pendingMenuIndex: -1

    function menuCurrentIndex() {
        return pendingMenuIndex >= 0 ? pendingMenuIndex : menuList.currentIndex
    }

    function resetMenu(index) {
        pendingMenuIndex = Math.max(0, index)
        Qt.callLater(function () {
            pendingMenuIndex = -1
            menuList.currentIndex = menuList.count > 0 ? Math.min(index, menuList.count - 1) : -1
            menuList.clampEnabled()
            if (menuList.currentIndex >= 0)
                menuList.positionViewAtIndex(menuList.currentIndex, ListView.Contain)
        })
    }

    function openSyncPlayMenu() {
        if (!syncPlayMenu.item)
            return
        root.overlay.syncPlay.refreshGroups()
        syncPlayMenu.item.openMenu()
    }

    function closeSyncPlayMenu() {
        if (syncPlayMenu.item)
            syncPlayMenu.item.closeMenu()
    }

    function routeSyncPlayMenuKey(key, repeat) {
        return syncPlayMenu.item ? syncPlayMenu.item.routeKey(key, "press", repeat) : false
    }

    function activateSyncPlayMenu() {
        if (syncPlayMenu.item)
            syncPlayMenu.item.activate()
    }

    function routeMenuKey(key, repeat) {
        if (overlay.debugAction(menuList.currentIndex) === "speed" && InputKeys.isHorizontal(key)) {
            overlay.adjustPlaybackSpeed(key === Qt.Key_Left ? -1 : 1)
            return true
        }
        return menuList.routeKey(key, "press", repeat)
    }

    function activateMenu() {
        menuList.activate()
    }

    TapHandler {
        property bool surfaceTap: false
        acceptedButtons: Qt.LeftButton
        onPressedChanged: {
            if (!pressed)
                return
            const overSegment = root.containsControl(skipSegment, point.position)
            const overUpNext = root.containsControl(upNextCard, point.position)
            surfaceTap = root.overlay.touchscreenControls && !root.overlay.audioSyncVisible &&
                    !root.overlay.subtitleSettingsVisible && !root.overlay.queuePanelVisible &&
                    !root.overlay.chaptersPanelVisible && !root.overlay.browsePanelVisible && !root.overlay.isMenuOpen(
                        ) && !root.syncPlayMenuOpen && !root.containsControl(backButton, point.position) && !root.containsControl(
                        hud, point.position) && !overSegment && !overUpNext

            if (root.overlay.touchscreenControls || overSegment || overUpNext)
                return
            if (root.syncPlayMenuOpen) {
                // The menu's PopupShield keeps presses inside it from reaching
                // this handler, so a press here is outside the menu. The
                // syncplay button toggles via its own handler.
                const syncTarget = actionRow.actionTarget("syncplay")
                if (!syncTarget || !root.containsControl(syncTarget, point.position))
                    root.overlay.closeMenu()
                return
            }
            root.overlay.showControlsFromPointer()
        }
        onTapped: {
            if (!surfaceTap)
                return
            if (root.overlay.controlsVisible)
                root.overlay.hideControls()
            else
                root.overlay.showControlsFromPointer()
        }
    }
    HoverHandler {
        acceptedDevices: PointerDevice.Mouse | PointerDevice.TouchPad
        // Entering is presence, not use: it only records where the pointer
        // is. Point changes are where actual movement shows up.
        onHoveredChanged: if (hovered)
                              root.notePointer(point.position)
        onPointChanged: if (hovered)
                            root.handlePointerMove(point.position)
    }
    WheelHandler {
        target: null
        acceptedDevices: PointerDevice.Mouse | PointerDevice.TouchPad
        onWheel: event => root.overlay.adjustVolumeFromWheel(event)
    }

    Rectangle {
        anchors.left: parent.left
        anchors.right: parent.right
        anchors.top: parent.top
        height: root.dp(150)
        visible: root.overlay.controlsVisible && !root.overlay.audioSyncVisible && !root.overlay.audioOnly
        gradient: Gradient {
            GradientStop {
                position: 0
                color: "#99000000"
            }
            GradientStop {
                position: 1
                color: "transparent"
            }
        }
    }

    Rectangle {
        anchors.left: parent.left
        anchors.right: parent.right
        anchors.bottom: parent.bottom
        height: root.dp(360)
        visible: root.overlay.controlsVisible && !root.overlay.audioOnly
        opacity: root.overlay.audioSyncVisible ? 0.35 : 1
        gradient: Gradient {
            GradientStop {
                position: 0
                color: "transparent"
            }
            GradientStop {
                position: 1
                color: Theme.overlayScrimStrong
            }
        }
    }

    Rectangle {
        id: backButton
        readonly property bool focused: root.overlay.isControlsActive() && root.overlay.focusZone === "back"
        readonly property bool highlighted: focused || backHover.hovered
        anchors.left: parent.left
        anchors.top: parent.top
        anchors.margins: hud.compactHud ? Metrics.pageMarginPx : root.dp(40)
        width: Math.max(Metrics.touchTargetPx, root.dp(64))
        height: width
        radius: width / 2
        visible: root.overlay.controlsVisible
        color: highlighted ? Qt.alpha(Theme.accent, 0.2) : "transparent"
        border.width: highlighted ? Theme.focusBorderWidth : 0
        border.color: Theme.accent
        Accessible.role: Accessible.Button
        Accessible.name: root.overlay.canMinimize ? qsTr("Minimize player") : qsTr("Back")
        Accessible.onPressAction: root.overlay.leavePlayback()

        MaterialIcon {
            anchors.centerIn: parent
            name: root.overlay.canMinimize ? "expand_more" : "arrow_back"
            iconColor: backButton.highlighted ? Theme.textPrimary : Theme.textSecondary
            iconSize: root.dp(34)
        }

        HoverHandler {
            id: backHover
        }

        TapHandler {
            onTapped: root.overlay.leavePlayback()
        }
    }

    PlayerTrickplayPreview {
        overlay: root.overlay
    }

    PlayerSkipSegmentCard {
        id: skipSegment
        overlay: root.overlay
        anchors.right: parent.right
        anchors.rightMargin: hud.compactHud ? Metrics.pageMarginPx : root.dp(36)
        anchors.bottom: parent.bottom
        anchors.bottomMargin: upNextCard.visible ? upNextCard.anchors.bottomMargin + upNextCard.height + root.dp(12) :
                                                   hud.visible ? Math.max(root.dp(12), Math.min(root.height - height
                                                                                                - root.dp(12),
                                                                                                hud.height
                                                                                                + hud.anchors.bottomMargin
                                                                                                + root.dp(12))) :
                                                                 root.dp(40)
    }

    PlayerUpNextOverlay {
        id: upNextCard
        anchors.right: parent.right
        anchors.bottom: parent.bottom
        anchors.rightMargin: root.dp(24)
        anchors.bottomMargin: Math.min(parent.height * 0.55, parent.height - hud.y + root.dp(8))
        width: Math.max(0, Math.min(implicitWidth, parent.width - 2 * anchors.rightMargin))
        visible: root.overlay.upNextVisible
        z: 31
        uiScale: root.overlay.uiScale
        navigationFocused: root.overlay.focusZone === "upNext"
        episodeTitle: App.upNextItem.title
        episodeCode: App.upNextEpisodeCode
        artworkUrl: visible && App.upNextItem.movieId ? Art.url(App.upNextItem, "landscape", root.dp(320)) : ""
        remainingSeconds: App.upNextRemainingSeconds
        progress: App.upNextProgress
        onPlayNowRequested: App.playUpNext()
        onWatchCreditsRequested: App.watchUpNextCredits()
        onDismissed: App.dismissUpNext()
    }

    Item {
        id: syncPlayWaitingIcon

        anchors.centerIn: parent
        width: root.dp(116)
        height: width
        visible: root.overlay.syncPlayWaiting
        z: 20

        Rectangle {
            anchors.fill: parent
            radius: width / 2
            color: "#C9161616"
            border.width: 1
            border.color: Theme.borderStrong
        }

        MaterialIcon {
            anchors.centerIn: parent
            name: "schedule"
            iconColor: Theme.textPrimary
            iconSize: root.dp(82)
        }

        MaterialIcon {
            anchors.centerIn: parent
            anchors.horizontalCenterOffset: root.dp(20)
            anchors.verticalCenterOffset: root.dp(15)
            name: "play_arrow"
            iconColor: Theme.accent
            iconSize: root.dp(38)
        }

        SequentialAnimation on opacity {
            running: syncPlayWaitingIcon.visible && !Theme.reducedMotion
            loops: Animation.Infinite
            NumberAnimation {
                from: 1
                to: 0.58
                duration: 650
            }
            NumberAnimation {
                from: 0.58
                to: 1
                duration: 650
            }
        }
    }

    // The shell's busy overlay stands down while the player owns the screen, so
    // a restart that keeps the player up — a quality change — needs to say so
    // here, in the same badge SyncPlay waits behind.
    Item {
        id: playbackBusyBadge

        anchors.centerIn: parent
        width: root.dp(116)
        height: width
        visible: App.busy && !syncPlayWaitingIcon.visible
        z: 21

        Rectangle {
            anchors.fill: parent
            radius: width / 2
            color: "#C9161616"
            border.width: 1
            border.color: Theme.borderStrong
        }

        BusySpinner {
            anchors.centerIn: parent
            width: root.dp(56)
            height: width
            running: playbackBusyBadge.visible
            color: Theme.accent
        }

        AppText {
            anchors.horizontalCenter: parent.horizontalCenter
            anchors.top: parent.bottom
            anchors.topMargin: root.dp(14)
            visible: App.busyText.length > 0
            text: App.busyText
            color: Theme.textSecondary
            font.pixelSize: root.dp(20)
            font.weight: Font.DemiBold
        }
    }

    Item {
        id: hud
        objectName: "playerHud"
        readonly property bool compactHud: Metrics.lane(parent.width) === "compact"
        readonly property real baseSideMargin: compactHud ? Metrics.pageMarginPx : root.dp(52)
        // Video runs the chrome the full width of the picture it belongs to.
        // Audio sets it under the record instead, narrow and centred, which
        // symmetric margins do without fighting the left and right anchors.
        readonly property real sideMargin: root.overlay.audioOnly ? Math.max(baseSideMargin, (parent.width - root.dp(
                                                                                                  860)) / 2) :
                                                                    baseSideMargin
        anchors.left: parent.left
        anchors.right: parent.right
        anchors.bottom: parent.bottom
        anchors.leftMargin: sideMargin
        // Shorten beside the queue rather than sliding under it. The seek bar
        // and transport row already fill their width, so they simply narrow.
        anchors.rightMargin: sideMargin + (root.overlay.queuePanelVisible ? root.overlay.queuePanelWidth + root.dp(24) :
                                                                            root.overlay.chaptersPanelVisible
                                                                            ? root.overlay.chaptersPanelWidth + root.dp(
                                                                                  24) : 0)
        anchors.bottomMargin: compactHud ? Metrics.pageMarginPx : root.dp(52)
        height: Math.max(root.overlay.audioOnly ? root.dp(176) : root.dp(276), hudColumn.implicitHeight)
        visible: root.overlay.controlsVisible

        ColumnLayout {
            id: hudColumn
            // Two rows of controls need more than the fixed height, so they
            // grow upward from the foot instead.
            height: actionRow.singleRow && !hud.compactHud ? parent.height : undefined
            anchors.left: parent.left
            anchors.right: parent.right
            anchors.bottom: parent.bottom
            // A title on its own sits closer to the clock beneath it; a
            // metadata line in between earns the wider gap.
            spacing: metadataLine.visible ? root.dp(16) : root.dp(8)

            RowLayout {
                Layout.fillWidth: true
                spacing: root.dp(20)

                ColumnLayout {
                    Layout.fillWidth: true
                    spacing: metadataLine.visible ? root.dp(6) : 0
                    // Whole pixels: a line's natural height carries a fraction
                    // from the font's metrics, and the line under it inherits
                    // that as its offset. The television rasterizes text with
                    // the platform's own hinting, which has nothing to give a
                    // glyph landing half a pixel down.
                    AppText {
                        Layout.fillWidth: true
                        Layout.preferredHeight: visible ? Math.ceil(implicitHeight) : 0
                        visible: !root.overlay.audioOnly && (!root.overlay.episodeQueue
                                                             || root.overlay.showEpisodeTitle)

                        text: root.overlay.overlayTitle
                        color: Theme.textPrimary
                        font.pixelSize: root.dp(40)
                        font.weight: Font.Bold
                        maximumLineCount: 1
                        elide: Text.ElideRight
                    }

                    AppText {
                        id: metadataLine
                        Layout.fillWidth: true
                        Layout.preferredHeight: visible ? Math.ceil(implicitHeight) : 0
                        visible: !root.overlay.audioOnly && root.overlay.overlayMetadataText.length > 0
                        text: root.overlay.overlayMetadataText
                        color: Theme.textSecondary
                        font.pixelSize: root.dp(22)
                        font.weight: Font.DemiBold
                        maximumLineCount: 1
                        elide: Text.ElideRight
                    }
                }
            }

            PlayerSeekBar {
                overlay: root.overlay
            }

            PlayerTransportBar {
                id: actionRow
                Layout.topMargin: metadataLine.visible ? 0 : root.dp(8)
                overlay: root.overlay
            }

            AppText {
                Layout.fillWidth: true
                visible: root.overlay.hasPlayer && root.overlay.player.errorText.length > 0
                text: root.overlay.hasPlayer ? root.overlay.player.errorText : ""
                color: Theme.errorText
                font.pixelSize: root.dp(18)
                wrapMode: Text.Wrap
            }
        }
    }

    // The group menu exists only for a source with SyncPlay; the loader keeps
    // its bindings from ever running otherwise.
    Loader {
        id: syncPlayMenu
        readonly property real edgeMargin: root.dp(16)
        readonly property real spaceAboveHud: Math.max(0, hud.y - root.dp(18) - edgeMargin)
        // Stay above the transport when there is room for a heading and row.
        // Very short windows let the menu cover the HUD so its list stays usable.
        readonly property real menuMaximumHeight: Math.min(Metrics.scaled(520), spaceAboveHud >= Metrics.controlHeightPx
                                                           * 2 ? spaceAboveHud : Math.max(0, root.height - edgeMargin
                                                                                          * 2))

        width: Math.max(0, Math.min(root.dp(420), root.width - edgeMargin * 2))
        x: Math.max(edgeMargin, root.width - width - root.dp(52))
        y: Math.max(edgeMargin, hud.y - height - root.dp(18))
        z: 55
        active: root.overlay.syncPlay !== null
        sourceComponent: Shell.GroupMenu {
            maximumHeight: syncPlayMenu.menuMaximumHeight
            onRequestClose: root.overlay.closeMenu()
        }
    }

    PlayerAudioSyncPanel {
        overlay: root.overlay
    }

    // A TV shows this as a modal sheet in the middle of the screen, where the
    // heading is the only thing naming what the remote is pointed at. A
    // desktop opens it from a button that is still on screen, so the same menu
    // belongs under that button as a dropdown and the heading is redundant.
    Item {
        id: menuDialog
        anchors.fill: parent
        visible: root.overlay.menuKind.length > 0
        z: 50

        readonly property bool dropdown: root.overlay.desktopControlsAvailable

        Rectangle {
            anchors.fill: parent
            color: menuDialog.dropdown ? "transparent" : "#99000000"
            MouseArea {
                anchors.fill: parent
                onClicked: root.overlay.closeMenu()
            }
        }

        // Reading menuDialog.visible keeps the placement bound to the moment
        // the menu opens, when the button it hangs from has settled.
        readonly property rect settingsButton: {
            const target = actionRow.actionTarget("debug")
            if (!menuDialog.visible || !target)
                return Qt.rect(0, 0, 0, 0)
            const origin = target.mapToItem(menuDialog, 0, 0)
            return Qt.rect(origin.x, origin.y, target.width, target.height)
        }

        Surface {
            id: menuPanel
            objectName: "playerOptionMenu"
            readonly property int automationRepeatFocusIndex: root.overlay.menuKind === "repeat"
                                                              ? menuList.currentIndex : -1
            width: Math.min(parent.width - root.dp(32), root.dp(menuDialog.dropdown ? 340 : 660))
            height: Math.min(parent.height - root.dp(64), menuBody.implicitHeight + menuBody.anchors.margins * 2)
            // Centre on the button rather than hanging off the screen edge,
            // clamped so the panel stays inside a narrow window.
            x: {
                if (!menuDialog.dropdown)
                    return (parent.width - width) / 2
                const button = menuDialog.settingsButton
                if (button.width <= 0)
                    return parent.width - width - root.dp(52)
                const centred = button.x + (button.width - width) / 2
                return Math.max(root.dp(16), Math.min(centred, parent.width - width - root.dp(16)))
            }
            y: {
                if (!menuDialog.dropdown)
                    return (parent.height - height) / 2
                const button = menuDialog.settingsButton
                const bottom = button.height > 0 ? button.y : hud.y
                return Math.max(root.dp(16), bottom - height - root.dp(10))
            }
            elevated: true
            clip: true
            baseColor: menuDialog.dropdown ? Theme.bgRaised : Theme.bgPanel

            PopupShield {}

            ColumnLayout {
                id: menuBody
                anchors.fill: parent
                anchors.margins: menuDialog.dropdown ? root.dp(10) : root.dp(20)
                spacing: menuDialog.dropdown ? root.dp(6) : root.dp(12)

                AppText {
                    Layout.fillWidth: true
                    Layout.preferredHeight: visible ? implicitHeight : 0
                    visible: !menuDialog.dropdown
                    text: root.overlay.menuTitle()
                    color: Theme.textPrimary
                    font.pixelSize: Metrics.titleSizePx
                    font.weight: Font.DemiBold
                }

                AppText {
                    Layout.fillWidth: true
                    Layout.preferredHeight: visible ? implicitHeight : 0
                    visible: menuList.count === 0
                    text: root.overlay.menuPlaceholder()
                    color: Theme.textMuted
                    font.pixelSize: Metrics.bodySizePx
                }

                MenuListView {
                    id: menuList
                    Layout.fillWidth: true
                    Layout.fillHeight: true
                    Layout.minimumHeight: 0
                    Layout.preferredHeight: visible ? Math.min(contentHeight, root.dp(420)) : 0
                    visible: count > 0
                    model: root.overlay.menuOptions
                    onDismissed: root.overlay.closeMenu()
                    onAccepted: index => root.overlay.activateMenuItem(index)

                    ListScrollBar {
                        id: menuScrollBar
                        parent: menuList
                        anchors.top: parent.top
                        anchors.right: parent.right
                        anchors.bottom: parent.bottom
                        width: implicitWidth
                        flickable: menuList
                        z: 2
                    }

                    delegate: MenuRow {
                        required property int index
                        required property var modelData
                        width: Math.max(0, menuList.width - (menuScrollBar.visible ? menuScrollBar.width : 0))
                        label: root.overlay.menuLabel(modelData)
                        detail: root.overlay.menuDetail(index)
                        detailObjectName: root.overlay.debugAction(index) === "repeat" ? "playerRepeatDetail" :
                                                                                         root.overlay.debugAction(
                                                                                             index) === "sleep"
                                                                                         ? "playerSleepDetail" : ""
                        compact: menuDialog.dropdown || root.overlay.touchscreenControls
                        checked: root.overlay.menuItemSelected(index)
                        Accessible.role: Accessible.MenuItem
                        Accessible.name: detail ? label + ", " + detail : label
                        Accessible.focusable: true
                        Accessible.focused: highlighted && visible
                        Accessible.checked: checked
                        Accessible.onPressAction: root.overlay.activateMenuItem(index)
                        highlighted: menuList.currentIndex === index
                        stepperVisible: root.overlay.debugAction(index) === "speed"
                        stepperEnabled: !root.overlay.syncPlayActive
                        stepperText: root.overlay.formatPlaybackSpeed(root.overlay.player.effectivePlaybackSpeed)
                        stepperEditText: Number(root.overlay.player.effectivePlaybackSpeed || 1).toFixed(2)
                        stepperEditable: stepperVisible && root.overlay.desktopControlsAvailable
                        onStepperAccepted: text => {
                            stepperInvalid = !root.overlay.applyPlaybackSpeedText(text)
                            if (!stepperInvalid)
                                menuList.forceActiveFocus()
                        }
                        onDecreaseRequested: {
                            menuList.currentIndex = index
                            root.overlay.adjustPlaybackSpeed(-1)
                        }
                        onIncreaseRequested: {
                            menuList.currentIndex = index
                            root.overlay.adjustPlaybackSpeed(1)
                        }
                        onHovered: menuList.currentIndex = index
                        onActivated: {
                            menuList.currentIndex = index
                            root.overlay.activateMenuItem(index)
                        }
                    }
                }
            }
        }
    }
}
