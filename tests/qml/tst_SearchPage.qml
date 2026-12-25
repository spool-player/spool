import QtQuick
import QtTest
import "../../qml/pages" as Pages
import "../../qml/theme" as ThemeModule
import "SurfaceTestUtils.js" as Utils
import "ScreenshotUtils.js" as Screenshots

TestCase {
    id: testCase
    name: "SearchPage"
    width: testScreenshotDirectory ? 1920 : 1280
    height: testScreenshotDirectory ? 1080 : 900
    visible: true
    when: windowShown
    property var page
    property var field
    QtObject {
        id: sources
        property bool multipleSources: true
        property var origins: ({})
        property var alternates: ({})
        function originOf(itemId) {
            return origins[itemId] || null
        }
        function alternatesOf(itemId) {
            return alternates[itemId] || []
        }
    }
    QtObject {
        id: appFixture
        property var openedSearch: null
        function openSearchKind(query, kind, title) {
            openedSearch = {
                "query": query,
                "kind": kind,
                "title": title
            }
        }
    }
    QtObject {
        id: shellFixture
        property string route: ""
        property var routeArgs: null
        function pushRoute(value, args) {
            route = value
            routeArgs = args || null
        }
        signal navFocused
        function focusNavBar() {
            navFocused()
        }
    }
    Component {
        id: pageComponent
        Pages.SearchPage {
            width: testCase.width
            height: testCase.height
            shell: shellFixture
            Rectangle {
                anchors.fill: parent
                z: -1
                color: ThemeModule.Theme.bg
            }
        }
    }
    SignalSpy {
        id: requestSpy
        target: SurfaceFixture
        signalName: "searchRequested"
    }
    SignalSpy {
        id: navSpy
        target: shellFixture
        signalName: "navFocused"
    }

    function initTestCase() {
        SurfaceFixture.install("Sources", sources)
        SurfaceFixture.install("App", appFixture)
    }
    function init() {
        appFixture.openedSearch = null
        shellFixture.route = ""
        shellFixture.routeArgs = null
        ThemeModule.Metrics.keyboardFocusActive = true
        ThemeModule.Theme.reducedMotion = true
        ThemeModule.Theme.textEntryFollowsFocus = true
        SurfaceFixture.resetSearch()
        requestSpy.clear()
        navSpy.clear()
        page = createTemporaryObject(pageComponent, testCase)
        verify(page)
        field = Utils.find(page, item => item.placeholderText === "Search everything" && item.focusField !== undefined)
        verify(field)
        tryVerify(() => field.editing)
    }
    function cleanup() {
        SurfaceFixture.resetSearch()
    }
    function typeQuery(value) {
        for (let i = 0; i < value.length; ++i)
            keyClick(value[i])
        compare(field.text, value)
        compare(Search.query, value)
    }
    function start(query) {
        Search.setQuery(query)
        Search.submit()
        tryCompare(requestSpy, "count", 1)
        verify(Search.busy)
    }

    function test_initialAndSingleCharacterHint() {
        verify(Utils.text(page, "Start typing"))
        typeQuery("a")
        compare(requestSpy.count, 0)
        verify(!Search.busy)
        compare(Search.resultCount, 0)
        verify(Utils.text(page, "Type at least 2 characters, or press Enter"))
        keyClick("b")
        verify(!Utils.text(page, "Type at least 2 characters, or press Enter"))
    }

    function test_clearButton_data() {
        return [
                    {
                        tag: "keyboard",
                        entersField: true
                    },
                    {
                        tag: "remote",
                        entersField: false
                    }
                ]
    }
    function test_clearButton(data) {
        const button = findChild(field, "fieldTrailingButton")
        verify(!button.visible)
        typeQuery("ab")
        verify(button.visible)
        ThemeModule.Theme.textEntryFollowsFocus = data.entersField
        if (!data.entersField)
            field.focusRow()
        keyClick(Qt.Key_Right)
        tryCompare(button, "activeFocus", true)
        keyClick(Qt.Key_Left)
        tryVerify(() => data.entersField ? field.editing : field.activeFocus)
        keyClick(Qt.Key_Right)
        tryCompare(button, "activeFocus", true)
        keyClick(Qt.Key_Return)
        compare(field.text, "")
        compare(Search.query, "")
        verify(!button.visible)
        compare(field.editing, data.entersField)
        verify(field.activeFocus || field.editing)
    }

    function test_oneCharacterEnter() {
        typeQuery("9")
        keyClick(Qt.Key_Return)
        tryCompare(requestSpy, "count", 1)
        verify(SurfaceFixture.finishSearch("9"))
        tryVerify(() => Utils.text(page, "9 Movie") !== null)
    }

    function test_typingDebouncesToOneLatestRequest() {
        typeQuery("matrix")
        // Key delivery is synchronous; the real controller owns the timer.
        compare(requestSpy.count, 0)
        tryCompare(requestSpy, "count", 1)
        compare(requestSpy.signalArguments[0][0], "matrix")
        verify(Search.busy)
        verify(Utils.find(page, item => item.running === true && item.visible))
        verify(!Utils.text(page, "No Results"))
        verify(SurfaceFixture.finishSearch("matrix", "empty"))
        tryVerify(() => !Search.busy)
        tryVerify(() => Utils.text(page, "No Results") !== null)
    }

    function test_enterSubmitsBeforeDebounce() {
        typeQuery("film")
        compare(requestSpy.count, 0)
        keyClick(Qt.Key_Return)
        tryCompare(requestSpy, "count", 1)
        compare(requestSpy.signalArguments[0][0], "film")
        verify(SurfaceFixture.finishSearch("film"))
        tryCompare(Search, "resultCount", 4)
        tryVerify(() => !Search.busy)
        compare(requestSpy.count, 1)
        verify(!Utils.text(page, "No Results"))
        tryVerify(() => Utils.text(page, "film Movie") !== null)
        verify(Utils.text(page, "Movies"))
        compare(Search.movieResults.get(0).title, "film Movie")
        compare(Search.seriesResults.get(0).title, "film Series")
        compare(Search.episodeResults.get(0).title, "film Episode")
        compare(Search.musicResults.get(0).title, "film Audio")
    }

    function test_partialFailureRemote() {
        start("partial")
        verify(SurfaceFixture.finishSearch("partial"))
        tryVerify(() => Utils.text(page, "No answer from Living Room. Showing results from your other sources.")
                        !== null)
        tryVerify(() => Utils.text(page, "partial Movie") !== null)
        verify(page.routeKey(Qt.Key_Down, "press", false))
        verify(page.retryButton.activeFocus)
        compare(page.retryButton.Accessible.description,
                "No answer from Living Room. Showing results from your other sources.")
        verify(page.routeKey(Qt.Key_Down, "press", false))
        tryVerify(() => page.results.activeFocus)
        verify(page.routeKey(Qt.Key_Up, "press", false))
        tryVerify(() => page.retryButton.activeFocus)
        page.activate()
        tryCompare(requestSpy, "count", 2)
        verify(SurfaceFixture.finishSearch("partial"))
    }

    function test_stoppedAccountAction() {
        SurfaceFixture.useSearchHub("stopped")
        Search.search("Film")
        tryVerify(() => page.showSearchFailure)
        verify(Utils.text(page, "Accounts"))
        verify(!Utils.text(page, "Try again"))
        verify(page.routeKey(Qt.Key_Down, "press", false))
        verify(page.accountsButton.activeFocus)
    }

    function test_signInAction() {
        ThemeModule.Theme.textEntryFollowsFocus = false
        start("expired")
        verify(SurfaceFixture.finishSearch("expired"))
        tryVerify(() => Utils.text(page, "Sign in again to Living Room. Showing results from your other sources.")
                        !== null)
        verify(page.routeKey(Qt.Key_Down, "press", false))
        verify(page.routeKey(Qt.Key_Right, "press", false))
        verify(page.accountsButton.activeFocus)
        page.activate()
        compare(shellFixture.route, "accounts")
        page.visible = false
        page.visible = true
        page.forceActiveFocus()
        tryVerify(() => field.activeFocus && !field.editing)
        verify(page.routeKey(Qt.Key_Down, "press", false))
        verify(page.accountsButton.activeFocus)
        verify(!Utils.text(page, "Try again"))
    }

    function test_cutNotice() {
        SurfaceFixture.useSearchHub("clipped")
        Search.search("Pilot")
        tryVerify(() => !Search.busy)
        const badge = page.rowBadge("episodes", Search.episodeResults)
        verify(badge)
        compare(badge.iconUrl, "")
        compare(badge.text, "Showing the first 80")
        SurfaceFixture.useSearchHub("limit")
        Search.search("Pilot")
        tryVerify(() => !Search.busy)
        tryVerify(() => Utils.text(page, "Some films, series or people from Study may be missing.") !== null)
    }

    function test_seeAllNavigation_data() {
        return [
                    {
                        tag: "keyboard",
                        entersField: true
                    },
                    {
                        tag: "remote",
                        entersField: false
                    }
                ]
    }
    function test_seeAllNavigation(data) {
        ThemeModule.Theme.textEntryFollowsFocus = data.entersField
        SurfaceFixture.useSearchHub("seeAll")
        Search.search("Pilot")
        tryVerify(() => !Search.busy && Search.movieResults.count === 3 && Search.episodeResults.count === 80)
        verify(Utils.text(page, "Some episodes from Study may be missing."))
        verify(!Utils.text(page, "Some films, series or people from Study may be missing."))
        if (!data.entersField)
            field.focusRow()
        verify(page.routeKey(Qt.Key_Down, "press", false))
        tryVerify(() => page.results && page.results.activeFocus)
        // First row is Movies (3 items, no See all card).
        const moviesRow = page.results.currentRow()
        verify(moviesRow && !moviesRow.hasTrailingAction)
        verify(page.routeKey(Qt.Key_Down, "press", false))
        tryVerify(() => page.results.currentRow() && page.results.currentRow().title === "Episodes")
        const episodesRow = page.results.currentRow()
        verify(episodesRow.hasTrailingAction)
        verify(episodesRow.positionIndexAtStart(78))
        tryVerify(() => episodesRow.selectionVisiblyUsable(page.results))
        verify(page.routeKey(Qt.Key_Right, "press", false))
        compare(episodesRow.currentIndex, 79)
        verify(!episodesRow.trailingFocused)
        verify(page.routeKey(Qt.Key_Right, "press", false))
        compare(episodesRow.currentIndex, 80)
        verify(episodesRow.trailingFocused)
        tryVerify(() => episodesRow.currentCard() && episodesRow.currentCard().objectName === "mediaRowSeeAllCard")
        // Left returns from "See all" back to the final episode card.
        verify(page.routeKey(Qt.Key_Left, "press", false))
        compare(episodesRow.currentIndex, 79)
        verify(!episodesRow.trailingFocused)
        verify(page.routeKey(Qt.Key_Right, "press", false))
        verify(episodesRow.trailingFocused)
        page.activate()
        verify(appFixture.openedSearch !== null)
        compare(appFixture.openedSearch.query, "Pilot")
        compare(appFixture.openedSearch.kind, "episodes")
        compare(shellFixture.route, "libraryGrid")
        compare(shellFixture.routeArgs.returnRoute, "search")
    }

    function test_pictures() {
        if (!testScreenshotDirectory)
            return
        for (const size of [Screenshots.sizes[0], Screenshots.sizes[1], Screenshots.sizes[2]]) {
            Screenshots.applySize(ThemeModule.Metrics, size, testCase)
            page.width = size.width
            page.height = size.height
            for (const state of ["broken", "partial", "limit", "seeAll"]) {
                SurfaceFixture.useSearchHub(state)
                Search.search(state === "limit" || state === "seeAll" ? "Pilot" : "Film")
                tryVerify(() => !Search.busy)
                if (state === "seeAll") {
                    tryVerify(() => page.results && Search.episodeResults.count === 80)
                    page.results.focusPreferred("episodes")
                    tryVerify(() => page.results.currentRow() && page.results.currentRow().title === "Episodes")
                    const row = page.results.currentRow()
                    row.currentIndex = 80
                    row.syncViewCurrentIndex()
                }
                wait(120)
                Screenshots.save(testCase, page, state + "-" + size.name)
            }
        }
        Screenshots.resetMetrics(ThemeModule.Metrics, testCase)
    }

    function test_failureRetryAndBackToInput() {
        start("broken")
        verify(SurfaceFixture.finishSearch("broken", "error"))
        tryVerify(() => page.showSearchFailure)
        verify(Utils.text(page, "Couldn't search"))
        verify(!Utils.text(page, "No Results"))
        verify(page.routeKey(Qt.Key_Down, "press", false))
        const retry = Utils.find(page, item => item.text === "Try again" && item.clicked !== undefined)
        verify(retry && retry.activeFocus)
        verify(page.back())
        verify(field.editing)
        verify(!page.back())
        page.routeKey(Qt.Key_Down, "press", false)
        page.activate()
        tryCompare(requestSpy, "count", 2)
        verify(field.editing)
        verify(!page.showSearchFailure)
        verify(SurfaceFixture.finishSearch("broken", "empty"))
        tryVerify(() => !Search.busy)
        tryVerify(() => Utils.text(page, "No Results") !== null)
    }

    function test_resultFocusAndBackNavigation() {
        start("focus")
        verify(SurfaceFixture.finishSearch("focus"))
        tryCompare(Search, "resultCount", 4)
        // Wait for the rendered row before dispatching one navigation event.
        tryVerify(() => Utils.text(page, "focus Movie") !== null)
        verify(page.routeKey(Qt.Key_Down, "press", false))
        tryVerify(() => !field.editing)
        compare(page.currentMediaItem().movieId, "focusMovie")
        verify(page.back())
        verify(field.editing)
        verify(!page.back())
        // TV text entry has a non-editing row stop; Up leaves for the rail.
        ThemeModule.Theme.textEntryFollowsFocus = false
        field.focusRow()
        verify(field.activeFocus && !field.editing)
        verify(page.routeKey(Qt.Key_Up, "press", false))
        compare(navSpy.count, 1)
    }

    // An on-screen keyboard holds the word it is building outside the field's
    // text until the word is finished; what the viewer sees is what is
    // searched, and the page never writes its own edit back over the field.
    function test_keyboardWordIsSearchedWhileComposed() {
        verify(SurfaceFixture.compose("mat"))
        compare(field.text, "")
        compare(Search.query, "mat")
        verify(SurfaceFixture.compose("matrix"))
        tryCompare(requestSpy, "count", 1)
        compare(requestSpy.signalArguments[0][0], "matrix")
        verify(SurfaceFixture.compose("", "matrix "))
        compare(field.text, "matrix ")
        verify(SurfaceFixture.compose("re"))
        compare(field.displayText, "matrix re")
        compare(Search.query, "matrix re")
    }

    function test_reopenedWordIsNotWrittenOver() {
        keyClick("x")
        keyClick(Qt.Key_Space)
        compare(field.text, "x ")
        // The keyboard takes the finished word back to edit it, as Android's
        // input context does: "x" is replaced by the unfinished "xy", which Qt
        // places at the cursor. The field's text is now only the space, and
        // the page must not write its trimmed query over the word.
        verify(SurfaceFixture.compose("xy", "", -2, 1))
        compare(field.text, " ")
        compare(field.displayText, " xy")
        compare(Search.query, "xy")
    }

    function test_staleResponseDoesNotReplaceNewQuery() {
        start("old")
        Search.setQuery("new")
        verify(SurfaceFixture.finishSearch("old"))
        // Explicit submission cancels the debounce and makes the new request
        // observable without assuming a response-time or frame-time budget.
        Search.submit()
        tryCompare(requestSpy, "count", 2)
        compare(page.queryReady, true)
        compare(field.text, "new")
        compare(Search.resultCount, 0)
        verify(SurfaceFixture.finishSearch("new"))
        tryCompare(Search, "resultCount", 4)
        compare(Search.movieResults.get(0).movieId, "newMovie")
        verify(!page.showSearchFailure)
    }

    function test_mergedTitleHasNoSourceBadge() {
        sources.multipleSources = true
        sources.origins = {
            "a:1": {
                "serverName": "Den",
                "iconUrl": ""
            },
            "a:2": {
                "serverName": "Den",
                "iconUrl": ""
            }
        }
        sources.alternates = {
            "a:2": ["a:2", "b:2"]
        }
        compare(page.sourceBadge({
                                     "movieId": "a:1"
                                 }).text, "Den")
        compare(page.sourceBadge({
                                     "movieId": "a:2"
                                 }), null)
        sources.multipleSources = false
        compare(page.sourceBadge({
                                     "movieId": "a:1"
                                 }), null)
        sources.multipleSources = true
        sources.origins = {}
        sources.alternates = {}
    }

    function test_resultCardsShowSourceBadgeWhenMultipleSources() {
        sources.multipleSources = true
        sources.origins = {
            "badgeMovie": {
                "serverName": "Den",
                "iconUrl": ""
            },
            "badgeSeries": {
                "serverName": "Attic",
                "iconUrl": ""
            }
        }
        sources.alternates = {
            "badgeSeries": ["badgeSeries", "other:series"]
        }
        try {
            start("badge")
            verify(SurfaceFixture.finishSearch("badge"))
            tryCompare(Search, "resultCount", 4)
            tryVerify(() => Utils.text(page, "badge Movie") !== null)
            tryVerify(() => Utils.text(page, "badge Series") !== null)

            const movieCard = Utils.find(page, item => item.item && item.item.movieId === "badgeMovie" && item.badgeText
                                                       !== undefined)
            const seriesCard = Utils.find(page, item => item.item && item.item.movieId === "badgeSeries"
                                                        && item.badgeText !== undefined)
            verify(movieCard !== null, "movie result card exists")
            verify(seriesCard !== null, "series result card exists")
            compare(movieCard.badgeText, "Den")
            const movieBadge = Utils.find(movieCard, item => item.objectName === "mediaCardSourceBadge")
            verify(movieBadge !== null && movieBadge.visible, "unmerged search card renders source badge")
            compare(movieBadge.text, "Den")

            compare(seriesCard.badgeText, "")
            const seriesBadge = Utils.find(seriesCard, item => item.objectName === "mediaCardSourceBadge")
            verify(!seriesBadge || !seriesBadge.visible, "merged search card hides source badge")

            sources.multipleSources = false
            tryCompare(movieCard, "badgeText", "")
        } finally {
            sources.multipleSources = true
            sources.origins = {}
            sources.alternates = {}
        }
    }

    function test_sameServerAccountsDisambiguateByUserName() {
        sources.multipleSources = true
        sources.origins = {
            "dupMovie": {
                "serverName": "Den",
                "userName": "Alice",
                "duplicateServer": true,
                "iconUrl": ""
            },
            "dupSeries": {
                "serverName": "Den",
                "userName": "Bob",
                "duplicateServer": true,
                "iconUrl": ""
            }
        }
        try {
            start("dup")
            verify(SurfaceFixture.finishSearch("dup"))
            tryCompare(Search, "resultCount", 4)
            tryVerify(() => Utils.text(page, "dup Movie") !== null)
            tryVerify(() => Utils.text(page, "dup Series") !== null)

            const aliceCard = Utils.find(page, item => item.item && item.item.movieId === "dupMovie" && item.badgeText
                                                       !== undefined)
            const bobCard = Utils.find(page, item => item.item && item.item.movieId === "dupSeries" && item.badgeText
                                                     !== undefined)
            verify(aliceCard !== null && bobCard !== null)
            compare(aliceCard.badgeText, "Den (Alice)")
            compare(bobCard.badgeText, "Den (Bob)")
        } finally {
            sources.multipleSources = true
            sources.origins = {}
            sources.alternates = {}
        }
    }
}
