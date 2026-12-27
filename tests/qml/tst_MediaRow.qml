import QtQuick
import Qt.labs.qmlmodels
import QtTest
import Spool
import "../../qml/primitives" as Primitives
import "../../qml/browse" as Browse
import "../../qml/shell" as Shell

TestCase {
    id: testCase
    name: "MediaRow"
    width: 640
    height: 240
    visible: true
    when: windowShown
    property var openedContext: null
    property var moves: []
    property int headerActivations: 0
    property var initialModel: null

    QtObject {
        id: shellHost
        function finishItemMenuOpeningGesture() {
        }
        function openItemMenu(item, anchor, context) {
            testCase.openedContext = {
                "item": item,
                "context": context
            }
            return true
        }
    }

    ListModel {
        id: libraryOrderModel
    }

    Component {
        id: libraryOwnerComponent
        ListModel {}
    }

    Primitives.MediaRow {
        id: libraryRow
        width: parent.width
        cardKind: "library"
        cardWidth: 156
        cardGap: 16
        shell: shellHost
        contextMenu: (item, anchor, context) => {
            testCase.openedContext = {
                "item": item,
                "context": context
            }
            return true
        }
        moveItem: (from, to) => {
            testCase.moves = testCase.moves.concat([
                                                       {
                                                           "from": from,
                                                           "to": to
                                                       }
                                                   ])
            libraryOrderModel.move(from, to, 1)
            return true
        }
        model: [
            {
                "name": "Movies",
                "libraryId": "aaaaaaaa:movies",
                "collectionType": "movies",
                "item": ({})
            },
            {
                "name": "Shows",
                "libraryId": "bbbbbbbb:movies",
                "collectionType": "tvshows",
                "item": ({})
            }
        ]
    }

    ListModel {
        id: episodeModel
        ListElement {
            title: "One"
            movieId: "aaaaaaaa:1"
        }
        ListElement {
            title: "Two"
            movieId: "aaaaaaaa:2"
        }
        ListElement {
            title: "Three"
            movieId: "aaaaaaaa:3"
        }
        ListElement {
            title: "Four"
            movieId: "aaaaaaaa:4"
        }
        ListElement {
            title: "Five"
            movieId: "aaaaaaaa:5"
        }
        ListElement {
            title: "Six"
            movieId: "aaaaaaaa:6"
        }
    }

    // A row recycled by a row stack: the same MediaRow shows an item model,
    // then a JS array of libraries, then the item model again.
    Primitives.MediaRow {
        id: recycledRow
        y: 120
        width: parent.width
        cardWidth: 156
        cardGap: 16
        shell: shellHost
    }

    Component {
        id: rowStackComponent

        Shell.KeyRouter {
            property alias stack: stackView
            activeTarget: stackView
            platformMayPairHolds: false

            Browse.RowStackView {
                id: stackView
                anchors.fill: parent
            }
        }
    }

    Component {
        id: contextRowComponent

        Item {
            // Eleven cards fit in the viewport, leaving the final card to the cache buffer.
            width: 11 * contextRow.cardWidth + 10 * contextRow.cardGap
            visible: false
            property alias row: contextRow
            property alias episodes: episodes

            TableModel {
                id: episodes
                property int count: rowCount

                TableModelColumn {
                    display: "episode"
                }
            }

            Primitives.MediaRow {
                id: contextRow
                model: episodes
                cardKind: "landscape"
                cardWidth: 156
                cardGap: 16
                allowTrailingSpace: true
            }
        }
    }

    SignalSpy {
        id: activatedSpy
        target: libraryRow
        signalName: "activated"
    }

    function initTestCase() {
        initialModel = libraryRow.model
    }

    function init() {
        libraryRow.finishMove()
        libraryOrderModel.clear()
        for (let index = 0; index < initialModel.length; ++index)
            libraryOrderModel.append(initialModel[index])
        libraryRow.model = libraryOrderModel
        libraryRow.reserveWhenEmpty = false
        libraryRow.keyboardFocusActive = true
        libraryRow.currentIndex = 0
        libraryRow.headerAction = null
        openedContext = null
        moves = []
        headerActivations = 0
        activatedSpy.clear()
    }

    function test_reorderRequiresExplicitMoveChoice() {
        verify(libraryRow.longPress())
        compare(openedContext.item.libraryId, "aaaaaaaa:movies")
        compare(libraryRow.moveMode, false, "a hold opens the menu, not move mode")
        compare(libraryRow.beginDrag(0, 180, 20, 10, 20), false, "normal pointer drags cannot reorder")
        compare(libraryRow.moveSelected(1), false, "remote reorder is gated too")
        compare(moves.length, 0)

        verify(openedContext.context.row.beginMoveById(openedContext.item.libraryId))
        compare(libraryRow.moveMode, true)
        verify(libraryRow.moveSelected(1))
        compare(moves, [
                    {
                        "from": 0,
                        "to": 1
                    }
                ])
        compare(libraryRow.currentIndex, 1)
        verify(libraryRow.routeKey(Qt.Key_Escape, "press", false))
        compare(libraryRow.moveMode, false)
        compare(libraryRow.beginDrag(1, 180, 20, 10, 20), false, "finishing returns to scrolling")
    }

    function test_releaseOnlyBackEndsMove() {
        verify(libraryRow.beginMove(0))
        verify(libraryRow.routeKey(Qt.Key_Back, "release", false))
        verify(!libraryRow.moveMode)
    }

    function test_moveEndsOnActivationOrModelChange() {
        verify(libraryRow.beginMoveById("bbbbbbbb:movies"))
        libraryRow.activate()
        compare(libraryRow.moveMode, false)
        verify(libraryRow.beginMove(0))
        const original = libraryRow.model
        libraryRow.model = []
        compare(libraryRow.moveMode, false)
        compare(libraryRow.currentIndex, -1)
        libraryRow.model = original
        compare(libraryRow.currentIndex, 0)
    }

    function test_retryKeepsFocusAndSpace() {
        libraryRow.model = []
        libraryRow.reserveWhenEmpty = true
        libraryRow.loading = true
        libraryRow.headerAction = () => ++testCase.headerActivations
        libraryRow.headerActionText = "Could not load. Try again"
        verify(waitForPolish(libraryRow.Window.window))
        const height = libraryRow.height
        verify(libraryRow.focusList())
        libraryRow.activate()
        compare(headerActivations, 1)
        libraryRow.model = initialModel
        libraryRow.headerAction = null
        libraryRow.loading = false
        verify(waitForPolish(libraryRow.Window.window))
        compare(libraryRow.height, height)
        verify(libraryRow.activeFocus && libraryRow.Window.window.activeFocusItem.visible)
        libraryRow.activate()
        compare(headerActivations, 1)
    }

    function test_emptyRowKeepsHiddenManagementAccessible() {
        const original = libraryRow.model
        libraryRow.headerAction = () => {
            ++testCase.headerActivations
            return true
        }
        libraryRow.reserveWhenEmpty = true
        libraryRow.model = []
        verify(libraryRow.rowVisible)
        verify(libraryRow.focusList())
        libraryRow.activate()
        compare(headerActivations, 1)
        verify(libraryRow.longPress())
        compare(headerActivations, 2)
        libraryRow.model = original
        libraryRow.reserveWhenEmpty = false
    }
    function test_rowActionsReachEveryCardMenu() {
        const actions = [
                  {
                      "icon": "chevron_right",
                      "label": "See all",
                      "run": () => true
                  }
              ]
        recycledRow.cardKind = "poster"
        recycledRow.model = episodeModel
        recycledRow.headerAction = () => true
        recycledRow.itemContextActions = actions
        tryCompare(recycledRow, "count", 6)
        recycledRow.currentIndex = 2
        verify(recycledRow.longPress(), "holding a card opens its menu, even with a header action")
        compare(openedContext.item.movieId, "aaaaaaaa:3")
        compare(openedContext.context.rowActions, actions)
        recycledRow.itemContextActions = null
        verify(recycledRow.longPress())
        compare(openedContext.context.rowActions.length, 0, "rows without actions add none")
        recycledRow.headerAction = null
    }

    function test_libraryCardOmitsCollectionTypeSubtitle() {
        tryCompare(libraryRow, "count", 2)
        tryVerify(function () {
            return libraryRow.currentCard() !== null
        })
        compare(libraryRow.currentCard().titleText(), "Movies")
        compare(libraryRow.currentCard().subtitleText(), "movies")
        compare(libraryRow.currentCard().showSubtitle, false)
        compare(libraryRow.currentCard().emphasizedTitle, true)
    }

    Component {
        id: pageList
        ListView {
            id: list
            width: 200
            height: 400
            clip: true
            model: 40
            ReaderView {
                content: list.contentItem
            }
            delegate: Item {
                required property int index
                width: 200
                height: 50
                Accessible.name: "Row " + index
            }
        }
    }

    function test_readerScrollsByPage() {
        accessibilityProbe.setReaderActive(true)
        const list = createTemporaryObject(pageList, testCase)
        const names = () => accessibilityProbe.names(list.contentItem)
        tryVerify(() => names().includes("Row 0"))
        verify(!names().includes("Row 13"))
        verify(accessibilityProbe.scrollPage(list.contentItem, true))
        tryVerify(() => names().includes("Row 13") || !accessibilityProbe.scrollPage(list.contentItem, true))
        verify(names().includes("Row 13"))
        while (accessibilityProbe.scrollPage(list.contentItem, true)) {}
        tryVerify(() => names().includes("Row 39"))
        while (accessibilityProbe.scrollPage(list.contentItem, false)) {}
        tryVerify(() => names().includes("Row 0"))
        compare(list.contentY, 0)
    }

    Component {
        id: unevenLine
        Item {
            id: line
            width: 200
            height: 100
            ReaderView {
                content: line
            }
            Item {
                x: 150
                width: 48
                height: 48
                Accessible.name: "Row button"
            }
            Item {
                y: 12
                width: 100
                height: 24
                Accessible.name: "Row title"
            }
            Item {
                y: 50
                width: 100
                height: 24
                Accessible.name: "Row below"
            }
        }
    }

    function test_readerTakesALineFromTheLeft() {
        accessibilityProbe.setReaderActive(true)
        const line = createTemporaryObject(unevenLine, testCase)
        compare(accessibilityProbe.names(line).filter(name => name.startsWith("Row ")), ["Row title", "Row button",
                                                                                         "Row below"])
    }

    function test_readerFollowsReusedCards() {
        accessibilityProbe.setReaderActive(false)
        recycledRow.cardKind = "landscape"
        recycledRow.model = Array.from({
                                           length: 24
                                       }, (_, i) => ({
                                           title: "Title " + i
                                       }))
        tryVerify(() => recycledRow.currentCard() !== null)
        const list = recycledRow.currentCard().ListView.view
        tryVerify(() => recycledRow.currentCard().Accessible.name === "")
        accessibilityProbe.setReaderActive(true)
        for (const index of [0, 13, 4, 20]) {
            list.positionViewAtIndex(index, ListView.Beginning)
            wait(100)
            const expected = []
            for (let i = 0; i < list.count; ++i) {
                const card = list.itemAtIndex(i)
                if (card && card.x < list.contentX + list.width && card.x + card.width > list.contentX)
                    expected.push("Title " + i)
            }
            verify(expected.length > 0)
            const names = accessibilityProbe.names(testCase.Window.window)
            compare(names.filter(name => name.startsWith("Title ")), expected)
        }
        recycledRow.model = null
    }

    function test_recycledRowRebuildsCardsForANewKindOfModel() {
        failOnWarning(/TypeError/)
        const libraries = [
                  {
                      "name": "Movies",
                      "libraryId": "aaaaaaaa:movies",
                      "collectionType": "movies",
                      "item": ({})
                  },
                  {
                      "name": "Shows",
                      "libraryId": "bbbbbbbb:shows",
                      "collectionType": "tvshows",
                      "item": ({})
                  }
              ]
        for (let round = 0; round < 3; ++round) {
            recycledRow.cardKind = "landscape"
            recycledRow.model = episodeModel
            tryCompare(recycledRow, "count", 6)
            recycledRow.currentIndex = 5
            tryVerify(() => recycledRow.currentCard() !== null)
            recycledRow.cardKind = "library"
            recycledRow.model = libraries
            tryCompare(recycledRow, "count", 2)
            recycledRow.currentIndex = 1
            tryVerify(() => recycledRow.currentCard() !== null)
            compare(recycledRow.currentCard().titleText(), "Shows")
        }
    }

    function episodeRows(prefix) {
        const rows = []
        for (let index = 1; index <= 12; ++index) {
            const episode = {
                "title": prefix + " " + index,
                "movieId": "episode-" + index
            }
            rows.push({
                          "episode": episode
                      })
        }
        return rows
    }

    function test_positionRequestSurvivingModelResetIsCancelledSafely() {
        failOnWarning(/DelegateModel/)
        const context = createTemporaryObject(contextRowComponent, testCase)
        verify(context)
        context.episodes.rows = episodeRows("Old episode")
        verify(context.row.positionIndexAtStart(0))
        context.episodes.clear()
        context.episodes.rows = episodeRows("New episode")
        context.visible = true
        tryVerify(() => context.row.positionIndexAtStart(11))
        tryVerify(() => context.row.currentCard() !== null)
        compare(context.row.currentCard().titleText(), "New episode 12")
    }

    function test_contextRowPositionRetriesUntilViewCatchesUp() {
        const context = createTemporaryObject(contextRowComponent, testCase)
        verify(context)
        // Publish the model count before the rows reach the view.
        context.episodes.count = 12
        compare(context.row.count, 12)
        verify(!context.row.positionIndexAtStart(11))
        context.episodes.rows = episodeRows("Episode")
        context.visible = true
        tryVerify(() => context.row.positionIndexAtStart(11))
        tryVerify(() => context.row.currentCard() !== null)
        compare(context.row.currentCard().titleText(), "Episode 12")
        fuzzyCompare(context.row.currentCard().x, context.row.contentX, 1)
    }

    function test_libraryRefreshKeepsSelectedIdentityWhenOrderChanges() {
        libraryRow.model = initialModel
        tryCompare(libraryRow, "count", 2)
        libraryRow.currentIndex = 0
        libraryRow.focusList()
        tryVerify(() => libraryRow.currentCard() !== null)
        verify(waitForPolish(libraryRow.Window.window))
        compare(libraryRow.currentCard().titleText(), "Movies")

        libraryRow.model = initialModel.slice().reverse()
        verify(waitForPolish(libraryRow.Window.window))
        compare(libraryRow.currentCard().titleText(), "Movies")
        libraryRow.activate()
        compare(activatedSpy.count, 1)
        compare(activatedSpy.signalArguments[0][1].libraryId, "aaaaaaaa:movies")
    }

    function test_okCannotOpenReplacementEpisode() {
        const router = createTemporaryObject(rowStackComponent, testCase, {
                                                 width: 640,
                                                 height: 240
                                             })
        const stack = router.stack
        const entries = createTemporaryObject(libraryOwnerComponent, testCase)
        entries.append({
                           movieId: "show:1",
                           playlistItemId: "first",
                           title: "A"
                       })
        stack.sections = [
                    {
                        key: "episodes",
                        kind: "landscape",
                        model: entries
                    }
                ]
        tryVerify(() => stack.rowAt(0) !== null)
        verify(stack.focusPreferred("episodes"))
        let opened = 0
        stack.activated.connect(() => ++opened)
        router.pressAccept(Qt.Key_Return, false)
        entries.setProperty(0, "playlistItemId", "second")
        router.releaseAccept(Qt.Key_Return, false)
        compare(opened, 0)
        router.pressAccept(Qt.Key_Return, false)
        router.releaseAccept(Qt.Key_Return, false)
        compare(opened, 1)
    }

    function test_pressCannotOpenReplacementMovie() {
        // Both fixtures have passive handlers and their viewports overlap.
        libraryRow.model = []
        recycledRow.cardKind = "poster"
        recycledRow.model = [
                    {
                        movieId: "aaaaaaaa:1",
                        title: "A",
                        itemType: "Movie"
                    }
                ]
        tryVerify(() => recycledRow.currentCard()?.cardItem.movieId === "aaaaaaaa:1")
        verify(waitForPolish(recycledRow.Window.window))
        const area = findChild(recycledRow, "mediaRowPointerArea")
        mousePress(area, 40, 24, Qt.RightButton)
        recycledRow.model = [
                    {
                        movieId: "aaaaaaaa:2",
                        title: "B",
                        itemType: "Movie"
                    }
                ]
        tryVerify(() => recycledRow.currentCard()?.cardItem.movieId === "aaaaaaaa:2")
        mouseRelease(area, 40, 24, Qt.RightButton)
        compare(openedContext, null)
        mouseClick(area, 40, 24, Qt.RightButton)
        compare(openedContext.item.movieId, "aaaaaaaa:2")
    }

    function test_inactiveRowDoesNotClaimReaderFocus() {
        libraryRow.focusList()
        tryVerify(() => libraryRow.currentCard() && libraryRow.currentCard().Accessible.focused)
        testCase.forceActiveFocus()
        verify(!libraryRow.activeFocus)
        verify(!libraryRow.currentCard().Accessible.focused)
    }

    function test_touchPressDoesNotMoveSelectionBeforeClick() {
        libraryRow.currentIndex = 0
        libraryRow.beginPointerSelection(1)
        compare(libraryRow.currentIndex, 0, "a scroll gesture must not briefly select the pressed card")
        compare(libraryRow.commitPointerSelection(), 1)
        compare(libraryRow.currentIndex, 1, "a completed tap should select the pressed card")
    }

    function test_touchOnlyModeHidesFocusRing() {
        libraryRow.keyboardFocusActive = false
        libraryRow.forceActiveFocus()
        tryVerify(function () {
            return libraryRow.currentCard() !== null
        })
        compare(libraryRow.currentCard().focused, false)
        libraryRow.keyboardFocusActive = true
    }

    function test_posterTallerThanOuterViewportAllowsRepeatedRight() {
        const router = createTemporaryObject(rowStackComponent, testCase, {
                                                 width: 640,
                                                 height: 160
                                             })
        const stack = router.stack
        const cards = ["A", "B", "C"].map(id => ({
            movieId: id,
            title: id,
            itemType: "Movie"
        }))
        stack.sections = [
                    {
                        key: "movies",
                        title: "Movies",
                        kind: "poster",
                        model: cards
                    }
                ]
        tryVerify(() => stack.rowAt(0) !== null)
        const row = stack.rowAt(0)
        row.cardWidth = 186
        verify(stack.focusPreferred("movies"))
        tryVerify(() => row.currentCard() !== null && row.activeFocus)
        verify(waitForPolish(row.Window.window))
        verify(row.cardHeight * 0.7 > stack.height)
        for (let i = 0; i < 3; ++i) {
            stack.routeKey(Qt.Key_Right, "press", false)
            stack.routeKey(Qt.Key_Right, "release", false)
        }
        compare(row.currentIndex, 2)
    }

    function test_offscreenLibraryRecoveryConsumesHoldUntilPhysicalRelease() {
        const router = createTemporaryObject(rowStackComponent, testCase, {
                                                 "width": testCase.width,
                                                 "height": testCase.height
                                             })
        verify(router)
        const cards = []
        for (let index = 0; index < 18; ++index)
            cards.push({
                           "name": "Library " + (index + 1),
                           "libraryId": "aaaaaaaa:library/" + index,
                           "collectionType": "movies",
                           "item": ({})
                       })
        router.stack.sections = [
                    {
                        "key": "libraries",
                        "title": "Libraries",
                        "kind": "library",
                        "model": cards
                    }
                ]
        tryVerify(() => router.stack.rowAt(0) !== null)
        const row = router.stack.rowAt(0)
        row.cardWidth = 156
        row.cardGap = 16
        const pointerSurface = findChild(row, "mediaRowPointerArea")
        verify(pointerSurface)
        const viewport = pointerSurface.parent
        viewport.forceLayout()
        verify(router.stack.focusPreferred("libraries"))
        row.currentIndex = 2
        tryVerify(() => row.currentCard() !== null && row.activeFocus)
        viewport.forceLayout()
        verify(waitForPolish(row.Window.window))
        // Real native ListView geometry after a horizontal scroll; there is no
        // synthetic pending flag or copied candidate/recovery implementation.
        viewport.contentX = viewport.originX + 6 * (row.cardWidth + row.cardGap)
        viewport.forceLayout()
        verify(waitForPolish(row.Window.window))
        compare(row.currentIndex, 2)
        const scrollX = viewport.contentX
        const scrollY = router.stack.contentY
        const event = {
            "modifiers": Qt.NoModifier,
            "text": ""
        }
        verify(router.dispatchNormalized(event, Qt.Key_Right, "press", false))
        compare(row.currentIndex, 6)
        compare(viewport.contentX, scrollX)
        compare(router.stack.contentY, scrollY)
        for (let repeat = 0; repeat < 20; ++repeat)
            verify(router.dispatchNormalized(event, Qt.Key_Right, "press", true))
        verify(router.dispatchNormalized(event, Qt.Key_Right, "release", true))
        verify(router.dispatchNormalized(event, Qt.Key_Right, "press", true))
        compare(row.currentIndex, 6)
        compare(viewport.contentX, scrollX)
        compare(router.stack.contentY, scrollY)
        verify(router.dispatchNormalized(event, Qt.Key_Right, "release", false))
        verify(router.dispatchNormalized(event, Qt.Key_Right, "press", false))
        compare(row.currentIndex, 7)
        verify(router.dispatchNormalized(event, Qt.Key_Right, "release", false))
    }

    function test_moveKeepsIdentityModeAndViewportThroughOrderPublication() {
        const owner = createTemporaryObject(libraryOwnerComponent, testCase)
        const router = createTemporaryObject(rowStackComponent, testCase, {
                                                 "width": testCase.width,
                                                 "height": testCase.height
                                             })
        verify(owner && router)
        for (let index = 0; index < 18; ++index)
            owner.append({
                             "name": "Library " + (index + 1),
                             "libraryId": "aaaaaaaa:library/" + index,
                             "collectionType": "movies",
                             "item": ({})
                         })
        function publishOrder() {
            const snapshot = []
            for (let index = 0; index < owner.count; ++index)
                snapshot.push(Object.assign({}, owner.get(index)))
            router.stack.sections = [
                        {
                            "key": "libraries",
                            "title": "Libraries",
                            "kind": "library",
                            "model": snapshot,
                            "moveItem": function (from, to) {
                                owner.move(from, to, 1)
                                return true
                            }
                        }
                    ]
        }
        owner.rowsMoved.connect(publishOrder)
        router.stack.measureFirstRow = true
        publishOrder()
        tryVerify(() => router.stack.rowAt(0) !== null)
        const row = router.stack.rowAt(0)
        row.cardWidth = 156
        row.cardGap = 16
        const viewport = findChild(row, "mediaRowPointerArea").parent
        viewport.forceLayout()
        tryVerify(() => row.delegatesPresented)
        verify(router.stack.focusPreferred("libraries"))
        verify(row.beginMoveById("aaaaaaaa:library/7"))
        viewport.forceLayout()
        viewport.contentX = viewport.originX + 6 * (row.cardWidth + row.cardGap)
        viewport.forceLayout()
        verify(waitForPolish(row.Window.window))
        const scrollX = viewport.contentX - viewport.originX
        const scrollY = router.stack.contentY
        const event = {
            "modifiers": Qt.NoModifier,
            "text": ""
        }
        verify(router.dispatchNormalized(event, Qt.Key_Right, "press", false))
        const movedRow = router.stack.currentRow()
        verify(movedRow)
        compare(movedRow.moveMode, true)
        compare(movedRow.currentIndex, 8)
        compare(movedRow.itemAt(movedRow.currentIndex).libraryId, "aaaaaaaa:library/7")
        compare(owner.get(8).libraryId, "aaaaaaaa:library/7")
        compare(viewport.contentX - viewport.originX, scrollX)
        compare(router.stack.contentY, scrollY)
        verify(router.dispatchNormalized(event, Qt.Key_Right, "release", false))
        verify(waitForPolish(movedRow.Window.window))
        compare(movedRow.moveMode, true)
        verify(movedRow.delegatesPresented)
        compare(movedRow.itemAt(movedRow.currentIndex).libraryId, "aaaaaaaa:library/7")
        movedRow.activate()
        compare(movedRow.moveMode, false)
        movedRow.model = []
        compare(movedRow.currentIndex, -1)
    }
}
