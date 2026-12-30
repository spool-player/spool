import QtQuick
import QtTest
import Spool
import "ScreenshotUtils.js" as Sizes

TestCase {
    id: testCase
    name: "HomeSearch"
    when: windowShown
    visible: true
    width: 960
    height: 540

    function cleanup() {
        if (HomeSearchFixture.offline || HomeSearchFixture.serversUnavailable || Home.latestLibraryRows.length) {
            HomeSearchFixture.clearDownloads()
            Sizes.resetMetrics(Metrics, testCase)
        }
        HomeSearchFixture.restored = false
        HomeSearchFixture.accounts = []
        HomeSearchFixture.setLoading(false)
        HomeSearchFixture.setSettled(false)
        HomeSearchFixture.setFailedRows({})
    }

    function init() {
        failOnWarning(/.*/)
    }

    function openPage(name) {
        const component = Qt.createComponent("qrc:/qt/qml/Spool/qml/pages/" + name + "Page.qml")
        compare(component.status, Component.Ready, component.errorString())
        const page = createTemporaryObject(component, testCase, {
                                               "width": testCase.width,
                                               "height": testCase.height
                                           })
        verify(page)
        page.forceActiveFocus()
        return page
    }

    function findItem(item, predicate) {
        if (predicate(item))
            return item
        for (const child of item.children) {
            const match = findItem(child, predicate)
            if (match)
                return match
        }
        return null
    }

    function test_coldObjects_data() {
        return [
                    {
                        "tag": "home-empty",
                        "page": "Home",
                        "populated": false
                    },
                    {
                        "tag": "home-libraries",
                        "page": "Home",
                        "populated": true
                    },
                    {
                        "tag": "search-empty",
                        "page": "Search",
                        "populated": false
                    },
                    {
                        "tag": "search-suggestions",
                        "page": "Search",
                        "populated": true
                    }
                ]
    }

    function test_coldObjects(data) {
        HomeSearchFixture.prepare(data.populated)
        const page = openPage(data.page)
        if (data.page === "Home")
            tryCompare(page, "contentReady", true)
        verify(waitForPolish(page.Window.window))
        console.info("COLD_OBJECTS", data.tag, HomeSearchFixture.objectCount(page))
    }

    TestScreenshot {
        id: screenshot
    }

    Component {
        id: background
        Rectangle {
            color: Theme.bg
            transformOrigin: Item.TopLeft
            scale: Math.min(1, testCase.width / width, testCase.height / height)
        }
    }

    function test_downloads_data() {
        return [
                    {
                        tag: "phone",
                        width: 412,
                        height: 915,
                        touch: true
                    },
                    {
                        tag: "desktop",
                        width: 1280,
                        height: 800,
                        touch: false
                    },
                    {
                        tag: "tv",
                        width: 1920,
                        height: 1080,
                        touch: false
                    }
                ]
    }

    function test_downloads(data) {
        Sizes.applySize(Metrics, data, testCase)
        const host = createTemporaryObject(background, testCase, {
                                               width: data.width,
                                               height: data.height
                                           })
        HomeSearchFixture.prepare(false)
        Providers.accounts = [
                    {
                        enabled: true,
                        connectionState: "starting"
                    }
                ]
        Providers.restored = true
        Providers.offline = true
        const page = openPage("Home")
        page.parent = host
        page.width = host.width
        page.height = host.height
        page.forceActiveFocus()
        page.focusInitial()
        tryVerify(() => page.headerAction && (data.touch || page.headerAction.activeFocus))
        compare(page.headerAction.text, "Try to connect")
        verify(!page.initialLoading && !page.hasHomeContent)
        verify(findItem(page, item => item.visible && item.text === "You are offline"))
        verify(waitForPolish(page.Window.window))
        verify(findItem(page, item => item.visible && item.text === "Nothing is downloaded yet."))
        const centre = page.headerAction.mapToItem(page, page.headerAction.width / 2, page.headerAction.height / 2)
        fuzzyCompare(centre.x, page.width / 2, 2)
        verify(centre.y >= page.height / 2)
        screenshot.save(testCase, host, "empty-" + data.tag)

        HomeSearchFixture.showDownloads()
        tryVerify(() => page.hasHomeContent && page.contentReady && page.latestRows.length === 1)
        verify(waitForPolish(page.Window.window))
        tryVerify(() => findItem(page, item => item.visible && item.title === "Downloads" && item.delegatesPresented && item.currentCard(
                                                   )) !== null)

        verify(!findItem(page, item => item.visible && item.objectName === "libraryMediaRow"))
        if (!data.touch)
            tryVerify(() => page.currentMediaItem().movieId === "The Last Train" && !page.headerAction.activeFocus)
        screenshot.save(testCase, host, "offline-" + data.tag)
        if (!data.touch) {
            verify(page.routeKey(Qt.Key_Up, "press", false))
            tryVerify(() => page.headerAction.activeFocus)
        }
        if (data.touch)
            mouseClick(page.headerAction)
        else
            page.activate()
        tryCompare(Providers, "offline", false)
        if (!data.touch)
            tryVerify(() => findItem(page, item => item.objectName === "libraryMediaRow" && item.activeFocus) !== null)
        Providers.accounts = [failedAccount(false)]
        Sources.serversUnavailable = true
        HomeSearchFixture.startDownload()
        tryVerify(() => page.homeRows.sections[0].model.count === 1)
        tryVerify(() => findItem(page, item => item.visible && item.title === "Continue watching"
                                               && item.delegatesPresented) !== null)
        page.focusInitial()
        if (!data.touch)
            tryVerify(() => page.currentMediaItem().movieId === "Summer Rain" && !page.headerAction.activeFocus)
        compare(page.headerAction.text, "Try again")
        verify(waitForPolish(page.Window.window))
        screenshot.save(testCase, host, "unavailable-" + data.tag)
        if (data.touch)
            mouseClick(page.headerAction)
        else {
            Sources.serversUnavailable = false
            tryVerify(() => findItem(page, item => item.activeFocus && item.objectName === "mediaRow") !== null)
        }
        tryCompare(Sources, "serversUnavailable", false)
        verify(page.activeFocus)
    }

    function test_noLibraries() {
        HomeSearchFixture.prepare(false)
        HomeSearchFixture.restored = true
        const page = openPage("Home")
        verify(waitForPolish(page.Window.window))
        const notice = findItem(page, item => item.visible && String(item.text).includes("No libraries"))
        verify(notice)
        compare(notice.font.pixelSize, Metrics.bodySizePx)
        page.shell = shellFixture
        page.focusInitial()
        tryVerify(() => page.headerAction && page.headerAction.activeFocus)
        compare(page.headerAction.text, "Accounts")
        page.activate()
        compare(shellFixture.routes.pop()[0], "accounts")
    }

    function failedAccount(needsSignIn) {
        return {
            id: "fixture",
            enabled: true,
            providerName: "Films",
            connectionState: "failed",
            needsSignIn
        }
    }

    function test_firstRefreshKeepsRowsInPlace() {
        HomeSearchFixture.prepare(true)
        HomeSearchFixture.setLoading(true)
        Providers.restored = true
        const page = openPage("Home")
        tryCompare(page, "contentReady", true)
        verify(waitForPolish(page.Window.window))
        const row = findChild(page, "libraryMediaRow")
        verify(row)
        const top = row.mapToItem(page, 0, 0).y
        Providers.accounts = [failedAccount(false)]
        verify(waitForPolish(page.Window.window))
        compare(row.mapToItem(page, 0, 0).y, top)
        HomeSearchFixture.setFailedRows({
                                            resumeItems: ["fixture"]
                                        })
        HomeSearchFixture.setLoading(false)
        verify(waitForPolish(page.Window.window))
        compare(row.mapToItem(page, 0, 0).y, top)
        verify(page.hasRetry)
        compare(page.connectionWarning, "")
    }

    // An empty row holds its space for the first answer only: Home on screen
    // is read again now and then, and must not jump for it.
    function test_readingHomeAgainMovesNothing() {
        HomeSearchFixture.prepare(true)
        HomeSearchFixture.showDownloads()
        Providers.restored = true
        const page = openPage("Home")
        page.height = 1600
        // Every row has its delegate.
        tryCompare(page, "contentReady", true)
        HomeSearchFixture.setLoading(true)
        verify(waitForPolish(page.Window.window))
        const title = findItem(page, item => item.text === "Recently added in Downloads")
        verify(title)
        const reserved = title.mapToItem(page, 0, 0).y
        HomeSearchFixture.setLoading(false)
        HomeSearchFixture.setSettled(true)
        verify(waitForPolish(page.Window.window))
        const top = title.mapToItem(page, 0, 0).y
        verify(top < reserved, "the empty rows above it have gone")
        HomeSearchFixture.setLoading(true)
        verify(waitForPolish(page.Window.window))
        compare(title.mapToItem(page, 0, 0).y, top)
    }

    // Titles of a late server join a row that a finger has pushed on.
    function test_pushedRowStaysWhenTitlesJoinIt_data() {
        return [
                    {
                        tag: "grown",
                        ids: ["a", "x", "b", "y", "c", "z", "d", "e", "f", "g", "h", "i", "j"],
                        stays: true
                    },
                    {
                        tag: "shorter than it was pushed",
                        ids: ["b", "a", "c", "d", "e"],
                        stays: false
                    }
                ]
    }
    function test_pushedRowStaysWhenTitlesJoinIt(data) {
        HomeSearchFixture.prepare(true)
        HomeSearchFixture.showDownloads()
        HomeSearchFixture.setResume(["a", "b", "c", "d", "e", "f", "g", "h", "i", "j"])
        Providers.restored = true
        const page = openPage("Home")
        page.height = 1600
        tryCompare(page, "contentReady", true)
        const isRow = item => item.model === Home.resumeItems && item.pageStep !== undefined
        tryVerify(() => findItem(page, isRow) !== null)
        const row = findItem(page, isRow)
        const view = findChild(row, "mediaRowPointerArea").parent
        tryVerify(() => view.contentWidth > view.width + 600)
        verify(row.focusList())
        Metrics.keyboardFocusActive = false
        const pushed = data.stays ? 600 : view.contentWidth - view.width
        view.contentX = view.originX + pushed
        verify(waitForPolish(page.Window.window))
        HomeSearchFixture.setResume(data.ids)
        HomeSearchFixture.setResume(data.ids.concat("k").reverse())
        tryCompare(row, "count", data.ids.length + 1)
        wait(50)
        const offset = view.contentX - view.originX
        if (data.stays)
            fuzzyCompare(offset, pushed, 1)
        else
            verify(offset < pushed)
        if (!data.stays)
            fuzzyCompare(offset, view.contentWidth - view.width + view.rightMargin, 1, "at its new end")
        compare(row.itemAt(row.currentIndex).movieId, "a")
        Metrics.keyboardFocusActive = true
    }

    function test_retryReplacesWarningUntilSignIn() {
        HomeSearchFixture.prepare(false)
        const page = openPage("Home")
        Providers.accounts = [failedAccount(false)]
        HomeSearchFixture.setFailedRows({
                                            libraries: ["fixture"]
                                        })
        Providers.restored = true
        const retry = item => item.visible && item.text === "Could not load. Try again"
        tryVerify(() => findItem(page, retry) !== null)
        compare(page.connectionWarning, "")
        Providers.accounts = [failedAccount(true)]
        tryVerify(() => page.connectionWarning.includes("Sign in again"))
        tryVerify(() => !findItem(page, retry))
        verify(!page.hasRetry)
    }

    function test_hiddenLibrariesKeepWarning() {
        HomeSearchFixture.prepare(true)
        Providers.restored = true
        Providers.accounts = [failedAccount(false)]
        HomeSearchFixture.setFailedRows({
                                            libraries: ["fixture"]
                                        })
        const page = openPage("Home")
        verify(page.connectionWarning.includes("Films"), "cached cards take the place of the retry")
        verify(Libraries.hideLibrary("fixture:series"))
        verify(Libraries.hideLibrary("fixture:movies"))
        tryCompare(Home.libraries, "count", 0)
        tryVerify(() => findItem(page, item => item.visible && item.text === "Show hidden libraries") !== null)
        verify(page.connectionWarning.includes("Films"))
        verify(!page.hasRetry)
        verify(Libraries.showLibrary("fixture:movies"))
        verify(Libraries.showLibrary("fixture:series"))
    }

    function test_homeLibraryNavigation() {
        HomeSearchFixture.prepare(true)
        const page = openPage("Home")
        tryCompare(page, "contentReady", true)
        const row = findChild(page, "libraryMediaRow")
        verify(row)
        verify(row.beginMove(0))
        verify(row.moveTo(0, 1))
        compare(Libraries.get(1).libraryId, "fixture:movies")
        compare(row.currentIndex, 1)
        row.finishMove()

        const selectedCard = row.currentCard()
        verify(selectedCard)
        HomeSearchFixture.refreshLibraries()
        verify(waitForPolish(page.Window.window))
        compare(row.currentCard(), selectedCard)
        compare(row.currentIndex, 1)

        verify(Libraries.hideLibrary("fixture:series"))
        verify(Libraries.hideLibrary("fixture:movies"))
        tryCompare(row, "count", 0)
        tryCompare(row, "hasHeaderAction", true)
        verify(row.focusList())
        verify(Libraries.showLibrary("fixture:movies"))
        tryCompare(row, "count", 1)
        verify(Libraries.showLibrary("fixture:series"))
        tryCompare(row, "hasHeaderAction", false)
    }

    function test_loadingLeavesTheAccountsButtonFocused_data() {
        return [
                    {
                        tag: "starts",
                        populated: true
                    },
                    {
                        tag: "ends",
                        populated: false
                    }
                ]
    }
    function test_loadingLeavesTheAccountsButtonFocused(data) {
        HomeSearchFixture.prepare(data.populated)
        const page = openPage("Home")
        tryCompare(page, "initialLoading", !data.populated)
        const accounts = findItem(page, item => item.text === "Accounts")
        accounts.parent.visible = true
        if (data.populated)
            page.edgeUp()
        else
            page.focusInitial()
        tryCompare(accounts, "activeFocus", true)
        HomeSearchFixture.prepare(!data.populated)
        tryCompare(page, "initialLoading", data.populated)
        wait(0)
        verify(accounts.activeFocus)
    }

    QtObject {
        id: shellFixture
        property int promptRequests: 0
        property var routes: []
        function pushRoute(route, args) {
            routes.push([route, args && args.accountId])
        }
        function focusUpdatePrompt() {
            promptRequests += 1
            return true
        }
        function focusNavBar() {
        }
    }

    // A prompt along the bottom of Home that was left with Up is reached
    // again by going Down past the last row.
    function test_downPastTheLastRowAsksForThePrompt() {
        HomeSearchFixture.prepare(true)
        const page = openPage("Home")
        page.shell = shellFixture
        tryCompare(page, "contentReady", true)
        shellFixture.promptRequests = 0
        const stack = findItem(page, item => typeof item.focusPreferred === "function")
        verify(stack.focusPreferred("libraries"))
        tryVerify(() => stack.activeFocus)
        for (let i = 0; i < 12 && shellFixture.promptRequests === 0; ++i) {
            verify(page.routeKey(Qt.Key_Down, "press", false))
            page.routeKey(Qt.Key_Down, "release", false)
            wait(0)
        }
        verify(shellFixture.promptRequests > 0)
    }

    // The Live TV page stays built, so it cannot tell whose library was opened next.
    function test_liveTvLibraryOpensItsOwnAccount() {
        HomeSearchFixture.prepare(true)
        const page = openPage("Home")
        page.shell = shellFixture
        shellFixture.routes = []
        for (const account of ["first", "second", "first"]) {
            page.activateAt({
                                "key": "libraries"
                            }, 0, {
                                "libraryId": account + ":live",
                                "collectionType": "livetv"
                            })
            compare(LiveTv.accountId, account)
            compare(shellFixture.routes.pop(), ["liveTv", account])
        }
    }

    function test_downOnAnEmptyHomeAsksForThePrompt() {
        HomeSearchFixture.prepare(false)
        const page = openPage("Home")
        page.shell = shellFixture
        tryCompare(page, "contentReady", true)
        shellFixture.promptRequests = 0
        verify(page.routeKey(Qt.Key_Up, "press", false))
        compare(shellFixture.promptRequests, 0)
        verify(page.routeKey(Qt.Key_Down, "press", false))
        compare(shellFixture.promptRequests, 1)
    }

    function test_searchNavigationAndRetry() {
        HomeSearchFixture.prepare(true)
        const page = openPage("Search")
        const suggestions = findItem(page, item => item.title === "Suggestions")
        verify(suggestions)
        tryVerify(() => suggestions.height > 0)
        const field = findItem(page, item => item.clearable === true)
        verify(field)
        tryVerify(() => {
            const gap = suggestions.mapToItem(page, 0, 0).y - field.mapToItem(page, 0, field.height).y
            return gap >= 0 && gap <= Metrics.sectionGapPx
        }, 5000, "the suggestions follow the field")
        verify(page.routeKey(Qt.Key_Down, "press", false))
        compare(page.currentMediaItem().movieId, "suggestion")
        verify(page.back())

        Search.search("results")
        const stack = findItem(page, item => typeof item.focusPreferred === "function")
        verify(stack)
        tryVerify(() => stack.rowAt(0) !== null && stack.rowAt(0).height > 0)
        verify(page.routeKey(Qt.Key_Down, "press", false))
        compare(page.currentMediaItem().movieId, "one")
        verify(page.routeKey(Qt.Key_Right, "press", false))
        compare(page.currentMediaItem().movieId, "two")
        page.routeKey(Qt.Key_Right, "release", false)
        verify(page.routeKey(Qt.Key_Down, "press", false))
        tryVerify(() => stack.rowAt(1) && stack.rowAt(1).activeFocus)
        compare(page.currentMediaItem().movieId, "series")
        page.routeKey(Qt.Key_Down, "release", false)
        verify(page.routeKey(Qt.Key_Up, "press", false))
        tryVerify(() => stack.rowAt(0) && stack.rowAt(0).activeFocus)
        compare(page.currentMediaItem().movieId, "two")
        page.routeKey(Qt.Key_Up, "release", false)
        verify(page.back())

        ignoreWarning("async: latest task failed: fixture search failure")
        Search.search("retry")
        tryCompare(Search, "failed", true)
        const retry = findItem(page, item => item.text === "Try again" && typeof item.clicked === "function")
        verify(retry)
        verify(page.routeKey(Qt.Key_Down, "press", false))
        verify(retry.activeFocus)
        page.activate()
        tryCompare(Search, "failed", false)
        tryCompare(Search, "resultCount", 2)
        tryVerify(() => stack.rowAt(0) && stack.rowAt(0).count === 2)
        verify(page.routeKey(Qt.Key_Down, "press", false))
        verify(stack.activeFocus)

        Search.search("empty")
        tryCompare(Search, "resultCount", 0)
        tryVerify(() => findItem(page, item => item.visible && item.text
                                               === "No matches. Try fewer words or another spelling.") !== null)
        tryCompare(stack, "activeFocus", false)
        Search.clear()
        verify(page.routeKey(Qt.Key_Down, "press", false))
        compare(page.currentMediaItem().movieId, "suggestion")
    }

    function test_searchRecreatedWithResults() {
        HomeSearchFixture.prepare(false)
        Search.search("results")
        const page = openPage("Search")
        const stack = findItem(page, item => typeof item.focusPreferred === "function")
        verify(stack)
        tryVerify(() => stack.rowAt(0) && stack.rowAt(0).height > 0)
        verify(page.routeKey(Qt.Key_Down, "press", false))
        compare(page.currentMediaItem().movieId, "one")
    }
}
