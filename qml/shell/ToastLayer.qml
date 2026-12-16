import QtQuick
import QtQuick.Layouts
import "../theme"
import "../primitives"

Item {
    id: root
    property string message: ""
    property var pending: []
    property string actionText: ""
    property var actionCallback: null

    function clearAction() {
        actionText = ""
        actionCallback = null
    }

    // Some messages are acknowledgements rather than news — connecting to a
    // device the user just picked, say — and want to be gone before they are
    // read twice.
    readonly property int defaultDurationMs: 2400
    readonly property int briefDurationMs: 1100
    // News with something to open stays long enough to reach for it.
    readonly property int actionDurationMs: 7000
    readonly property int displayedDurationMs: timer.interval

    function display(text, duration, assertive) {
        message = text
        timer.interval = duration
        timer.restart()
        Accessible.announce(text, assertive ? Accessible.Assertive : Accessible.Polite)
    }

    function show(text, durationMs, isError) {
        const normalized = String(text || "")
        if (normalized.length === 0)
            return
        const duration = durationMs > 0 ? durationMs : defaultDurationMs
        if (message.length === 0) {
            clearAction()
            display(normalized, duration, isError)
            return
        }
        const next = pending.slice()
        next.push({
                      "text": normalized,
                      "duration": duration,
                      "isError": isError
                  })
        while (next.length > 2)
            next.shift()
        pending = next
    }

    // An undo is urgent and brief by default; news that happened on its own
    // (an update installed) passes a longer duration and is announced politely.
    function showAction(text, label, callback, durationMs, polite) {
        const normalized = String(text || "")
        if (normalized.length === 0)
            return
        actionText = String(label || "")
        actionCallback = callback
        pending = []
        display(normalized, durationMs > 0 ? durationMs : defaultDurationMs, !polite)
    }

    function triggerAction() {
        const callback = actionCallback
        message = ""
        clearAction()
        timer.stop()
        if (callback)
            callback()
        showNext()
    }

    function showNext() {
        clearAction()
        if (pending.length === 0) {
            message = ""
            return
        }
        const next = pending.slice()
        const entry = next.shift()
        pending = next
        display(entry.text, entry.duration, entry.isError)
    }

    Timer {
        id: timer
        interval: root.defaultDurationMs
        onTriggered: root.showNext()
    }

    Surface {
        anchors.horizontalCenter: parent.horizontalCenter
        anchors.bottom: parent.bottom
        anchors.bottomMargin: Metrics.scaled(34)
        width: Math.min(parent.width - Metrics.pageMarginPx * 2, toastContent.implicitWidth + Metrics.scaled(42))
        height: Math.max(Metrics.controlHeightPx, toastContent.implicitHeight + Metrics.scaled(24))
        visible: root.message.length > 0
        elevated: true

        RowLayout {
            id: toastContent
            anchors.left: parent.left
            anchors.right: parent.right
            anchors.verticalCenter: parent.verticalCenter
            anchors.leftMargin: Metrics.scaled(21)
            anchors.rightMargin: Metrics.scaled(21)
            spacing: Metrics.scaled(16)

            AppText {
                objectName: "toastMessage"
                Layout.fillWidth: true
                text: root.message
                Accessible.role: Accessible.AlertMessage
                Accessible.name: text
                color: Theme.textPrimary
                font.pixelSize: Metrics.bodySizePx
                wrapMode: Text.Wrap
            }

            ActionButton {
                visible: root.actionText.length > 0
                Layout.alignment: Qt.AlignVCenter
                text: root.actionText
                kind: "flat"
                onClicked: root.triggerAction()
            }
        }
    }
}
