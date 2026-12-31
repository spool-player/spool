import QtQuick
import QtTest
import Spool
import "../../qml/theme" as ThemeModule
import "SurfaceTestUtils.js" as Utils

TestCase {
    id: testCase
    name: "LibraryFilters"
    width: 960
    height: 640
    visible: true
    when: windowShown

    QtObject {
        id: sources
        readonly property bool multipleSources: false
    }
    QtObject {
        id: nativeWindow
        property real systemMemoryBytes: 0
    }
    QtObject {
        id: settings
        property var values: ({})
        property int uiScalePercent: 100
    }

    QtObject {
        id: app
        function browsePlace() {
            return {
                browseSeed: Browse.query.sortBy === "Random" ? "shuffled" : ""
            }
        }
    }
    QtObject {
        id: router
        property var kept: ({})
        function checkpoint(args) {
            kept = Object.assign({}, kept, args)
        }
    }

    function answerPage(message) {
        tryVerify(() => ArtworkFixture.pagedListWaits(), 1000, message)
        ArtworkFixture.answerPagedList()
    }

    // The page over a playlist read 50 rows at a time, on row `row`.
    function openPagedList(rows, row) {
        ArtworkFixture.install("App", app)
        ArtworkFixture.install("Router", router)
        ArtworkFixture.preparePagedList(nativeWindow, settings, rows)
        answerPage()
        const component = Qt.createComponent("qrc:/qt/qml/Spool/qml/pages/LibraryGridPage.qml")
        compare(component.status, Component.Ready, component.errorString())
        const page = createTemporaryObject(component, testCase, {
                                               width: testCase.width,
                                               height: testCase.height
                                           })
        verify(page)
        page.forceActiveFocus()
        const grid = findChild(page, "libraryResultsGrid")
        while (grid.count <= row) {
            grid.currentIndex = grid.count - 1
            answerPage()
        }
        grid.currentIndex = row
        return page
    }

    function test_readerNamesTheCardsInView() {
        accessibilityProbe.setReaderActive(false)
        const page = openPagedList(200, 0)
        const grid = findChild(page, "libraryResultsGrid")
        verify(waitForPolish(grid.Window.window))
        tryVerify(() => grid.itemAtIndex(0) && grid.itemAtIndex(0).Accessible.name === "")
        accessibilityProbe.setReaderActive(true)
        const spoken = () => accessibilityProbe.names(grid.contentItem).filter(name => name.startsWith("Movie "))
        // A card being made stands in the corner until the grid's next layout.
        let names = []
        tryVerify(() => {
            names = spoken()
            return names.length > page.columns && names.every((name, index) => name === "Movie " + index)
        }, 5000, "the cards are read in the order of the screen")
        verify(names.length < grid.count)
        verify(accessibilityProbe.scrollPage(grid.contentItem, true))
        tryVerify(() => spoken().length > 0 && !spoken().includes(names[0]))
        accessibilityProbe.setReaderActive(false)
        tryVerify(() => grid.itemAtIndex(grid.topLeftVisibleIndex()).Accessible.name === "")
        accessibilityProbe.setReaderActive(true)
    }

    function test_readerNamesListRows() {
        const page = openPagedList(20, 0)
        page.listMode = true
        const grid = findChild(page, "libraryResultsGrid")
        tryVerify(() => grid.currentItem && findChild(grid.currentItem, "libraryListWatchedMark"))
        const row = grid.currentItem
        accessibilityProbe.setReaderActive(false)
        tryCompare(row.Accessible, "name", "")
        accessibilityProbe.setReaderActive(true)
        tryCompare(row.Accessible, "name", "Movie 0")
        row.displaySubtitle = "2024"
        row.item = {
            itemType: "Movie",
            played: true
        }
        tryCompare(row.Accessible, "name", "Movie 0 · 2024 · Watched")
        row.item = {
            itemType: "Movie",
            runtimeTicks: 200000000,
            resumeTicks: 50000000
        }
        tryCompare(row.Accessible, "name", "Movie 0 · 2024 · 25% played")
    }

    function test_selectedRowStaysInView() {
        const page = openPagedList(200, 199)
        const grid = findChild(page, "libraryResultsGrid")
        grid.currentIndex = 40
        const button = findChild(page, "libraryViewButton")
        const rowVisible = () => {
            verify(waitForPolish(grid.Window.window))
            tryCompare(grid, "geometryAnchorIndex", -1)
            verify(waitForPolish(grid.Window.window))
            compare(grid.currentIndex, 40)
            const row = grid.currentItem
            verify(row && row.item.title === "Movie 40")
            return row.y >= grid.contentY - 1 && row.y + row.height <= grid.contentY + grid.height + 1
        }
        page.listMode = true
        verify(waitForPolish(grid.Window.window))
        tryCompare(grid, "geometryAnchorIndex", -1)
        grid.ensureCurrentVisible()
        verify(rowVisible())
        const results = []
        for (const list of [false, true]) {
            button.forceActiveFocus()
            keyClick(Qt.Key_Return)
            compare(page.listMode, list)
            results.push(rowVisible())
        }
        compare(results, [true, true])
    }

    // A finger or a wheel scrolls away from the selection without moving it.
    function test_viewSwitchKeepsRowsScrolledTo() {
        const page = openPagedList(200, 199)
        const grid = findChild(page, "libraryResultsGrid")
        grid.currentIndex = 0
        verify(waitForPolish(grid.Window.window))
        for (const list of [true, false]) {
            grid.positionViewAtIndex(150, GridView.Beginning)
            page.beginPointerNavigation(null)
            const top = grid.topLeftVisibleIndex()
            verify(top > 100)
            page.toggleViewMode()
            compare(page.listMode, list)
            verify(waitForPolish(grid.Window.window))
            tryCompare(grid, "geometryAnchorIndex", -1)
            verify(waitForPolish(grid.Window.window))
            const row = grid.itemAtIndex(top)
            verify(row && row.y + row.height > grid.contentY && row.y < grid.contentY + grid.height, "row " + top
                   + " left the view")
            compare(grid.currentIndex, 0)
        }
    }

    function test_selectedRowStaysInViewWhenResizedToo() {
        const page = openPagedList(200, 199)
        const grid = findChild(page, "libraryResultsGrid")
        grid.currentIndex = 40
        verify(waitForPolish(grid.Window.window))
        grid.ensureCurrentVisible()
        for (const size of [[560, 640], [960, 400], [400, 640], [960, 640]]) {
            page.toggleViewMode()
            page.width = size[0]
            page.height = size[1]
            verify(waitForPolish(grid.Window.window))
            tryCompare(grid, "geometryAnchorIndex", -1)
            verify(waitForPolish(grid.Window.window))
            const row = grid.currentItem
            verify(row && row.y >= grid.contentY - 1 && row.y + row.height <= grid.contentY + grid.height + 1, size
                   + " hid row 40")
        }
    }

    // Once the number of posters in a row is known they take the whole
    // width: the same margin at both sides, equal gaps between, whole pixels.
    function test_postersTakeTheWholeWidth_data() {
        return [
                    {
                        "tag": "small phone",
                        "width": 360,
                        "height": 800,
                        "handset": true,
                        "columns": 2
                    },
                    {
                        "tag": "phone",
                        "width": 412,
                        "height": 915,
                        "handset": true,
                        "columns": 3
                    },
                    {
                        "tag": "phone set to show more",
                        "width": 480,
                        "height": 1067,
                        "handset": true,
                        "columns": 3
                    },
                    {
                        "tag": "fold, closed",
                        "width": 345,
                        "height": 882,
                        "handset": true,
                        "columns": 2
                    },
                    {
                        "tag": "window",
                        "width": 1280,
                        "height": 800,
                        "handset": false
                    },
                    {
                        "tag": "full screen",
                        "width": 1920,
                        "height": 1080,
                        "handset": false,
                        "columns": 8
                    }
                ]
    }

    function test_postersTakeTheWholeWidth(data) {
        const metrics = ThemeModule.Metrics
        const saved = [metrics.mobileLayout, metrics.coarsePointer, metrics.baselinePx, metrics.viewportWidth,
                       metrics.viewportHeight]

        try {
            metrics.mobileLayout = metrics.coarsePointer = data.handset
            metrics.baselinePx = data.handset ? 720 : 1440
            metrics.viewportWidth = data.width
            metrics.viewportHeight = data.height
            const page = openPagedList(200, 0)
            page.width = data.width
            page.height = data.height
            const grid = findChild(page, "libraryResultsGrid")
            verify(waitForPolish(grid.Window.window))
            tryCompare(grid, "geometryAnchorIndex", -1)
            const columns = page.columns
            if (data.columns)
                compare(columns, data.columns)
            tryVerify(() => grid.itemAtIndex(columns) !== null)
            const cards = []
            for (let column = 0; column < columns; ++column)
                cards.push(grid.itemAtIndex(column))
            const left = cards[0].mapToItem(page, 0, 0).x
            const right = page.width - cards[columns - 1].mapToItem(page, cards[columns - 1].width, 0).x
            verify(Math.abs(left - right) <= 1, "margins of " + left + " and " + right)
            for (let column = 1; column < columns; ++column)
                compare(cards[column].x - cards[column - 1].x - cards[column - 1].width, metrics.gapPx)
            compare(cards[0].width, Math.round(cards[0].width))
            compare(findChild(cards[0], "mediaCardArtwork").height, Math.round(cards[0].width * 1.5),
                    "a poster is half as tall again as it is wide")
            compare(grid.cellHeight, Math.round(grid.cellHeight))
            compare(grid.itemAtIndex(columns).y - cards[0].y, grid.cellHeight)
        } finally {
            [metrics.mobileLayout, metrics.coarsePointer, metrics.baselinePx, metrics.viewportWidth,
            metrics.viewportHeight] = saved
        }
    }

    function test_threeAcrossShowALongerTitle_data() {
        return [
                    {
                        "tag": "three across",
                        "width": 412,
                        "height": 915,
                        "columns": 3
                    },
                    {
                        "tag": "two across",
                        "width": 360,
                        "height": 800,
                        "columns": 2
                    }
                ]
    }

    // Three posters across a phone are too narrow for a title at the size of
    // the page's text. Only there the caption is smaller, and may take two lines.
    function test_threeAcrossShowALongerTitle(data) {
        const metrics = ThemeModule.Metrics
        const saved = [metrics.mobileLayout, metrics.coarsePointer, metrics.baselinePx, metrics.viewportWidth,
                       metrics.viewportHeight]

        try {
            metrics.mobileLayout = metrics.coarsePointer = true
            metrics.baselinePx = 720
            metrics.viewportWidth = data.width
            metrics.viewportHeight = data.height
            const page = openPagedList(200, 0)
            page.width = data.width
            page.height = data.height
            const grid = findChild(page, "libraryResultsGrid")
            verify(waitForPolish(grid.Window.window))
            tryCompare(grid, "geometryAnchorIndex", -1)
            compare(page.columns, data.columns)
            tryVerify(() => grid.itemAtIndex(data.columns) !== null)
            const cell = grid.itemAtIndex(1)
            const card = cell.titleOverride !== undefined ? cell : Utils.find(cell, item => item.titleOverride
                                                                                            !== undefined)
            const name = "After the Rain 2"
            card.titleOverride = name
            const title = Utils.find(card, item => item.text === name)
            verify(title)
            verify(waitForPolish(grid.Window.window))
            if (data.columns === 3) {
                tryVerify(() => !title.truncated, 1000, "sixteen letters are cut")
                card.titleOverride = "The Long Way Round to Valparaiso"
                tryVerify(() => title.lineCount === 2, 1000, "a longer title takes a second line")
            } else {
                compare(title.font.pixelSize, metrics.bodySizePx, "two across keep the size of the page's text")
                compare(title.lineCount, 1)
            }
            // Whatever the title, the cell is the row's and the caption ends inside it.
            const other = grid.itemAtIndex(0)
            compare(cell.height, other.height)
            const last = Utils.find(card, item => item.text !== undefined && item.visible && item !== title && item.y
                                                  > title.y) || title
            verify(last.mapToItem(cell, 0, last.height).y <= cell.height, "the caption ends below its cell")
        } finally {
            [metrics.mobileLayout, metrics.coarsePointer, metrics.baselinePx, metrics.viewportWidth,
            metrics.viewportHeight] = saved
        }
    }

    function test_headerSpinnerScalesWithText() {
        const page = openPagedList(50, 0)
        const spinner = findChild(page, "libraryHeaderSpinner")
        verify(spinner)
        const zoom = ThemeModule.Metrics.zoomPercent
        try {
            ThemeModule.Metrics.zoomPercent = 180
            verify(waitForPolish(page.Window.window))
            compare(spinner.width, ThemeModule.Metrics.scaled(28))
            compare(spinner.height, spinner.width)
        } finally {
            ThemeModule.Metrics.zoomPercent = zoom
        }
    }

    function test_returnsToARowOnALaterPage_data() {
        return [
                    {
                        tag: "opened again",
                        inPlace: false
                    },
                    {
                        tag: "refreshed in place, as after a removal",
                        inPlace: true
                    }
                ]
    }
    function test_returnsToARowOnALaterPage(data) {
        failOnWarning(/.*/)
        const page = openPagedList(180, 130)
        const grid = findChild(page, "libraryResultsGrid")
        tryVerify(() => grid.currentItem && grid.currentItem.item.title === "Movie 130")

        ArtworkFixture.reloadPagedList(data.inPlace)
        if (!data.inPlace)
            page.returnToPlace(130)
        answerPage()
        compare(grid.count, 50)
        page.rememberPlace()
        compare(router.kept.focusIndex, 130, "leaving before the row has loaded keeps the place")
        while (grid.count <= 130)
            answerPage("the list is read on to the row")
        tryCompare(grid, "currentIndex", 130)
        tryVerify(() => grid.currentItem && grid.currentItem.item.title === "Movie 130")
        tryVerify(() => grid.currentItem.y >= grid.contentY && grid.currentItem.y + grid.currentItem.height
                        <= grid.contentY + grid.height + 1, 5000, "the row is on screen")
    }

    function test_randomOrderSavedWithoutLeavingTheGrid() {
        ArtworkFixture.install("App", app)
        ArtworkFixture.install("Router", router)
        const browse = ArtworkFixture.prepareSparseLibrary(sources, nativeWindow, settings, 32, 0)
        browse.setSort("SortName", "Ascending")
        const component = Qt.createComponent("qrc:/qt/qml/Spool/qml/pages/LibraryGridPage.qml")
        const page = createTemporaryObject(component, testCase, {
                                               width: testCase.width,
                                               height: testCase.height,
                                               shell: {
                                                   route: "libraryGrid",
                                                   routeArgs: {}
                                               }
                                           })
        router.kept = {}
        page.activateSortEntry({
                                   value: "Random"
                               })
        tryVerify(() => router.kept.browseSeed === "shuffled")
    }

    function test_flickSavedWithoutLeavingTheGrid() {
        const page = openPagedList(180, 130)
        page.shell = {
            route: "libraryGrid",
            routeArgs: {}
        }
        const grid = findChild(page, "libraryResultsGrid")
        router.kept = {}
        grid.currentIndex = 0
        tryVerify(() => router.kept.focusIndex === 0)
        page.beginPointerNavigation(null)
        grid.positionViewAtIndex(130, GridView.Center)
        tryVerify(() => grid.topLeftVisibleIndex() > 60)
        tryVerify(() => router.kept.focusIndex === grid.topLeftVisibleIndex())
        const place = router.kept.focusIndex
        page.visible = false
        const restored = openPagedList(180, 0)
        restored.returnToPlace(place)
        const again = findChild(restored, "libraryResultsGrid")
        while (again.count <= place)
            answerPage()
        tryCompare(again, "currentIndex", place)
    }

    function test_placeOfAPointer_data() {
        return [
                    {
                        tag: "a pressed row, opened again",
                        press: 130,
                        inPlace: false
                    },
                    {
                        tag: "a pressed row, refreshed in place",
                        press: 130,
                        inPlace: true
                    },
                    {
                        tag: "scrolled to, opened again",
                        press: -1,
                        inPlace: false
                    },
                    {
                        tag: "scrolled to, refreshed in place",
                        press: -1,
                        inPlace: true
                    }
                ]
    }
    function test_placeOfAPointer(data) {
        const page = openPagedList(180, 130)
        const grid = findChild(page, "libraryResultsGrid")
        grid.currentIndex = 0
        verify(waitForPolish(grid.Window.window))
        page.beginPointerNavigation(null)
        grid.positionViewAtIndex(130, GridView.Center)
        verify(waitForPolish(grid.Window.window))
        const contentY = grid.contentY
        const place = data.press >= 0 ? data.press : grid.topLeftVisibleIndex()
        verify(place > 60)
        if (data.press >= 0)
            page.openDetailsAt(data.press)
        fuzzyCompare(grid.contentY, contentY, 1, "pressing a card moves nothing")
        page.rememberPlace()
        compare(router.kept.focusIndex, place)

        ArtworkFixture.reloadPagedList(data.inPlace)
        answerPage()
        while (grid.count <= place)
            answerPage("the list is read on to the row")
        tryCompare(grid, "currentIndex", place)
        tryVerify(() => grid.currentItem && grid.currentItem.y >= grid.contentY && grid.currentItem.y
                        + grid.currentItem.height <= grid.contentY + grid.height + 1, 5000, "the row is on screen")
    }

    function test_anotherListStartsAtItsTop_data() {
        const lists = [
                  {
                      tag: "a short one",
                      rows: 20
                  },
                  {
                      tag: "a long one",
                      rows: 180
                  },
                  {
                      tag: "one still known",
                      rows: 180,
                      known: true
                  }
              ]
        const places = [
                  {
                      tag: "by keys",
                      leave: () => {}
                  },
                  {
                      tag: "by touch",
                      leave: (page, grid) => {
                          grid.currentIndex = 0
                          verify(waitForPolish(grid.Window.window))
                          page.beginPointerNavigation(null)
                          grid.positionViewAtIndex(130, GridView.Center)
                          verify(waitForPolish(grid.Window.window))
                          page.rememberPlace()
                      }
                  },
                  {
                      tag: "waiting for a later row",
                      leave: page => {
                          ArtworkFixture.reloadPagedList(false)
                          page.returnToPlace(130)
                          answerPage()
                      }
                  }
              ]
        const result = []
        for (const list of lists)
            for (const place of places)
                result.push({
                                tag: list.tag + ", left " + place.tag,
                                rows: list.rows,
                                known: Boolean(list.known),
                                leave: place.leave
                            })
        return result
    }
    function test_anotherListStartsAtItsTop(data) {
        const page = openPagedList(180, 130)
        const grid = findChild(page, "libraryResultsGrid")
        data.leave(page, grid)
        ArtworkFixture.openPagedList("01234567:other", data.rows, data.known)
        if (!data.known)
            answerPage()
        verify(grid.count > 0)
        tryCompare(grid, "currentIndex", 0)
        wait(50)
        compare(grid.currentIndex, 0)
        tryVerify(() => grid.topLeftVisibleIndex() === 0)
        page.rememberPlace()
        compare(router.kept.focusIndex, 0)

        ArtworkFixture.openPagedList("01234567:list", 180, false)
        page.returnToPlace(130)
        while (grid.count <= 130)
            answerPage("the way back reads on to its row")
        tryCompare(grid, "currentIndex", 130)
    }

    function openSearch(routeArgs) {
        ArtworkFixture.install("App", app)
        ArtworkFixture.install("Router", router)
        ArtworkFixture.prepareSearch(nativeWindow, settings)
        const component = Qt.createComponent("qrc:/qt/qml/Spool/qml/pages/LibraryGridPage.qml")
        const page = createTemporaryObject(component, testCase, {
                                               width: testCase.width,
                                               height: testCase.height,
                                               shell: {
                                                   route: "libraryGrid",
                                                   routeArgs: routeArgs || {}
                                               }
                                           })
        verify(page)
        page.forceActiveFocus()
        return page
    }
    readonly property var firstAnswer: ["f0", "f1", "f2", "f3", "f4", "f5"]
    readonly property var allAnswers: ["g0", "f0", "g1", "f1", "f2", "g2", "f3", "f4", "f5"]

    function test_aLateServerLeavesTheCardOfASearch_data() {
        return [
                    {
                        tag: "while its page is open",
                        expected: 6
                    },
                    {
                        tag: "searched again on return",
                        again: true,
                        expected: 6
                    },
                    {
                        tag: "on a page made anew",
                        again: true,
                        rebuilt: true,
                        expected: 6
                    },
                    {
                        tag: "unless the viewer moved on",
                        moved: true,
                        expected: 4
                    },
                    {
                        tag: "from the first answer to the last",
                        again: true,
                        last: ["f3"],
                        expected: 0
                    }
                ]
    }
    function test_aLateServerLeavesTheCardOfASearch(data) {
        let page = openSearch()
        let grid = findChild(page, "libraryResultsGrid")
        ArtworkFixture.answerSearch(firstAnswer)
        tryCompare(grid, "count", 6)
        grid.currentIndex = 3
        page.rememberPlace()
        const place = router.kept
        if (data.again) {
            if (data.rebuilt) {
                page.destroy()
                wait(0)
                page = openSearch(place)
                grid = findChild(page, "libraryResultsGrid")
            } else {
                ArtworkFixture.openSearch()
                page.returnToPlace(place.focusIndex, place.rowKey)
            }
            ArtworkFixture.answerSearch(["f0", "f1", "f2", "f4", "f5"])
            wait(50)
        }
        if (data.moved) {
            page.routeKey(Qt.Key_Right, "press", false)
            page.routeKey(Qt.Key_Right, "release", false)
            tryCompare(grid, "currentIndex", 4)
        }
        ArtworkFixture.answerSearch(data.last || allAnswers)
        wait(50)
        tryCompare(grid, "currentIndex", data.expected)
        page.rememberPlace()
        compare(router.kept.focusIndex, data.expected)
    }

    function test_aListingOfTheSameNameStartsAtItsTop_data() {
        return [
                    {
                        tag: "genre"
                    },
                    {
                        tag: "folder"
                    }
                ]
    }
    function test_aListingOfTheSameNameStartsAtItsTop(data) {
        const page = openPagedList(180, 0)
        const grid = findChild(page, "libraryResultsGrid")
        ArtworkFixture.openTwin(data.tag, "01234567:one")
        answerPage()
        tryCompare(grid, "count", 50)
        wait(0)
        grid.currentIndex = 30
        ArtworkFixture.reloadPagedList(true)
        answerPage()
        wait(50)
        compare(grid.currentIndex, 30, "a refresh is the same visit")
        ArtworkFixture.openTwin(data.tag, "89abcdef:two")
        answerPage()
        tryCompare(grid, "count", 50)
        tryCompare(grid, "currentIndex", 0)
    }

    function test_aNewPageStartsAtItsRoutesRow() {
        ArtworkFixture.install("App", app)
        ArtworkFixture.install("Router", router)
        ArtworkFixture.preparePagedList(nativeWindow, settings, 180)
        const component = Qt.createComponent("qrc:/qt/qml/Spool/qml/pages/LibraryGridPage.qml")
        const page = createTemporaryObject(component, testCase, {
                                               width: testCase.width,
                                               height: testCase.height,
                                               shell: {
                                                   route: "libraryGrid",
                                                   routeArgs: {
                                                       focusIndex: 130
                                                   }
                                               }
                                           })
        const grid = findChild(page, "libraryResultsGrid")
        while (grid.count <= 130)
            answerPage("the list is read on to the row")
        tryCompare(grid, "currentIndex", 130)
    }

    function test_returnStopsWhereTheListEnds() {
        const page = openPagedList(180, 130)
        const grid = findChild(page, "libraryResultsGrid")
        ArtworkFixture.setPagedRows(70)
        ArtworkFixture.reloadPagedList(false)
        page.returnToPlace(130)
        answerPage()
        answerPage()
        compare(grid.count, 70)
        tryCompare(grid, "currentIndex", 69)
        page.rememberPlace()
        compare(router.kept.focusIndex, 69)
    }

    function test_movingEndsTheWaitForALaterRow_data() {
        return [
                    {
                        tag: "to another row",
                        move: page => page.routeKey(Qt.Key_Up, "press", false)
                    },
                    {
                        tag: "against the end of what has loaded",
                        move: page => page.routeKey(Qt.Key_Down, "press", false)
                    },
                    {
                        tag: "by scrolling",
                        move: page => page.beginPointerNavigation(null),
                        seen: true
                    }
                ]
    }
    function test_movingEndsTheWaitForALaterRow(data) {
        const page = openPagedList(180, 130)
        const grid = findChild(page, "libraryResultsGrid")
        ArtworkFixture.reloadPagedList(false)
        page.returnToPlace(130)
        answerPage()
        data.move(page)
        const chosen = grid.currentIndex
        verify(chosen < 50)
        page.rememberPlace()
        compare(router.kept.focusIndex, data.seen ? grid.topLeftVisibleIndex() : chosen,
                "a finger has left the selection behind: its place is what is in view")
        while (grid.count < 180) {
            Browse.prefetchNextPage()
            answerPage()
            wait(0)
        }
        compare(grid.currentIndex, chosen, "a later page does not take the selection back")
    }

    function choose(page, indexName, entries, label) {
        const target = entries.findIndex(entry => !entry.section && entry.label === label)
        verify(target >= 0, "Expected menu entry: " + label)
        while (page[indexName] !== target) {
            const before = page[indexName]
            const direction = before < target ? Qt.Key_Down : Qt.Key_Up
            verify(page.routeKey(direction, "press", false))
            page.routeKey(direction, "release", false)
            verify(page[indexName] !== before, "D-Pad moves through the menu")
        }
        page.activate()
    }

    function test_aFingerNeedNotHitASmallChip() {
        const browse = ArtworkFixture.prepareSparseLibrary(sources, nativeWindow, settings, 32, 0)
        browse.clearFilters()
        ThemeModule.Metrics.pixelsPerMm = 6.3
        ThemeModule.Metrics.coarsePointer = true
        const target = ThemeModule.Metrics.touchTargetPx
        const component = Qt.createComponent("qrc:/qt/qml/Spool/qml/pages/LibraryGridPage.qml")
        const page = createTemporaryObject(component, testCase, {
                                               width: 412,
                                               height: testCase.height
                                           })
        browse.setQueryListValue("genres", "Drama", true)
        const chips = findChild(page, "libraryFilterChips")
        const button = findChild(page, "libraryFilterButton")
        tryVerify(() => chips.width > 0 && chips.height >= target)
        verify(button.height >= target && button.width >= 48)
        // Above the chip itself, still in its row.
        mouseClick(chips, 20, 3)
        tryCompare(browse, "filterActiveCount", 0)
        ThemeModule.Metrics.coarsePointer = false
        ThemeModule.Metrics.pixelsPerMm = 3.8
    }

    function test_composeSortAndRemoveUsingFocus() {
        failOnWarning(/.*/)
        const browse = ArtworkFixture.prepareSparseLibrary(sources, nativeWindow, settings, 32, 0)
        browse.clearFilters()
        browse.setSort("SortName", "Ascending")
        const component = Qt.createComponent("qrc:/qt/qml/Spool/qml/pages/LibraryGridPage.qml")
        compare(component.status, Component.Ready, component.errorString())
        const page = createTemporaryObject(component, testCase, {
                                               width: testCase.width,
                                               height: testCase.height
                                           })
        verify(page)
        const filter = findChild(page, "libraryFilterButton")
        const sort = findChild(page, "librarySortButton")
        const chips = findChild(page, "libraryFilterChips")
        const grid = findChild(page, "libraryResultsGrid")
        verify(filter && sort && chips && grid)
        verify(!chips.visible)
        browse.setQueryListValue("genres", "Drama", true)
        browse.setQueryListValue("genres", "Comedy", true)
        verify(chips.visible)
        compare(chips.entries.length, 2)

        filter.forceActiveFocus()
        page.activate()
        tryVerify(() => page.filterList && page.filterList.activeFocus)
        choose(page, "filterIndex", page.filterEntries, "Watched state")
        choose(page, "filterIndex", page.filterEntries, "In Progress")
        compare(browse.query.watched, "inProgress")
        choose(page, "filterIndex", page.filterEntries, "Watched")
        compare(browse.query.watched, "watched")
        choose(page, "filterIndex", page.filterEntries, "Decade")
        choose(page, "filterIndex", page.filterEntries, "1990s")
        compare(browse.query.yearFrom, 1990)
        compare(browse.query.yearTo, 1999)
        choose(page, "filterIndex", page.filterEntries, "Minimum rating")
        choose(page, "filterIndex", page.filterEntries, "7.5+ / 10")
        compare(browse.query.minRating, 7.5)
        compare(chips.entries.length, 5)
        compare(browse.filterActiveCount, 5)
        verify(page.back())
        verify(filter.activeFocus)

        // D-Pad can reach the chip row from the filter button. Desktop Enter
        // removes the focused chip without dropping focus or touching sort.
        verify(page.routeKey(Qt.Key_Down, "press", false))
        verify(chips.activeFocus)
        compare(chips.currentIndex, 0)
        verify(page.routeKey(Qt.Key_Right, "press", false))
        compare(chips.currentIndex, 1)
        keyClick(Qt.Key_Return)
        tryCompare(browse, "filterActiveCount", 4)
        verify(chips.activeFocus)
        verify(page.routeKey(Qt.Key_Up, "press", false))
        verify(filter.activeFocus)

        verify(page.routeKey(Qt.Key_Left, "press", false))
        verify(sort.activeFocus)
        page.activate()
        tryVerify(() => page.sortList && page.sortList.activeFocus)
        choose(page, "sortIndex", page.sortEntries, "Community rating")
        choose(page, "sortIndex", page.sortEntries, "Ascending")
        compare(browse.query.sortBy, "CommunityRating")
        compare(browse.query.sortOrder, "Descending")
        verify(page.back())
        verify(sort.activeFocus)

        // The final chip returns focus to the filter button. Clearing all
        // filters, including a half-open year bound, preserves the sort.
        page.width = 420
        filter.forceActiveFocus()
        page.activate()
        tryVerify(() => page.filterList && page.filterList.activeFocus)
        choose(page, "filterIndex", page.filterEntries, "Clear all filters")
        compare(browse.filterActiveCount, 0)
        verify(page.back())
        verify(grid.activeFocus)
        browse.setYearRange(2000, 0)
        compare(chips.entries.length, 1)
        compare(chips.entries[0].label, "From 2000")
        chips.forceActiveFocus()
        page.activate()
        compare(browse.filterActiveCount, 0)
        verify(!chips.visible)
        verify(filter.activeFocus)
        compare(browse.query.sortBy, "CommunityRating")
        compare(browse.query.sortOrder, "Descending")
    }

    function test_filterGroupCountsAndSelectionStyles() {
        failOnWarning(/.*/)
        const browse = ArtworkFixture.prepareSparseLibrary(sources, nativeWindow, settings, 32, 0)
        browse.clearFilters()
        browse.setSort("SortName", "Ascending")
        const component = Qt.createComponent("qrc:/qt/qml/Spool/qml/pages/LibraryGridPage.qml")
        compare(component.status, Component.Ready, component.errorString())
        const page = createTemporaryObject(component, testCase, {
                                               width: 1280,
                                               height: 800
                                           })
        verify(page)
        compare(page.activeFilterCount, 0)
        page.openFilterMenu()
        tryVerify(() => page.filterList && page.filterList.activeFocus)

        const singleChoice = ["Watched state", "Decade", "From year", "Through year", "Minimum rating"]
        const multiChoice = ["Genres", "Status", "Video", "Features"]
        const categories = page.filterEntries.filter(entry => entry.kind === "category")
        verify(categories.length >= singleChoice.length)
        for (let i = 0; i < categories.length; ++i) {
            compare(categories[i].detail, "", "No filter set should give empty detail for group: "
                    + categories[i].sectionName)
            if (singleChoice.indexOf(categories[i].sectionName) >= 0)
                compare(categories[i].selectionStyle, "radio", "Single-choice group should report radio style: "
                        + categories[i].sectionName)
            if (multiChoice.indexOf(categories[i].sectionName) >= 0)
                compare(categories[i].selectionStyle, "check", "Multi-choice group should report check style: "
                        + categories[i].sectionName)
        }

        // Choosing Unwatched sets "1 selected" on Watched state only.
        choose(page, "filterIndex", page.filterEntries, "Watched state")
        const watchedOptions = page.filterEntries.filter(entry => entry.kind === "scalar" && entry.sectionName
                                                                  === "Watched state")
        verify(watchedOptions.length === 4)
        for (let j = 0; j < watchedOptions.length; ++j)
            compare(watchedOptions[j].selectionStyle, "radio")

        choose(page, "filterIndex", page.filterEntries, "Unwatched")
        compare(page.activeFilterCount, 1)
        const updatedCategories = page.filterEntries.filter(entry => entry.kind === "category")
        for (let k = 0; k < updatedCategories.length; ++k) {
            const group = updatedCategories[k]
            compare(group.detail, group.sectionName === "Watched state" ? "1 selected" : "",
                    "Only Watched state should show 1 selected, got '" + group.detail + "' for " + group.sectionName)
        }
    }

    function test_drawerClosesOnLibraryOrRouteChange() {
        failOnWarning(/.*/)
        const browse = ArtworkFixture.prepareSparseLibrary(sources, nativeWindow, settings, 32, 0)
        browse.clearFilters()
        const component = Qt.createComponent("qrc:/qt/qml/Spool/qml/pages/LibraryGridPage.qml")
        compare(component.status, Component.Ready, component.errorString())
        const page = createTemporaryObject(component, testCase, {
                                               width: 1280,
                                               height: 800
                                           })
        verify(page)
        page.openFilterMenu()
        tryVerify(() => page.filtersOpen && page.filterList && page.filterList.activeFocus)
        choose(page, "filterIndex", page.filterEntries, "Watched state")
        compare(page.expandedFilterSection, "Watched state")

        ArtworkFixture.switchSparseLibrary("01234567:collections", "Collections")
        compare(page.filtersOpen, false)
        compare(page.expandedFilterSection, "")

        page.openFilterMenu()
        tryVerify(() => page.filtersOpen)
        page.visible = false
        compare(page.filtersOpen, false)
    }

    function test_sortMenuToolbarRingsLandscapeFitAndListPreview() {
        failOnWarning(/.*/)
        const browse = ArtworkFixture.prepareSparseLibrary(sources, nativeWindow, settings, 32, 0)
        browse.clearFilters()
        ThemeModule.Metrics.zoomPercent = 100
        ThemeModule.Metrics.viewportWidth = 412
        ThemeModule.Metrics.viewportHeight = 915
        const component = Qt.createComponent("qrc:/qt/qml/Spool/qml/pages/LibraryGridPage.qml")
        compare(component.status, Component.Ready, component.errorString())
        const page = createTemporaryObject(component, testCase, {
                                               width: 412,
                                               height: 840
                                           })
        verify(page)

        // Tall phone portrait: sort menu fits all rows including Release date without scrolling.
        page.openSortMenu()
        tryVerify(() => page.sortList && page.sortList.activeFocus && page.sortList.height > 0)
        verify(page.sortList.contentHeight <= page.sortList.height,
               "Sort menu should fit all rows on tall viewport: contentHeight=" + page.sortList.contentHeight
               + " height=" + page.sortList.height)
        page.closeMenus()

        // Short phone landscape: sort menu scrolls with visible ListScrollBar, and first grid card fits cleanly.
        ThemeModule.Metrics.viewportWidth = 915
        ThemeModule.Metrics.viewportHeight = 412
        page.width = 915
        page.height = 350
        wait(50)
        page.openSortMenu()
        tryVerify(() => page.sortList && page.sortList.activeFocus && page.sortList.height > 0)
        const sortScrollBar = findChild(page, "menuScrollBar")
        verify(sortScrollBar && sortScrollBar.visible, "Short sort menu must show ListScrollBar")
        page.closeMenus()

        const grid = findChild(page, "libraryResultsGrid")
        verify(grid)
        tryVerify(() => grid.currentItem && grid.currentItem.focusOutlineHeight > 0)
        verify(grid.currentItem.focusOutlineHeight <= grid.height, "Focused card focus ring ("
               + grid.currentItem.focusOutlineHeight + ") must fit inside grid height (" + grid.height
               + ") on phone landscape")

        // Filter, Sort, View toolbar buttons use the accent focus ring.
        ThemeModule.Metrics.viewportWidth = 1280
        ThemeModule.Metrics.viewportHeight = 800
        page.width = 1280
        page.height = 800
        wait(50)
        const buttonNames = ["libraryViewButton", "librarySortButton", "libraryFilterButton"]
        for (let i = 0; i < buttonNames.length; ++i) {
            const btn = findChild(page, buttonNames[i])
            verify(btn, "Missing toolbar button: " + buttonNames[i])
            btn.forceActiveFocus()
            verify(btn.activeFocus)
            const bg = findChild(btn, "toolbarButtonBg")
            verify(bg, "Missing toolbar button background: " + buttonNames[i])
            compare(bg.border.color, ThemeModule.Theme.accent, buttonNames[i] + " should use Theme.accent focus border")
        }

        // List view preview shows the selected item's poster URL.
        page.listMode = true
        tryVerify(() => page.paneItem && page.paneItem.movieId)
        const poster = findChild(page, "libraryListPreviewPoster")
        verify(poster && poster.imageUrl.length > 0, "List preview must bind selected item's poster URL")
        compare(poster.fallbackIcon, "movie")

        // The tick follows the item while the row stays.
        const listRow = grid.itemAtIndex(0)
        const tick = findChild(listRow, "libraryListWatchedMark")
        verify(tick && !tick.visible)
        ArtworkFixture.setSparsePlayed(listRow.item.movieId, true)
        tryVerify(() => tick.visible)
        ArtworkFixture.setSparsePlayed(listRow.item.movieId, false)
        tryVerify(() => !tick.visible)
        compare(grid.itemAtIndex(0), listRow)
    }

    function test_menusOpenBelowTheToolbar_data() {
        return [
                    {
                        "tag": "100%",
                        "zoom": 100
                    },
                    {
                        "tag": "150%",
                        "zoom": 150
                    }
                ]
    }

    function test_menusOpenBelowTheToolbar(data) {
        failOnWarning(/.*/)
        ArtworkFixture.prepareSparseLibrary(sources, nativeWindow, settings, 32, 0).clearFilters()
        ThemeModule.Metrics.zoomPercent = data.zoom
        const component = Qt.createComponent("qrc:/qt/qml/Spool/qml/pages/LibraryGridPage.qml")
        compare(component.status, Component.Ready, component.errorString())
        const page = createTemporaryObject(component, testCase, {
                                               width: 1280,
                                               height: 800
                                           })
        verify(page)
        page.libraryEntries = [
                    {
                        "label": "Films",
                        "libraryId": "01234567:films",
                        "index": 0
                    }
                ]
        page.openFilterMenu()
        page.libraryOpen = true
        page.sortOpen = true
        const button = findChild(page, "libraryFilterButton")
        for (const name of ["libraryPickerMenu", "librarySortMenu", "libraryFilterMenu"]) {
            const menu = findChild(page, name)
            tryVerify(() => menu.item && menu.height > 0)
            tryVerify(() => menu.mapToItem(page, 0, 0).y >= button.mapToItem(page, 0, button.height).y, 5000, name
            + " covers the toolbar")
        }
        page.resetOpenMenus(false)
        ThemeModule.Metrics.zoomPercent = 100
    }

    SignalSpy {
        id: reloadSpy
        signalName: "reloadRequested"
    }

    function test_loadFailedShowsErrorAndRetries() {
        failOnWarning(/.*/)
        const browse = ArtworkFixture.prepareSparseLibrary(sources, nativeWindow, settings, 32, 0)
        browse.clearFilters()
        ArtworkFixture.clearSparseItems()
        reloadSpy.target = browse
        reloadSpy.clear()

        const component = Qt.createComponent("qrc:/qt/qml/Spool/qml/pages/LibraryGridPage.qml")
        compare(component.status, Component.Ready, component.errorString())
        const page = createTemporaryObject(component, testCase, {
                                               width: 1280,
                                               height: 800
                                           })
        verify(page)
        page.forceActiveFocus()

        verify(browse.failLoad("Spool could not complete this action. Try again."))
        const errorBox = findChild(page, "libraryErrorPlaceholder")
        const retryBtn = findChild(page, "libraryRetryButton")
        const emptyText = findChild(page, "libraryEmptyText")
        verify(errorBox && retryBtn && emptyText)
        verify(errorBox.visible)
        verify(!emptyText.visible)
        compare(errorBox.title, "Couldn’t load this library")
        compare(errorBox.detail, "Spool could not complete this action. Try again.")
        compare(page.loadErrorText, errorBox.detail)
        tryVerify(() => retryBtn.activeFocus)

        // Activating Try again requests a reload.
        page.activate()
        compare(reloadSpy.count, 1)
        verify(!browse.loadFailed)
        verify(!errorBox.visible)
        compare(page.loadErrorText, "")
    }

    function test_columnsStableAcrossFocusChipsAndKeyboard() {
        failOnWarning(/.*/)
        const browse = ArtworkFixture.prepareSparseLibrary(sources, nativeWindow, settings, 32, 0)
        browse.clearFilters()
        ArtworkFixture.setSparseMediaInfo(0, true)
        ArtworkFixture.setSparseMediaInfo(1, false)
        ThemeModule.Theme.technicalMetadataMode = "Always"
        ThemeModule.Metrics.zoomPercent = 100
        ThemeModule.Metrics.viewportWidth = 915
        ThemeModule.Metrics.viewportHeight = 412

        const component = Qt.createComponent("qrc:/qt/qml/Spool/qml/pages/LibraryGridPage.qml")
        compare(component.status, Component.Ready, component.errorString())
        // Height sits right on the 5<->6 column boundary when mediaInfoBar toggles.
        const page = createTemporaryObject(component, testCase, {
                                               width: 915,
                                               height: 370
                                           })
        verify(page)
        const grid = findChild(page, "libraryResultsGrid")
        const infoBar = findChild(page, "libraryMediaInfoBar")
        const chips = findChild(page, "libraryFilterChips")
        verify(grid && infoBar && chips)

        // Focused item 0 has media info -> bar visible.
        grid.currentIndex = 0
        tryVerify(() => infoBar.visible)
        const columnsWithBar = page.columns

        // Moving focus to item 1 (no media info -> bar hidden) must not re-flow columns.
        grid.currentIndex = 1
        tryVerify(() => !infoBar.visible)
        compare(page.columns, columnsWithBar,
                "Stepping from an item with media info to one without must not change columns")

        // Moving focus back to item 0 keeps the exact same columns.
        grid.currentIndex = 0
        tryVerify(() => infoBar.visible)
        compare(page.columns, columnsWithBar)

        // Showing filter chips must not re-flow columns.
        browse.setQueryListValue("genres", "Drama", true)
        tryVerify(() => chips.visible)
        compare(page.columns, columnsWithBar, "Showing filter chips must not change columns")
        browse.clearFilters()
        tryVerify(() => !chips.visible)
        compare(page.columns, columnsWithBar, "Clearing filter chips must not change columns")

        // Opening the on-screen keyboard and shrinking the page height must not re-flow columns.
        page.inputMethodVisible = true
        page.height = 220
        wait(20)
        compare(page.columns, columnsWithBar, "Opening the on-screen keyboard must not change columns")
    }
}
