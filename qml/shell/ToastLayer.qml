import QtQuick
import QtQuick.Layouts
import "../theme"
import "../primitives"

Item {
    id: root
    property string message: ""
    property bool isError: false
    property bool pageScoped: false
    property var pending: []
    property string actionText: ""
    property var actionCallback: null
    property var app: typeof App !== "undefined" ? App : null
    property var router: typeof Router !== "undefined" ? Router : null
    property var browse: typeof Browse !== "undefined" ? Browse : null
    property var liveTv: typeof LiveTv !== "undefined" ? LiveTv : null
    // What already stands at the foot of the window: the bars, then the update
    // card or an open menu on top of them. Toasts clear the tallest.
    property real chromeInset: 0
    property real cardTop: 0
    property real menuTop: 0
    readonly property real bottomInset: {
        const covered = Math.max(cardTop, menuTop)
        return covered > 0 ? covered + Metrics.scaled(12) : chromeInset > 0 ? chromeInset + Metrics.scaled(16) : 0
    }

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

    function display(text, duration, assertive, error, scoped) {
        message = text
        isError = Boolean(error)
        pageScoped = Boolean(scoped)
        timer.interval = duration
        timer.restart()
        Accessible.announce(text, assertive ? Accessible.Assertive : Accessible.Polite)
    }

    function show(text, durationMs, isError, pageScoped) {
        const normalized = String(text || "")
        if (normalized.length === 0)
            return
        const duration = durationMs > 0 ? durationMs : defaultDurationMs
        const errorFlag = Boolean(isError)
        const scopedFlag = Boolean(pageScoped)
        if (message.length === 0) {
            clearAction()
            display(normalized, duration, errorFlag, errorFlag, scopedFlag)
            return
        }
        const next = pending.slice()
        next.push({
                      "text": normalized,
                      "duration": duration,
                      "isError": errorFlag,
                      "pageScoped": scopedFlag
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
            isError = false
            pageScoped = false
            return
        }
        const next = pending.slice()
        const entry = next.shift()
        pending = next
        display(entry.text, entry.duration, entry.isError, entry.isError, entry.pageScoped)
    }

    function dismissPageErrors() {
        pending = pending.filter(entry => !entry.pageScoped)
        if (message.length > 0 && pageScoped) {
            timer.stop()
            message = ""
            isError = false
            pageScoped = false
            showNext()
        }
    }

    Connections {
        target: root.app
        enabled: root.app !== null && root.app !== undefined
        ignoreUnknownSignals: true
        function onPageErrorToast(message) {
            root.show(message, 0, true, true)
        }
    }

    Connections {
        target: root.router
        enabled: root.router !== null && root.router !== undefined
        ignoreUnknownSignals: true
        function onRouteChanged() {
            root.dismissPageErrors()
        }
    }

    Connections {
        target: root.browse
        enabled: root.browse !== null && root.browse !== undefined
        ignoreUnknownSignals: true
        function onLoadErrorChanged() {
            if (root.browse && root.browse.loadFailed)
                root.dismissPageErrors()
        }
    }

    Connections {
        target: root.liveTv
        enabled: root.liveTv !== null && root.liveTv !== undefined
        ignoreUnknownSignals: true
        function onLoadErrorChanged() {
            if (root.liveTv && root.liveTv.loadFailed)
                root.dismissPageErrors()
        }
    }

    Timer {
        id: timer
        interval: root.defaultDurationMs
        onTriggered: root.showNext()
    }

    Surface {
        id: toastSurface
        objectName: "toastSurface"
        anchors.horizontalCenter: parent.horizontalCenter
        anchors.bottom: parent.bottom
        anchors.bottomMargin: root.bottomInset > 0 ? root.bottomInset : Metrics.scaled(34)
        width: Math.min(parent.width - Metrics.pageMarginPx * 2, toastContent.implicitWidth + Metrics.scaled(42))
        height: Math.max(Metrics.controlHeightPx, toastContent.implicitHeight + Metrics.scaled(24))
        visible: root.message.length > 0
        baseColor: root.isError ? Theme.errorPanel : Theme.bgPanel
        border.color: root.isError ? Qt.rgba(Theme.errorText.r, Theme.errorText.g, Theme.errorText.b, 0.35) :
                                     Theme.border
        elevated: true

        GridLayout {
            id: toastContent
            anchors.left: parent.left
            anchors.right: parent.right
            anchors.verticalCenter: parent.verticalCenter
            anchors.leftMargin: Metrics.scaled(21)
            anchors.rightMargin: Metrics.scaled(21)
            columns: root.actionText.length > 0 && toastSurface.width < Metrics.scaled(380) ? 1 : 2
            columnSpacing: Metrics.scaled(16)
            rowSpacing: Metrics.scaled(8)

            AppText {
                objectName: "toastMessage"
                Layout.fillWidth: true
                Layout.minimumWidth: 0
                text: root.message
                Accessible.role: Accessible.AlertMessage
                Accessible.name: text
                color: root.isError ? Theme.errorText : Theme.textPrimary
                font.pixelSize: Metrics.bodySizePx
                wrapMode: Text.Wrap
            }

            ActionButton {
                visible: root.actionText.length > 0
                minimumWidth: 0
                Layout.alignment: toastContent.columns === 1 ? Qt.AlignRight : Qt.AlignVCenter
                Layout.maximumWidth: Math.max(0, toastContent.width)
                text: root.actionText
                kind: "flat"
                onClicked: root.triggerAction()
            }
        }
    }
}
