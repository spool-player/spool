pragma ComponentBehavior: Bound
import QtQuick
import QtQuick.Layouts
import Spool

// A sign-in code to type on another device. Instructions come first;
// the address can be followed wherever there is a browser, and the code can
// be copied wherever there is a clipboard.
ColumnLayout {
    id: root
    property string code: ""
    property string instructions: ""
    property string linkUrl: ""
    property bool copied: false
    readonly property string linkText: linkUrl.replace(/^https?:\/\//i, "").replace(/\/+$/, "")
    readonly property bool interactive: !Platform.isTV

    property bool hadCode: false
    function resetNotice() {
        hadCode = false
        renewalTimeout.stop()
    }
    onCodeChanged: {
        copied = false
        renewalTimeout.stop()
        if (!code)
            return
        if (hadCode) {
            renewalTimeout.restart()
            Qt.callLater(() => {
                if (renewed.visible)
                    renewed.Accessible.announce(renewed.text, Accessible.Polite)
            })
        }
        hadCode = true
    }
    spacing: Metrics.scaled(14)

    Timer {
        id: renewalTimeout
        objectName: "renewalTimeout"
        interval: 10000
    }
    AppText {
        Layout.fillWidth: true
        visible: !!root.instructions
        text: root.instructions
        wrapMode: Text.WordWrap
        color: Theme.textSecondary
        font.pixelSize: Metrics.scaled(22)
        lineHeight: 1.15
    }

    AppText {
        Layout.fillWidth: true
        visible: !!root.linkUrl
        text: root.linkText
        elide: Text.ElideRight
        color: Theme.accent
        font.pixelSize: Metrics.scaled(30)
        font.weight: Font.DemiBold
        font.underline: root.interactive && linkHover.hovered
        HoverHandler {
            id: linkHover
            enabled: root.interactive
            cursorShape: Qt.PointingHandCursor
        }
        TapHandler {
            enabled: root.interactive
            margin: Math.max(0, (Metrics.touchTargetPx - parent.height) / 2)
            onTapped: Qt.openUrlExternally(root.linkUrl)
        }
    }

    RowLayout {
        Layout.fillWidth: true
        Layout.topMargin: Metrics.scaled(6)
        spacing: Metrics.scaled(12)

        Loader {
            active: Platform.isTV && !!root.linkUrl && !!root.code
            visible: active
            Layout.preferredWidth: Math.round(Math.min(root.width * 0.47, Metrics.viewportHeight * 0.34))
            Layout.preferredHeight: Layout.preferredWidth
            sourceComponent: Image {
                objectName: "signInQr"
                source: SignIn.qrCode(root.linkUrl)
                sourceSize: Qt.size(width, height)
                smooth: false
                Accessible.ignored: true
            }
        }
        Surface {
            Layout.fillWidth: true
            implicitHeight: digits.implicitHeight + Metrics.scaled(36)
            baseColor: Theme.accentPanel
            Column {
                id: digits
                anchors.centerIn: parent
                width: parent.width - Metrics.scaled(12)
                spacing: Metrics.scaled(4)
                AppText {
                    width: parent.width
                    horizontalAlignment: Text.AlignHCenter
                    fontSizeMode: Text.HorizontalFit
                    minimumPixelSize: Metrics.scaled(20)
                    text: root.code
                    font.pixelSize: Metrics.scaled(56)
                    font.weight: Font.Bold
                    font.letterSpacing: Math.min(Metrics.scaled(14), Math.max(0, width / (root.code.length || 1)
                                                                              - Metrics.scaled(39)))
                }
                AppText {
                    id: renewed
                    width: parent.width
                    visible: renewalTimeout.running
                    text: qsTr("New code. The last one ran out.")
                    font.weight: Font.DemiBold
                    font.pixelSize: Metrics.bodySizePx
                    horizontalAlignment: Text.AlignHCenter
                    wrapMode: Text.WordWrap
                }
            }
        }

        ActionButton {
            Layout.alignment: Qt.AlignVCenter
            visible: root.interactive
            iconName: root.copied ? "check" : "content_copy"
            text: root.copied ? qsTr("Copied") : qsTr("Copy")
            onClicked: {
                clipboard.copyText(root.code)
                root.copied = true
            }
        }
    }
    // Qt Quick has no clipboard of its own; a text editor's does.
    TextEdit {
        id: clipboard
        visible: false
        function copyText(value) {
            text = value
            selectAll()
            copy()
            text = ""
        }
    }
}
