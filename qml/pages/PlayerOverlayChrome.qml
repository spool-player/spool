pragma ComponentBehavior: Bound

import QtQuick
import QtQuick.Layouts
import QtQml.Models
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
    readonly property real controlsRoom: y + backButtonBottom + (hud.shownHeight > 0 ? hud.shownHeight : hud.height) + dp(
                                             16)

    // The transport behind a modal TV menu would cover the lines below it.
    readonly property bool menuOverSubtitles: overlay.smartTvPlatform && menuDialog.visible
                                              && overlay.player.selectedSubtitleIndex > 0
    readonly property real controlsTop: y + hud.y
    readonly property real backButtonRight: backButton.x + backButton.width
    readonly property real backButtonTop: backButton.y
    readonly property real backButtonBottom: backButton.y + backButton.height
    // A floating menu leaves room below as well as above.
    readonly property rect subtitleMenu: {
        const tracks = overlay.menuKind === "audio" || overlay.menuKind === "subtitles"
        if (menuDialog.visible && (overlay.smartTvPlatform || (menuDialog.dropdown && tracks)))
            return Qt.rect(x + menuPanel.x, y + menuPanel.y, menuPanel.width, menuPanel.height)
        return Qt.rect(0, 0, 0, 0)
    }
    readonly property rect menuRoom: {
        if (menuPanel.sheetShown)
            return Qt.rect(0, y, overlay.width, overlay.height - y - menuPanel.height)
        if (menuDialog.visible && menuDialog.docked)
            return Qt.rect(0, 0, overlay.width - menuPanel.dockedWidth, overlay.height)
        return Qt.rect(0, 0, 0, 0)
    }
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

    function selectTimeRow(index) {
        menuList.currentIndex = index
        menuList.positionViewAtIndex(index, ListView.Contain)
    }

    function routeMenuKey(key, repeat) {
        if (overlay.menuKind === "goTo")
            overlay.firstDigit = -1
        if (InputKeys.isHorizontal(key) && menuList.currentItem?.stepperVisible) {
            menuList.currentItem.adjust(key === Qt.Key_Left ? -1 : 1)
            return true
        }
        return menuList.routeKey(key, "press", repeat)
    }

    function activateMenu() {
        menuList.activate()
    }

    // Whether a press here is the picture's rather than a control's or an open
    // panel's.
    function pictureAt(position) {
        return !overlay.audioSyncVisible && !overlay.subtitleSettingsVisible && !overlay.queuePanelVisible &&
                !overlay.chaptersPanelVisible && !overlay.browsePanelVisible && !overlay.isMenuOpen() &&
                !syncPlayMenuOpen && !containsControl(backButton, position) && !containsControl(hud, position) &&
                !containsControl(skipSegment, position) && !containsControl(upNextCard, position)
    }

    readonly property alias pullOffset: touchSurface.pullOffset
    function letGoOfPicture() {
        touchSurface.letGo()
    }

    PlayerTouchSurface {
        id: touchSurface
        // The whole panel, cut-out strips included, and beneath every control:
        // it takes each touch it is offered, so one on top would leave the
        // buttons dead.
        parent: root.parent
        anchors.fill: parent
        z: -1
        overlay: root.overlay
        levels: NativeWindow
        blockedAt: (x, y) => !root.pictureAt(mapToItem(root, x, y))
    }

    TapHandler {
        property bool surfaceTap: false
        acceptedButtons: Qt.LeftButton
        acceptedDevices: root.overlay.touchscreenControls ? PointerDevice.AllDevices & ~PointerDevice.TouchScreen :
                                                            PointerDevice.AllDevices
        onPressedChanged: {
            if (!pressed)
                return
            const overSegment = root.containsControl(skipSegment, point.position)
            const overUpNext = root.containsControl(upNextCard, point.position)
            surfaceTap = root.overlay.touchscreenControls && root.pictureAt(point.position)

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
        visible: root.overlay.controlsVisible && !root.overlay.audioSyncVisible && !root.overlay.audioOnly &&
                 !root.overlay.videoPlace.clear
        gradient: Gradient {
            GradientStop {
                position: 0
                color: Theme.overlayScrim
            }
            GradientStop {
                position: 1
                color: "transparent"
            }
        }
    }

    Rectangle {
        objectName: "playerHudShadow"
        anchors.left: parent.left
        anchors.right: parent.right
        anchors.bottom: parent.bottom
        anchors.bottomMargin: hud.queueSheet ? hud.anchors.bottomMargin - root.dp(8) : 0
        height: Math.min(parent.height - anchors.bottomMargin, Math.max(root.dp(420), hud.height + hud.anchors.bottomMargin
                                                                        - anchors.bottomMargin + root.dp(140)))
        visible: root.overlay.controlsVisible && !root.menuOverSubtitles && !root.overlay.audioOnly && (hud.queueSheet
                                                                                                        || !root.overlay.videoPlace.clear)
        opacity: root.overlay.audioSyncVisible ? 0.35 : 1
        gradient: Gradient {
            GradientStop {
                position: 0
                color: "transparent"
            }
            GradientStop {
                position: 0.28
                color: Theme.overlayScrim
            }
            GradientStop {
                position: 0.45
                color: Theme.overlayScrimMid
            }
            GradientStop {
                position: 1
                color: "#E0000000"
            }
        }
    }

    Rectangle {
        id: backButton
        objectName: "playerBackButton"
        readonly property bool focused: root.overlay.isControlsActive() && root.overlay.focusZone === "back"
                                        && Metrics.keyboardFocusActive
        readonly property bool highlighted: focused || (!root.overlay.modalOpen && backHover.hovered
                                                        && Metrics.pointerActive)
        anchors.left: parent.left
        anchors.top: parent.top
        anchors.margins: hud.compactHud ? Metrics.pageMarginPx : root.dp(40)
        width: Math.max(Metrics.touchTargetPx, root.dp(64))
        height: width
        radius: width / 2
        visible: root.overlay.controlsVisible
        color: highlighted ? Qt.tint(Theme.overlayPill, Qt.alpha(Theme.accent, 0.2)) : Theme.overlayPill
        border.width: highlighted ? Theme.focusBorderWidth : 1
        border.color: highlighted ? Theme.accent : Theme.overlayPillBorder
        antialiasing: true
        Accessible.role: Accessible.Button
        Accessible.name: root.overlay.arrowMinimizes ? qsTr("Minimize player") : qsTr("Back")
        Accessible.onPressAction: root.overlay.leavePlayback()

        MaterialIcon {
            anchors.centerIn: parent
            name: root.overlay.arrowMinimizes ? "expand_more" : "arrow_back"
            iconColor: Theme.textPrimary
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
        id: hoverPreviewItem
        timeline: seekBar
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
        hasCredits: App.upNextHasCredits
        onPlayNowRequested: App.playUpNext()
        onWatchCreditsRequested: App.watchUpNextCredits()
        canBrowse: root.overlay.canMinimize
        onBrowseRequested: {
            App.dismissUpNext()
            root.overlay.minimizeRequested()
        }
        onDismissed: App.dismissUpNext()
    }

    // One place for the reason the picture stopped. A local wait takes
    // precedence over the group's, and a playback failure has its own dialog.
    Item {
        id: playbackBusyBadge
        objectName: "playbackBusyBadge"
        readonly property bool buffering: root.overlay.showGroupStall || (root.overlay.hasPlayer
                                                                          && root.overlay.player.bufferingShown)
        readonly property bool busy: App.busy || buffering
        readonly property bool waiting: !busy && root.overlay.syncPlayWaiting
        readonly property string message: {
            if (App.busy)
                return App.busyText
            if (buffering)
                return qsTr("Buffering…")
            if (waiting)
                return qsTr("Waiting for the group")
            return root.overlay.showGroupPause ? qsTr("Group paused") : ""
        }

        // Keep the line above the controls and out of the lower subtitle area.
        // In a shallow window the clock gives up space before the words do.
        readonly property real limit: Math.min(root.height * 0.62, hud.visible ? hud.y + hudColumn.y - root.dp(12) :
                                                                                 root.height)
        readonly property rect notice: root.overlay.notice
        readonly property real topInset: notice.x < root.x + (root.width + Math.max(ground.width, root.dp(116))) / 2
                                         ? Math.max(0, notice.y + notice.height - root.y) : 0
        readonly property real room: limit - ground.height - root.dp(14)
        anchors.horizontalCenter: parent.horizontalCenter
        width: busy || waiting ? Math.max(0, Math.min(root.dp(116), room - topInset - root.dp(12))) : 0
        height: width
        y: Math.max(topInset, Math.min((root.height - height) / 2, room - height))
        visible: (topInset === 0 || room >= topInset) && (busy || waiting || root.overlay.showGroupPause) &&
                 !root.overlay.hasError && !(App.playProblem && App.playProblem.itemId)
        z: 21

        Rectangle {
            anchors.fill: parent
            radius: width / 2
            color: Theme.overlayFeedback
            border.width: 1
            border.color: Theme.borderStrong
        }

        Item {
            id: syncPlayWaitingIcon
            anchors.fill: parent
            visible: playbackBusyBadge.waiting

            MaterialIcon {
                anchors.centerIn: parent
                name: "schedule"
                iconColor: Theme.textPrimary
                iconSize: Math.round(parent.width * 0.71)
            }

            MaterialIcon {
                anchors.centerIn: parent
                anchors.horizontalCenterOffset: parent.width * 0.17
                anchors.verticalCenterOffset: parent.width * 0.13
                name: "play_arrow"
                iconColor: Theme.accent
                iconSize: Math.round(parent.width * 0.33)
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

        BusySpinner {
            anchors.centerIn: parent
            width: Math.min(root.dp(56), parent.width)
            height: width
            running: playbackBusyBadge.visible && playbackBusyBadge.busy
            visible: running
            color: Theme.accent
        }

        // The text lies over the picture, so it brings its own ground.
        OverlayPill {
            id: ground
            objectName: "playbackBusyGround"
            anchors.horizontalCenter: parent.horizontalCenter
            anchors.top: parent.bottom
            anchors.topMargin: root.dp(14)
            width: busyMessage.width + root.dp(36)
            height: busyMessage.height + root.dp(16)
            visible: playbackBusyBadge.message.length > 0
            overlay: true
            color: Theme.bgPanel

            AppText {
                id: busyMessage
                anchors.centerIn: parent
                width: Math.min(implicitWidth, root.width - root.dp(84))
                horizontalAlignment: Text.AlignHCenter
                wrapMode: playbackBusyBadge.busy ? Text.WordWrap : Text.NoWrap
                elide: playbackBusyBadge.busy ? Text.ElideNone : Text.ElideRight
                text: playbackBusyBadge.message
                color: Theme.textPrimary
                font.pixelSize: Platform.isTV ? Metrics.scaled(24) : root.dp(20)
                font.weight: Font.DemiBold
            }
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
        readonly property bool queueSheet: Boolean(root.overlay.queueSheetVisible)
        readonly property bool sidePanelOpen: !queueSheet && Boolean(root.overlay.sidePanelVisible
                                                                     || root.overlay.queuePanelVisible
                                                                     || root.overlay.browsePanelVisible
                                                                     || root.overlay.chaptersPanelVisible || (
                                                                         menuDialog.visible && menuDialog.docked))
        readonly property real sidePanelSpace: {
            if (!sidePanelOpen)
                return 0
            // Both reach the edge of the screen, past the inset this layer ends at.
            if (menuDialog.visible)
                return menuPanel.width - root.anchors.rightMargin
            if (Number(root.overlay.sidePanelOccupiedWidth) > 0)
                return Number(root.overlay.sidePanelOccupiedWidth) - root.anchors.rightMargin
            return root.overlay.queuePanelVisible || root.overlay.browsePanelVisible ? Number(
                                                                                           root.overlay.queuePanelWidth
                                                                                           || 0) + Metrics.pageMarginPx
                                                                                       + root.dp(14) : Number(
                                                                                           root.overlay.chaptersPanelWidth
                                                                                           || 0) + Metrics.pageMarginPx
                                                                                       + Metrics.scaled(14)
        }
        readonly property bool sheetCoversHud: sidePanelOpen && (parent.width - sidePanelSpace - baseSideMargin - root.dp(
                                                                     20)) < root.dp(180)
        anchors.left: parent.left
        anchors.right: parent.right
        anchors.bottom: parent.bottom
        anchors.leftMargin: sidePanelOpen ? baseSideMargin : sideMargin
        // Shorten beside any open right-hand sheet rather than sliding under it.
        // The seek bar and transport row already fill their width, so they narrow cleanly.
        anchors.rightMargin: sidePanelOpen ? Math.min(parent.width - anchors.leftMargin, Math.max(sideMargin,
                                                                                                  sidePanelSpace
                                                                                                  + root.dp(20))) :
                                             sideMargin
        // Make room for at least one scrollable row in a short window.
        readonly property bool tightDropdown: menuDialog.visible && menuDialog.dropdown && root.height
                                              < actionRow.implicitHeight + root.dp(210)
        anchors.bottomMargin: queueSheet ? Math.max(0, root.y + root.height - root.overlay.queueSheetTop) + root.dp(8) :
                                           tightDropdown ? root.dp(4) : compactHud ? Metrics.pageMarginPx : root.dp(52)
        height: Math.max(root.overlay.audioOnly ? root.dp(176) : root.dp(276), hudColumn.implicitHeight)
        visible: root.overlay.controlsVisible && !root.menuOverSubtitles && !sheetCoversHud &&
                 !root.overlay.queueCoversControls

        // Hidden, its rows count for nothing and it is lower. The queue that
        // hides it goes by the height it had; by the lower one the queue made
        // room again, showed it, and hid it again without end (320 x 640).
        property real shownHeight: 0
        onHeightChanged: if (visible)
                             shownHeight = height

        ColumnLayout {
            id: hudColumn
            objectName: "playerHudColumn"
            // Two rows of controls or an error bar need more than the fixed
            // height, so they grow upward from the foot instead.
            height: actionRow.singleRow && !hud.compactHud && !errorRow.visible ? parent.height : undefined
            anchors.left: parent.left
            anchors.right: parent.right
            anchors.bottom: parent.bottom
            // A title on its own sits closer to the clock beneath it; a
            // metadata line in between earns the wider gap.
            spacing: hud.tightDropdown ? 0 : metadataLine.visible ? root.dp(16) : root.dp(8)

            RowLayout {
                Layout.fillWidth: true
                // In a low window the heading is level with Back and starts beside it.
                Layout.leftMargin: backButton.visible && hud.y + hudColumn.y < root.backButtonBottom ? Math.max(0,
                                                                                                                root.backButtonRight
                                                                                                                + root.dp(
                                                                                                                    16) - hud.x) :
                                                                                                       0
                spacing: root.dp(20)
                // A short dropdown can share the heading's space, but Back
                // and the clock still need to be legible beside it.
                visible: !menuDialog.visible || !menuDialog.dropdown || root.height >= actionRow.implicitHeight
                         + root.dp(330)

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
                        visible: !root.overlay.audioOnly && (!root.overlay.episodeQueue || root.overlay.showEpisodeTitle)
                                 && text.length > 0

                        objectName: "playerTitle"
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
                        // Leave room above a two-row transport for Back and the wait sign.
                        visible: !root.overlay.audioOnly && root.overlay.overlayMetadataText.length > 0 && (
                                     !root.overlay.followsGroup || !playbackBusyBadge.visible || actionRow.singleRow
                                     || root.height >= actionRow.implicitHeight + root.dp(330))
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
                id: seekBar
                hoverPreview: hoverPreviewItem
                compact: hud.tightDropdown
                overlay: root.overlay
            }

            PlayerTransportBar {
                id: actionRow
                Layout.topMargin: metadataLine.visible || hud.tightDropdown ? 0 : root.dp(8)
                overlay: root.overlay
            }

            Surface {
                id: errorRow
                objectName: "playerErrorRow"
                readonly property int padding: root.dp(12)
                visible: root.overlay.hasError
                baseColor: Theme.errorPanel
                border.color: Qt.alpha(Theme.errorText, 0.35)
                Layout.fillWidth: hud.compactHud
                Layout.maximumWidth: hudColumn.width
                implicitWidth: errorContent.implicitWidth + padding * 2
                implicitHeight: errorContent.implicitHeight + padding * 2

                GridLayout {
                    id: errorContent
                    anchors.fill: parent
                    anchors.margins: errorRow.padding
                    columns: hud.compactHud ? 1 : 2
                    columnSpacing: root.dp(16)
                    rowSpacing: root.dp(10)

                    AppText {
                        objectName: "playerErrorText"
                        Layout.fillWidth: true
                        Layout.minimumWidth: 0
                        text: {
                            if (!root.overlay.hasError)
                                return ""
                            const error = root.overlay.player.errorText
                            return App.hasOneShotFiles ? qsTr(
                                                             "%1\nSpool can’t reopen this file. Open it again from the other app.").arg(
                                                             error) : error
                        }
                        color: Theme.errorText
                        opacity: root.overlay.retryingPlayback ? 0.6 : 1
                        font.pixelSize: root.dp(18)
                        wrapMode: Text.Wrap
                    }

                    RowLayout {
                        visible: root.overlay.retryingPlayback
                        spacing: root.dp(8)
                        BusySpinner {
                            Layout.preferredWidth: root.dp(20)
                            Layout.preferredHeight: root.dp(20)
                        }
                        AppText {
                            objectName: "playerRetryingLabel"
                            text: qsTr("Trying again…")
                            color: Theme.textPrimary
                            font.pixelSize: root.dp(18)
                            font.weight: Font.DemiBold
                        }
                    }

                    ActionButton {
                        objectName: "playerRetryButton"
                        visible: root.overlay.retryButtonVisible
                        Layout.fillWidth: hud.compactHud
                        kind: "primary"
                        text: qsTr("Try again")
                        focused: root.overlay.isControlsActive() && root.overlay.focusZone === "errorRetry"
                        onClicked: root.overlay.retryPlayback()
                    }
                }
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
        // Under a finger it stands where the queue does: at the right edge, or
        // as a sheet on a phone held upright.
        readonly property bool docked: root.overlay.touchscreenControls && !Metrics.sheetMenus

        Rectangle {
            anchors.fill: parent
            color: menuDialog.dropdown || root.overlay.touchscreenControls ? "transparent" : Theme.overlayScrim
            MouseArea {
                anchors.fill: parent
                onClicked: root.overlay.closeMenu()
            }
        }

        // Reading menuDialog.visible, menuKind and root size keeps the placement
        // bound to the moment the menu opens or the bar reflows.
        // TODO(ui): a binding that names six properties only to run again is a hand-made layout; see whether the menu
        // can anchor to its button and drop the mapToItem arithmetic.
        readonly property rect anchorButton: {
            void root.width
            void root.height
            void actionRow.singleRow
            void actionRow.y
            void hudColumn.y
            void hud.y
            if (!menuDialog.visible)
                return Qt.rect(0, 0, 0, 0)
            const target = actionRow.actionTarget(root.overlay.menuKind) || actionRow.actionTarget("debug")
            if (!target)
                return Qt.rect(0, 0, 0, 0)
            const origin = target.mapToItem(menuDialog, 0, 0)
            return Qt.rect(origin.x, origin.y, target.width, target.height)
        }

        readonly property real seekBarTop: {
            void root.width
            void root.height
            void hud.y
            void hud.height
            void seekBar.y
            void hudColumn.y
            if (!menuDialog.visible)
                return hud.y
            if (seekBar.visible)
                return seekBar.mapToItem(menuDialog, 0, 0).y
            return anchorButton.height > 0 ? anchorButton.y : hud.y
        }

        readonly property real dropdownBottom: {
            const buttonTop = anchorButton.height > 0 ? anchorButton.y : seekBarTop
            return Math.min(buttonTop, seekBarTop) - root.dp(10)
        }

        readonly property real dropdownInset: hud.tightDropdown ? root.dp(4) : root.dp(16)
        readonly property real dropdownMaxHeight: Math.max(0, dropdownBottom - dropdownInset)

        // Measure with the hinting AppText draws with: on Windows that makes
        // the text wider.
        FontMetrics {
            id: dropdownLabelFont
            font.family: Typography.sans
            font.hintingPreference: Typography.sansHinting
            font.pixelSize: Metrics.metaSizePx + 2
            font.weight: Font.DemiBold
        }

        FontMetrics {
            id: dropdownDetailFont
            font.family: Typography.sans
            font.hintingPreference: Typography.sansHinting
            font.pixelSize: Metrics.metaSizePx + (menuDialog.dropdown ? 1 : Metrics.scaled(1))
            font.weight: Font.Normal
        }

        readonly property real dropdownDesiredWidth: {
            if (!menuDialog.visible || !menuDialog.dropdown)
                return root.dp(340)
            const options = root.overlay.menuOptions || []
            const rowMargins = Metrics.scaled(20)
            const bodyMargins = root.dp(20)
            const checkWidth = Metrics.scaled(32)
            const scrollAllowance = menuScrollBar.implicitWidth
            const stepperW = Math.max(Metrics.touchTargetPx, Metrics.scaled(34)) * 2 + Math.max(Metrics.touchTargetPx,
                                                                                                Metrics.scaled(54))
                  + Metrics.scaled(12)
            let widest = root.overlay.menuKind === "goTo" ? Metrics.scaled(340) : root.dp(220)
            for (let i = 0; i < options.length; ++i) {
                const label = String(root.overlay.menuLabel(options[i]) || "")
                const detail = String(root.overlay.menuDetail(i) || "")
                const textW = Math.ceil(Math.max(dropdownLabelFont.advanceWidth(label), dropdownDetailFont.advanceWidth(
                                                     detail)))
                const action = root.overlay.debugAction(i)
                const hasStepper = action === "speed" || action === "volume"
                const needed = textW + rowMargins + bodyMargins + scrollAllowance + (hasStepper ? stepperW : checkWidth)
                      + root.dp(8)
                if (needed > widest)
                    widest = needed
            }
            // In the text's own unit: dp shrinks with the window and the labels do
            // not, so a dp limit could be narrower than the speed row.
            return Math.min(Metrics.scaled(440), widest)
        }

        PopupMenuPanel {
            id: menuPanel
            objectName: "playerOptionMenu"
            readonly property int automationRepeatFocusIndex: root.overlay.menuKind === "repeat"
                                                              ? menuList.currentIndex : -1
            readonly property real dockedWidth: root.overlay.queuePanelWidth + root.dp(28) + root.anchors.rightMargin
            open: root.overlay.menuKind.length > 0
            openHeight: menuBody.implicitHeight + menuBody.anchors.margins * 2
            // Outside this layer the menu would miss its conversion for HDR.
            host: root.overlay
            scroller: menuList
            sheetShare: 0.6
            scrimColor: root.overlay.fitsVideo ? "transparent" : "#99000000"
            onSheetDismissed: root.overlay.closeMenu()
            width: menuDialog.docked ? dockedWidth : Math.min(parent.width - root.dp(32), menuDialog.dropdown
                                                              ? menuDialog.dropdownDesiredWidth : root.dp(660))
            height: menuDialog.docked ? parent.height + root.anchors.topMargin + root.anchors.bottomMargin : Math.min(
                                            menuDialog.dropdown ? menuDialog.dropdownMaxHeight : (parent.height
                                                                                                  - root.dp(64)),
                                            openHeight)
            topLeftRadius: menuDialog.docked ? 0 : radius
            topRightRadius: topLeftRadius
            bottomLeftRadius: topLeftRadius
            bottomRightRadius: topLeftRadius
            border.width: menuDialog.docked ? 0 : 1
            // Centre on the button that opened it rather than hanging off the
            // screen edge, clamped so the panel stays inside a narrow window.
            x: {
                if (menuDialog.docked)
                    return parent.width + root.anchors.rightMargin - width
                if (!menuDialog.dropdown)
                    return (parent.width - width) / 2
                const button = menuDialog.anchorButton
                if (button.width <= 0)
                    return parent.width - width - root.dp(52)
                const centred = button.x + (button.width - width) / 2
                return Math.max(root.dp(16), Math.min(centred, parent.width - width - root.dp(16)))
            }
            y: {
                if (menuDialog.docked)
                    return -root.anchors.topMargin
                if (!menuDialog.dropdown)
                    return (parent.height - height) / 2
                return Math.max(menuDialog.dropdownInset, menuDialog.dropdownBottom - height)
            }
            baseColor: menuDialog.dropdown ? Theme.bgRaised : Theme.bgPanel

            ColumnLayout {
                id: menuBody
                anchors.fill: parent
                anchors.margins: menuDialog.dropdown ? root.dp(hud.tightDropdown ? 4 : 10) : root.dp(
                                                           root.overlay.touchscreenControls ? 14 : 20)
                anchors.topMargin: anchors.margins + (menuDialog.docked ? root.anchors.topMargin : 0)
                anchors.rightMargin: anchors.margins + (menuDialog.docked ? root.anchors.rightMargin : 0)
                anchors.bottomMargin: anchors.margins + (menuDialog.docked ? root.anchors.bottomMargin : 0)
                spacing: menuDialog.dropdown ? root.dp(6) : root.dp(12)

                PanelHeader {
                    Layout.fillWidth: true
                    visible: !menuDialog.dropdown
                    title: root.overlay.menuTitle()
                    closeVisible: root.overlay.touchscreenControls
                    onClosed: root.overlay.closeMenu()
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
                    Layout.preferredHeight: visible ? root.overlay.touchscreenControls ? contentHeight : Math.min(
                                                                                             contentHeight, root.dp(
                                                                                                 420)) : 0
                    visible: count > 0
                    model: root.overlay.menuOptions
                    // The list is a focus scope. Focus the row itself to leave its number editor.
                    onCurrentItemChanged: if (root.overlay.menuKind === "goTo")
                                              currentItem?.forceActiveFocus()
                    onDismissed: root.overlay.leaveMenu()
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

                    delegate: DelegateChooser {
                        role: "action"
                        DelegateChoice {
                            roleValue: "seekTime"
                            ActionButton {
                                width: menuList.width
                                height: Math.max(48, implicitHeight)
                                kind: "primary"
                                text: root.overlay.jumpLabel
                                focused: ListView.isCurrentItem && Metrics.keyboardFocusActive
                                onClicked: root.overlay.activateMenuItem(root.overlay.timeRows)
                            }
                        }
                        DelegateChoice {
                            delegate: menuList.optionRow
                        }
                    }
                    readonly property Component optionRow: MenuRow {
                        required property int index
                        required property var modelData
                        readonly property string rowDebugAction: root.overlay.debugAction(index)
                        width: Math.max(0, menuList.width - (menuScrollBar.visible && !menuScrollBar.touch
                                                             ? menuScrollBar.width : 0))
                        label: root.overlay.menuLabel(modelData)
                        detail: {
                            const full = root.overlay.menuDetail(index)
                            // Measure only after the menu has sized itself for the full label.
                            if (rowDebugAction === "quality" && root.overlay.player.conversionExplanation
                                    && dropdownDetailFont.advanceWidth(full) > width - Metrics.scaled(20))
                                return root.overlay.player.conversionExplanation
                            return full
                        }
                        detailObjectName: rowDebugAction === "repeat" ? "playerRepeatDetail" : rowDebugAction
                                                                        === "shuffle" ? "playerShuffleDetail" :
                                                                                        rowDebugAction === "sleep"
                                                                                        ? "playerSleepDetail" : ""
                        compact: menuDialog.dropdown
                        minimumRowHeight: {
                            if (!root.overlay.touchscreenControls)
                                return Metrics.touchTargetPx
                            // A phone on its side has room for few rows as it is.
                            const target = menuDialog.docked && root.overlay.height < 480 ? 48 : Math.max(48,
                                                                                                          Metrics.touchTargetPx)
                            // Account for MenuRow's vertical pill insets.
                            return stepperVisible ? Math.max(target, root.dp(48)) + Metrics.scaled(8) : target
                        }
                        labelElide: menuDialog.dropdown || root.overlay.menuKind === "version" ? Text.ElideMiddle :
                                                                                                 Text.ElideRight

                        checked: root.overlay.menuItemSelected(index)
                        Accessible.role: Accessible.MenuItem
                        Accessible.name: {
                            const parts = [label]
                            if (stepperVisible && stepperText.length > 0)
                                parts.push(stepperText)
                            if (detail.length > 0)
                                parts.push(detail)
                            return parts.join(", ")
                        }
                        Accessible.focusable: true
                        Accessible.focused: highlighted && visible
                        Accessible.checked: checked
                        highlighted: menuList.currentIndex === index
                        stepperDigits: root.overlay.menuKind === "goTo"
                        stepperVisible: stepperDigits || rowDebugAction === "speed" || rowDebugAction === "volume"
                        stepperEnabled: stepperDigits || (rowDebugAction === "speed" ? !root.overlay.syncPlayActive :
                                                                                       root.overlay.appVolumeAvailable)
                        stepperText: {
                            const player = root.overlay.player
                            if (stepperDigits)
                                return String(root.overlay.jumpTime[index]).padStart(2, "0")
                            if (rowDebugAction === "volume")
                                return Math.round(player?.volume ?? 100) + "%"
                            return root.overlay.formatPlaybackSpeed(root.overlay.chosenSpeed)
                        }
                        stepperEditText: stepperDigits ? stepperText : root.overlay.chosenSpeed.toFixed(2)
                        stepperEditable: stepperDigits ? !root.overlay.smartTvPlatform : rowDebugAction === "speed"
                                                         && root.overlay.desktopControlsAvailable
                        onStepperAccepted: text => {
                            if (stepperDigits)
                                return root.overlay.editTime(index, Number(text))
                            stepperInvalid = !root.overlay.applyPlaybackSpeedText(text)
                            if (!stepperInvalid)
                                forceActiveFocus()
                        }
                        onDecreaseRequested: adjust(-1)
                        onIncreaseRequested: adjust(1)
                        function adjust(step) {
                            menuList.currentIndex = index
                            forceActiveFocus()
                            stepperInvalid = false
                            if (stepperDigits)
                                root.overlay.editTime(index, root.overlay.jumpTime[index] + step)
                            else if (rowDebugAction === "volume")
                                root.overlay.adjustAppVolume(step)
                            else
                                root.overlay.adjustPlaybackSpeed(step)
                        }
                        // MenuRow paints hover separately. Scrolling or opening a
                        // submenu under a resting pointer must not move focus.
                        onActivated: {
                            menuList.currentIndex = index
                            if (stepperDigits)
                                root.overlay.firstDigit = -1
                            else
                                root.overlay.activateMenuItem(index)
                        }
                    }
                }
            }
        }
    }
}
