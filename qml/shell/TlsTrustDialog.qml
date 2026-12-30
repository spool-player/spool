import QtQuick
import QtQuick.Layouts
import "../theme"
import "../primitives"

FocusScope {
    id: root
    required property var trustController
    required property var inputKeys
    property int actionIndex: 0
    readonly property bool stacked: Metrics.mobileLayout || width < Metrics.scaled(560)

    anchors.fill: parent
    focus: visible

    function routeKey(key, phase, repeat) {
        if (root.inputKeys.isBack(key, false, false))
            return false
        if (!root.inputKeys.isDirection(key))
            return true
        if (phase === "press" && (root.inputKeys.isHorizontal(key) || stacked)) {
            const buttons = [cancelButton, onceButton, rememberButton]
            actionIndex = Math.max(0, Math.min(buttons.length - 1, actionIndex + (key === Qt.Key_Left || key === Qt.Key_Up
                                                                                  ? -1 : 1)))
            root.inputKeys.focus(buttons[actionIndex])
        }
        return true
    }

    function activate() {
        if (actionIndex === 1)
            root.trustController.trustOnce()
        else if (actionIndex === 2)
            root.trustController.remember()
        else
            root.trustController.cancel()
    }

    function back() {
        root.trustController.cancel()
        return true
    }

    onVisibleChanged: {
        if (visible) {
            actionIndex = 0
            Qt.callLater(function () {
                root.inputKeys.focus(cancelButton)
            })
        }
    }

    Rectangle {
        anchors.fill: parent
        color: "#B8000000"
    }

    Surface {
        anchors.centerIn: parent
        width: Math.min(parent.width - Metrics.scaled(72), Metrics.scaled(760))
        height: Math.min(parent.height - Metrics.scaled(72), content.implicitHeight + Metrics.scaled(48))
        elevated: true
        baseColor: Theme.floatingPanel

        ColumnLayout {
            id: content
            anchors.fill: parent
            anchors.margins: Metrics.scaled(24)
            spacing: Metrics.scaled(14)

            AppText {
                Layout.fillWidth: true
                objectName: "clockWarning"
                text: root.trustController.checkClock ? qsTr("Check the date and time on this device.") : qsTr(
                                                            "Certificate trust required")
                font.pixelSize: Metrics.titleSizePx
                font.weight: Font.DemiBold
                wrapMode: Text.Wrap
            }

            AppText {
                Layout.fillWidth: true
                text: qsTr(
                          "The secure connection could not be verified. Compare this SHA-256 fingerprint with the server administrator before continuing.")
                color: Theme.textSecondary
                font.pixelSize: Metrics.bodySizePx
                wrapMode: Text.Wrap
            }

            GridLayout {
                Layout.fillWidth: true
                columns: 2
                columnSpacing: Metrics.scaled(16)
                rowSpacing: Metrics.scaled(8)

                AppText {
                    text: qsTr("Connection")
                    color: Theme.textSecondary
                }
                SecondaryText {
                    Layout.fillWidth: true
                    text: root.trustController.pendingSource + " — " + root.trustController.pendingAuthority
                    wrapMode: Text.WrapAnywhere
                }
                AppText {
                    text: qsTr("Issuer")
                    color: Theme.textSecondary
                }
                SecondaryText {
                    Layout.fillWidth: true
                    text: root.trustController.pendingIssuer || qsTr("Not provided")
                    wrapMode: Text.WrapAnywhere
                }
                AppText {
                    text: qsTr("Fingerprint")
                    color: Theme.textSecondary
                }
                SecondaryText {
                    Layout.fillWidth: true
                    text: root.trustController.pendingFingerprint
                    wrapMode: Text.WrapAnywhere
                }
                AppText {
                    text: qsTr("TLS error")
                    color: Theme.textSecondary
                }
                AppText {
                    Layout.fillWidth: true
                    text: root.trustController.pendingErrors || qsTr("Certificate verification failed")
                    color: Theme.errorText
                    wrapMode: Text.Wrap
                }
            }

            GridLayout {
                columns: root.stacked ? 1 : 3
                Layout.fillWidth: true
                Layout.topMargin: Metrics.scaled(8)
                columnSpacing: Metrics.scaled(10)
                rowSpacing: Metrics.scaled(10)

                ActionButton {
                    id: cancelButton
                    objectName: "cancelTrust"
                    kind: root.trustController.checkClock ? "primary" : "secondary"
                    Layout.fillWidth: true
                    text: qsTr("Cancel")
                    onActiveFocusChanged: if (activeFocus)
                                              root.actionIndex = 0
                    onClicked: root.trustController.cancel()
                }
                ActionButton {
                    id: onceButton
                    Layout.fillWidth: true
                    text: qsTr("Trust once")
                    onActiveFocusChanged: if (activeFocus)
                                              root.actionIndex = 1
                    onClicked: root.trustController.trustOnce()
                }
                ActionButton {
                    id: rememberButton
                    Layout.fillWidth: true
                    text: qsTr("Remember")
                    onActiveFocusChanged: if (activeFocus)
                                              root.actionIndex = 2
                    kind: root.trustController.checkClock ? "secondary" : "primary"
                    onClicked: root.trustController.remember()
                }
            }
        }
    }
}
