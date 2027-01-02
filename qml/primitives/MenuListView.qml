import QtQuick
import Spool
import "../theme"

ListView {
    id: root

    property bool dismissOnBack: true
    property bool dismissOnHorizontal: true
    property Item edgeEscapeItem: null
    property bool autoPositionCurrentItem: true
    // ListView converts JavaScript arrays into an opaque instance model.
    // Supply a lookup callback when navigation needs to inspect their entries.
    property var entryProvider: null
    // Instead of a model, for an array that is made anew while the list is
    // open: a new model puts a ListView on its first row, and the selection
    // belongs on its entry, wherever that is now.
    property var entries: null
    property var shownEntries: []
    property var entryKey: entry => entry
    property var rowEnabled: function (entry, index) {
        return !(entry && (entry.section || entry.enabled === false || entry.actionable === false))
    }

    signal edgeUp
    signal edgeDown
    signal accepted(int index)
    signal dismissed

    focus: true
    clip: true
    keyNavigationEnabled: false
    // Menu delegates own their visual inset; spacing here leaves untappable
    // strips between rows. Non-menu lists may still choose their own spacing.
    spacing: 0
    boundsBehavior: Flickable.StopAtBounds
    flickDeceleration: Metrics.flickDecelerationPx
    maximumFlickVelocity: Metrics.maximumFlickVelocityPx

    // Shrinking the model must not leave the view a stale pending row.
    PendingRowGuard {}
    TouchScroll {
        view: root
    }

    function entryAt(index) {
        if (index < 0 || index >= count)
            return null
        if (entryProvider)
            return entryProvider(index)
        if (entries)
            return shownEntries[index]
        if (model && model.get)
            return model.get(index)
        return null
    }

    function isRowEnabled(index) {
        return index >= 0 && index < count && rowEnabled(entryAt(index), index)
    }

    function firstEnabled(start, step) {
        const direction = step < 0 ? -1 : 1
        for (let index = start; index >= 0 && index < count; index += direction)
            if (isRowEnabled(index))
                return index
        return -1
    }

    function clampEnabled() {
        if (isRowEnabled(currentIndex))
            return true
        currentIndex = firstEnabled(Math.max(0, currentIndex), 1)
        if (currentIndex < 0)
            currentIndex = firstEnabled(count - 1, -1)
        return currentIndex >= 0
    }

    function moveSelection(step, repeat) {
        if (!clampEnabled())
            return true
        const next = InputKeys.menuIndex(currentIndex, firstEnabled(currentIndex + step, step), repeat)
        if (next >= 0)
            currentIndex = next
        else if (step < 0) {
            if (edgeEscapeItem)
                InputKeys.focus(edgeEscapeItem)
            else
                edgeUp()
        } else {
            edgeDown()
        }
        return true
    }

    function routeKey(key, phase, repeat) {
        if (phase === "release")
            return !InputKeys.isBack(key, false, false)
        if (dismissOnBack && InputKeys.isBack(key, false, false)) {
            dismissed()
            return true
        }
        if (dismissOnHorizontal && InputKeys.isHorizontal(key)) {
            dismissed()
            return true
        }
        if (key === Qt.Key_Up)
            return moveSelection(-1, repeat)
        if (key === Qt.Key_Down)
            return moveSelection(1, repeat)
        return false
    }

    function activate() {
        if (clampEnabled())
            accepted(currentIndex)
    }

    // A row has unfolded `rows` rows under it. As many of them as fit come
    // into view and the row that unfolded them stays in it; a view that shows
    // them already does not move.
    function revealUnfolded(row, rows) {
        if (row < 0 || rows <= 0 || height <= 0)
            return
        unfoldScroll.stop()
        forceLayout()
        let opener = itemAtIndex(row)
        const stood = opener ? opener.y - contentY : NaN
        positionViewAtIndex(Math.min(count - 1, row + rows), ListView.Contain)
        opener = itemAtIndex(row)
        if (!opener || opener.y < contentY) {
            positionViewAtIndex(row, ListView.Beginning)
            opener = itemAtIndex(row)
        }
        // A jump lays the rows out afresh, so the way here is measured from
        // the row itself. One that was out of sight has no way to show.
        const from = opener ? opener.y - stood : NaN
        if (Theme.reducedMotion || !(Math.abs(from - contentY) >= 1))
            return
        unfoldScroll.from = from
        unfoldScroll.to = contentY
        unfoldScroll.start()
    }

    function back() {
        if (!dismissOnBack)
            return false
        dismissed()
        return true
    }

    onEntriesChanged: {
        if (!entries)
            return
        const keyOf = entry => entry === undefined ? undefined : entryKey(entry)
        const row = currentIndex
        const key = keyOf(shownEntries[row])
        model = shownEntries = entries
        const now = keyOf(entries[row]) === key ? row : entries.findIndex(entry => keyOf(entry) === key)
        currentIndex = now < 0 ? Math.min(row, count - 1) : now
        clampEnabled()
    }
    onCountChanged: clampEnabled()
    onCurrentIndexChanged: {
        // The selection moves on from where the unfolded rows are shown.
        unfoldScroll.complete()
        if (autoPositionCurrentItem && currentIndex >= 0 && height > 0)
            positionViewAtIndex(currentIndex, ListView.Contain)
    }
    onDraggingChanged: if (dragging)
                           unfoldScroll.stop()

    NumberAnimation {
        id: unfoldScroll
        target: root
        property: "contentY"
        duration: 160
        easing.type: Easing.OutCubic
    }

    FastWheelHandler {
        flickable: root
        onScrolled: unfoldScroll.stop()
    }
}
