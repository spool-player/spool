import QtQuick
import QtQuick.Layouts
import "../theme"
import "../primitives"

Item {
    id: root
    property string message: ""
    property bool isError: false
    property var pending: []
    property string actionText: ""
    property var actionCallback: null
    property var router: typeof Router !== "undefined" ? Router : null
    property var browse: typeof Browse !== "undefined" ? Browse : null
    property var liveTv: typeof LiveTv !== "undefined" ? LiveTv : null

    function clearAction() {
        actionText = ""
        actionCallback = null
    }

    // Some messages are acknowledgements rather than news — connecting to a
    // device the user just picked, say — and want to be gone before they are
    // read twice.
    readonly property int defaultDurationMs: 2400
    readonly property int briefDurationMs: 1100

    function display(text, duration, assertive, error) {
        message = text
        isError = Boolean(error)
        timer.interval = duration
        timer.restart()
        Accessible.announce(text, assertive ? Accessible.Assertive : Accessible.Polite)
    }

    function show(text, durationMs, isError) {
        const normalized = String(text || "")
        if (normalized.length === 0)
            return
        const duration = durationMs > 0 ? durationMs : defaultDurationMs
        const errorFlag = Boolean(isError)
        if (message.length === 0) {
            clearAction()
            display(normalized, duration, errorFlag, errorFlag)
            return
        }
        const next = pending.slice()
        next.push({
                      "text": normalized,
                      "duration": duration,
                      "isError": errorFlag
                  })
        while (next.length > 2)
            next.shift()
        pending = next
    }

    function showAction(text, label, callback) {
        const normalized = String(text || "")
        if (normalized.length === 0)
            return
        actionText = String(label || "")
        actionCallback = callback
        pending = []
        display(normalized, defaultDurationMs, true)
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
            isError = false
            return
        }
        const next = pending.slice()
        const entry = next.shift()
        pending = next
        display(entry.text, entry.duration, entry.isError, entry.isError)
    }

    function dismissErrors() {
        pending = pending.filter(entry => !entry.isError)
        if (message.length > 0 && isError) {
            timer.stop()
            message = ""
            isError = false
            showNext()
        }
    }

    Connections {
        target: root.router
        enabled: root.router !== null && root.router !== undefined
        ignoreUnknownSignals: true
        function onRouteChanged() {
            root.dismissErrors()
        }
    }

    Connections {
        target: root.browse
        enabled: root.browse !== null && root.browse !== undefined
        ignoreUnknownSignals: true
        function onLoadErrorChanged() {
            if (root.browse && root.browse.loadFailed)
                root.dismissErrors()
        }
    }

    Connections {
        target: root.liveTv
        enabled: root.liveTv !== null && root.liveTv !== undefined
        ignoreUnknownSignals: true
        function onLoadErrorChanged() {
            if (root.liveTv && root.liveTv.loadFailed)
                root.dismissErrors()
        }
    }

    Timer {
        id: timer
        interval: root.defaultDurationMs
        onTriggered: root.showNext()
    }

    Surface {
        objectName: "toastSurface"
        anchors.horizontalCenter: parent.horizontalCenter
        anchors.bottom: parent.bottom
        anchors.bottomMargin: Metrics.scaled(34)
        width: Math.min(parent.width - Metrics.pageMarginPx * 2, toastContent.implicitWidth + Metrics.scaled(42))
        height: Math.max(Metrics.controlHeightPx, toastContent.implicitHeight + Metrics.scaled(24))
        visible: root.message.length > 0
        baseColor: root.isError ? Theme.errorPanel : Theme.bgPanel
        border.color: root.isError ? Qt.rgba(Theme.errorText.r, Theme.errorText.g, Theme.errorText.b, 0.35) :
                                     Theme.border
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
                color: root.isError ? Theme.errorText : Theme.textPrimary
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
