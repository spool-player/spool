import QtQuick
import QtQuick.Layouts
import "../theme"
import "../primitives"
import "../pages"

// Why a Play the viewer asked for could not start: the source, the reason
// and the fix, in one column of buttons. Modal: presses behind it do nothing,
// so further taps on Play cannot stack answers.
FocusScope {
    id: root
    objectName: "playProblemDialog"

    property var problem: ({})
    // settings or signIn: the shell opens the account's screen.
    signal issueAction(string action, string accountId)

    readonly property var issue: problem.issue || ({})
    readonly property string action: String(issue.action || "")
    readonly property var otherSource: problem.otherSource || ({})
    // Someone who only wants to watch comes first: another copy, then the fix.
    readonly property var buttons: [otherButton, actionButton, retryButton, closeButton].filter(button
                                                                                                => button.visible)
    // A press of Play already on its way, or a tap that lands as the dialog
    // appears, must not answer it unread: for a moment after it opens OK and
    // its buttons do nothing. Back closes at once. The key router activates
    // only on a fresh press, so a key repeat never counts.
    readonly property bool acceptHeld: acceptGuard.running
    // How long the hold lasts. Only tests change it, to hold past any stall.
    property int acceptHoldMs: 700

    anchors.fill: parent
    focus: true

    function routeKey(key, phase, repeat) {
        if (InputKeys.isBack(key, false, false)) {
            if (phase === "press" && !repeat)
                close()
            return phase === "press"
        }
        if (!InputKeys.isDirection(key))
            return InputKeys.isAccept(key)
        if (phase === "press" && !InputKeys.isHorizontal(key)) {
            const index = buttons.findIndex(button => button.activeFocus)
            const step = key === Qt.Key_Up ? -1 : 1
            InputKeys.focus(buttons[Math.max(0, Math.min(buttons.length - 1, index + step))])
        }
        return true
    }

    function activate() {
        if (acceptHeld)
            return
        const focused = buttons.find(button => button.activeFocus)
        if (focused)
            focused.clicked()
    }

    function back() {
        close()
        return true
    }

    function close() {
        App.dismissPlayProblem()
    }

    // Every button goes through here, so the guard covers taps too.
    function press(run) {
        if (!acceptHeld)
            run()
    }

    function runAction() {
        if (action === "retry") {
            App.retryPlay()
            return
        }
        // Asked for before the dialog goes, since closing it destroys it.
        issueAction(action, String(problem.accountId || ""))
        App.dismissPlayProblem()
    }

    Component.onCompleted: {
        acceptGuard.start()
        Qt.callLater(function () {
            InputKeys.focus(root.buttons[0])
        })
    }

    Timer {
        id: acceptGuard
        interval: root.acceptHoldMs
    }

    // Swallows every press and wheel turn meant for the page behind.
    Rectangle {
        anchors.fill: parent
        color: "#99000000"

        MouseArea {
            anchors.fill: parent
            acceptedButtons: Qt.AllButtons
            preventStealing: true
            onWheel: wheel => wheel.accepted = true
        }
    }

    Surface {
        id: panel
        anchors.centerIn: parent
        width: Math.min(parent.width - Metrics.scaled(48), Metrics.scaled(560))
        height: Math.min(parent.height - Metrics.scaled(48), content.implicitHeight + Metrics.scaled(48))
        elevated: true
        baseColor: Theme.floatingPanel

        PopupShield {}

        ColumnLayout {
            id: content
            anchors.fill: parent
            anchors.margins: Metrics.scaled(24)
            spacing: Metrics.scaled(16)

            AppText {
                objectName: "playProblemTitle"
                Layout.fillWidth: true
                text: "Can’t play from " + String(root.problem.sourceName || "this source")
                font.pixelSize: Metrics.titleSizePx
                font.weight: Font.DemiBold
                wrapMode: Text.Wrap
                Accessible.role: Accessible.Heading
                Accessible.name: text
            }

            IssueLine {
                objectName: "playProblemIssue"
                Layout.fillWidth: true
                issue: root.issue
                inline: false
            }

            ColumnLayout {
                Layout.fillWidth: true
                Layout.topMargin: Metrics.scaled(4)
                spacing: Metrics.scaled(10)

                ActionButton {
                    id: otherButton
                    objectName: "playProblemOtherSource"
                    Layout.fillWidth: true
                    visible: String(root.otherSource.itemId || "").length > 0
                    kind: "primary"
                    text: "Play from " + String(root.otherSource.name || "")
                    onClicked: root.press(() => App.playOtherSource())
                }
                ActionButton {
                    id: actionButton
                    objectName: "playProblemAction"
                    Layout.fillWidth: true
                    visible: root.action.length > 0
                    kind: otherButton.visible ? "secondary" : "primary"
                    text: String(root.issue.actionLabel || "")
                    onClicked: root.press(root.runAction)
                }
                ActionButton {
                    id: retryButton
                    objectName: "playProblemRetry"
                    Layout.fillWidth: true
                    visible: Boolean(root.problem.retry) && root.action !== "retry"
                    text: "Try again"
                    onClicked: root.press(() => App.retryPlay())
                }
                ActionButton {
                    id: closeButton
                    objectName: "playProblemClose"
                    Layout.fillWidth: true
                    text: "Close"
                    onClicked: root.press(root.close)
                }
            }
        }
    }
}
