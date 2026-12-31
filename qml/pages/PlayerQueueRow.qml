pragma ComponentBehavior: Bound

import QtQuick
import QtQuick.Layouts
import Spool
import "../primitives"
import "../theme"

// One row of the queue outline. Most rows are a queue entry; some also carry
// the band for a folded run of episodes, and one carries the divider where
// what the queue filled in for itself gives way to what the user added.
//
// The band belongs to the run's first row rather than to a row of its own, so
// every visible row still maps to a real queue entry. When the run is open
// the band sits above that row's own content and its members are ruled
// together down the left edge -- shown as belonging to it without being
// indented out of line with everything else.
Item {
    id: row

    required property var dp
    // The whole MovieItem. Art.url() reads every artwork tag off the gadget,
    // where a plain map would only carry the handful ArtworkService unpacks.
    property var entry: null
    property var activationItem: entry
    function activationKey(action = actionFocus || "play") {
        const edit = action === "up" || action === "down" || action === "remove"
        const allowed = edit ? editsEnabled : action !== "play" || activatable
        // Only Down changes meaning when another page arrives.
        return InputKeys.actionKey(activationItem, [outlineKind, action === "down" && loadAdjacent ? "load" : action],
                                   enabled && allowed, position)
    }
    required property string entryType
    required property string title
    required property string subtitle
    property string episodeCode: ""
    readonly property string secondaryText: {
        if (entryType !== "Episode" || !episodeCode)
            return subtitle
        // The queue already falls back to the series for an untitled episode.
        return entry?.title ? entry.seriesName || "" : ""
    }
    property bool genericEpisodeTitle: false
    required property bool playable
    property real progress: 0
    required property int position

    // Outline shape, from PlayQueueOutlineModel.
    property string outlineKind: "item"
    property string groupLabel: ""
    property string groupDetail: ""
    property int groupCount: 0
    property bool inGroup: false
    property bool userQueuedRunStart: false

    property bool current: false
    property bool busy: false
    property real artSlotWidth: artWidth
    property bool highlighted: false
    property bool activatable: playable
    property bool editsEnabled: true
    property bool selectOnHold: true
    property string accessibleTitle: title
    property string artworkUrl: ""
    property string artShape: audio ? "square" : "landscape"
    property bool showArt: true
    property real runtimeTicks: entry?.runtimeTicks || 0
    property bool canMoveUp: false
    property bool canMoveDown: false
    property bool canRemove: true
    property bool loadAdjacent: false
    property bool compactActions: false
    property string actionFocus: ""
    readonly property bool removeFocused: actionFocus === "remove"
    readonly property bool showMore: compactActions && !actionFocus && (canMoveUp || canMoveDown)
    property int actionSize: Math.max(Metrics.touchTargetPx, Metrics.scaled(44))
    property bool grabbed: false
    property bool reordering: false
    property bool pointerEnabled: false
    // A drag is passing over this row and will land here if released.
    property bool dropTarget: false

    readonly property bool folded: outlineKind === "group"
    readonly property bool unfolded: outlineKind === "groupOpen"
    readonly property bool hasBand: folded || unfolded
    // A folded row stands for its whole run, so there is no single entry to
    // play or remove and no duration that would mean anything.
    readonly property bool showsEntry: !folded

    // Tapping a row starts playback, so touch must expose Remove up front.
    readonly property bool actionsVisible: showsEntry && !reordering && (canRemove || canMoveUp || canMoveDown) && (
                                               compactActions || Platform.touchscreen || highlighted || actionFocus || (
                                                   pointerEnabled && rowHover.hovered))

    signal moveUpRequested
    signal moveDownRequested
    signal moreRequested
    signal activated
    signal selectRequested
    signal removeRequested
    signal toggleRequested

    property bool readerActive: false
    Accessible.role: Accessible.ListItem
    Accessible.name: {
        if (!readerActive)
            return ""
        const parts = []
        if (hasBand)
            parts.push(groupLabel, groupDetail)
        if (showsEntry)
            parts.push(primaryText(), secondaryText, durationText())
        if (current)
            parts.push(qsTr("Playing"))
        return parts.filter(Boolean).join(" · ")
    }
    Accessible.focusable: folded || activatable
    Accessible.focused: highlighted && !actionFocus
    Accessible.onPressAction: {
        if (folded)
            toggleRequested()
        else if (activatable)
            activated()
    }

    readonly property bool audio: entryType === "Audio" || entryType === "AudioBook"
    property real artHeight: row.dp(audio ? 46 : 40)
    readonly property real artWidth: artShape === "square" ? artHeight : Math.round(artHeight * (artShape === "poster" ? 2 / 3 :
                                                                                                                         16 / 9))
    readonly property real bandHeight: Math.max(Metrics.touchTargetPx, row.dp(Platform.isTV ? 50 : 40))
    property real entryHeight: Math.max(Metrics.touchTargetPx, row.dp(Platform.isTV ? 78 : 62))
    readonly property real dividerHeight: userQueuedRunStart ? row.dp(Platform.isTV ? 34 : 28) : 0

    implicitHeight: dividerHeight + (hasBand ? bandHeight : 0) + (showsEntry ? entryHeight : 0)

    function durationText() {
        if (!(runtimeTicks > 0))
            return ""
        const total = Math.round(runtimeTicks / 10000000)
        const hours = Math.floor(total / 3600)
        const minutes = Math.floor((total % 3600) / 60)
        const seconds = total % 60
        const padded = seconds < 10 ? "0" + seconds : String(seconds)
        if (hours > 0)
            return hours + ":" + (minutes < 10 ? "0" + minutes : String(minutes)) + ":" + padded
        return minutes + ":" + padded
    }

    function primaryText() {
        if (entryType !== "Episode")
            return title
        // A bare "Episode 7" says nothing next to its own episode number, so
        // the code carries the row on its own in that case.
        return genericEpisodeTitle || episodeCode.length === 0 ? (episodeCode.length > 0 ? episodeCode : title) : episodeCode
                                                                 + " · " + title
    }

    // Where the run that opened above this row is ruled, so its members read
    // as one block without being pushed out of line.
    Rectangle {
        visible: row.inGroup
        x: row.dp(4)
        y: row.dividerHeight
        width: Math.max(1, row.dp(2))
        height: row.height - row.dividerHeight
        radius: width / 2
        color: Qt.alpha(Theme.accent, 0.45)
    }

    // The seam between what the queue filled in and what the user added.
    Item {
        id: divider

        anchors.left: parent.left
        anchors.right: parent.right
        anchors.top: parent.top
        height: row.dividerHeight
        visible: row.userQueuedRunStart

        Rectangle {
            anchors.left: parent.left
            anchors.right: dividerLabel.left
            anchors.rightMargin: row.dp(10)
            anchors.verticalCenter: parent.verticalCenter
            height: 1
            color: Theme.borderStrong
        }

        SecondaryText {
            id: dividerLabel
            anchors.horizontalCenter: parent.horizontalCenter
            anchors.verticalCenter: parent.verticalCenter
            text: qsTr("Added by you")
            color: Theme.textMuted
            font.pixelSize: Metrics.metaSizePx
        }

        Rectangle {
            anchors.left: dividerLabel.right
            anchors.leftMargin: row.dp(10)
            anchors.right: parent.right
            anchors.verticalCenter: parent.verticalCenter
            height: 1
            color: Theme.borderStrong
        }
    }

    // The band for a folded run: how many rows it stands for, and where they
    // begin and end.
    Item {
        id: band

        anchors.left: parent.left
        anchors.right: parent.right
        anchors.top: parent.top
        anchors.topMargin: row.dividerHeight
        height: row.hasBand ? row.bandHeight : 0
        visible: row.hasBand

        Rectangle {
            anchors.fill: parent
            radius: Theme.radiusSmall
            color: row.grabbed ? Theme.focusedFill : (row.highlighted && !row.unfolded) ? Theme.bgHover : row.unfolded
                                                                                          ? Qt.alpha(Theme.accentPanel,
                                                                                                     0.35) : "transparent"
            border.width: row.grabbed || (row.highlighted && !row.unfolded) ? Theme.focusBorderWidth : 0
            border.color: Theme.accent
        }

        RowLayout {
            anchors.fill: parent
            anchors.leftMargin: row.dp(8)
            anchors.rightMargin: row.dp(8)
            spacing: row.dp(12)

            Item {
                Layout.preferredWidth: row.dp(24)
                Layout.fillHeight: true

                MaterialIcon {
                    anchors.centerIn: parent
                    name: "chevron_right"
                    iconSize: row.dp(20)
                    iconColor: row.highlighted ? Theme.accent : Theme.textSecondary
                    rotation: row.unfolded ? 90 : 0

                    Behavior on rotation {
                        enabled: !Theme.reducedMotion
                        NumberAnimation {
                            duration: 120
                            easing.type: Easing.OutCubic
                        }
                    }
                }
            }

            AppText {
                Layout.fillWidth: true
                text: row.groupLabel
                color: row.highlighted ? Theme.textPrimary : Theme.textSecondary
                font.pixelSize: Metrics.bodySizePx
                font.weight: Font.DemiBold
                maximumLineCount: 1
                elide: Text.ElideRight
            }

            SecondaryText {
                visible: row.groupDetail.length > 0
                text: row.groupDetail
                color: Theme.textMuted
                font.pixelSize: Metrics.metaSizePx
                maximumLineCount: 1
                elide: Text.ElideRight
            }
        }

        TapHandler {
            enabled: row.pointerEnabled || !Platform.isTV
            property string pressedKey
            onPressedChanged: if (pressed)
                                  pressedKey = row.activationKey("toggle")
            onTapped: if (pressedKey === row.activationKey("toggle"))
                          row.toggleRequested()
        }
    }

    // The queue entry itself.
    Item {
        id: entryBody

        anchors.left: parent.left
        anchors.right: parent.right
        anchors.top: band.bottom
        anchors.bottom: parent.bottom
        visible: row.showsEntry

        Rectangle {
            anchors.fill: parent
            radius: Theme.radiusSmall
            color: row.grabbed ? Theme.focusedFill : row.highlighted ? Theme.bgHover : "transparent"
            border.width: row.grabbed || (row.highlighted && !row.actionFocus) ? Theme.focusBorderWidth : 0
            border.color: Theme.accent
        }

        // Where a dragged row would land if it were let go now.
        Rectangle {
            anchors.left: parent.left
            anchors.right: parent.right
            anchors.top: parent.top
            height: Math.max(2, row.dp(2))
            radius: height / 2
            visible: row.dropTarget
            color: Theme.accent
        }

        RowLayout {
            anchors.fill: parent
            anchors.leftMargin: row.dp(8)
            anchors.rightMargin: row.dp(8)
            spacing: row.dp(12)

            // Position, or the state that replaces it: playing, or picked up.
            Item {
                Layout.preferredWidth: row.dp(24)
                Layout.fillHeight: true

                Loader {
                    anchors.centerIn: parent
                    active: row.busy
                    width: row.dp(20)
                    height: width
                    sourceComponent: BusySpinner {
                        objectName: "queueEditSpinner"
                        color: Theme.accent
                    }
                }
                SecondaryText {
                    anchors.centerIn: parent
                    visible: !row.current && !row.grabbed && !row.busy
                    text: String(row.position)
                    color: Theme.textMuted
                    font.pixelSize: Metrics.metaSizePx
                }

                MaterialIcon {
                    anchors.centerIn: parent
                    visible: row.current && !row.grabbed && !row.busy
                    name: "graphic_eq"
                    iconSize: row.dp(18)
                    iconColor: Theme.accent
                }

                MaterialIcon {
                    anchors.centerIn: parent
                    visible: row.grabbed
                    name: "drag_indicator"
                    iconSize: row.dp(18)
                    iconColor: Theme.accent
                }
            }

            ImageCard {
                decorative: true
                Layout.preferredWidth: row.artWidth
                Layout.leftMargin: Math.floor((row.artSlotWidth - row.artWidth) / 2)
                Layout.rightMargin: Math.ceil((row.artSlotWidth - row.artWidth) / 2)
                Layout.preferredHeight: row.artHeight
                visible: row.showArt
                imageUrl: !visible ? "" : row.artworkUrl || (row.entry ? Art.url(row.entry, row.artShape, Math.round(
                                                                                     row.artWidth * 2)) : "")
                fallbackIcon: row.audio ? "music_note" : row.entryType === "Episode" ? "tv" : "movie"
                fallbackTint: row.highlighted ? Theme.bgRaised : Theme.bgHover

                // Resume position, on the artwork where the eye already is.
                Rectangle {
                    anchors.left: parent.left
                    anchors.right: parent.right
                    anchors.bottom: parent.bottom
                    height: row.dp(3)
                    visible: row.progress > 0
                    color: Qt.alpha("#000000", 0.55)

                    Rectangle {
                        anchors.left: parent.left
                        anchors.top: parent.top
                        anchors.bottom: parent.bottom
                        width: Math.round(parent.width * Math.min(1, Math.max(0, row.progress)))
                        color: Theme.accent
                    }
                }
            }

            ColumnLayout {
                Layout.fillWidth: true
                spacing: 0

                AppText {
                    Layout.fillWidth: true
                    text: row.primaryText()
                    color: row.playable ? (row.current ? Theme.accent : Theme.textPrimary) : Theme.textDisabled
                    font.pixelSize: Metrics.bodySizePx
                    font.weight: row.current ? Font.DemiBold : Font.Normal
                    maximumLineCount: 1
                    elide: Text.ElideRight
                }

                SecondaryText {
                    Layout.fillWidth: true
                    visible: row.secondaryText.length > 0
                    text: row.secondaryText
                    color: Theme.textSecondary
                    font.pixelSize: Metrics.metaSizePx
                    maximumLineCount: 1
                    elide: Text.ElideRight
                }
            }

            SecondaryText {
                visible: !row.actionsVisible && text.length > 0
                text: row.durationText()
                color: Theme.textMuted
                font.pixelSize: Metrics.metaSizePx
            }

            // The list owns focus even when Right selects an action.
            Row {
                id: actions
                visible: row.actionsVisible
                Layout.preferredWidth: implicitWidth
                Layout.preferredHeight: row.actionSize

                QueueButton {
                    action: "up"
                    visible: row.canMoveUp && !row.showMore
                    focused: row.actionFocus === "up"
                    iconName: "arrow_upward"
                    accessibleName: qsTr("Move %1 up").arg(row.accessibleTitle)
                    onClicked: row.moveUpRequested()
                }
                QueueButton {
                    action: "down"
                    visible: row.canMoveDown && !row.showMore
                    focused: row.actionFocus === "down"
                    iconName: "arrow_downward"
                    accessibleName: row.loadAdjacent ? qsTr("Load more of the queue") : qsTr("Move %1 down").arg(
                                                           row.accessibleTitle)
                    onClicked: row.moveDownRequested()
                }
                QueueButton {
                    action: "more"
                    visible: row.showMore
                    iconName: "more_vert"
                    accessibleName: qsTr("Move %1").arg(row.accessibleTitle)
                    onClicked: row.moreRequested()
                }
                QueueButton {
                    action: "remove"
                    objectName: "queueRowRemoveButton"
                    visible: row.canRemove
                    focused: row.removeFocused
                    iconName: "delete"
                    accessibleName: qsTr("Remove from queue")
                    Accessible.name: row.accessibleTitle ? qsTr("Remove %1 from queue").arg(row.accessibleTitle) :
                                                           accessibleName
                    onClicked: row.removeRequested()
                }
            }
        }

        Item {
            anchors.fill: parent
            anchors.rightMargin: actions.visible ? actions.width + row.dp(8) : 0
            TapHandler {
                property bool longPressHandled: false
                enabled: row.activatable && !row.reordering
                property string pressedKey
                onPressedChanged: if (pressed) {
                                      longPressHandled = false
                                      pressedKey = row.activationKey("play")
                                  }
                onLongPressed: {
                    if (!row.selectOnHold || pressedKey !== row.activationKey("play"))
                        return
                    longPressHandled = true
                    row.selectRequested()
                }
                onTapped: {
                    if (longPressHandled) {
                        longPressHandled = false
                        return
                    }
                    if (pressedKey === row.activationKey("play"))
                        row.activated()
                }
            }
        }
    }

    component QueueButton: IconButton {
        required property string action
        function activationKey() {
            return row.activationKey(action)
        }
        Accessible.ignored: !visible
        width: row.actionSize
        height: width
        focusPolicy: Qt.NoFocus
        focusOnClick: false
        chromeless: !focused
        Accessible.focused: row.highlighted && focused && visible
    }

    HoverHandler {
        id: rowHover
        enabled: row.playable
    }
}
