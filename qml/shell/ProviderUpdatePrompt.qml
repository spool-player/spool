pragma ComponentBehavior: Bound
import QtQuick
import QtQuick.Layouts
import "../theme"
import "../primitives"

// Offered on Home for updates that need the viewer: every update under "Ask
// first", and an update that waits for review under any policy. "Not now" is
// remembered for that version. A remote reaches it because it takes focus as
// it appears; Back hands focus back without answering.
FocusScope {
    id: root

    property bool shown: false
    property var store: Store
    property var settings: Settings
    // What Back set aside: these exact updates stay out of the way until
    // something else needs the viewer.
    property string setAside: ""

    readonly property string policy: {
        root.settings.values
        return String(root.settings.value("providers/updates") || "auto")
    }
    readonly property var pending: (store.updates || []).filter(entry => !entry.dismissed && (entry.review || policy
                                                                                              === "ask"))
    readonly property var review: pending.find(entry => entry.review) || null
    // A review is asked about on its own; the rest together.
    readonly property var offered: review ? [review] : pending
    readonly property string offeredKey: offered.map(entry => entry.id + "@" + entry.version).join(",")
    readonly property bool visibleNow: shown && offered.length > 0 && offeredKey !== setAside
    readonly property var buttons: [notNowButton, updateButton]
    // The prompt can appear under a remote press already on its way. For a
    // moment after it takes focus on its own, OK does nothing; direction
    // keys and Back work at once. The key router only activates on a fresh
    // press, so a repeat or the release of an earlier press never counts.
    readonly property bool acceptHeld: acceptGuard.running

    // The shell gives the prompt focus, or takes it back.
    signal focusRequested
    signal leaveRequested

    height: visibleNow ? card.height : 0
    visible: visibleNow

    onVisibleNowChanged: if (visibleNow)
                             Qt.callLater(root.askForFocus)
    onActiveFocusChanged: if (activeFocus && !notNowButton.activeFocus && !updateButton.activeFocus)
                              InputKeys.focus(updateButton)

    function askForFocus() {
        if (!visibleNow)
            return
        focusRequested()
        if (activeFocus)
            acceptGuard.restart()
    }

    function names(entries) {
        const list = entries.map(entry => String(entry.name || entry.id))
        if (list.length <= 1)
            return list.join("")
        return qsTr("%1 and %2").arg(list.slice(0, -1).join(", ")).arg(list[list.length - 1])
    }

    function title() {
        if (review)
            return qsTr("%1 update needs your OK").arg(names([review]))
        return offered.length > 1 ? qsTr("Updates for %1").arg(names(offered)) : qsTr("Update for %1").arg(names(
                                                                                                               offered))
    }

    function detail() {
        if (review)
            return qsTr("Version %1 can do more than before.").arg(review.version)
        if (offered.length === 1)
            return offered[0].notes ? qsTr("Version %1. What’s new: %2").arg(offered[0].version).arg(offered[0].notes) :
                                      qsTr("Version %1").arg(offered[0].version)
        return ""
    }

    function dismiss() {
        for (const entry of offered)
            store.dismissUpdate(entry.id)
        leaveRequested()
    }

    function accept() {
        const entries = offered.slice()
        leaveRequested()
        // A review opens the shell's review dialog; the rest install now.
        for (const entry of entries)
            store.update(entry.id)
    }

    function routeKey(key, phase, repeat) {
        if (InputKeys.isBack(key, false, false))
            return false
        if (!InputKeys.isDirection(key))
            return InputKeys.isAccept(key)
        if (phase !== "press")
            return true
        if (key === Qt.Key_Left || key === Qt.Key_Right) {
            InputKeys.focus(key === Qt.Key_Left ? notNowButton : updateButton)
        } else if (key === Qt.Key_Up) {
            leaveRequested()
        }
        return true
    }

    function activate() {
        if (acceptHeld)
            return
        if (notNowButton.activeFocus)
            dismiss()
        else
            accept()
    }

    function back() {
        setAside = offeredKey
        leaveRequested()
        return true
    }

    Timer {
        id: acceptGuard
        interval: 700
    }

    Surface {
        id: card
        objectName: "providerUpdatePrompt"
        anchors.horizontalCenter: parent.horizontalCenter
        width: Math.min(parent.width - Metrics.pageMarginPx * 2, Metrics.scaled(720))
        height: content.implicitHeight + Metrics.scaled(28)
        baseColor: Theme.floatingPanel
        elevated: true

        readonly property bool narrow: width < Metrics.scaled(560)

        GridLayout {
            id: content
            anchors.left: parent.left
            anchors.right: parent.right
            anchors.verticalCenter: parent.verticalCenter
            anchors.leftMargin: Metrics.scaled(18)
            anchors.rightMargin: Metrics.scaled(14)
            columns: card.narrow ? 1 : 2
            columnSpacing: Metrics.scaled(12)
            rowSpacing: Metrics.scaled(10)

            RowLayout {
                Layout.fillWidth: true
                Layout.minimumWidth: 0
                spacing: Metrics.scaled(12)

                MaterialIcon {
                    Layout.alignment: Qt.AlignTop
                    name: "system_update"
                    iconSize: Metrics.scaled(24)
                    iconColor: Theme.accent
                }

                ColumnLayout {
                    Layout.fillWidth: true
                    spacing: Metrics.scaled(2)
                    AppText {
                        objectName: "providerUpdatePromptTitle"
                        Layout.fillWidth: true
                        text: root.title()
                        font.pixelSize: Metrics.bodySizePx
                        font.weight: Font.Medium
                        wrapMode: Text.Wrap
                    }
                    SecondaryText {
                        objectName: "providerUpdatePromptDetail"
                        Layout.fillWidth: true
                        visible: text.length > 0
                        text: root.detail()
                        wrapMode: Text.Wrap
                        maximumLineCount: 3
                        elide: Text.ElideRight
                    }
                }
            }

            RowLayout {
                Layout.fillWidth: card.narrow
                Layout.alignment: Qt.AlignRight | Qt.AlignVCenter
                spacing: Metrics.scaled(10)

                ActionButton {
                    id: notNowButton
                    objectName: "providerUpdateNotNow"
                    minimumWidth: card.narrow ? 0 : Metrics.scaled(132)
                    Layout.fillWidth: card.narrow
                    Layout.minimumWidth: 0
                    text: qsTr("Not now")
                    kind: "flat"
                    onClicked: root.dismiss()
                }
                ActionButton {
                    id: updateButton
                    objectName: "providerUpdateAccept"
                    minimumWidth: card.narrow ? 0 : Metrics.scaled(132)
                    Layout.fillWidth: card.narrow
                    Layout.minimumWidth: 0
                    text: root.review ? qsTr("Review") : qsTr("Update")
                    kind: "primary"
                    onClicked: root.accept()
                }
            }
        }
    }
}
