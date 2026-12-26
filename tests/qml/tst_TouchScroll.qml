import QtQuick
import QtTest
import "../../qml/primitives" as Primitives
import "../../qml/theme"

// A finger's scroll, through the real touch path. The distances are Android's
// own (OverScroller, in dp), which is what every other app on the phone does.
TestCase {
    id: testCase
    name: "TouchScroll"
    visible: true
    when: windowShown
    width: 400
    height: 1100

    property int accepted: 0
    property int rows: 400

    Primitives.MenuListView {
        id: list
        width: 400
        height: 600
        model: testCase.rows
        delegate: Rectangle {
            width: 400
            height: 50

            Primitives.TouchTapHandler {
                onActivated: testCase.accepted++
            }
        }
    }

    Flickable {
        id: page
        y: 700
        width: 400
        height: 400
        contentHeight: 300

        Primitives.TouchScroll {
            id: pageScroll
            view: page
            pullable: true
        }
        Primitives.PullToRefresh {
            id: refresher
            view: page
            onRequested: {
                testCase.refreshes++
                busy = testCase.slowLoad
            }
        }
    }

    property int refreshes: 0
    property bool slowLoad: false

    Item {
        anchors.fill: parent
        z: 1
        PointHandler {
            id: finger
        }
    }

    // Qt merges moves until the next frame. Let the view see each one,
    // especially the first few that establish where the drag starts.
    function move(touch, view, x, y, delay = 16) {
        touch.move(0, view, x, y).commit()
        // Release flushes the last move of a throw. Waiting a frame there
        // would let the finger come to rest before it lifts.
        if (!delay)
            return
        wait(delay)
        const at = view.mapToItem(null, x, y)
        for (let i = 0; i < 250 && !arrived(at); ++i) {
            view.Window.window.update()
            wait(4)
        }
    }

    function arrived(at) {
        return Math.abs(finger.point.scenePosition.x - at.x) < 0.5 && Math.abs(finger.point.scenePosition.y - at.y)
                < 0.5
    }

    function pull(distance) {
        const touch = touchEvent(page)
        touch.press(0, page, 200, 20).commit()
        for (let y = 40; y <= 20 + distance; y += 20)
            move(touch, page, 200, y)
        return touch
    }

    function test_pullingDownRefreshes() {
        let touch = pull(60)
        touch.release(0, page, 200, 80).commit()
        compare(refreshes, 0, "a short pull asks for nothing")
        tryCompare(page, "moving", false)

        touch = pull(300)
        compare(refreshes, 0, "nor does a long one until it is let go")
        tryCompare(refresher, "armed", true)
        compare(pageScroll.stretch.yScale, 1, "the pull is the indicator's")
        slowLoad = true
        touch.release(0, page, 200, 320).commit()
        compare(refreshes, 1)
        verify(refresher.refreshing)
        wait(800)
        verify(refresher.refreshing, "it turns for as long as the load takes")
        refresher.busy = false
        tryCompare(refresher, "refreshing", false)
    }

    // Allow the same 400 ms of animation for the edge to spring back,
    // even if the compositor pauses. A throw left running past the edge
    // must still be caught by the reverse drag.
    Timer {
        id: rebound
        interval: 400
    }

    function waitForRebound(view) {
        rebound.restart()
        tryVerify(() => !view.moving || !rebound.running)
        rebound.stop()
    }

    // The view stands still at its edge while a throw runs on past it, so what
    // is left of the throw shows only in the next swipe, which it swallowed.
    function test_swipeAfterAThrowPastTheTopScrolls() {
        page.contentHeight = 6000
        try {
            const down = touchEvent(page)
            down.press(0, page, 200, 10).commit()
            for (let y = 22; !page.dragging && y < 86; y += 4)
                move(down, page, 200, y)
            verify(page.dragging)
            for (let y = 86; y <= 390; y += 76)
                move(down, page, 200, y, y === 390 ? 0 : 12)
            down.release(0, page, 200, 390).commit()
            compare(refreshes, 1)
            waitForRebound(page)
            const up = touchEvent(page)
            up.press(0, page, 200, 390).commit()
            for (let y = 370; y >= 190; y -= 20)
                move(up, page, 200, y)
            tryVerify(() => page.contentY > 130, 1000, "the list followed the finger only " + page.contentY)
            up.release(0, page, 200, 190).commit()
            compare(refreshes, 1, "scrolling away is not a pull")
        } finally {
            page.cancelFlick()
            page.contentY = 0
            page.contentHeight = 300
        }
    }

    function test_throwTurnsBackAtTheEnd() {
        rows = 40
        list.positionViewAtEnd()
        const end = list.contentY
        list.contentY = end - 300
        swipe(-55)
        tryVerify(() => list.contentY === end)
        waitForRebound(list)
        const back = touchEvent(list)
        back.press(0, list, 200, 100).commit()
        for (let y = 120; y <= 300; y += 20)
            move(back, list, 200, y)
        tryVerify(() => end - list.contentY > 130, 1000, "the list followed the finger only " + (end - list.contentY))
        back.release(0, list, 200, 300).commit()
    }

    // Asking again would throw away the page that is on its way.
    function test_pullWhileLoadingAsksForNothing() {
        refresher.busy = true
        const touch = pull(300)
        compare(refresher.visible, false)
        touch.release(0, page, 200, 320).commit()
        compare(refreshes, 0)
        refresher.busy = false
        compare(refresher.refreshing, false)
        tryCompare(page, "verticalOvershoot", 0)
        tryCompare(page, "moving", false)
    }

    // A television and a desktop scroll through the same views.
    function test_scrollingCostsNothingExtraPerFrame() {
        list.contentY = 700
        compare(list.contentItem.transform[0].origin.y, 0, "at rest between the edges nothing follows the scrolling")
        compare(list.contentItem.transform.length, 1)
        Metrics.coarsePointer = false
        compare(list.contentItem.transform.length, 0, "without a finger there is nothing to stretch")
        Metrics.coarsePointer = true
        compare(list.contentItem.transform.length, 1)
    }

    function test_pullTakenBackRefreshesNothing() {
        const touch = pull(300)
        for (let y = 300; y >= 40; y -= 20) {
            wait(16)
            touch.move(0, page, 200, y).commit()
        }
        touch.release(0, page, 200, 40).commit()
        compare(refreshes, 0)
    }

    function init() {
        refreshes = 0
        slowLoad = false
        refresher.busy = false
        rows = 400
        Metrics.mobileLayout = true
        Metrics.coarsePointer = true
        list.cancelFlick()
        list.positionViewAtBeginning()
        list.contentY = 0
        accepted = 0
    }

    function cleanupTestCase() {
        Metrics.mobileLayout = false
        Metrics.coarsePointer = false
    }

    // TouchScroll binds the view's speed limit to the speed it braked
    // for. All the views share the window's reading of the lifted finger.
    function throwSpeed(view, axis) {
        verify(view.flicking, "the swipe throws the list")
        const speed = view.maximumFlickVelocity
        const lifted = Math.abs(pageScroll.finger.lifted()[axis])
        if (!isNaN(lifted))
            compare(speed, Math.max(50, Math.min(Metrics.maximumFlickVelocityPx, lifted)))
        return speed
    }

    function swipe(step, frames = 8) {
        const touch = touchEvent(list)
        let y = step < 0 ? 560 : 40
        touch.press(0, list, 200, y).commit()
        wait(16)
        for (let frame = 0; frame < frames; ++frame) {
            y += step
            move(touch, list, 200, y, frame === frames - 1 ? 0 : 16)
        }
        touch.release(0, list, 200, y).commit()
        return throwSpeed(list, "y")
    }

    function androidDistance(velocity) {
        return 778.35 * Math.pow(Math.min(8000, Math.abs(velocity)) / 2223.9, 1.7363)
    }

    function test_throwTravelsAsFarAsAndroids_data() {
        return [
                    {
                        tag: "gentle",
                        step: -14
                    },
                    {
                        tag: "ordinary",
                        step: -30
                    },
                    {
                        tag: "hard",
                        step: -55
                    },
                    {
                        tag: "short and hard",
                        step: -60,
                        frames: 4
                    }
                ]
    }

    function test_throwTravelsAsFarAsAndroids(data) {
        const speed = swipe(data.step, data.frames)
        const start = list.contentY
        const expected = androidDistance(speed)
        tryCompare(list, "moving", false, 8000)
        const travelled = list.contentY - start
        verify(Math.abs(travelled - expected) < expected * (data.frames ? 0.35 : 0.2), "thrown at " + Math.round(speed)
               + " dp/s the list ran " + Math.round(travelled) + " dp; Android's runs " + Math.round(expected))
    }

    Flickable {
        id: row
        y: 600
        width: 400
        height: 100
        contentWidth: 20000

        Primitives.TouchScroll {
            view: row
        }
    }

    function test_sidewaysThrowTravelsAsFar() {
        row.contentX = 0
        const touch = touchEvent(row)
        let x = 380
        touch.press(0, row, x, 50).commit()
        wait(16)
        for (let frame = 0; frame < 8; ++frame) {
            x -= 40
            move(touch, row, x, 50, frame === 7 ? 0 : 16)
        }
        touch.release(0, row, x, 50).commit()
        const from = row.contentX
        const expected = androidDistance(throwSpeed(row, "x"))
        tryCompare(row, "moving", false, 8000)
        verify(Math.abs(row.contentX - from - expected) < expected * 0.2, "ran " + Math.round(row.contentX - from)
               + " dp; Android's runs " + Math.round(expected))
    }

    function test_fingerThatRestsThrowsNothing() {
        const touch = touchEvent(list)
        touch.press(0, list, 200, 500).commit()
        for (let y = 480; y >= 300; y -= 20)
            move(touch, list, 200, y)
        wait(70)
        const place = list.contentY
        touch.release(0, list, 200, 300).commit()
        tryCompare(list, "moving", false)
        verify(Math.abs(list.contentY - place) < 20, "ran on by " + (list.contentY - place))
    }

    // Swiping a long list again and again covers the ground of each swipe, not
    // a runaway multiple of it.
    function test_repeatedThrowsDoNotRunAway() {
        rows = 2000
        tryCompare(list, "contentHeight", 100000)
        for (let i = 0; i < 4; ++i)
            swipe(-40)
        const start = list.contentY
        const expected = androidDistance(swipe(-40))
        tryCompare(list, "moving", false, 8000)
        const travelled = list.contentY - start - 320
        verify(travelled < expected * 1.25, "ran " + Math.round(travelled) + " dp; Android's runs " + Math.round(
                   expected))
    }

    function test_touchThatStopsAThrowOpensNothing() {
        swipe(-55)
        verify(list.moving)
        const touch = touchEvent(list)
        touch.press(0, list, 200, 300).commit()
        wait(20)
        touch.release(0, list, 200, 300).commit()
        compare(accepted, 0)
        tryCompare(list, "moving", false)
        wait(500)
        touch.press(0, list, 200, 300).commit()
        wait(20)
        touch.release(0, list, 200, 300).commit()
        compare(accepted, 1, "the next tap is an ordinary one")
    }

    // The content gives under the finger, and nothing that reads the position
    // can tell.
    function test_pullingPastAnEdgeStretchesWithoutMovingThePosition() {
        const stretch = list.contentItem.transform[0]
        verify(stretch)
        compare(stretch.yScale, 1)
        const touch = touchEvent(list)
        touch.press(0, list, 200, 100).commit()
        for (let y = 130; y <= 400; y += 30)
            move(touch, list, 200, y)
        tryVerify(() => stretch.yScale > 1.01, 1000, "stretched by " + stretch.yScale)
        verify(stretch.yScale < 1.06)
        compare(list.contentY, 0)
        touch.release(0, list, 200, 400).commit()
        tryCompare(stretch, "yScale", 1, 2000)
        compare(list.contentY, 0)
    }

    function test_listThatFitsStaysStill() {
        rows = 3
        tryCompare(list, "contentHeight", 150)
        const touch = touchEvent(list)
        touch.press(0, list, 200, 100).commit()
        for (let y = 130; y <= 400; y += 30) {
            wait(16)
            touch.move(0, list, 200, y).commit()
        }
        compare(list.contentItem.transform.length, 0, "there is nothing to stretch it with")
        verify(!list.dragging, "the drag is left to whatever holds the list")
        touch.release(0, list, 200, 400).commit()
    }

    function test_mouseAndRemoteKeepTheirOwnMotion() {
        Metrics.mobileLayout = false
        Metrics.coarsePointer = false
        compare(list.boundsBehavior, Flickable.StopAtBounds)
        compare(list.flickDeceleration, Metrics.flickDecelerationPx)
        compare(Metrics.flickDecelerationPx, Math.round(1500 * Metrics.densityRatio))
        compare(Metrics.maximumFlickVelocityPx, Math.round(2500 * Metrics.densityRatio))
    }
}
