import QtQuick
import "../theme"

// The pointer on a row that the keys can select too. A row that opens or
// scrolls under a mouse at rest is hovered like any other, only a frame later:
// between two presses that would send the keys on from a row nobody chose. So
// a row is pointed at only by a pointer that has moved since the last key.
HoverHandler {
    readonly property bool pointing: hovered && Metrics.pointerActive

    signal pointed

    onPointingChanged: if (pointing)
                           pointed()
}
