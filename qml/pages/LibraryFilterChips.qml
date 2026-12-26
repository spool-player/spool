pragma ComponentBehavior: Bound

import QtQuick
import "../primitives"
import "../theme"

FocusScope {
    id: root

    property var entries: []
    property alias currentIndex: list.currentIndex
    signal removeRequested(var entry)
    signal edgeUp
    signal edgeDown
    signal emptied
    implicitHeight: Math.max(Metrics.touchTargetPx, Metrics.scaled(32))
    visible: list.count > 0
    activeFocusOnTab: visible

    function activate() {
        const entry = entries[list.currentIndex]
        if (entry)
            removeRequested(entry)
    }

    function routeKey(key, phase) {
        if (!InputKeys.isDirection(key))
            return false
        if (phase === "press") {
            if (key === Qt.Key_Up)
                edgeUp()
            else if (key === Qt.Key_Down)
                edgeDown()
            else {
                const next = list.currentIndex + (key === Qt.Key_Left ? -1 : 1)
                list.currentIndex = Math.max(0, Math.min(list.count - 1, next))
                list.positionViewAtIndex(list.currentIndex, ListView.Contain)
            }
        }
        return true
    }

    Keys.onPressed: event => {
        if (event.key === Qt.Key_Space || event.key === Qt.Key_Return || event.key === Qt.Key_Enter) {
            activate()
            event.accepted = true
        } else {
            event.accepted = routeKey(event.key, "press")
        }
    }

    // Keep the selected position when removing a chip; if there was no
    // adjacent chip, fall back to the toolbar instead of losing focus.
    onEntriesChanged: {
        const index = list.currentIndex
        const focused = activeFocus
        list.model = entries
        list.currentIndex = Math.min(Math.max(0, index), list.count - 1)
        if (list.count === 0 && focused)
            emptied()
        else if (list.currentIndex >= 0)
            list.positionViewAtIndex(list.currentIndex, ListView.Contain)
    }

    ListView {
        id: list

        anchors.fill: parent
        orientation: ListView.Horizontal
        spacing: Metrics.scaled(8)
        clip: true
        keyNavigationEnabled: false
        boundsBehavior: Flickable.StopAtBounds
        focus: true

        delegate: Rectangle {
            id: chip
            required property var modelData
            required property int index

            width: Math.min(list.width, label.implicitWidth + Metrics.scaled(40))
            height: Metrics.scaled(32)
            anchors.verticalCenter: parent?.verticalCenter
            radius: height / 2
            color: root.activeFocus && ListView.isCurrentItem ? Theme.accentPanel : Theme.bgRaised
            border.width: root.activeFocus && ListView.isCurrentItem ? Theme.focusBorderWidth : 1
            border.color: root.activeFocus && ListView.isCurrentItem ? Theme.accent : Theme.border
            antialiasing: true

            Accessible.role: Accessible.Button
            Accessible.name: qsTr("Remove filter: %1, %2").arg(modelData.sectionName).arg(modelData.label)
            Accessible.focusable: true
            Accessible.focused: root.activeFocus && ListView.isCurrentItem
            Accessible.onPressAction: root.removeRequested(modelData)

            AppText {
                id: label
                anchors.left: parent.left
                anchors.leftMargin: Metrics.scaled(12)
                anchors.right: closeIcon.left
                anchors.rightMargin: Metrics.scaled(4)
                anchors.verticalCenter: parent.verticalCenter
                text: chip.modelData.label
                font.pixelSize: Metrics.metaSizePx
                elide: Text.ElideRight
            }

            MaterialIcon {
                id: closeIcon
                anchors.right: parent.right
                anchors.rightMargin: Metrics.scaled(7)
                anchors.verticalCenter: parent.verticalCenter
                name: "close"
                iconSize: Metrics.scaled(16)
                iconColor: Theme.textSecondary
            }

            TapHandler {
                margin: (list.height - chip.height) / 2
                onTapped: {
                    list.currentIndex = chip.index
                    root.forceActiveFocus(Qt.MouseFocusReason)
                    root.activate()
                }
            }
        }

        TouchScroll {
            view: list
        }
    }
}
