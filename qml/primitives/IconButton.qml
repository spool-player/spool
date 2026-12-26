import QtQuick
import QtQuick.Templates as T
import "../theme"

T.Control {
    id: root
    property string iconText: ""
    property string iconName: ""
    property bool selected: false
    property bool checked: false
    property bool railStyle: false
    property bool chromeless: false
    property bool pointerHovered: hover.hovered && Metrics.pointerActive
    // Touch targets may grow without enlarging the glyph. Size from the
    // visual control scale, bounded by both dimensions of the actual button.
    property real iconRatio: railStyle ? 0.545 : 0.5
    property string accessibleName: ""
    property color iconColor: !root.enabled ? Theme.textDisabled : root.selected ? Theme.accent : root.focusRingVisible
                                                                                   || root.pointerHovered
                                                                                   ? Theme.textPrimary :
                                                                                     Theme.textSecondary
    // A click normally leaves the keyboard selection on what was clicked, so
    // a remote or a keyboard carries on from there. A button that navigates
    // away wants the opposite: the selection belongs to the page it opens,
    // and a ring painted on the button first only flashes on the way out --
    // it lands on mouse press, so it is on screen for the whole time a finger
    // rests on the button before the page even starts changing. Focusing it
    // by keyboard still works: that goes through forceActiveFocus, which no
    // focus policy gates.
    property bool focusOnClick: true
    property alias acceptedButtons: tap.acceptedButtons
    // Lists can own the actual focus while routing OK to a row action.
    property bool focused: false
    readonly property bool focusRingVisible: focused || (Metrics.keyboardFocusActive && root.activeFocus)
    // Under a finger the page that is open is a filled pill. An outline there
    // reads as the keyboard's, which has its own when it is in use.
    readonly property bool pillShown: railStyle && selected && Metrics.mobileLayout && !focusRingVisible
    signal clicked

    width: Math.max(Metrics.touchTargetPx, Metrics.scaled(44))
    height: width
    focusPolicy: Metrics.keyboardFocusActive && root.focusOnClick ? Qt.StrongFocus : Qt.NoFocus

    Accessible.role: Accessible.Button
    Accessible.name: root.accessibleName || root.iconText
    Accessible.focusable: root.enabled
    Accessible.focused: root.activeFocus
    Accessible.pressed: tap.pressed
    Accessible.onPressAction: {
        if (root.enabled) {
            if (root.focusOnClick)
                InputKeys.focus(root)
            root.clicked()
        }
    }

    background: Rectangle {
        radius: Theme.radiusSmall
        color: root.pillShown ? "transparent" : root.chromeless ? (tap.showPressed ? Theme.bgHover : "transparent") :
                                                                  tap.showPressed ? Theme.bgHover : root.railStyle
                                                                                    && root.selected
                                                                                    ? Theme.accentPanel : root.selected
                                                                                      ? Theme.bgPanel : "transparent"
        border.width: root.pillShown ? 0 : root.focusRingVisible ? Theme.focusBorderWidth : !root.chromeless && (
                                                                       root.selected || root.pointerHovered)
                                                                   ? Theme.hoverBorderWidth : 0
        border.color: root.focusRingVisible ? Theme.accent : root.selected ? Theme.accent : Theme.borderStrong
        antialiasing: true

        Rectangle {
            objectName: "railPill"
            visible: root.pillShown
            anchors.centerIn: parent
            width: parent.width
            height: Math.round(parent.height * 0.68)
            radius: height / 2
            color: tap.showPressed ? Theme.bgHover : Theme.focusedFill
        }

        Rectangle {
            visible: border.width > 0
            anchors.fill: parent
            anchors.margins: -Metrics.scaled(4)
            radius: parent.radius + Metrics.scaled(4)
            color: "transparent"
            border.width: !root.chromeless && root.railStyle && root.focusRingVisible ? Theme.focusBorderWidth : 0
            border.color: Theme.accent
            opacity: 0.55
        }
    }

    contentItem: Item {
        MaterialIcon {
            anchors.centerIn: parent
            visible: root.iconName.length > 0
            name: root.iconName
            iconSize: Math.round(Math.min(root.width, root.height, Metrics.scaled(44)) * root.iconRatio)
            iconColor: root.iconColor
            Accessible.ignored: true
        }

        AppText {
            anchors.fill: parent
            visible: root.iconName.length === 0
            text: root.iconText
            font.pixelSize: Metrics.scaled(20)
            font.weight: Font.DemiBold
            color: root.selected ? Theme.accent : root.focusRingVisible || root.pointerHovered ? Theme.textPrimary :
                                                                                                 Theme.textSecondary
            horizontalAlignment: Text.AlignHCenter
            verticalAlignment: Text.AlignVCenter
            Accessible.ignored: true
        }
    }

    TouchTapHandler {
        id: tap
        onActivated: {
            if (root.focusOnClick)
                InputKeys.focus(root)
            root.clicked()
        }
    }

    HoverHandler {
        id: hover
    }
}
