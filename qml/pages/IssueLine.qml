import QtQuick
import QtQuick.Layouts
import "../theme"
import "../primitives"

// One health note about a source: an icon in the note's colour, its sentence,
// and what it affects. On a card the detail follows the sentence on the same
// line; on the details page each detail has its own line.
RowLayout {
    id: root

    property var issue: ({})
    property bool inline: true

    readonly property string severity: String(issue.severity || "info")
    readonly property color tone: severity === "error" ? Theme.errorText : severity === "warning" ? Theme.pending :
                                                                                                    Theme.textMuted

    readonly property var details: issue.details || []
    readonly property string text: inline && details.length > 0 ? String(issue.summary) + ": " + details.join(", ") :
                                                                  String(issue.summary || "")

    spacing: Metrics.scaled(8)
    Accessible.role: Accessible.StaticText
    Accessible.name: severity === "error" ? qsTr("Problem: %1").arg(text) : severity === "warning" ? qsTr("Warning: %1").arg(
                                                                                                         text) : text

    MaterialIcon {
        Layout.alignment: Qt.AlignTop
        Layout.topMargin: Math.max(0, Math.round((sentence.font.pixelSize * 1.3 - iconSize) / 2))
        name: root.severity === "error" ? "error" : root.severity === "warning" ? "warning" : "info"
        iconSize: Metrics.scaled(18)
        iconColor: root.tone
        Accessible.ignored: true
    }
    ColumnLayout {
        Layout.fillWidth: true
        spacing: Metrics.scaled(2)
        AppText {
            id: sentence
            objectName: "issueText:" + String(root.issue.code || "")
            Layout.fillWidth: true
            text: root.text
            color: root.severity === "info" ? Theme.textMuted : root.tone
            font.pixelSize: Metrics.bodySizePx
            wrapMode: Text.Wrap
            maximumLineCount: root.inline ? 2 : 4
            elide: Text.ElideRight
            Accessible.ignored: true
        }
        Repeater {
            model: root.inline ? [] : root.details
            delegate: SecondaryText {
                required property var modelData
                Layout.fillWidth: true
                text: String(modelData)
                color: Theme.textMuted
                font.pixelSize: Metrics.metaSizePx
                wrapMode: Text.Wrap
                Accessible.ignored: true
            }
        }
    }
}
