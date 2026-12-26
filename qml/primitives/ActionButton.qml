import QtQuick
import QtQuick.Templates as T
import "../theme"

T.Control {
    id: root
    property string kind: "secondary"
    property string iconName: ""
    property bool trailingIcon: false
    property bool pointerHovered: hover.hovered
    property bool focused: false
    property string text: ""
    property string captionObjectName: ""
    property int minimumWidth: Metrics.scaled(132)
    signal clicked
    readonly property bool showFocus: (Metrics.keyboardFocusActive && root.activeFocus) || root.focused
    // Something that cannot be taken back.
    property bool destructive: false
    readonly property color foreground: !enabled ? Theme.textMuted : destructive ? Theme.errorText : kind === "current"
                                                                                   ? Theme.accent : kind === "primary"
                                                                                     || kind === "blue"
                                                                                     ? Theme.accentText : kind
                                                                                       === "danger" ? Theme.errorText :
                                                                                                      Theme.textPrimary

    implicitWidth: Math.max(minimumWidth, buttonContent.implicitWidth + Metrics.scaled(trailingIcon ? 8 : 34))
    implicitHeight: Metrics.controlHeightPx
    focusPolicy: Metrics.keyboardFocusActive ? Qt.StrongFocus : Qt.NoFocus
    Accessible.role: Accessible.Button
    Accessible.name: text
    Accessible.focusable: enabled
    Accessible.focused: activeFocus || focused
    Accessible.pressed: tap.pressed
    Accessible.onPressAction: if (enabled)
                                  clicked()

    background: Rectangle {
        radius: Theme.radiusMedium
        color: root.kind === "blue" ? Qt.darker(Theme.paletteBlue, !root.enabled ? 2.8 : tap.showPressed ? 1.25 : 1) :
                                      !root.enabled ? Theme.bgPanel : root.kind === "current" ? Theme.focusedFill :
                                                                                                root.kind === "primary"
                                                                                                ? (tap.showPressed &&
                                                                                                   !Metrics.keyboardFocusActive
                                                                                                   ? Theme.accentDim :
                                                                                                     Theme.accent) :
                                                                                                  root.kind
                                                                                                  === "danger"
                                                                                                  ? Theme.errorPanel :
                                                                                                    tap.showPressed
                                                                                                    ? Theme.bgRaised :
                                                                                                      root.kind
                                                                                                      === "flat"
                                                                                                      ? "transparent" :
                                                                                                        Theme.bgPanel
        border.width: root.kind === "current" ? 0 : root.showFocus ? Theme.focusBorderWidth : root.pointerHovered
                                                                     ? Theme.hoverBorderWidth : root.kind === "flat"
                                                                       ? 0 : Theme.hoverBorderWidth
        border.color: root.kind === "blue" ? (root.showFocus ? Theme.textPrimary : Qt.darker(Theme.paletteBlue, 1.4)) :
                                             !root.enabled ? Theme.border : root.showFocus ? Theme.textPrimary :
                                                                                             root.pointerHovered
                                                                                             ? Theme.borderStrong :
                                                                                               root.kind === "primary"
                                                                                               ? Theme.accentDim :
                                                                                                 root.kind === "danger"
                                                                                                 ? Qt.rgba(
                                                                                                       Theme.errorText.r,
                                                                                                       Theme.errorText.g,
                                                                                                       Theme.errorText.b,
                                                                                                       0.35) : Theme.border
        antialiasing: true
    }

    contentItem: Item {
        clip: true
        Item {
            id: buttonContent
            LayoutMirroring.enabled: root.trailingIcon
            LayoutMirroring.childrenInherit: true
            anchors.centerIn: parent
            // Measure unelided text with an unconstrained AppText using the exact
            // same variable font shaping path without feeding buttonLabel's elided
            // width back into buttonContent.width on Qt 6.12.
            AppText {
                id: labelMeasure
                visible: false
                text: root.text
                font.pixelSize: buttonLabel.font.pixelSize
                font.weight: buttonLabel.font.weight
                elide: Text.ElideNone
                maximumLineCount: 1
                Accessible.ignored: true
            }
            readonly property real maxContentWidth: Math.max(0, parent.width - Metrics.scaled(root.trailingIcon ? 8 :
                                                                                                                  34))
            readonly property bool needsElide: implicitWidth > maxContentWidth
            implicitWidth: Math.ceil(labelMeasure.implicitWidth) + 8 + (buttonIcon.visible ? buttonIcon.width
                                                                                             + Metrics.scaled(8) : 0)
            width: buttonIcon.visible ? Math.min(implicitWidth, maxContentWidth) : maxContentWidth
            height: Math.max(buttonLabel.implicitHeight, buttonIcon.visible ? buttonIcon.height : 0)

            MaterialIcon {
                id: buttonIcon
                anchors.left: parent.left
                anchors.verticalCenter: parent.verticalCenter
                visible: root.iconName.length > 0
                name: root.iconName
                iconSize: Metrics.bodySizePx + 6
                iconColor: root.foreground
                Accessible.ignored: true
            }

            AppText {
                id: buttonLabel
                objectName: root.captionObjectName
                anchors.left: buttonIcon.visible ? buttonIcon.right : parent.left
                anchors.leftMargin: buttonIcon.visible ? Metrics.scaled(8) : 0
                anchors.right: parent.right
                anchors.verticalCenter: parent.verticalCenter
                horizontalAlignment: buttonIcon.visible ? Text.AlignLeft : Text.AlignHCenter
                text: root.text
                color: root.foreground

                font.pixelSize: Metrics.bodySizePx
                font.weight: root.kind === "primary" || root.kind === "blue" || root.kind === "danger" ? Font.DemiBold :
                                                                                                         Font.Medium
                elide: buttonContent.needsElide ? Text.ElideRight : Text.ElideNone
                maximumLineCount: 1
                Accessible.ignored: true
            }
        }
    }

    TouchTapHandler {
        id: tap
        enabled: root.enabled
        onActivated: {
            InputKeys.focus(root)
            root.clicked()
        }
    }

    HoverHandler {
        id: hover
    }
}
