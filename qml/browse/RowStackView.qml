pragma ComponentBehavior: Bound

import QtQuick
import Spool
import "../theme"
import "../primitives"
import "../primitives/ModelAccess.js" as ModelAccess
import "../shell/RoutePolicy.js" as RoutePolicy

// A vertical stack of horizontal media rows, walked top to bottom by a
// remote and scrolled by a wheel or a finger.
//
// The home page and the search results page each grew their own copy of
// this: the same ListView of MediaRows, the same skip-the-empty-rows
// movement, the same handing focus back up at the top edge, and the same
// dance to recover a sensible focus after a pointer scrolled the view out
// from under it. They now share one, which is also what the sheet over the
// player shows for Home.
//
// Sections are plain descriptors, so a caller can build them from anything:
//   { key, title, model, kind, useSeriesPoster, preferEpisodeTitle,
//     contextSource, moveItem, contextMenu, headerAction, headerActionText,
//     headerActionIcon, itemContextActions, reserveWhenEmpty, reserveWhileLoading }
FocusScope {
    id: root

    property var shell
    property var sections: []
    // Loading changes row reservation without replacing the section model,
    // which would discard every row's delegates and horizontal position.
    property bool loading: false
    // Whether rows still to come hold their space.
    property bool reserveRows: loading
    // Whether pulling the rows down asks for them again.
    property bool refreshable: false
    // Back finishes a move before it leaves anything.
    readonly property bool holdsBack: {
        const row = currentRow()
        return Boolean(row && row.moveMode)
    }
    signal refreshRequested
    property string contextReturnRoute: ""
    property bool navigationFocusVisible: true
    // Set on the first row so the shell can time the first frame it draws.
    property bool measureFirstRow: false
    property bool firstRowReady: false
    property real rowSpacing: Metrics.scaled(14)
    // Anything the host wants above the rows (a person's portrait) or below
    // them (an empty state that fills the remaining height).
    property Component header: null
    property Component footer: null

    // Which section holds focus. Counted over every section, not only the
    // visible ones, so it survives a row emptying and refilling.
    property int currentSection: -1

    property bool pointerNavigationPending: false
    property var pendingScrollController: null
    readonly property bool directionRelease: true
    property var recoveryGesture: ({
                                       "key": 0
                                   })
    onVisibleChanged: if (!visible)
                          recoveryGesture.key = 0

    signal activated(var section, int index, var item)
    signal contextRequested(var section, int index, var item, var anchor)
    // Nothing above the first row: the host decides where focus goes, which
    // is the navigation bar on a page and the search field on a sheet.
    signal edgeUp
    signal edgeDown

    readonly property alias count: sectionList.count
    readonly property alias contentY: sectionList.contentY

    readonly property int sectionCount: sections ? sections.length : 0
    ListModel {
        id: sectionModel
    }
    property bool sectionObjectsReady: false
    onSectionsChanged: if (sectionObjectsReady)
                           updateSectionObjects()
    Component.onCompleted: {
        sectionObjectsReady = true
        updateSectionObjects()
    }

    Component {
        id: sectionObjectComponent
        QtObject {
            property var descriptor
        }
    }

    // Mutate the view's model in place: assigning a replacement JS array resets
    // every row, even when its descriptor object was reused.
    function updateSectionObjects() {
        const nextCount = sections ? sections.length : 0
        const selectedKey = currentSection >= 0 && currentSection < sectionModel.count ? String(sectionModel.get(
                                                                                                    currentSection).sectionObject.descriptor.key) :
                                                                                         null
        const selectedRow = currentRow()
        const restoreFocus = selectedRow && activeFocus && Metrics.keyboardFocusActive && !pointerNavigationPending
        const selectedIndex = selectedRow ? selectedRow.currentIndex : -1
        const screenY = restoreFocus ? selectedRow.mapToItem(sectionList, 0, 0).y : 0
        let structureChanged = false
        let anchor = -1
        for (let index = 0; index < nextCount; ++index) {
            const key = String(sections[index].key)
            let existing = index
            while (existing < sectionModel.count && String(sectionModel.get(existing).sectionObject.descriptor.key)
                   !== key)
                ++existing
            if (existing < sectionModel.count) {
                if (existing !== index) {
                    sectionModel.move(existing, index, 1)
                    structureChanged = true
                }
                sectionModel.get(index).sectionObject.descriptor = sections[index]
            } else {
                const sectionObject = sectionObjectComponent.createObject(root, {
                                                                              "descriptor": sections[index]
                                                                          })
                sectionModel.insert(index, {
                                        "sectionObject": sectionObject
                                    })
                structureChanged = true
            }
            if (key === selectedKey)
                anchor = index
        }
        while (sectionModel.count > nextCount) {
            const removed = sectionModel.get(nextCount).sectionObject
            sectionModel.remove(nextCount)
            structureChanged = true
            removed.destroy()
        }
        if (anchor >= 0) {
            currentSection = anchor
            // An insertion can push the focused row out of the zero-buffer view.
            // Restore its card and screen position before the next frame.
            if (restoreFocus && structureChanged) {
                sectionList.positionViewAtIndex(anchor, ListView.Contain)
                sectionList.forceLayout()
                const row = currentRow()
                if (row) {
                    row.currentIndex = selectedIndex
                    const desiredY = sectionList.contentY + row.mapToItem(sectionList, 0, 0).y - screenY
                    const lastY = Math.max(sectionList.originY, sectionList.originY + sectionList.contentHeight
                                           - sectionList.height)
                    sectionList.contentY = Math.max(sectionList.originY, Math.min(lastY, desiredY))
                    row.focusList()
                }
            }
            return
        }
        currentSection = populatedNear(currentSection)
    }

    function sectionAt(index) {
        return index >= 0 && index < sectionCount ? sections[index] : null
    }

    function rowAt(index) {
        const slot = index >= 0 && index < sectionList.count ? sectionList.itemAtIndex(index) : null
        return slot ? slot.item : null
    }

    function currentRow() {
        return rowAt(currentSection)
    }

    // A row is worth stopping on when it has something to show. MediaRow
    // already answers that, including the case where it is holding space for
    // a load in flight.
    function isPopulated(index) {
        const row = rowAt(index)
        if (row)
            return row.rowVisible && (row.count > 0 || row.hasHeaderAction)
        const section = sectionAt(index)
        return Boolean(section) && section.enabled !== false && (ModelAccess.count(section.model) > 0 || typeof section.headerAction
                                                                 === "function")
    }

    function nextPopulated(start, direction) {
        for (let index = start; index >= 0 && index < sectionCount; index += direction) {
            if (isPopulated(index))
                return index
        }
        return -1
    }

    // The row that takes the place of one that is gone, or stands above it.
    function populatedNear(index) {
        const start = Math.max(0, Math.min(index, sectionCount - 1))
        const below = nextPopulated(start, 1)
        return below >= 0 ? below : nextPopulated(start, -1)
    }

    function focusCurrentSection() {
        const row = currentRow()
        if (!row || !row.focusList())
            return false
        sectionList.positionViewAtIndex(currentSection, ListView.Contain)
        return true
    }

    function focusSection(index) {
        if (!isPopulated(index))
            return false
        currentSection = index
        return focusCurrentSection()
    }

    // Focus the first row of a given kind, falling back to the first row
    // there is. Search uses this to return you to the results you were last
    // looking at rather than always to Movies.
    function focusPreferred(key) {
        for (let index = 0; index < sectionCount; ++index) {
            const section = sectionAt(index)
            if (section && String(section.key || "") === String(key) && isPopulated(index))
                return focusSection(index)
        }
        const first = nextPopulated(0, 1)
        return first >= 0 && focusSection(first)
    }

    function moveSection(direction, repeat) {
        const next = nextPopulated(currentSection + direction, direction)
        if (next < 0) {
            if (direction < 0)
                root.edgeUp()
            else if (!repeat)
                root.edgeDown()
            return true
        }
        currentSection = next
        sectionList.positionViewAtIndex(next, ListView.Contain)
        Qt.callLater(focusCurrentSection)
        return true
    }

    function positionAtBeginning() {
        sectionList.positionViewAtBeginning()
    }

    function reset() {
        firstRowReady = false
        for (let index = 0; index < sectionList.count; ++index) {
            const row = rowAt(index)
            if (row)
                row.startOver()
        }
        currentSection = nextPopulated(0, 1)
        Qt.callLater(focusCurrentSection)
    }

    // Where the focus is, for the route to keep while another page is shown.
    function placeKey() {
        const row = currentRow()
        const section = sectionAt(currentSection)
        return row && section ? RoutePolicy.placeKey(section.key, row.currentIndex, currentItem()) : ""
    }

    // Back to a card placeKey() named, or to the one that took its place.
    function returnTo(place) {
        const own = (sections || []).findIndex(section => String(section.key || "") === place.zone)
        const candidates = own >= 0 ? [own] : []
        for (let index = 0; index < sectionCount; ++index)
            if (index !== own)
                candidates.push(index)
        let target = -1
        let card = -1
        for (const index of candidates) {
            const model = sectionAt(index).model
            card = RoutePolicy.placeIndex(place, ModelAccess.count(model), row => ModelAccess.at(model, row))
            if (card >= 0) {
                target = index
                break
            }
        }
        if (target < 0) {
            if (own < 0 || !isPopulated(own))
                return false
            target = own
            card = Math.min(place.index, ModelAccess.count(sectionAt(own).model) - 1)
        }
        sectionList.positionViewAtIndex(target, ListView.Contain)
        sectionList.forceLayout()
        currentSection = target
        const row = currentRow()
        if (!row)
            return false
        row.currentIndex = card
        if (activeFocus && Metrics.keyboardFocusActive)
            row.focusList()
        return true
    }

    // Keep focus somewhere sensible when rows repopulate underneath it.
    function repair() {
        if (!isPopulated(currentSection)) {
            const next = populatedNear(currentSection)
            if (next < 0)
                return false
            currentSection = next
        }
        return activeFocus && Metrics.keyboardFocusActive && !pointerNavigationPending ? focusCurrentSection() : true
    }

    function currentItem() {
        const row = currentRow()
        const section = sectionAt(currentSection)
        return row && section ? ModelAccess.at(section.model, row.currentIndex) : ({})
    }

    function clearPendingPointerNavigation() {
        pointerNavigationPending = false
        pendingScrollController = null
    }

    function beginPointerNavigation(controller) {
        // A wheel can cross several rows in one gesture. Each row has a
        // handler, but only one animation may write this page's contentY.
        if (pendingScrollController && pendingScrollController !== controller)
            pendingScrollController.stopScrolling()
        if (controller)
            pendingScrollController = controller
        pointerNavigationPending = true
        navigationFocusVisible = false
    }

    // After a scroll, the focused card is usually off screen. Rather than
    // yanking the view back to it, adopt whatever card the scroll left in the
    // top-left corner and carry on from there.
    function topLeftVisibleCard() {
        sectionList.forceLayout()
        let best = null
        for (let index = 0; index < sectionList.count; ++index) {
            const row = rowAt(index)
            if (!row || !row.topLeftVisibleCandidate)
                continue
            const card = row.topLeftVisibleCandidate(sectionList)
            if (!card)
                continue
            const candidate = {
                "index": card.index,
                "top": card.top,
                "left": card.left,
                "rowIndex": index,
                "row": row
            }
            if (!best || InputKeys.earlierVisibleCandidate(candidate, best))
                best = candidate
        }
        return best
    }

    function recoverPointerNavigation() {
        if (pendingScrollController && pendingScrollController.stopScrolling)
            pendingScrollController.stopScrolling()
        sectionList.cancelFlick()
        const candidate = topLeftVisibleCard()
        if (!candidate)
            return true
        const contentY = sectionList.contentY
        if (!InputKeys.focusIndexWithoutScrolling(sectionList, candidate.rowIndex))
            return true
        if (!candidate.row.focusIndexWithoutScrolling(candidate.index))
            return true
        sectionList.contentY = contentY
        currentSection = candidate.rowIndex
        navigationFocusVisible = true
        clearPendingPointerNavigation()
        return true
    }

    function routeKey(key, phase, repeat) {
        const row = currentRow()
        if (phase === "release" && InputKeys.isDirection(key)) {
            InputKeys.consumeRecoveryGesture(recoveryGesture, key, phase, repeat, false)
            if (row)
                row.routeKey(key, phase, repeat)
            return true
        }
        if (!row)
            return false
        if (row.moveMode)
            return row.routeKey(key, phase, repeat)
        if (InputKeys.isDirection(key)) {
            if (InputKeys.consumeRecoveryGesture(recoveryGesture, key, phase, repeat, false))
                return true
            if (pointerNavigationPending || !row.selectionVisiblyUsable(sectionList)) {
                InputKeys.consumeRecoveryGesture(recoveryGesture, key, phase, repeat, true)
                return recoverPointerNavigation()
            }
        }
        if (key === Qt.Key_Up || key === Qt.Key_Down)
            return moveSection(key === Qt.Key_Down ? 1 : -1, repeat)
        return row.routeKey(key, phase, repeat)
    }

    function activate() {
        const row = currentRow()
        if (row)
            row.activate()
    }

    function longPress() {
        const row = currentRow()
        return Boolean(row && row.longPress && row.longPress())
    }

    onActiveFocusChanged: {
        clearPendingPointerNavigation()
        if (!activeFocus)
            recoveryGesture.key = 0
        if (activeFocus && Metrics.keyboardFocusActive) {
            navigationFocusVisible = true
            Qt.callLater(settleFocus)
        }
    }

    // Focus may have moved on by the time this runs.
    function settleFocus() {
        if (activeFocus)
            focusCurrentSection()
    }

    ListView {
        id: sectionList
        ReaderView {
            content: sectionList.contentItem
        }

        anchors.fill: parent
        model: sectionModel
        header: root.header
        footer: root.footer
        spacing: root.rowSpacing
        clip: true
        reuseItems: true
        cacheBuffer: 0
        boundsBehavior: Flickable.StopAtBounds
        flickableDirection: Flickable.VerticalFlick
        flickDeceleration: Metrics.flickDecelerationPx
        maximumFlickVelocity: Metrics.maximumFlickVelocityPx
        keyNavigationEnabled: false
        focus: true

        FastWheelHandler {
            id: wheel
            flickable: sectionList
            onScrolled: root.beginPointerNavigation(wheel)
        }

        onDraggingChanged: if (dragging)
                               root.beginPointerNavigation(null)

        delegate: Loader {
            id: slot

            required property int index
            required property var sectionObject
            readonly property var sectionDescriptor: sectionObject && sectionObject.descriptor || ({})
            readonly property bool enabledRow: sectionDescriptor.enabled === undefined || Boolean(
                                                   sectionDescriptor.enabled)
            readonly property bool reserveWhenEmpty: Boolean(sectionDescriptor.reserveWhenEmpty) || (root.reserveRows
                                                                                                     && Boolean(
                                                                                                         sectionDescriptor.reserveWhileLoading))
            // Loading a row for the first time costs a list view and all its
            // input handlers. Keep populated or reserved rows once visited so
            // a loading or visibility change preserves horizontal selection.
            readonly property bool needsRow: enabledRow && (reserveWhenEmpty || ModelAccess.count(
                                                                sectionDescriptor.model) > 0)
            active: false
            width: sectionList.width
            focus: true
            onNeedsRowChanged: if (needsRow)
                                   active = true
            Component.onCompleted: if (needsRow)
                                       active = true
            // The next section it shows knows nothing of this one's titles.
            ListView.onPooled: if (item)
                                   item.place = null
            onLoaded: {
                if (root.measureFirstRow && index === 0 && item.count === 0)
                    root.firstRowReady = true
                Qt.callLater(root.repair)
            }

            sourceComponent: MediaRow {
                readonly property var section: slot.sectionDescriptor
                title: String(section.title || "")
                model: section.model
                shell: root.shell
                cardKind: String(section.kind || "poster")
                useSeriesPoster: Boolean(section.useSeriesPoster)
                preferEpisodeTitle: Boolean(section.preferEpisodeTitle)
                enabledRow: slot.enabledRow
                reserveWhenEmpty: slot.reserveWhenEmpty
                loading: Boolean(section.loading)
                emptyText: String(section.emptyText || "")
                headerBadge: section.headerBadge || null
                cardBadge: section.cardBadge || null
                focusVisible: root.navigationFocusVisible
                moveItem: section.moveItem || null
                contextMenu: section.contextMenu || null
                headerAction: section.headerAction || null
                headerActionText: String(section.headerActionText || "")
                headerActionIcon: String(section.headerActionIcon || "visibility")
                trailingAction: section.trailingAction || null
                itemContextActions: section.itemContextActions || null
                onCountChanged: Qt.callLater(root.repair)
                onHasHeaderActionChanged: Qt.callLater(root.repair)
                // This view is already inset by its host; use its usable width.
                cardWidth: cardKind === "poster" || cardKind === "square" ? Metrics.rowCardWidth(root.width) : Metrics.rowLandscapeCardWidth(
                                                                                root.width)

                smallCaptions: (cardKind === "poster" || cardKind === "square") && Metrics.captionsSmall(cardWidth)
                cardGap: Metrics.gapPx
                wheelFlickable: sectionList
                atomicPopulate: root.measureFirstRow && slot.index === 0
                itemContextSource: String(section.contextSource || section.key || "")
                itemContextReturnRoute: root.contextReturnRoute

                onVerticalWheelScrolled: controller => root.beginPointerNavigation(controller)
                onPointerSelected: {
                    root.clearPendingPointerNavigation()
                    root.currentSection = slot.index
                }
                onDelegatesPresentedChanged: if (root.measureFirstRow && slot.index === 0 && delegatesPresented)
                                                 root.firstRowReady = true
                onActivated: (itemIndex, item) => {
                    root.currentSection = slot.index
                    root.activated(section, itemIndex, item)
                }
            }
        }

        TouchScroll {
            view: sectionList
            pullable: root.refreshable
        }
        PullToRefresh {
            view: sectionList
            enabled: root.refreshable
            busy: root.loading
            onRequested: root.refreshRequested()
        }
    }
}
