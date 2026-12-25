import QtQuick
import QtQuick.Layouts
import QtQuick.Templates as T
import "../theme"

T.Control {
    id: root
    property string title: ""
    property string description: ""
    property string valueText: ""
    property bool valueTextVisible: true
    property bool rowFocus: activeFocus
    property bool pointerActivationEnabled: true
    readonly property bool compactLayout: Metrics.lane(root.width) === "compact"
    // How many leading items from `trailing` drop below the description on a
    // compact lane (e.g. SliderRow's slider or SelectRow's dropdown).
    property int compactFooterTrailingCount: 0
    // Controls placed where valueText would otherwise go, laid out rather than
    // anchored so the title column cannot run underneath them. Kept as a list
    // property so `trailing[0]` keeps its identity when compact layout moves it
    // to the footer line.
    property list<Item> trailing
    signal clicked
    focusPolicy: Qt.StrongFocus
    focus: true
    implicitHeight: Math.max(Metrics.touchTargetPx, Metrics.scaled(68), implicitContentHeight + Metrics.scaled(28))
    leftPadding: Metrics.scaled(14)
    rightPadding: Metrics.scaled(14)
    topPadding: Metrics.scaled(14)
    bottomPadding: Metrics.scaled(14)
    Accessible.role: Accessible.Button
    Accessible.name: title
    Accessible.description: description + (valueTextVisible && valueText.length ? ". " + valueText : "")
    Accessible.focused: rowFocus
    Accessible.onPressAction: if (enabled && pointerActivationEnabled)
                                  clicked()

    function placeTrailing() {
        const footerCount = compactLayout ? Math.max(0, compactFooterTrailingCount) : 0
        for (let i = 0; i < trailing.length; ++i) {
            const item = trailing[i]
            if (!item)
                continue
            item.parent = i < footerCount ? footerColumn : trailingRow
        }
    }

    Component.onCompleted: placeTrailing()
    onCompactLayoutChanged: placeTrailing()
    onCompactFooterTrailingCountChanged: placeTrailing()
    onTrailingChanged: placeTrailing()

    background: Surface {
        focused: root.rowFocus && Metrics.keyboardFocusActive
        hovered: (hover.hovered && Metrics.keyboardFocusActive) || tap.showPressed
    }

    HoverHandler {
        id: hover
    }
    TouchTapHandler {
        id: tap
        enabled: root.pointerActivationEnabled
        onActivated: {
            if (root.focusPolicy !== Qt.NoFocus)
                InputKeys.focus(root)
            root.clicked()
        }
    }

    contentItem: ColumnLayout {
        spacing: root.compactLayout ? Metrics.scaled(8) : 0

        RowLayout {
            Layout.fillWidth: true
            Layout.minimumWidth: 0
            spacing: Metrics.scaled(18)

            ColumnLayout {
                Layout.fillWidth: true
                Layout.minimumWidth: 0
                spacing: Metrics.scaled(3)
                AppText {
                    Layout.fillWidth: true
                    Layout.minimumWidth: 0
                    text: root.title
                    font.pixelSize: Metrics.bodySizePx
                    font.weight: Font.Medium
                    wrapMode: root.compactLayout ? Text.Wrap : Text.NoWrap
                    maximumLineCount: root.compactLayout ? 2 : 1
                    elide: Text.ElideRight
                }
                AppText {
                    text: root.description
                    visible: !root.compactLayout && text.length > 0
                    color: Theme.textMuted
                    font.pixelSize: Metrics.metaSizePx
                    elide: Text.ElideRight
                    Layout.fillWidth: true
                    Layout.minimumWidth: 0
                }
            }

            SecondaryText {
                visible: root.valueTextVisible && text.length > 0
                text: root.valueText
                color: Theme.textSecondary
                font.pixelSize: Metrics.metaSizePx
                Layout.maximumWidth: Math.max(Metrics.scaled(96), root.width * 0.42)
                maximumLineCount: 1
                elide: Text.ElideRight
            }

            RowLayout {
                id: trailingRow
                visible: children.length > 0
                spacing: Metrics.scaled(12)
                Layout.alignment: Qt.AlignVCenter
            }
        }

        AppText {
            visible: root.compactLayout && root.description.length > 0
            text: root.description
            color: Theme.textMuted
            font.pixelSize: Metrics.metaSizePx
            wrapMode: Text.Wrap
            Layout.fillWidth: true
            Layout.minimumWidth: 0
        }

        ColumnLayout {
            id: footerColumn
            visible: children.length > 0
            Layout.fillWidth: true
            Layout.minimumWidth: 0
            spacing: Metrics.scaled(8)
        }
    }
}
