pragma ComponentBehavior: Bound

import QtQuick
import "../theme"
import "../primitives"

Row {
    id: root

    required property var overlay
    readonly property int targetSize: Math.max(Metrics.touchTargetPx, overlay.dp(56))
    readonly property bool sourcePrompt: overlay.sourcePromptVisible
    readonly property string label: {
        if (sourcePrompt)
            return qsTr("Switch")
        switch (overlay.player.activeSegmentType) {
        case "Intro":
            return qsTr("Skip intro")
        case "Recap":
            return qsTr("Skip recap")
        case "Outro":
            return qsTr("Skip credits")
        case "Preview":
            return qsTr("Skip preview")
        case "Commercial":
            return qsTr("Skip commercial")
        default:
            return ""
        }
    }

    visible: overlay.segmentPromptVisible
    spacing: overlay.dp(8)
    z: 30

    Rectangle {
        visible: root.sourcePrompt
        height: root.targetSize
        width: Math.min(promptText.implicitWidth + root.overlay.dp(36), root.overlay.dp(520))
        radius: height / 2
        color: Theme.overlayScrimStrong
        border.color: Theme.borderStrong
        border.width: Theme.hoverBorderWidth

        AppText {
            id: promptText
            objectName: "sourcePromptText"
            anchors.verticalCenter: parent.verticalCenter
            anchors.left: parent.left
            anchors.right: parent.right
            anchors.leftMargin: root.overlay.dp(18)
            anchors.rightMargin: root.overlay.dp(18)
            text: root.sourcePrompt ? root.overlay.sourcePromptMessage : ""
            color: Theme.textPrimary
            font.pixelSize: root.overlay.dp(16)
            maximumLineCount: 2
            wrapMode: Text.Wrap
            elide: Text.ElideRight
        }
    }

    component SegmentButton: Rectangle {
        id: button

        required property string buttonName
        required property string zone
        signal triggered

        readonly property bool selected: root.overlay.isControlsActive() && root.overlay.focusZone === zone

        height: root.targetSize
        radius: height / 2
        color: selected || hover.hovered || tap.pressed ? Theme.focusedFill : Theme.overlayScrimStrong
        border.color: selected ? Theme.textPrimary : Theme.borderStrong
        border.width: selected ? Theme.focusBorderWidth : Theme.hoverBorderWidth
        antialiasing: true

        Accessible.role: Accessible.Button
        Accessible.name: buttonName
        Accessible.focusable: true
        Accessible.focused: selected
        Accessible.onPressAction: if (visible)
                                      triggered()

        HoverHandler {
            id: hover
        }

        TapHandler {
            id: tap
            onTapped: button.triggered()
        }
    }

    SegmentButton {
        objectName: "skipSegmentButton"
        buttonName: root.label
        zone: "skip"
        width: Math.max(height, content.implicitWidth + root.overlay.dp(36))
        onTriggered: root.overlay.acceptPrompt()

        Row {
            id: content
            anchors.centerIn: parent
            spacing: root.overlay.dp(8)

            MaterialIcon {
                anchors.verticalCenter: parent.verticalCenter
                name: root.sourcePrompt ? "swap_horiz" : "skip_next"
                iconColor: Theme.textPrimary
                iconSize: root.overlay.dp(24)
                Accessible.ignored: true
            }

            AppText {
                anchors.verticalCenter: parent.verticalCenter
                text: root.label
                color: Theme.textPrimary
                font.pixelSize: root.overlay.dp(18)
                font.weight: Font.DemiBold
                Accessible.ignored: true
            }
        }
    }

    SegmentButton {
        objectName: "dismissSegmentButton"
        buttonName: root.sourcePrompt ? qsTr("Dismiss account prompt") : qsTr("Dismiss skip prompt")
        zone: "skipDismiss"
        width: height
        onTriggered: root.overlay.dismissActiveSegment()

        MaterialIcon {
            anchors.centerIn: parent
            name: "close"
            iconColor: Theme.textPrimary
            iconSize: root.overlay.dp(20)
            Accessible.ignored: true
        }
    }
}
