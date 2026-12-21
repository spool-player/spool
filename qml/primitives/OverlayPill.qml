import QtQuick
import "../theme"

// Quiet rounded pill shared by artwork overlays and page badges.
Rectangle {
    id: root

    // Over artwork the pill needs its own dark ground; on the page it does not.
    property bool overlay: false

    radius: height / 2
    color: overlay ? Theme.overlayPill : Theme.bgPanel
    border.width: 1
    border.color: overlay ? Theme.overlayPillBorder : Theme.border
    antialiasing: true
}
