import QtQuick
import QtTest
import Spool

// The library page against a 20,000-title library behind a server with real
// latency: the real page, browse controller and artwork pipeline. Asserts
// only what must always hold -- a held key keeps moving, the view fills when
// it stops, typing settles -- and reports the timings as LIBRARY_PROFILE for
// comparison between builds. Timings are not gated: they measure the machine.
TestCase {
    id: testCase
    name: "LibraryScaleProfile"
    width: 1280
    height: 720
    visible: true
    when: windowShown

    readonly property int rows: 20000
    readonly property int latencyMs: 60
    property var gaps: []
    property double lastTick: 0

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

    // How late a 16 ms timer fires is how long the GUI thread was busy.
    Timer {
        id: probe
        interval: 16
        repeat: true
        onTriggered: {
            const now = Date.now()
            if (testCase.lastTick > 0)
                testCase.gaps.push(Math.max(0, now - testCase.lastTick - interval))
            testCase.lastTick = now
        }
    }

    Timer {
        id: autoRepeat
        interval: 33
        repeat: true
        property var page
        property int presses: 0
        onTriggered: {
            page.routeKey(Qt.Key_Down, "press", true);
            ++presses
        }
    }

    function findGrid(item) {
        if (typeof item.positionViewAtIndex === "function")
            return item
        for (const child of item.children || []) {
            const found = findGrid(child)
            if (found)
                return found
        }
        return null
    }
    function imageCard(item) {
        if (item.appliedSource !== undefined)
            return item
        for (const child of item.children || []) {
            const found = imageCard(child)
            if (found)
                return found
        }
        return null
    }
    function percentile(values, fraction) {
        if (values.length === 0)
            return 0
        const sorted = values.slice().sort((a, b) => a - b)
        return sorted[Math.min(sorted.length - 1, Math.floor(sorted.length * fraction))]
    }
    function startProbe() {
        gaps = []
        lastTick = 0
        probe.start()
    }
    function stopProbe() {
        probe.stop()
        return {
            "p50": percentile(gaps, 0.5),
            "p95": percentile(gaps, 0.95),
            "max": percentile(gaps, 1)
        }
    }

    function test_holdThroughLargeLibrary() {
        const browse = ArtworkFixture.prepareSparseLibrary(sources, nativeWindow, settings, rows, latencyMs)
        const component = Qt.createComponent("qrc:/qt/qml/Spool/qml/pages/LibraryGridPage.qml")
        compare(component.status, Component.Ready, component.errorString())
        const page = createTemporaryObject(component, testCase, {
                                               width: testCase.width,
                                               height: testCase.height
                                           })
        verify(page)
        const grid = findChild(page, "libraryResultsGrid")
        verify(grid)
        compare(grid.count, rows)
        tryVerify(() => grid.cacheBuffer > 0)
        grid.forceActiveFocus()
        tryVerify(() => grid.activeFocus && grid.currentItem && ArtworkFixture.sparseRowLoaded(grid.currentIndex))

        // Deliver repeats as events, even while QtTest is pumping the loop.
        // A chain of wait(33) calls otherwise stretches the gap between
        // repeats by the time spent draining work in each wait.
        startProbe()
        autoRepeat.page = page
        autoRepeat.presses = 0
        const holdStart = Date.now()
        let maxRate = 0
        try {
            verify(page.routeKey(Qt.Key_Down, "press", false))
            autoRepeat.start()
            tryVerify(() => {
                compare(grid.heldKey, Qt.Key_Down, "holding through the library never stops on its own")
                maxRate = Math.max(maxRate, grid.holdRate)
                return Date.now() - holdStart >= 4000 && grid.currentIndex > 1000
            }, 8000, "a continuous hold crosses a large part of the library")
        } finally {
            autoRepeat.stop()
            autoRepeat.page = null
            page.routeKey(Qt.Key_Down, "release", false)
        }
        const travelled = grid.currentIndex
        const hold = stopProbe()
        compare(grid.heldKey, 0)

        // Letting go: rows on screen load, then their posters paint.
        startProbe()
        const released = Date.now()
        tryVerify(() => ArtworkFixture.sparseRowLoaded(grid.currentIndex), 5000)
        const rowsMs = Date.now() - released
        tryVerify(() => {
            const card = grid.itemAtIndex(grid.currentIndex)
            const picture = card ? imageCard(card) : null
            return picture && picture.artworkReady && !picture.showingFallback
        }, 8000)
        const postersMs = Date.now() - released
        const settle = stopProbe()

        // Typing a prefix a long way from here.
        const seekStart = Date.now()
        verify(browse.seekPrefix("m"))
        tryVerify(() => !browse.seeking, 5000)
        const seekMs = Date.now() - seekStart

        // The remote's letter bar: each step ends on that letter's first title.
        verify(page.enterLetterBar())
        for (let step = 0; step < 3; ++step) {
            page.routeKey(Qt.Key_Down, "press", false)
            const letter = page.barLabel
            tryVerify(() => !browse.seeking && ArtworkFixture.sparseRowLoaded(grid.currentIndex), 5000)
            compare(browse.labelAt(grid.currentIndex), letter)
            verify(grid.currentIndex === 0 || browse.labelAt(grid.currentIndex - 1) !== letter)
            compare(page.alphabetLetters[page.barIndex].label, letter, "the bar stays on its letter")
        }
        page.leaveLetterBar()

        console.info("LIBRARY_PROFILE " + JSON.stringify({
                                                             "rows": rows,
                                                             "serverLatencyMs": latencyMs,
                                                             "travelledRows": travelled,
                                                             "keyRepeats": autoRepeat.presses,
                                                             "peakItemsPerSecond": Math.round(maxRate),
                                                             "holdStallP50Ms": hold.p50,
                                                             "holdStallP95Ms": hold.p95,
                                                             "holdStallMaxMs": hold.max,
                                                             "rowsAfterReleaseMs": rowsMs,
                                                             "postersAfterReleaseMs": postersMs,
                                                             "settleStallMaxMs": settle.max,
                                                             "seekMs": seekMs,
                                                             "blockRequests": ArtworkFixture.sparseBlockRequests(),
                                                             "artworkRequests": ArtworkFixture.requestedItems.length
                                                         }))
    }
}
