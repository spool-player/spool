pragma ComponentBehavior: Bound
import QtQuick
import QtQuick.Layouts
import Spool

// A sign-in code to type on another device. Instructions sit below its box;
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
    onCodeChanged: {
        copied = false
        if (!code)
            return
        if (hadCode) {
            renewed.visible = true
            Qt.callLater(() => {
                if (renewed.visible)
                    renewed.Accessible.announce(renewed.text, Accessible.Polite)
            })
        }
        hadCode = true
    }
    spacing: Metrics.scaled(14)

    AppText {
        id: renewed
        Layout.fillWidth: true
        visible: false
        text: qsTr("New code")
        font.weight: Font.DemiBold
        font.pixelSize: Metrics.bodySizePx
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
            implicitHeight: codeText.implicitHeight + Metrics.scaled(36)
            baseColor: Theme.accentPanel
            AppText {
                id: codeText
                anchors.centerIn: parent
                width: parent.width - Metrics.scaled(12)
                horizontalAlignment: Text.AlignHCenter
                fontSizeMode: Text.HorizontalFit
                minimumPixelSize: Metrics.scaled(20)
                text: root.code
                font.pixelSize: Metrics.scaled(56)
                font.weight: Font.Bold
                font.letterSpacing: Math.min(Metrics.scaled(14), Math.max(0, width / (root.code.length || 1) - Metrics.scaled(
                                                                              39)))
            }
        }

        ActionButton {
            Layout.alignment: Qt.AlignVCenter
            visible: root.interactive
            iconName: root.copied ? "check" : "content_copy"
            text: root.copied ? "Copied" : "Copy"
            onClicked: {
                clipboard.copyText(root.code)
                root.copied = true
            }
        }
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
