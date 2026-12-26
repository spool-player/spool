import QtQuick
import QtQuick.Layouts
import Spool
import "../theme"
import "../primitives"

OverlayDialog {
    id: root

    property bool opened: false
    property var focusFallback: null
    property Item returnFocus: null
    property bool pinnedToEnd: false

    visible: opened
    focus: false
    preferredWidth: 780
    preferredHeight: 800
    padding: 16
    viewportMargin: 12
    Accessible.role: Accessible.Dialog
    Accessible.name: heading.text

    onDismissed: close()

    function open() {
        if (opened)
            return
        returnFocus = Window.window ? Window.window.activeFocusItem : null
        opened = true
        pinnedToEnd = false
        shortcutsList.contentY = 0
        closeButton.forceActiveFocus(Qt.ShortcutFocusReason)
    }

    function close() {
        if (!opened)
            return
        const target = returnFocus && returnFocus.visible && returnFocus.enabled ? returnFocus : focusFallback
        returnFocus = null
        opened = false
        if (target && target.visible && target.enabled && target.forceActiveFocus)
            target.forceActiveFocus(Qt.ShortcutFocusReason)
    }

    function back() {
        close()
        return true
    }

    function activate() {
        close()
    }

    function routeKey(key, phase) {
        if (phase === "press") {
            const step = Metrics.controlHeightPx
            const page = Math.max(step, shortcutsList.height - step)
            const deltas = {
                [Qt.Key_Up]: -step,
                [Qt.Key_Down]: step,
                [Qt.Key_PageUp]: -page,
                [Qt.Key_PageDown]: page,
                [Qt.Key_Home]: -shortcutsList.contentHeight,
                [Qt.Key_End]: shortcutsList.contentHeight
            }
            const delta = deltas[key]
            if (delta !== undefined) {
                wheel.stopScrolling()
                shortcutsList.cancelFlick()
                // End keeps the list on its last row while rows finish laying
                // out (fonts, wrapping); any other movement releases it.
                pinnedToEnd = key === Qt.Key_End
                const maximumY = Math.max(0, shortcutsList.contentHeight - shortcutsList.height)
                shortcutsList.contentY = Math.max(0, Math.min(maximumY, shortcutsList.contentY + delta))
            }
        }
        // Return control to KeyRouter for Back so it can claim both phases.
        return key !== Qt.Key_Back
    }

    AppText {
        id: heading
        Layout.fillWidth: true
        text: qsTr("Keyboard shortcuts")
        font.pixelSize: Metrics.titleSizePx
        font.weight: Font.DemiBold
        wrapMode: Text.Wrap
        Accessible.role: Accessible.Heading
        Accessible.name: text
    }

    Flickable {
        id: shortcutsList
        objectName: "shortcutsHelpList"

        Layout.fillWidth: true
        Layout.fillHeight: true
        contentWidth: width
        contentHeight: groups.implicitHeight
        boundsBehavior: Flickable.StopAtBounds
        clip: true

        function keepPinnedEnd() {
            if (root.pinnedToEnd)
                contentY = Math.max(0, contentHeight - height)
        }
        onContentHeightChanged: keepPinnedEnd()
        onHeightChanged: keepPinnedEnd()
        onMovementStarted: root.pinnedToEnd = false

        FastWheelHandler {
            id: wheel
            flickable: shortcutsList
        }

        ListScrollBar {
            id: scrollBar
            parent: shortcutsList
            flickable: shortcutsList
            anchors.top: parent.top
            anchors.bottom: parent.bottom
            anchors.right: parent.right
            z: 1
        }

        ColumnLayout {
            id: groups
            width: Math.max(0, shortcutsList.width - scrollBar.width - Metrics.scaled(8))
            spacing: Metrics.scaled(18)

            Repeater {
                model: root.opened ? Shortcuts.groups() : []

                ColumnLayout {
                    id: group
                    required property var modelData
                    Layout.fillWidth: true
                    spacing: Metrics.scaled(8)

                    AppText {
                        Layout.fillWidth: true
                        text: group.modelData.title
                        font.pixelSize: Metrics.bodySizePx
                        font.weight: Font.DemiBold
                        wrapMode: Text.Wrap
                        Accessible.role: Accessible.Heading
                        Accessible.name: text
                    }

                    Repeater {
                        model: group.modelData.rows

                        GridLayout {
                            id: row
                            required property var modelData
                            Layout.fillWidth: true
                            columns: width >= Metrics.scaled(460) ? 2 : 1
                            columnSpacing: Metrics.scaled(16)
                            rowSpacing: Metrics.scaled(2)

                            AppText {
                                Layout.fillWidth: true
                                Layout.preferredWidth: row.columns === 2 ? Metrics.scaled(370) : -1
                                text: row.modelData.label
                                font.pixelSize: Metrics.bodySizePx
                                wrapMode: Text.Wrap
                            }
                            AppText {
                                Layout.fillWidth: true
                                Layout.preferredWidth: row.columns === 2 ? Metrics.scaled(250) : -1
                                text: row.modelData.keys
                                color: Theme.textSecondary
                                font.pixelSize: Metrics.bodySizePx
                                wrapMode: Text.Wrap
                            }
                        }
                    }
                }
            }
        }

        TouchScroll {
            view: shortcutsList
        }
    }

    ActionButton {
        id: closeButton
        objectName: "shortcutsHelpClose"
        Layout.alignment: Qt.AlignRight
        Layout.maximumWidth: parent.width
        text: qsTr("Close")
        onClicked: root.close()
    }
}
