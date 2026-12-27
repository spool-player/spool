import QtQuick
import QtTest
import Spool
import "../../qml/shell" as Shell

// The order of what Back does on a page, on a phone and on a television.
TestCase {
    id: testCase
    name: "PageBack"

    QtObject {
        id: app
        property bool pending: false
        property int cancelled: 0
        function callOffPlay() {
            if (!pending)
                return false
            pending = false;
            ++cancelled
            return true
        }
    }
    QtObject {
        id: router
        property string route: "home"
        property var args: ({})
        property bool canPop: false
        property var stack: []
    }
    QtObject {
        id: nativeWindow
        property int exits: 0
        property int leaves: 0
        function exitToLauncher() {
            ++exits
        }
        function leaveApp() {
            ++leaves
        }
    }
    QtObject {
        id: routes
        property int steps: 0
        property int taken: 0
        function back() {
            if (steps === 0)
                return false
            --steps;
            ++taken
            return true
        }
    }
    Shell.PageBack {
        id: pageBack
        property int hints: 0
        property int homes: 0
        property var pops: []
        routes: routes
        signedIn: true
        exitsAtRoot: true
        onExitHinted: ++hints
        onHomeRequested: ++homes
        onPopRequested: fallback => pops.push(fallback)
    }

    function initTestCase() {
        SurfaceFixture.install("App", app)
        SurfaceFixture.install("Router", router)
        SurfaceFixture.install("NativeWindow", nativeWindow)
    }

    function init() {
        app.pending = false
        app.cancelled = 0
        router.route = "home"
        router.canPop = false
        router.stack = []
        nativeWindow.exits = nativeWindow.leaves = 0
        routes.steps = routes.taken = 0
        pageBack.exitArmedAt = 0
        pageBack.hints = pageBack.homes = 0
        pageBack.pops = []
    }

    function on(kind) {
        Platform.touchscreen = kind === "phone"
        Platform.isTV = kind === "television"
    }

    function cleanupTestCase() {
        Platform.touchscreen = false
        Platform.isTV = false
    }

    function test_backCallsOffTheFilmFirst_data() {
        return [
                    {
                        tag: "phone"
                    },
                    {
                        tag: "television"
                    }
                ]
    }

    function test_backCallsOffTheFilmFirst(data) {
        on(data.tag)
        app.pending = true
        routes.steps = 1
        router.canPop = true
        verify(pageBack.back())
        compare(app.cancelled, 1)
        compare(routes.taken + pageBack.pops.length, 0, "the page stays")
        verify(pageBack.back())
        compare(routes.taken, 1, "the next Back is the page's")
    }

    function test_aPageIsAskedOnce() {
        on("television")
        routes.steps = 1
        router.route = "settings"
        router.canPop = true
        verify(pageBack.back(true))
        compare(routes.taken, 0, "it has already said no")
        compare(pageBack.pops.length, 1)
    }

    function test_televisionLeavesOnTheSecondBackAfterThat() {
        on("television")
        app.pending = true
        verify(pageBack.back())
        compare(app.cancelled, 1)
        compare(pageBack.hints, 0, "calling a film off is not the first of the two")
        verify(pageBack.back())
        compare(pageBack.hints, 1)
        compare(nativeWindow.exits, 0)
        verify(pageBack.back())
        compare(nativeWindow.exits, 1)
    }

    function test_aGenreGoesBackToItsTitle() {
        router.route = "libraryGrid"
        router.stack = [
                    {
                        route: "itemDetails"
                    }
                ]
        verify(pageBack.back())
        compare(pageBack.pops, ["home"])
        compare(pageBack.homes, 0)
        router.stack = []
        verify(pageBack.back())
        compare(pageBack.homes, 1, "a library goes Home")
    }

    // Accounts begins anew when the last viewer is switched off.
    function test_aPageWithoutHistoryGoesHome() {
        for (const route of ["accounts", "settings"]) {
            router.route = route
            verify(pageBack.back())
        }
        compare(pageBack.homes, 2)
        compare(pageBack.hints, 0, "Home comes before leaving")
    }

    function test_phoneLeavesAtOnce() {
        on("phone")
        verify(pageBack.back())
        compare(nativeWindow.leaves, 1)
        compare(nativeWindow.exits, 0)
    }
}
