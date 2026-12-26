import QtQuick
import "../theme"

// The panel every menu is drawn in. On a phone it is a sheet instead: it rises
// from the bottom edge, where the thumb is, over a dimmed app, and a drag down
// puts it away. Owners position it as a popup and never as a sheet.
Surface {
    id: root
    default property alias content: body.data
    property bool open: false
    property real openHeight: 0
    readonly property bool sheet: Metrics.sheetMenus
    // The list inside, when there is one: pulled down at its top, it takes the
    // sheet with it.
    property Flickable scroller: null
    // Off while the finger that opened the sheet is still down.
    property bool dismissArmed: true
    readonly property bool sheetShown: sheet && open
    property real sheetOffset: 0
    readonly property real handleHeight: sheet ? Metrics.scaled(24) : 0
    readonly property real sheetInset: sheet && sheetHost ? sheetHost.SafeArea.margins.bottom : 0
    property Item sheetHost: null
    // For an owner whose layer the sheet must not leave.
    property Item host: null
    property color scrimColor: "#99000000"
    // How much of the screen the sheet takes before it is pulled up by its top.
    property real sheetShare: sheetLimit
    readonly property real sheetLimit: 0.85
    readonly property real sheetFullHeight: sheetHost ? Math.min(sheetHost.height * sheetLimit, openHeight + handleHeight
                                                                 + sheetInset) : 0
    readonly property real sheetLift: sheetHost ? Math.max(0, sheetFullHeight - sheetHost.height * sheetShare) : 0

    signal sheetDismissed

    height: open ? openHeight : 0
    visible: open
    z: 21
    baseColor: Theme.bgRaised
    elevated: true
    clip: true

    // Over everything the key router holds, but inside it. Beside it, a row
    // that takes the focus takes it from the router for good: no key, Back
    // included, would reach the app any more, not even with the sheet away.
    function outermostItem() {
        let item = parent
        while (item && !item.routesKeys && item.parent && item.parent.parent)
            item = item.parent
        return item
    }

    onSheetShownChanged: {
        sheetMotion.stop()
        if (!sheetShown)
            return
        // The keyboard would lie over the bottom of it.
        if (Qt.inputMethod.visible)
            Qt.inputMethod.hide()
        sheetHost = host || outermostItem()
        sheetOffset = Theme.reducedMotion ? 0 : openHeight
        slideTo(0, false)
    }

    function slideTo(offset, dismiss) {
        sheetMotion.stop()
        sheetMotion.dismissing = dismiss
        sheetMotion.to = offset
        sheetMotion.start()
    }

    states: State {
        name: "sheet"
        when: root.sheetShown && root.sheetHost !== null

        ParentChange {
            target: root
            parent: root.sheetHost
        }
        PropertyChanges {
            root.x: Math.round((root.sheetHost.width - root.width) / 2)
            // With a field in it, out of the way of the keyboard.
            root.y: Qt.inputMethod.visible ? root.sheetHost.SafeArea.margins.top : root.sheetHost.height - root.height
            root.width: Math.min(root.sheetHost.width, Metrics.scaled(720))
            // Pulled up, it grows instead of leaving the edge.
            root.height: root.sheetFullHeight - Math.max(0, root.sheetLift + Math.min(0, root.sheetOffset))
            root.z: 70
            root.bottomLeftRadius: 0
            root.bottomRightRadius: 0
            root.border.width: 0
        }
    }

    transform: Translate {
        y: root.sheetShown ? Math.max(0, root.sheetOffset) : 0
    }

    NumberAnimation {
        id: sheetMotion
        property bool dismissing: false
        target: root
        property: "sheetOffset"
        duration: Theme.reducedMotion ? 0 : 200
        easing.type: Easing.OutCubic
        onFinished: if (dismissing)
                        root.sheetDismissed()
    }

    Rectangle {
        objectName: "menuSheetScrim"
        parent: root.sheetHost
        anchors.fill: parent
        z: 69
        visible: root.sheetShown
        color: root.scrimColor
        opacity: root.height > 0 ? Math.max(0, 1 - root.sheetOffset / root.height) : 0

        // Both, as in PopupShield, and each answers for its own device: the
        // handler takes a touch before the area sees it, the area a mouse.
        MouseArea {
            anchors.fill: parent
            onClicked: if (root.dismissArmed)
                           root.sheetDismissed()

            TapHandler {
                acceptedDevices: PointerDevice.TouchScreen
                gesturePolicy: TapHandler.ReleaseWithinBounds
                onTapped: if (root.dismissArmed)
                              root.sheetDismissed()
            }
        }
    }

    // Inert rows and panel padding belong to the popup, not its dismiss
    // backdrop. Row handlers remain free to give a drag to their Flickable.
    PopupShield {}

    Item {
        id: body
        anchors.fill: parent
        anchors.topMargin: root.handleHeight
        anchors.bottomMargin: root.sheetInset
    }

    Rectangle {
        objectName: "menuSheetHandle"
        anchors.horizontalCenter: parent.horizontalCenter
        y: Metrics.scaled(10)
        width: Metrics.scaled(36)
        height: Metrics.scaled(4)
        radius: height / 2
        color: Theme.borderStrong
        visible: root.sheet
    }

    // Watches the finger without taking it from the rows or the list, so a tap
    // stays a tap and a long list still scrolls.
    Item {
        anchors.fill: parent

        PointHandler {
            id: finger
            property real lastY: 0
            property real speed: 0
            property bool onTop: false
            enabled: root.sheetShown
            acceptedDevices: PointerDevice.TouchScreen
            onActiveChanged: {
                if (active) {
                    lastY = point.scenePosition.y
                    speed = 0
                    onTop = point.position.y < root.handleHeight + Metrics.controlHeightPx
                } else if (root.sheetOffset < 0) {
                    root.slideTo(root.sheetOffset < -root.sheetLift / 2 ? -root.sheetLift : 0, false)
                } else if (root.sheetOffset > 0 && !sheetMotion.dismissing) {
                    const away = speed > Metrics.scaled(700) || root.sheetOffset > root.height * 0.4 && speed >= 0
                    root.slideTo(away ? root.height : 0, away)
                }
            }
            onPointChanged: {
                if (!active)
                    return
                const moved = point.scenePosition.y - lastY
                lastY = point.scenePosition.y
                speed = point.velocity.y
                const atTop = !root.scroller || root.scroller.contentY <= root.scroller.originY
                const pulled = point.scenePosition.y - point.scenePressPosition.y
                const lifting = onTop && root.sheetLift > 0 && (root.sheetOffset < 0 || -pulled
                                                                > Qt.styleHints.startDragDistance)
                if (root.sheetOffset > 0 || lifting || (moved > 0 && atTop && pulled
                                                        > Qt.styleHints.startDragDistance)) {
                    sheetMotion.stop()
                    root.sheetOffset = Math.max(onTop ? -root.sheetLift : Math.min(0, root.sheetOffset), root.sheetOffset
                                                + moved)
                }
            }
        }
    }
}
