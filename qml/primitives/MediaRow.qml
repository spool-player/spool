pragma ComponentBehavior: Bound

import QtQuick
import Spool
import "../theme"
import "ModelAccess.js" as ModelAccess

FocusScope {
    id: root
    objectName: cardKind === "library" ? "libraryMediaRow" : "mediaRow"

    property string title: ""
    // Where the row, or each of its cards, comes from, when the page says so:
    // a map of iconUrl, text and (for a card) an optional detail line.
    property var headerBadge: null
    property var cardBadge: null
    property var model
    property var shell
    property string cardKind: "poster" // poster, square, landscape, library, or person
    property bool useSeriesPoster: false
    property bool preferEpisodeTitle: false
    property int cardWidth: Metrics.scaled(156)
    property bool smallCaptions: false
    property int cardGap: Metrics.scaled(16)
    property int currentIndex: 0
    readonly property Item automationCurrentCard: currentCard()
    property bool enabledRow: true
    property bool reserveWhenEmpty: false
    property bool loading: false
    property string emptyText: qsTr("Loading…")
    property bool atomicPopulate: false
    property string itemContextSource: ""
    property string itemContextReturnRoute: ""
    property var wheelFlickable: null
    property bool focusVisible: true
    property bool keyboardFocusActive: Metrics.keyboardFocusActive
    property int pointerPressedIndex: -1
    // Reordering is opt-in; the host owns the model and persistence.
    property var moveItem: null
    readonly property bool reorderEnabled: typeof moveItem === "function"
    property var headerAction: null
    property string headerActionText: ""
    property string headerActionIcon: "visibility"
    readonly property bool retrying: loading && count === 0 && hasHeaderAction
    readonly property bool hasHeaderAction: typeof headerAction === "function"
    property var trailingAction: null
    readonly property bool hasTrailingAction: typeof trailingAction === "function"
    // Extra entries for each card's item menu: [{ icon, label, run }].
    property var itemContextActions: null
    property var contextMenu: null
    property bool moveMode: false
    property bool publishingMove: false
    // The title that holds the focus, for a change of the model to find it
    // again: null until somebody has stood in this row.
    property var place: null
    property bool settling: false
    property bool settlePending: false
    property bool settlingQuietly: false
    // How far the cards were pushed when the model began anew, until they are
    // back there. Null while the view follows the focus.
    property var heldOffset: null
    // Nothing moves under a key or a finger that is down.
    readonly property bool held: InputKeys.keyHeld || cardTap.pressed || listView.moving
    onHeldChanged: if (!held && settlePending)
                       settleInPlace()
    property bool dragActive: false
    property int dragSourceIndex: -1
    property int dragTargetIndex: -1
    property real dragPointerX: 0
    property real dragPointerY: 0
    property real dragOffsetX: 0
    property real dragOffsetY: 0
    property var dragCardData: ({})
    // Lets even the final card be positioned at the start of the viewport.
    property bool allowTrailingSpace: false
    readonly property bool delegatesPresented: presentation.delegatesReady

    readonly property int count: modelCount()
    readonly property int maxIndex: count > 0 ? count - 1 + (hasTrailingAction ? 1 : 0) : -1
    readonly property bool trailingFocused: hasTrailingAction && count > 0 && currentIndex === count
    readonly property bool rowVisible: enabledRow && (count > 0 || reserveWhenEmpty)
    readonly property bool posterCard: cardKind === "poster" || cardKind === "person"
    readonly property bool squareCard: cardKind === "square"
    readonly property real cardAspect: squareCard ? 1 : posterCard ? 1.5 : 9 / 16
    readonly property int headerHeight: Math.max(moveMode || (hasHeaderAction && !retrying) ? Metrics.touchTargetPx : 0,
                                                 Metrics.scaled(44))
    readonly property int cardHeight: Math.round(cardWidth * cardAspect + Metrics.scaled(60))
    readonly property int focusPadding: Math.max(2, Metrics.scaled(2))
    readonly property int pageStep: Math.max(1, Math.floor((listView.width + cardGap) / (cardWidth + cardGap)))
    readonly property real contentX: listView.contentX

    signal verticalWheelScrolled(var controller)
    signal pointerSelected
    signal activated(int index, var item)

    width: parent ? parent.width : implicitWidth
    height: rowVisible ? headerHeight + (count > 0 || loading || !hasHeaderAction ? Metrics.scaled(10) + cardHeight :
                                                                                    0) : 0
    implicitHeight: height
    visible: rowVisible
    onVisibleChanged: if (!visible && (moveMode || dragActive))
                          finishMove()
    onActiveFocusChanged: if (!activeFocus && !publishingMove && (moveMode || dragActive))
                              finishMove()
    focus: true

    // Row stacks recycle whole rows, so one row can go from a JS array of
    // libraries to an item model of episodes. Qt's card pool keeps cards
    // built for the old kind of model and hands them to the new one, which
    // reads null role data and can crash inside the delegate model. When the
    // kind changes, assign the model with reuse off: that drains the pool and
    // destroys the released cards instead of recycling them.
    property string boundModelKind: ""
    function modelKind(value) {
        if (!value)
            return ""
        return Array.isArray(value) ? "list" : value.rowCount !== undefined ? "item" : "other"
    }
    function bindModel() {
        const kind = modelKind(root.model)
        if (kind === boundModelKind) {
            listView.model = root.model
        } else {
            boundModelKind = kind
            listView.reuseItems = false
            listView.model = root.model
            listView.reuseItems = true
        }
        settlingQuietly = false
        heldOffset = null
        settle()
        syncViewCurrentIndex()
        Qt.callLater(syncViewCurrentIndex)
    }

    function identity(item) {
        const id = String(item.movieId || item.itemId || item.libraryId || item.id || "")
        return id.length > 0 ? id + "\n" + String(item.playlistItemId || item.entryId || "") : ""
    }

    function rememberPlace() {
        if (modelCount() <= 0)
            return
        settlePending = false
        const item = itemAt(currentIndex)
        place = {
            "id": identity(item),
            "series": String(item.seriesId || ""),
            "next": identity(itemAt(currentIndex + 1)),
            "trailing": trailingFocused
        }
    }

    function startOver() {
        place = heldOffset = null
        settlePending = settlingQuietly = false
        settling = true
        currentIndex = modelCount() > 0 ? 0 : -1
        settling = false
    }

    // Where the remembered title stands now. One that left the row gives way
    // to the episode that follows it, or to the card that stood behind it.
    // A title can be there twice, so the nearest one counts.
    function settledIndex(index) {
        if (place.trailing && hasTrailingAction)
            return modelCount()
        if (place.id.length <= 0)
            return index
        const total = modelCount()
        let follower = -1
        let neighbour = -1
        for (let distance = 0; distance < total; ++distance) {
            for (const row of distance ? [index - distance, index + distance] : [index]) {
                if (row < 0 || row >= total)
                    continue
                const item = itemAt(row)
                const id = identity(item)
                if (id === place.id)
                    return row
                if (follower < 0 && place.series.length > 0 && String(item.seriesId || "") === place.series)
                    follower = row
                if (neighbour < 0 && id.length > 0 && id === place.next)
                    neighbour = row
            }
        }
        return follower >= 0 ? follower : neighbour >= 0 ? neighbour : index
    }

    // The model changed: keep the focus on its title.
    function settle(quietly = false) {
        if (publishingMove || (settlingQuietly && !quietly))
            return
        const total = modelCount()
        const last = total > 0 ? total - 1 + (hasTrailingAction ? 1 : 0) : -1
        const index = last < 0 ? -1 : Math.max(0, Math.min(currentIndex, last))
        const follows = place !== null && last >= 0
        settling = true
        currentIndex = follows && !held ? settledIndex(Math.min(index, total - 1)) : index
        settling = false
        if (follows && !held)
            rememberPlace()
        else
            settlePending = follows
    }

    function viewFollowsFocus() {
        return keyboardFocusActive && focusVisible
    }

    // Only a remote or a keyboard has the view follow its focus. Otherwise
    // the cards stay where they were pushed, once the view has taken the
    // change in.
    // TODO(ui): any dataChanged, a progress tick included, queues a settle with forceLayout(); count the calls during
    // one Home refresh and skip roles that cannot move a card.
    function settleInPlace() {
        if (viewFollowsFocus()) {
            settle()
            Qt.callLater(syncViewCurrentIndex)
            return
        }
        settlingQuietly = true
        Qt.callLater(settleQuietly)
    }

    function settleQuietly() {
        if (!settlingQuietly)
            return
        let contentX = listView.contentX
        listView.forceLayout()
        settle(true)
        syncViewCurrentIndex()
        if (heldOffset !== null)
            contentX = boundedContentX(listView.originX + heldOffset)
        if (listView.contentX !== contentX)
            listView.contentX = contentX
        heldOffset = null
        settlingQuietly = false
    }

    function boundedContentX(contentX) {
        const minimum = listView.originX - listView.leftMargin
        const maximum = Math.max(minimum, listView.originX + listView.contentWidth - listView.width
                                 + listView.rightMargin)
        return Math.max(minimum, Math.min(maximum, contentX))
    }

    Component.onCompleted: {
        bindModel()
        resetPresentation()
    }
    onAtomicPopulateChanged: Qt.callLater(resetPresentation)
    onModelChanged: {
        bindModel()
        if (!publishingMove && (moveMode || dragActive))
            finishMove()
        if (!publishingMove)
            Qt.callLater(resetPresentation)
    }
    onCountChanged: {
        if (count > 0 && headerButton.activeFocus)
            focusList()
        if (!publishingMove) {
            settle()
            if (moveMode || dragActive)
                finishMove()
        }
        // The view rewrites its currentIndex internally on model changes;
        // re-assert ours once it has processed them.
        Qt.callLater(syncViewCurrentIndex)
        if (!publishingMove)
            Qt.callLater(resetPresentation)
    }
    onHasTrailingActionChanged: {
        settle()
        Qt.callLater(syncViewCurrentIndex)
    }
    onCurrentIndexChanged: {
        if (!settling)
            rememberPlace()
        syncViewCurrentIndex()
    }
    onReorderEnabledChanged: if (!reorderEnabled && (moveMode || dragActive))
                                 finishMove()

    // listView.currentIndex must never be a declarative binding: the view
    // writes the property itself (model resets, item removal), after which a
    // binding can sit stale — logical index and highlight then disagree until
    // the next property change. One-way imperative sync, re-asserted at every
    // interaction point, keeps the highlight truthful.
    function syncViewCurrentIndex() {
        if (trailingFocused) {
            listView.currentIndex = -1
            listView.positionViewAtEnd()
            return
        }
        const target = count > 0 ? Math.max(0, Math.min(currentIndex, count - 1)) : -1
        if (listView.currentIndex !== target)
            listView.currentIndex = target
    }

    Connections {
        target: root.model && root.model.rowCount !== undefined ? root.model : null
        ignoreUnknownSignals: true

        function onModelAboutToBeReset() {
            // A second change can come before the first has settled.
            if (!root.viewFollowsFocus() && root.heldOffset === null)
                root.heldOffset = listView.contentX - listView.originX
            // Cancel delegate incubation while its indexes still exist.
            listView.model = null
        }

        function onModelReset() {
            listView.model = root.model
            if (!root.publishingMove) {
                root.finishMove()
                root.settlingQuietly = root.heldOffset !== null
                if (root.settlingQuietly)
                    Qt.callLater(root.settleQuietly)
                else
                    root.settle()
            }
            Qt.callLater(root.syncViewCurrentIndex)
        }

        function onRowsInserted() {
            root.settleInPlace()
        }

        function onRowsRemoved() {
            root.settleInPlace()
        }

        function onRowsMoved() {
            root.settleInPlace()
        }

        function onLayoutChanged() {
            root.settleInPlace()
        }

        function onDataChanged() {
            root.settleInPlace()
        }
    }

    function modelCount() {
        return ModelAccess.count(model)
    }

    function itemAt(index) {
        return ModelAccess.at(model, index)
    }

    function focusList() {
        if (count <= 0) {
            if (hasHeaderAction)
                InputKeys.focus(headerButton)
            return hasHeaderAction
        }
        currentIndex = Math.max(0, Math.min(currentIndex, maxIndex))
        if (!settlePending)
            rememberPlace()
        syncViewCurrentIndex()
        if (keyboardFocusActive && focusVisible && !trailingFocused)
            listView.positionViewAtIndex(currentIndex, ListView.Contain)
        InputKeys.focus(listView)
        return true
    }

    function topLeftVisibleCandidate(outerViewport) {
        listView.forceLayout()
        return InputKeys.topLeftVisibleCandidate(listView, outerViewport)
    }

    function selectionVisiblyUsable(outerViewport) {
        if (headerButton.activeFocus)
            return true
        for (let index = 0; index < carouselButtons.children.length; ++index)
            if (carouselButtons.children[index].activeFocus)
                return true
        return InputKeys.selectionVisiblyUsable(listView, outerViewport, trailingFocused ? listView.footerItem : null)
    }

    function focusIndexWithoutScrolling(index) {
        if (!InputKeys.focusIndexWithoutScrolling(listView, index))
            return false
        currentIndex = index
        return true
    }

    function positionIndexAtStart(index) {
        if (index < 0 || index >= count || index >= listView.count || listView.width <= 0)
            return false
        currentIndex = index
        syncViewCurrentIndex()
        listView.forceLayout()
        listView.positionViewAtIndex(index, ListView.Beginning)
        return true
    }

    function currentCard() {
        return trailingFocused ? listView.footerItem : listView.currentItem
    }

    function moveBy(delta) {
        if (count <= 0)
            return false
        currentIndex = Math.max(0, Math.min(maxIndex, currentIndex + delta))
        // Covers the clamped no-op case too (already at an edge): the view
        // may still be showing a stale highlight that needs re-asserting.
        syncViewCurrentIndex()
        return true
    }

    function pageBy(direction) {
        if (moveBy(direction * pageStep))
            focusList()
    }

    function routeKey(key, phase, repeat) {
        if (moveMode) {
            if (InputKeys.isBack(key, false)) {
                finishMove()
                return true
            }
            if (phase !== "release") {
                if (key === Qt.Key_Left)
                    moveSelected(-1)
                else if (key === Qt.Key_Right)
                    moveSelected(1)
            }
            return true
        }
        if (phase === "release")
            return true
        if (key === Qt.Key_Left)
            return moveBy(-1)
        if (key === Qt.Key_Right)
            return moveBy(1)
        return false
    }

    function activateIndex(index) {
        if (hasHeaderAction && (count <= 0 || headerButton.activeFocus)) {
            headerAction()
            return
        }
        if (moveMode) {
            finishMove()
            return
        }
        if (hasTrailingAction && index === count) {
            currentIndex = index
            trailingAction()
            return
        }
        if (index < 0 || index >= count)
            return
        currentIndex = index
        rememberPlace()
        activated(index, itemAt(index))
    }

    function beginPointerSelection(index) {
        pointerPressedIndex = index
    }

    function commitPointerSelection() {
        const index = pointerPressedIndex
        pointerPressedIndex = -1
        if (index < 0)
            return -1
        pointerSelected()
        currentIndex = index
        return index
    }

    function activationKey() {
        const header = hasHeaderAction && (count <= 0 || headerButton.activeFocus)
        const action = header ? "header" : moveMode ? "drop" : trailingFocused ? "trailing" : cardKind
        return InputKeys.actionKey(itemAt(currentIndex), action, enabledRow, itemContextSource)
    }

    function activate() {
        activateIndex(currentIndex)
    }

    function longPress() {
        if (hasHeaderAction && (count <= 0 || headerButton.activeFocus))
            return Boolean(headerAction())
        if (cardKind === "person" || currentIndex < 0 || !shell)
            return false
        return openItemContext(currentIndex, currentCard(), true)
    }

    function openItemContext(index, anchor, deferBackdropDismissal) {
        if (!shell || index < 0 || index >= count)
            return false
        if (typeof contextMenu === "function")
            return Boolean(contextMenu(itemAt(index), anchor, {
                                           "row": root,
                                           "deferBackdropDismissal": Boolean(deferBackdropDismissal)
                                       }))
        if (cardKind === "library")
            return false
        return Boolean(shell.openItemMenu(itemAt(index), anchor, {
                                              "model": model,
                                              "index": index,
                                              "source": itemContextSource,
                                              "returnRoute": itemContextReturnRoute,
                                              "rowActions": itemContextActions || [],
                                              "deferBackdropDismissal": Boolean(deferBackdropDismissal)
                                          }))
    }
    function libraryIndex(libraryId) {
        for (let index = 0; index < count; ++index)
            if (String(itemAt(index).libraryId || "") === libraryId)
                return index
        return -1
    }

    function beginMoveById(libraryId) {
        const index = libraryIndex(libraryId)
        return index >= 0 && beginMove(index)
    }

    function beginMove(index) {
        if (!reorderEnabled || index < 0 || index >= count)
            return false
        pointerPressedIndex = -1
        pointerSelected()
        currentIndex = index
        moveMode = true
        focusList()
        return true
    }

    function finishMove() {
        moveMode = false
        dragActive = false
        dragSourceIndex = -1
        dragTargetIndex = -1
        pointerPressedIndex = -1
        syncViewCurrentIndex()
    }

    function moveTo(from, to) {
        if (!moveMode || !reorderEnabled || from < 0 || to < 0 || from >= count || to >= count)
            return false
        const libraryId = String(itemAt(from).libraryId || "")
        const scrollOffset = listView.contentX - listView.originX
        publishingMove = true
        try {
            if (from !== to && !moveItem(from, to))
                return false
            const movedIndex = libraryIndex(libraryId)
            if (movedIndex < 0) {
                finishMove()
                return false
            }
            currentIndex = movedIndex
            syncViewCurrentIndex()
            listView.forceLayout()
            listView.contentX = listView.originX + scrollOffset
            if (movedIndex < listView.count)
                listView.positionViewAtIndex(movedIndex, ListView.Contain)
            focusList()
            return true
        } finally {
            publishingMove = false
        }
    }

    function moveSelected(direction) {
        return moveTo(currentIndex, Math.max(0, Math.min(count - 1, currentIndex + direction)))
    }

    function beginDrag(index, x, y, pressX, pressY) {
        if (!moveMode || !reorderEnabled || index < 0 || index >= count)
            return false
        listView.cancelFlick()
        pointerSelected()
        currentIndex = index
        dragSourceIndex = index
        dragTargetIndex = index
        dragCardData = itemAt(index)
        const card = listView.itemAtIndex(index)
        dragOffsetX = card ? pressX + listView.contentX - card.x : cardWidth / 2
        dragOffsetY = pressY
        dragActive = true
        updateDrag(x, y)
        return true
    }

    function updateDrag(x, y) {
        dragPointerX = x
        dragPointerY = y
        // The nearest card stays a valid target even over gaps or an edge.
        const contentPosition = Math.max(0, Math.min(listView.width, x)) + listView.contentX - listView.originX
        dragTargetIndex = Math.max(0, Math.min(count - 1, Math.floor(contentPosition / (cardWidth + cardGap))))
    }

    function dropDrag() {
        const from = dragSourceIndex
        const to = dragTargetIndex
        dragActive = false
        dragSourceIndex = -1
        dragTargetIndex = -1
        pointerPressedIndex = -1
        moveTo(from, to)
    }

    function resetPresentation() {
        presentation.reset()
    }

    function schedulePresentation() {
        presentation.schedule()
    }

    AtomicViewReveal {
        id: presentation

        view: listView
        latencyMonitor: InputLatency
        enabled: root.atomicPopulate && root.count > 0 && listView.width > 0
        firstIndex: 0
        lastIndex: Math.min(root.count, Math.max(1, Math.ceil((listView.width + root.cardGap) / (root.cardWidth
                                                                                                 + root.cardGap)))) - 1
    }

    Component {
        id: cardDelegate

        MediaItemCard {
            id: card

            property bool pooled: false
            ListView.onPooled: pooled = true
            ListView.onReused: pooled = false
            Accessible.ignored: pooled || !root.visible
            rowCoversState: true
            smallCaption: root.smallCaptions
            required property int index
            required property var modelData
            Accessible.role: Accessible.Button
            Accessible.name: reader.active ? spokenName() : ""
            Accessible.focusable: true
            Accessible.focused: focused && listView.activeFocus
            Accessible.onPressAction: root.activateIndex(index)
            // Qt supplies a live role object for our native models, and the
            // element itself for a QVariantList/JS array. Read the item role
            // directly so one changed row does not re-fetch every card.
            readonly property var cardData: modelData || ({})
            readonly property var cardItem: {
                // Bindings can evaluate before cardData's own binding lands
                // during delegate construction; treat that as empty.
                const data = cardData || ({})
                const itemRole = data.item
                return libraryCard ? (itemRole || ({})) : itemRole !== undefined ? itemRole : data
            }
            readonly property bool libraryCard: root.cardKind === "library"
            readonly property bool personCard: root.cardKind === "person"
            readonly property var badge: root.cardBadge ? root.cardBadge(libraryCard ? (cardData || ({})) : (cardItem || (
                                                                                                                 {}))) : null

            // The same ordering hazard as cardItem: a binding below can run
            // before cardData's does, while it is still null. Reading a role
            // off null failed the binding and left, say, a library card with
            // no name until something else made it re-evaluate.
            function role(name) {
                const data = cardData || modelData
                return data ? data[name] : undefined
            }

            width: root.cardWidth
            height: listView.height
            shell: libraryCard || personCard ? null : root.shell
            kind: libraryCard ? "landscape" : personCard ? "poster" : root.cardKind
            showWatchState: !libraryCard && !personCard
            item: cardItem || ({})
            titleOverride: libraryCard || personCard ? String(role("name") || "") : ""
            subtitleOverride: libraryCard ? String(badge && badge.detail || role("collectionType") || "") : personCard
                                            ? String(role("role") || role("type") || "") : ""
            showSubtitle: !libraryCard || Boolean(badge && badge.detail)
            badgeIcon: badge ? badge.iconUrl : ""
            badgeText: badge ? String(badge.text || "") : ""
            downloadMark: shell && shell.downloadMark ? shell.downloadMark(item.movieId) : ""
            emphasizedTitle: libraryCard
            imageOverride: libraryCard ? Art.url(cardItem, "landscape") : personCard ? Art.url(cardItem, "poster") : ""
            fallbackIcon: libraryCard ? Theme.libraryIcon(role("collectionType")) : personCard ? "person" : ""
            fallbackTint: libraryCard ? Theme.libraryTint(role("name")) : "transparent"
            useSeriesPoster: root.useSeriesPoster
            preferEpisodeTitle: root.preferEpisodeTitle
            focused: root.keyboardFocusActive && root.focusVisible && card.index === listView.currentIndex
            pressed: cardTap.pressedIndex === card.index
            moving: (root.moveMode && card.index === root.currentIndex) || (root.dragActive && card.index
                                                                            === root.dragTargetIndex)
            opacity: root.dragActive && card.index === root.dragSourceIndex ? 0.3 : 1
            artworkVisible: true

            Component.onCompleted: root.schedulePresentation()
            onArtworkReadyChanged: root.schedulePresentation()
        }
    }

    SectionHeader {
        id: rowHeader
        anchors.left: parent.left
        anchors.right: moveButtons.visible ? moveButtons.left : headerButton.visible && !root.retrying ? headerButton.left :
                                                                                                         carouselButtons.visible
                                                                                                         ? carouselButtons.left :
                                                                                                           parent.right

        anchors.top: parent.top
        height: root.headerHeight
        title: root.moveMode ? Metrics.coarsePointer ? qsTr("Move") : qsTr("Move · Left/Right · OK or Back to finish") :
                                                       root.title
        badgeIcon: root.headerBadge ? root.headerBadge.iconUrl : ""
        badgeText: root.headerBadge ? String(root.headerBadge.text || "") : ""
    }

    ActionButton {
        id: headerButton
        objectName: "showHiddenLibrariesButton"
        anchors.top: root.retrying ? rowHeader.bottom : parent.top
        anchors.right: root.retrying ? undefined : carouselButtons.visible ? carouselButtons.left : parent.right
        anchors.left: root.retrying ? parent.left : undefined
        width: Math.min(implicitWidth, root.width)
        height: Math.max(Metrics.touchTargetPx, root.headerHeight)
        visible: root.hasHeaderAction && !root.moveMode
        text: root.headerActionText
        iconName: root.headerActionIcon
        Accessible.role: Accessible.Button
        Accessible.name: text
        Accessible.onPressAction: root.headerAction()
        onClicked: {
            root.pointerSelected()
            root.headerAction()
        }
    }

    Row {
        id: carouselButtons
        anchors.top: parent.top
        anchors.right: parent.right
        height: root.headerHeight
        spacing: Metrics.scaled(4)
        // A finger pages by swiping, and a phone needs the width for the title.
        visible: !root.moveMode && !Metrics.mobileLayout && root.maxIndex >= root.pageStep

        IconButton {
            width: root.headerHeight
            height: width
            iconName: "chevron_left"
            chromeless: true
            accessibleName: qsTr("Scroll %1 left").arg(root.title)
            enabled: root.currentIndex > 0
            opacity: enabled ? 1 : 0.35
            onClicked: root.pageBy(-1)
        }

        IconButton {
            width: root.headerHeight
            height: width
            iconName: "chevron_right"
            chromeless: true
            accessibleName: qsTr("Scroll %1 right").arg(root.title)
            enabled: root.currentIndex < root.maxIndex
            opacity: enabled ? 1 : 0.35
            onClicked: root.pageBy(1)
        }
    }
    Row {
        id: moveButtons
        anchors.top: parent.top
        anchors.right: parent.right
        height: root.headerHeight
        spacing: Metrics.scaled(4)
        visible: root.moveMode

        IconButton {
            width: root.headerHeight
            height: width
            iconName: "chevron_left"
            accessibleName: qsTr("Move selected library left")
            focusOnClick: false
            Accessible.role: Accessible.Button
            Accessible.name: accessibleName
            Accessible.onPressAction: if (enabled)
                                          root.moveSelected(-1)
            enabled: root.currentIndex > 0
            opacity: enabled ? 1 : 0.35
            onClicked: root.moveSelected(-1)
        }

        IconButton {
            width: root.headerHeight
            height: width
            iconName: "chevron_right"
            accessibleName: qsTr("Move selected library right")
            focusOnClick: false
            enabled: root.currentIndex < root.count - 1
            Accessible.role: Accessible.Button
            Accessible.name: accessibleName
            Accessible.onPressAction: if (enabled)
                                          root.moveSelected(1)
            opacity: enabled ? 1 : 0.35
            onClicked: root.moveSelected(1)
        }

        ActionButton {
            width: implicitWidth
            height: root.headerHeight
            text: qsTr("Done")
            iconName: "check"
            Accessible.role: Accessible.Button
            Accessible.name: qsTr("Done moving %1").arg(root.title)
            Accessible.onPressAction: {
                root.finishMove()
                root.focusList()
            }
            onClicked: {
                root.finishMove()
                root.focusList()
            }
        }
    }

    Timer {
        interval: 30
        repeat: true
        running: root.moveMode && root.dragActive
        onTriggered: {
            const edge = Math.min(Metrics.scaled(64), listView.width / 4)
            const direction = root.dragPointerX < edge ? -1 : root.dragPointerX > listView.width - edge ? 1 : 0
            if (!direction)
                return
            listView.contentX = root.boundedContentX(listView.contentX + direction * Metrics.scaled(14))
            root.updateDrag(root.dragPointerX, root.dragPointerY)
        }
    }

    ListView {
        id: listView
        ReaderView {
            id: reader
            content: listView.contentItem
        }
        anchors.left: parent.left
        anchors.right: parent.right
        anchors.top: rowHeader.bottom
        anchors.topMargin: Metrics.scaled(10)
        height: root.cardHeight
        visible: root.count > 0
        opacity: root.delegatesPresented ? 1 : 0
        focus: true
        keyNavigationEnabled: false
        clip: true
        orientation: ListView.Horizontal
        flickableDirection: Flickable.HorizontalFlick
        acceptedButtons: Qt.LeftButton
        boundsBehavior: Flickable.StopAtBounds
        interactive: !root.moveMode
        flickDeceleration: Metrics.flickDecelerationPx
        maximumFlickVelocity: Metrics.maximumFlickVelocityPx
        spacing: root.cardGap
        cacheBuffer: root.atomicPopulate ? 0 : Math.round(root.cardWidth + root.cardGap)
        leftMargin: root.focusPadding
        rightMargin: root.allowTrailingSpace ? Math.max(root.focusPadding, width - root.cardWidth) : root.focusPadding
        reuseItems: true
        // Assigned by bindModel(), never bound: see boundModelKind.
        delegate: cardDelegate
        footer: root.hasTrailingAction && root.count > 0 ? trailingCardComponent : null

        // Removing cards must not leave the row a stale pending card.
        PendingRowGuard {}
        TouchScroll {
            view: listView
        }

        highlightFollowsCurrentItem: true
        highlightMoveDuration: 16
        highlightResizeDuration: Theme.reducedMotion ? 0 : 75
        highlight: Item {
            z: 2
            Rectangle {
                anchors.top: parent.top
                anchors.left: parent.left
                anchors.right: parent.right
                height: listView.currentItem ? listView.currentItem.focusOutlineHeight : parent.height
                color: "transparent"
                radius: Math.max(0, Theme.radiusMedium - Theme.focusBorderWidth)
                border.width: Theme.focusBorderWidth
                border.color: root.keyboardFocusActive && root.focusVisible && listView.activeFocus ? Theme.accent :
                                                                                                      "transparent"
            }
        }

        Component.onCompleted: root.syncViewCurrentIndex()
        onCurrentIndexChanged: {
            // The view can follow a moved delegate before the row has settled.
            if (!root.settlingQuietly && !cardTap.pressed && currentIndex >= 0 && currentIndex < count)
                positionViewAtIndex(currentIndex, ListView.Contain)
        }

        FastWheelHandler {
            id: wheelHandler
            enabled: root.wheelFlickable !== null
            flickable: root.wheelFlickable
            onScrolled: root.verticalWheelScrolled(wheelHandler)
        }

        GridPointerArea {
            id: cardTap
            objectName: "mediaRowPointerArea"
            view: listView
            enabled: !root.moveMode
            scope: root.itemContextSource
            onActivated: (index, button) => {
                root.pointerSelected()
                root.currentIndex = index
                if (button === Qt.RightButton)
                    root.openItemContext(index, listView.itemAtIndex(index))
                else
                    root.activateIndex(index)
            }
            onContextRequested: index => {
                root.pointerSelected()
                root.currentIndex = index
                root.openItemContext(index, listView.itemAtIndex(index), true)
            }
            onContextGestureEnded: if (root.shell)
                                       root.shell.finishItemMenuOpeningGesture()
        }

        MouseArea {
            id: pointerArea
            objectName: "mediaRowMovePointerArea"
            parent: listView
            enabled: root.moveMode
            property bool gestureConsumed: false
            property bool menuHeld: false
            property real pressX: 0
            property real pressY: 0
            anchors.fill: parent
            z: 3
            acceptedButtons: Qt.LeftButton | Qt.RightButton
            pressAndHoldInterval: 520
            preventStealing: root.moveMode
            onPressed: mouse => {
                gestureConsumed = false
                menuHeld = false
                pressX = mouse.x
                pressY = mouse.y
                root.beginPointerSelection(listView.indexAt(mouse.x + listView.contentX, mouse.y + listView.contentY))
            }
            onPositionChanged: mouse => {
                if (!(pressedButtons & Qt.LeftButton) || !root.moveMode)
                    return
                const dx = Math.abs(mouse.x - pressX)
                const dy = Math.abs(mouse.y - pressY)
                if (!root.dragActive && dy >= Qt.styleHints.startDragDistance && dy > dx) {
                    // Leave vertical swipes to the containing homepage Flickable.
                    gestureConsumed = true
                    root.pointerPressedIndex = -1
                } else if (!root.dragActive && !gestureConsumed && dx >= Qt.styleHints.startDragDistance && dx >= dy) {
                    gestureConsumed = root.beginDrag(root.pointerPressedIndex, mouse.x, mouse.y, pressX, pressY)
                } else if (root.dragActive) {
                    root.updateDrag(mouse.x, mouse.y)
                }
            }
            onReleased: {
                if (root.dragActive)
                    root.dropDrag()
                if (menuHeld && root.shell)
                    root.shell.finishItemMenuOpeningGesture()
            }
            onCanceled: {
                root.dragActive = false
                root.dragSourceIndex = -1
                root.dragTargetIndex = -1
                root.pointerPressedIndex = -1
                if (menuHeld && root.shell)
                    root.shell.finishItemMenuOpeningGesture()
            }
            onClicked: mouse => {
                if (gestureConsumed) {
                    root.pointerPressedIndex = -1
                    return
                }
                const selectedIndex = root.commitPointerSelection()
                if (selectedIndex < 0)
                    return
                if (mouse.button === Qt.RightButton) {
                    root.openItemContext(selectedIndex, listView.itemAtIndex(selectedIndex))
                } else {
                    root.activateIndex(selectedIndex)
                }
            }
            onPressAndHold: {
                if (root.dragActive || root.pointerPressedIndex < 0)
                    return
                menuHeld = root.openItemContext(root.pointerPressedIndex, listView.itemAtIndex(root.pointerPressedIndex),
                                                true)
                gestureConsumed = menuHeld
            }
        }

        Loader {
            x: Math.max(0, Math.min(listView.width - width, root.dragPointerX - root.dragOffsetX))
            y: Math.max(0, Math.min(listView.height - height, root.dragPointerY - root.dragOffsetY))
            width: root.cardWidth
            height: root.cardHeight
            z: 4
            active: root.dragActive

            sourceComponent: MediaItemCard {
                readonly property bool libraryCard: root.cardKind === "library"
                readonly property var previewData: root.dragCardData
                readonly property var badge: root.cardBadge ? root.cardBadge(previewData) : null
                kind: libraryCard ? "landscape" : root.cardKind
                showWatchState: !libraryCard
                item: libraryCard ? previewData.item || ({}) : previewData
                titleOverride: libraryCard ? String(previewData.name || "") : ""
                subtitleOverride: libraryCard ? String(badge && badge.detail || "") : ""
                showSubtitle: !libraryCard || Boolean(badge && badge.detail)
                badgeIcon: badge ? badge.iconUrl : ""
                badgeText: badge ? String(badge.text || "") : ""
                emphasizedTitle: libraryCard
                smallCaption: root.smallCaptions
                fallbackIcon: libraryCard ? Theme.libraryIcon(previewData.collectionType) : ""
                fallbackTint: libraryCard ? Theme.libraryTint(previewData.name) : "transparent"
                useSeriesPoster: root.useSeriesPoster
                preferEpisodeTitle: root.preferEpisodeTitle
                moving: true
                opacity: 0.9
            }
        }
    }

    Component {
        id: trailingCardComponent

        Item {
            id: trailingSlot
            objectName: "mediaRowSeeAllCard"
            width: root.cardWidth + root.cardGap
            height: listView.height
            readonly property bool cardFocused: root.keyboardFocusActive && root.focusVisible && listView.activeFocus
                                                && root.trailingFocused
            readonly property real focusOutlineHeight: cardBox.height
            Accessible.role: Accessible.Button
            Accessible.name: qsTr("See all %1").arg(root.title)
            Accessible.onPressAction: if (root.hasTrailingAction)
                                          root.trailingAction()

            Rectangle {
                id: cardBox
                x: root.cardGap
                width: root.cardWidth
                height: Math.round(root.cardWidth * root.cardAspect)
                radius: Theme.radiusMedium
                color: trailingSlot.cardFocused ? Theme.focusedFill : Theme.bgRaised
                border.width: trailingSlot.cardFocused ? Theme.focusBorderWidth : 1
                border.color: trailingSlot.cardFocused ? Theme.accent : Theme.border
                opacity: footerTap.showPressed && Metrics.coarsePointer ? 0.65 : 1
                TouchTapHandler {
                    id: footerTap
                    onActivated: {
                        root.pointerSelected()
                        root.activateIndex(root.count)
                    }
                }

                Column {
                    anchors.centerIn: parent
                    width: parent.width - Metrics.scaled(16)
                    spacing: Metrics.scaled(8)
                    MaterialIcon {
                        anchors.horizontalCenter: parent.horizontalCenter
                        name: "arrow_forward"
                        iconSize: Metrics.scaled(32)
                        iconColor: trailingSlot.cardFocused ? Theme.accent : Theme.textPrimary
                    }
                    AppText {
                        width: parent.width
                        horizontalAlignment: Text.AlignHCenter
                        text: qsTr("See all")
                        font.pixelSize: Metrics.bodySizePx
                        font.weight: Font.DemiBold
                        maximumLineCount: 2
                        elide: Text.ElideRight
                    }
                }
            }
        }
    }

    SecondaryText {
        anchors.left: parent.left
        anchors.right: parent.right
        anchors.top: rowHeader.bottom
        anchors.topMargin: Metrics.scaled(18)
        height: root.cardHeight
        visible: root.count <= 0 && root.reserveWhenEmpty
        text: root.loading ? root.emptyText : ""
        color: Theme.textMuted
        font.pixelSize: Metrics.metaSizePx
        verticalAlignment: Text.AlignTop
    }
}
