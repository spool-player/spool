import QtQuick
import QtQuick.Layouts
import "../theme"
import "../primitives"

// Shows the whole support report before it is saved or shared. The report
// scrolls on its own (Up/Down, drag, wheel) so Cancel and Save stay on screen.
OverlayDialog {
    id: root

    property string title: qsTr("Save diagnostics report?")
    property string intro: ""
    property string report: ""
    property string confirmText: qsTr("Save")
    property string cancelText: qsTr("Cancel")

    signal accepted

    preferredWidth: 720
    padding: 20
    viewportMargin: 16
    z: 200
    Accessible.role: Accessible.Dialog
    Accessible.name: title

    readonly property var buttons: confirmButton.visible ? [cancelButton, confirmButton] : [cancelButton]

    function scrollBy(delta) {
        wheel.stopScrolling()
        reportView.cancelFlick()
        const maximumY = Math.max(0, reportView.contentHeight - reportView.height)
        reportView.contentY = Math.max(0, Math.min(maximumY, reportView.contentY + delta))
    }

    function routeKey(key, phase, repeat) {
        if (InputKeys.isBack(key, false, false)) {
            if (phase === "press" && !repeat)
                dismissed()
            return phase === "press"
        }
        if (phase !== "press")
            return InputKeys.isDirection(key) || InputKeys.isAccept(key)
        const step = Metrics.controlHeightPx
        const page = Math.max(step, reportView.height - step)
        const deltas = {
            [Qt.Key_Up]: -step,
            [Qt.Key_Down]: step,
            [Qt.Key_PageUp]: -page,
            [Qt.Key_PageDown]: page,
            [Qt.Key_Home]: -reportView.contentHeight,
            [Qt.Key_End]: reportView.contentHeight
        }
        if (deltas[key] !== undefined) {
            scrollBy(deltas[key])
            return true
        }
        if (InputKeys.isHorizontal(key)) {
            InputKeys.focus(key === Qt.Key_Left || !confirmButton.visible ? cancelButton : confirmButton)
            return true
        }
        return InputKeys.isAccept(key)
    }

    function activate() {
        if (confirmButton.visible && confirmButton.activeFocus)
            accepted()
        else
            dismissed()
    }

    function back() {
        dismissed()
        return true
    }

    Component.onCompleted: Qt.callLater(function () {
        InputKeys.focus(cancelButton)
    })

    AppText {
        Layout.fillWidth: true
        text: root.title
        font.pixelSize: Metrics.titleSizePx
        font.weight: Font.DemiBold
        wrapMode: Text.Wrap
        Accessible.role: Accessible.Heading
        Accessible.name: text
    }

    AppText {
        Layout.fillWidth: true
        visible: text.length > 0
        text: root.intro
        color: Theme.textSecondary
        font.pixelSize: Metrics.bodySizePx
        wrapMode: Text.Wrap
    }

    Rectangle {
        Layout.fillWidth: true
        Layout.fillHeight: true
        Layout.minimumHeight: Metrics.controlHeightPx * 2
        Layout.preferredHeight: reportText.implicitHeight + Metrics.scaled(24)
        radius: Metrics.scaled(8)
        color: Theme.bg
        border.color: Theme.border

        Flickable {
            id: reportView
            objectName: "diagnosticsReportView"

            anchors.fill: parent
            anchors.margins: Metrics.scaled(12)
            contentWidth: width
            contentHeight: reportText.implicitHeight
            boundsBehavior: Flickable.StopAtBounds
            clip: true

            FastWheelHandler {
                id: wheel
                flickable: reportView
            }

            ListScrollBar {
                id: scrollBar
                parent: reportView
                flickable: reportView
                anchors.top: parent.top
                anchors.bottom: parent.bottom
                anchors.right: parent.right
                z: 1
            }

            AppText {
                id: reportText
                objectName: "diagnosticsReportText"
                width: Math.max(0, reportView.width - scrollBar.width - Metrics.scaled(8))
                text: root.report
                color: Theme.textSecondary
                font.pixelSize: Metrics.bodySizePx
                wrapMode: Text.WrapAtWordBoundaryOrAnywhere
            }

            TouchScroll {
                view: reportView
            }
        }
    }

    GridLayout {
        id: buttonRow
        // The dialog body's width, which does not depend on the buttons.
        readonly property real available: parent ? parent.width : 0
        columns: available < Metrics.scaled(360) ? 1 : 3
        Layout.fillWidth: true
        rowSpacing: Metrics.scaled(12)
        columnSpacing: Metrics.scaled(12)

        Item {
            Layout.fillWidth: true
            visible: buttonRow.columns > 1
        }

        ActionButton {
            id: cancelButton
            objectName: "diagnosticsExportCancel"
            Layout.fillWidth: buttonRow.columns === 1
            Layout.minimumWidth: 0
            Layout.maximumWidth: buttonRow.available
            text: root.cancelText
            onClicked: root.dismissed()
        }

        ActionButton {
            id: confirmButton
            objectName: "diagnosticsExportConfirm"
            visible: root.confirmText.length > 0
            Layout.fillWidth: buttonRow.columns === 1
            Layout.minimumWidth: 0
            Layout.maximumWidth: buttonRow.available
            text: root.confirmText
            kind: "primary"
            onClicked: root.accepted()
        }
    }
}
