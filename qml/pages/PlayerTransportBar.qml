pragma ComponentBehavior: Bound

import QtQuick
import QtQuick.Layouts
import "../theme"
import "../primitives"

Item {
    id: root
    objectName: "playerTransportBar"

    required property var overlay
    readonly property bool showVolumeSlider: Settings.values["playback/showVolumeSlider"] !== false
    readonly property int baseSpacing: overlay.dp(8)
    readonly property int fullTarget: overlay.actionTargetSize
    readonly property int minTargetSize: Math.max(Metrics.touchTargetPx, 48)
    readonly property int minSpacing: 4
    // Two rows have room for full-size targets, so both rows keep the floor.
    readonly property int stackedTarget: Math.max(fullTarget, minTargetSize)
    // The audio cluster may tighten a little to stay on one row, as it always has.
    readonly property int singleRowMinimum: overlay.audioOnly ? Math.max(Metrics.touchTargetPx, Math.round(fullTarget
                                                                                                           * 0.9)) : fullTarget
    readonly property int iconVolumeWidth: overlay.desktopControlsAvailable ? minTargetSize : 0
    readonly property int fullVolumeWidth: overlay.desktopControlsAvailable && showVolumeSlider ? overlay.dp(254) :
                                                                                                  iconVolumeWidth
    readonly property real singleRowRequiredWidth: {
        const tCount = (overlay.transportActions || []).length
        const uCount = (overlay.utilityActions || []).length
        const tWidth = tCount * singleRowMinimum + Math.max(0, tCount - 1) * baseSpacing
        const uWidth = uCount * singleRowMinimum + Math.max(0, uCount - 1) * baseSpacing
        const volPart = overlay.desktopControlsAvailable ? (fullVolumeWidth + baseSpacing) : 0
        const gapPart = overlay.audioOnly ? (overlay.dp(40) + 2 * baseSpacing) : (3 * baseSpacing)
        return tWidth + uWidth + volPart + gapPart
    }
    readonly property bool singleRow: width <= 0 || width >= singleRowRequiredWidth

    // Progressive fit for the utility row when the transport splits onto two rows:
    // shrink targets evenly down to the touch/pointer floor, then collapse the
    // volume slider to its icon-only form, then fold lowest-priority utilities
    // (Watch together, Chapters, Queue) into the settings menu.
    readonly property var utilityPlan: {
        const avail = Math.max(0, root.width)
        const allUtilities = overlay.utilityActions || []
        const hasVol = overlay.desktopControlsAvailable
        const rowGap = avail < 320 ? minSpacing : Math.max(minSpacing, baseSpacing)
        if (singleRow || avail <= 0) {
            return {
                "compactVolume": false,
                "overflowActions": [],
                "targetSize": fullTarget,
                "spacing": baseSpacing
            }
        }
        function fits(count, targetW, volW) {
            const items = count + (hasVol ? 1 : 0)
            const gaps = Math.max(0, items - 1) * rowGap
            return count * targetW + (hasVol ? volW : 0) + gaps <= avail
        }
        function targetFor(count, volW) {
            if (count <= 0)
                return stackedTarget
            const items = count + (hasVol ? 1 : 0)
            const gaps = Math.max(0, items - 1) * rowGap
            const per = Math.floor((avail - (hasVol ? volW : 0) - gaps) / count)
            return Math.max(minTargetSize, Math.min(stackedTarget, per))
        }

        if (fits(allUtilities.length, minTargetSize, fullVolumeWidth)) {
            return {
                "compactVolume": false,
                "overflowActions": [],
                "targetSize": targetFor(allUtilities.length, fullVolumeWidth),
                "spacing": rowGap
            }
        }

        const volW = hasVol ? iconVolumeWidth : 0
        if (fits(allUtilities.length, minTargetSize, volW)) {
            return {
                "compactVolume": true,
                "overflowActions": [],
                "targetSize": targetFor(allUtilities.length, volW),
                "spacing": rowGap
            }
        }

        const overflowOrder = ["browse", "syncplay", "chapters", "queue"]
        const overflow = []
        let remaining = allUtilities.length
        for (let i = 0; i < overflowOrder.length; ++i) {
            const candidate = overflowOrder[i]
            if (allUtilities.indexOf(candidate) < 0)
                continue
            overflow.push(candidate);
            --remaining
            if (fits(remaining, minTargetSize, volW)) {
                return {
                    "compactVolume": true,
                    "overflowActions": overflow,
                    "targetSize": targetFor(remaining, volW),
                    "spacing": rowGap
                }
            }
        }

        // On the narrowest desktop Live view, put volume and mute in
        // settings just as on phones. Keep Guide and the track buttons.
        if (hasVol)
            overflow.push("volume")
        return {
            "compactVolume": true,
            "overflowActions": overflow,
            "targetSize": minTargetSize,
            "spacing": minSpacing
        }
    }
    readonly property var overflowActions: utilityPlan.overflowActions
    // Chapter skips go first when the transport row is short of room: the
    // chapter list still reaches every chapter.
    readonly property var overflowTransportActions: {
        const actions = overlay.transportActions || []
        if (singleRow || width <= 0 || actions.length * minTargetSize + (actions.length - 1) * minSpacing <= width)
            return []
        return actions.filter(action => action === "prevChapter" || action === "nextChapter")
    }
    readonly property int transportCount: (overlay.transportActions || []).length - overflowTransportActions.length
    readonly property int transportSpacing: {
        const count = transportCount
        if (singleRow || count <= 1 || root.width <= 0)
            return baseSpacing
        return Math.max(minSpacing, Math.min(baseSpacing, Math.floor((root.width - count * minTargetSize) / (count
                                                                                                             - 1))))
    }
    readonly property int transportTargetSize: {
        const count = transportCount
        if (singleRow || count <= 0 || root.width <= 0)
            return fullTarget
        const gaps = Math.max(0, count - 1) * transportSpacing
        const per = Math.floor((root.width - gaps) / count)
        return Math.max(minTargetSize, Math.min(stackedTarget, per))
    }

    Layout.fillWidth: true
    Layout.minimumWidth: 0
    Layout.preferredHeight: singleRow ? singleRowLayout.implicitHeight : stackedColumn.implicitHeight
    implicitHeight: Layout.preferredHeight

    function actionTarget(action) {
        const utilities = overlay.barUtilityActions || overlay.utilityActions || []
        const uIndex = utilities.indexOf(action)
        if (uIndex >= 0) {
            const repeater = singleRow ? singleUtilityRepeater : stackedUtilityRepeater
            return repeater.itemAt(uIndex)
        }
        const transports = overlay.barTransportActions || overlay.transportActions || []
        const tIndex = transports.indexOf(action)
        if (tIndex >= 0) {
            const repeater = singleRow ? singleTransportRepeater : stackedTransportRepeater
            return repeater.itemAt(tIndex)
        }
        return null
    }

    readonly property bool modalBlocked: Boolean(overlay.modalOpen)

    component ActionTarget: Rectangle {
        id: targetRoot
        required property string action
        property int targetSize: root.fullTarget
        objectName: action === "debug" ? "playerSettingsButton" : action === "guide" ? "playerGuideButton" : action === "browse"
                                                                                       ? "playerBrowseButton" : ""
        readonly property int globalIndex: root.overlay.barActions.indexOf(action)
        enabled: globalIndex >= 0
        readonly property bool focused: root.overlay.isControlsActive() && root.overlay.focusZone === "actions"
                                        && root.overlay.actionIndex === globalIndex && Metrics.keyboardFocusActive
        readonly property bool selected: action === "syncplay" && root.overlay.syncPlayMenuOpen
        readonly property bool modalBlocked: root.modalBlocked
        readonly property bool emphasized: focused || selected || (!modalBlocked && hover.hovered
                                                                   && Metrics.pointerActive)
        Accessible.role: Accessible.Button
        Accessible.name: root.overlay.actionTooltip(action)
        Accessible.focusable: enabled
        Accessible.focused: focused
        Accessible.onPressAction: {
            root.overlay.controlsVisible = true
            root.overlay.focusZone = "actions"
            root.overlay.actionIndex = targetRoot.globalIndex
            root.overlay.activateAction()
        }
        readonly property string tooltip: Settings.playerControlTooltipsEnabled && !waitingForSyncPlay
                                          ? root.overlay.actionTooltip(action) : ""
        readonly property bool waitingForSyncPlay: action === "pause" && root.overlay.syncPlayWaiting
        readonly property string badge: !root.overlay.audioOnly && (action === "prevQueue" || action === "nextQueue")
                                        ? "EP" : ""
        Layout.minimumWidth: root.singleRow ? 0 : root.minTargetSize
        Layout.preferredWidth: targetSize
        Layout.preferredHeight: targetSize
        radius: width / 2
        color: emphasized ? Qt.alpha(Theme.accent, 0.2) : "transparent"
        border.width: emphasized ? Theme.focusBorderWidth : 0
        border.color: Theme.accent

        MaterialIcon {
            anchors.centerIn: parent
            name: targetRoot.action.length > 0 ? root.overlay.actionIcon(targetRoot.action) : ""
            iconColor: !targetRoot.enabled ? Theme.textDisabled : targetRoot.emphasized ? Theme.textPrimary :
                                                                                          Theme.textSecondary

            iconSize: Math.min(Math.max(12, Math.round(targetRoot.width * 0.72)), root.overlay.dp(targetRoot.action
                                                                                                  === "debug" ? 32 :
                                                                                                                38))
        }

        MaterialIcon {
            anchors.centerIn: parent
            anchors.horizontalCenterOffset: Math.round(targetRoot.width * 0.13)
            anchors.verticalCenterOffset: Math.round(targetRoot.height * 0.1)
            visible: targetRoot.waitingForSyncPlay
            name: "play_arrow"
            iconColor: targetRoot.focused ? Theme.textPrimary : Theme.textSecondary
            iconSize: Math.min(Math.max(10, Math.round(targetRoot.width * 0.34)), root.overlay.dp(20))
        }
        AppText {
            anchors.right: parent.right
            anchors.bottom: parent.bottom
            anchors.rightMargin: Math.min(root.overlay.dp(5), Math.round(targetRoot.width * 0.08))
            anchors.bottomMargin: Math.min(root.overlay.dp(5), Math.round(targetRoot.height * 0.08))
            visible: targetRoot.badge.length > 0
            text: targetRoot.badge
            color: targetRoot.emphasized ? Theme.textPrimary : Theme.textSecondary
            font.pixelSize: Math.min(root.overlay.dp(10), Math.max(8, Math.round(targetRoot.width * 0.2)))
            font.weight: Font.Bold
        }

        HoverHandler {
            id: hover
        }

        Rectangle {
            objectName: "actionTooltip"
            visible: !root.overlay.touchscreenControls && targetRoot.tooltip.length > 0 && !targetRoot.modalBlocked && (
                         targetRoot.focused || hover.hovered)
            x: {
                if (!visible)
                    return 0
                const origin = targetRoot.mapToItem(root, 0, 0)
                const ideal = (targetRoot.width - width) / 2
                return Math.max(-origin.x, Math.min(root.width - width - origin.x, ideal))
            }
            anchors.bottom: parent.top
            anchors.bottomMargin: root.overlay.dp(8)
            width: Math.min(root.width, tooltipText.implicitWidth + root.overlay.dp(20))
            height: root.overlay.dp(34)
            radius: root.overlay.dp(6)
            color: "#E6222222"
            border.width: 1
            border.color: Theme.borderStrong
            z: 10

            AppText {
                id: tooltipText
                anchors.centerIn: parent
                width: Math.min(implicitWidth, parent.width - root.overlay.dp(12))
                text: targetRoot.tooltip
                color: Theme.textPrimary
                font.pixelSize: root.overlay.dp(15)
                font.weight: Font.Medium
                elide: Text.ElideRight
            }
        }

        TapHandler {
            onTapped: {
                root.overlay.controlsVisible = true
                root.overlay.focusZone = "actions"
                root.overlay.actionIndex = targetRoot.globalIndex
                root.overlay.activateAction()
            }
        }
    }

    component VolumeBlock: RowLayout {
        id: volumeBlock

        property bool compact: false
        readonly property bool showSlider: root.showVolumeSlider && !compact
        readonly property real blockWidth: showSlider ? root.fullVolumeWidth : root.iconVolumeWidth

        visible: root.overlay.desktopControlsAvailable && root.overflowActions.indexOf("volume") < 0
        Layout.minimumWidth: visible && !compact ? blockWidth : 0
        Layout.preferredWidth: visible ? blockWidth : 0
        Layout.maximumWidth: visible ? blockWidth : 0
        spacing: showSlider ? root.overlay.dp(10) : 0

        Item {
            Layout.preferredWidth: volumeBlock.showSlider ? volumeIcon.implicitWidth : volumeBlock.blockWidth
            Layout.preferredHeight: volumeBlock.showSlider ? volumeIcon.implicitHeight : volumeBlock.blockWidth
            Layout.alignment: Qt.AlignVCenter

            MaterialIcon {
                id: volumeIcon
                anchors.verticalCenter: parent.verticalCenter
                anchors.horizontalCenter: parent.horizontalCenter
                name: root.overlay.hasPlayer && (root.overlay.player.muted || root.overlay.player.volume === 0)
                      ? "volume_off" : "volume_up"
                iconColor: !root.modalBlocked && muteHover.hovered && Metrics.pointerActive ? Theme.textPrimary :
                                                                                              Theme.textSecondary

                iconSize: !volumeBlock.showSlider ? Math.min(Math.max(12, Math.round(root.iconVolumeWidth * 0.72)),
                                                             root.overlay.dp(38)) : root.overlay.dp(38)
            }

            HoverHandler {
                id: muteHover
            }

            TapHandler {
                onTapped: if (root.overlay.hasPlayer)
                              root.overlay.player.toggleMuted()
            }
        }

        InlineSlider {
            visible: volumeBlock.showSlider
            opacity: root.overlay.hasPlayer && root.overlay.player.muted ? 0.5 : 1
            Layout.minimumWidth: visible ? root.overlay.dp(144) : 0
            Layout.preferredWidth: visible ? root.overlay.dp(144) : 0
            Layout.maximumWidth: visible ? root.overlay.dp(144) : 0
            from: 0
            to: 100
            stepSize: 1
            value: root.overlay.hasPlayer ? root.overlay.player.volume : 100
            barHeight: root.overlay.dp(8)
            handleSize: root.overlay.dp(20)
            interactionMargin: handleSize
            onMoved: newValue => {
                if (root.overlay.hasPlayer)
                    root.overlay.player.setVolume(Math.round(newValue))
            }
        }

        AppText {
            visible: volumeBlock.showSlider
            opacity: root.overlay.hasPlayer && root.overlay.player.muted ? 0.5 : 1
            text: root.overlay.hasPlayer ? Math.round(root.overlay.player.volume) + "%" : "100%"
            color: Theme.textSecondary
            font.pixelSize: root.overlay.dp(18)
            font.weight: Font.DemiBold
        }
    }

    // Wide / single-row layout: identical to the desktop and TV baseline.
    // TODO(ui): two layouts and four Repeaters draw the same actions, so turning a phone rebuilds every button; one
    // GridLayout whose column count changes would keep them.
    RowLayout {
        id: singleRowLayout
        visible: root.singleRow
        anchors.left: parent.left
        anchors.right: parent.right
        anchors.top: parent.top
        spacing: root.baseSpacing

        // Video spreads the controls across the foot of the picture. Audio has no
        // picture to frame, so the same controls gather into one centred cluster
        // under the record.
        Item {
            Layout.fillWidth: root.overlay.audioOnly
        }

        Repeater {
            id: singleTransportRepeater
            model: root.singleRow ? root.overlay.transportActions : []
            delegate: ActionTarget {
                required property string modelData
                action: modelData
                targetSize: root.fullTarget
            }
        }

        Item {
            Layout.fillWidth: !root.overlay.audioOnly
            Layout.preferredWidth: root.overlay.audioOnly ? root.overlay.dp(40) : 0
        }

        Repeater {
            id: singleUtilityRepeater
            model: root.singleRow ? root.overlay.barUtilityActions : []
            delegate: ActionTarget {
                required property string modelData
                action: modelData
                targetSize: root.fullTarget
            }
        }

        VolumeBlock {
            compact: false
        }

        Item {
            visible: root.overlay.audioOnly
            Layout.fillWidth: root.overlay.audioOnly
        }
    }

    // Two-row layout when the single row does not fit: transport centred on
    // top, utilities (and volume) centred below.
    ColumnLayout {
        id: stackedColumn
        visible: !root.singleRow
        anchors.left: parent.left
        anchors.right: parent.right
        anchors.top: parent.top
        spacing: root.overlay.dp(8)

        RowLayout {
            id: stackedTransportRow
            Layout.alignment: Qt.AlignHCenter
            Layout.minimumWidth: 0
            spacing: root.transportSpacing

            Repeater {
                id: stackedTransportRepeater
                model: !root.singleRow ? root.overlay.barTransportActions : []
                delegate: ActionTarget {
                    required property string modelData
                    action: modelData
                    targetSize: root.transportTargetSize
                }
            }
        }

        RowLayout {
            id: stackedUtilityRow
            Layout.alignment: Qt.AlignHCenter
            Layout.minimumWidth: 0
            spacing: root.utilityPlan.spacing

            Repeater {
                id: stackedUtilityRepeater
                model: !root.singleRow ? root.overlay.barUtilityActions : []
                delegate: ActionTarget {
                    required property string modelData
                    action: modelData
                    targetSize: root.utilityPlan.targetSize
                }
            }

            VolumeBlock {
                compact: root.utilityPlan.compactVolume
            }
        }
    }
}
