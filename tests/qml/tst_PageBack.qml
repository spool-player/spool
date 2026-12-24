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
        function cancelPendingPlayback() {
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
        property int pops: 0
        function pop() {
            ++pops
        }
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
        routes: routes
        signedIn: true
        exitsAtRoot: true
        onExitHinted: ++hints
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
        router.pops = 0
        nativeWindow.exits = nativeWindow.leaves = 0
        routes.steps = routes.taken = 0
        pageBack.exitArmedAt = 0
        pageBack.hints = 0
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
        compare(routes.taken + router.pops, 0, "the page stays")
        verify(pageBack.back())
        compare(routes.taken, 1, "the next Back is the page's")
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

    function test_phoneLeavesAtOnce() {
        on("phone")
        verify(pageBack.back())
        compare(nativeWindow.leaves, 1)
        compare(nativeWindow.exits, 0)
    }
}
