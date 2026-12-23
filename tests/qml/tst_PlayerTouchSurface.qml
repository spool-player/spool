import QtQuick
import QtTest
import "../../qml/pages" as Pages

// What each touch on the picture means, through the real touch path.
TestCase {
    id: testCase
    name: "PlayerTouchSurface"
    visible: true
    when: windowShown
    width: 800
    height: 400

    QtObject {
        id: overlay
        property bool touchscreenControls: true
        property bool canSeek: true
        property bool hasPlayer: true
        property bool audioOnly: false
        property bool canMinimize: false
        property bool controlsVisible: false
        property real preview: 0
        property int previews: 0
        property int commits: 0
        property int cancels: 0
        property int skipped: 0
        property int exits: 0
        property var filled: null

        function hideControls() {
            controlsVisible = false
        }
        function showControlsFromPointer() {
            controlsVisible = true
        }
        function seekPreviewBy(delta) {
            preview += delta
            previews++
        }
        function commitSeekPreview() {
            commits++
        }
        function cancelSeekPreview() {
            cancels++
        }
        function touchSkip(delta) {
            skipped += delta
        }
        function setPictureFilled(fill) {
            filled = fill
            return true
        }
        function leavePlayback() {
            exits++
        }
    }

    QtObject {
        id: device
        property bool touchLevelsAvailable: true
        property real brightness: 0.5
        property real volume: 0.5
        function screenBrightness() {
            return brightness
        }
        function setScreenBrightness(value) {
            brightness = value
        }
        function mediaVolume() {
            return volume
        }
        function setMediaVolume(value) {
            volume = value
        }
    }

    // The glass stays where it is; the player under the finger moves with it.
    Item {
        id: glass
        anchors.fill: parent

        Item {
            anchors.fill: parent
            transform: Translate {
                y: surface.pullOffset
            }

            Pages.PlayerTouchSurface {
                id: surface
                anchors.fill: parent
                overlay: overlay
                levels: device
                blockedAt: (x, y) => y > 340
            }
        }
    }

    function init() {
        wait(700)
        overlay.canSeek = true
        overlay.canMinimize = false
        overlay.controlsVisible = false
        overlay.preview = overlay.previews = overlay.commits = overlay.cancels = overlay.skipped = overlay.exits = 0
        overlay.filled = null
        device.touchLevelsAvailable = true
        device.brightness = device.volume = 0.5
    }

    function tap(x, y) {
        const touch = touchEvent(glass)
        touch.press(0, glass, x, y).commit()
        wait(10)
        touch.release(0, glass, x, y).commit()
        wait(30)
    }

    // Qt hands moves over once a frame, so one that a slow frame held back
    // would be missing from what the gesture has seen so far.
    function arrive(x, y) {
        const at = glass.mapToItem(null, x, y)
        for (let i = 0; i < 250 && (Math.abs(surface.lastX - at.x) > 0.5 || Math.abs(surface.lastY - at.y) > 0.5); ++i)
            wait(4)
    }

    function drag(fromX, fromY, toX, toY, release) {
        const touch = touchEvent(glass)
        touch.press(0, glass, fromX, fromY).commit()
        for (let i = 1; i <= 10; ++i) {
            wait(8)
            touch.move(0, glass, fromX + (toX - fromX) * i / 10, fromY + (toY - fromY) * i / 10).commit()
            arrive(fromX + (toX - fromX) * i / 10, fromY + (toY - fromY) * i / 10)
        }
        if (release !== false)
            touch.release(0, glass, toX, toY).commit()
        return touch
    }

    function untouched() {
        compare(overlay.previews, 0)
        compare(overlay.commits, 0)
        compare(overlay.skipped, 0)
        compare(device.brightness, 0.5)
        compare(device.volume, 0.5)
        compare(overlay.exits, 0)
    }

    function test_middleTapAnswersAtOnce() {
        tap(400, 200)
        compare(overlay.controlsVisible, true)
        tap(400, 200)
        compare(overlay.controlsVisible, false)
        untouched()
    }

    function test_sideTapStillShowsTheControls() {
        tap(700, 200)
        compare(overlay.controlsVisible, false, "it may yet be a double tap")
        tryCompare(overlay, "controlsVisible", true, 500)
        untouched()
    }

    function test_doubleTapSkipsAndFurtherTapsAdd() {
        tap(700, 200)
        tap(700, 200)
        compare(overlay.skipped, 10)
        tap(710, 190)
        compare(overlay.skipped, 20)
        wait(300)
        compare(overlay.controlsVisible, false, "skipping leaves the picture clear")
        wait(500)
        tap(100, 200)
        tap(100, 200)
        compare(overlay.skipped, 10)
    }

    function test_tapsOnDifferentSidesAreNotADoubleTap() {
        tap(100, 200)
        tap(700, 200)
        compare(overlay.skipped, 0)
    }

    function test_dragAcrossSeeksOnceOnRelease() {
        const touch = drag(300, 200, 500, 205, false)
        verify(overlay.preview > 20 && overlay.preview < 50, "previewed " + overlay.preview)
        compare(overlay.commits, 0)
        touch.release(0, glass, 500, 205).commit()
        compare(overlay.commits, 1)
        compare(overlay.controlsVisible, false)
    }

    function test_dragBackToTheStartSeeksNowhere() {
        const touch = drag(300, 200, 500, 200, false)
        for (let x = 480; x >= 320; x -= 20)
            touch.move(0, glass, x, 200).commit()
        touch.move(0, glass, 340, 200).commit()
        while (Math.abs(surface.soughtSeconds) >= 1) {
            const next = surface.lastX - surface.soughtSeconds / surface.secondsPerPixel
            touch.move(0, glass, next, 200).commit()
        }
        touch.release(0, glass, surface.lastX, 200).commit()
        compare(overlay.commits, 0)
        compare(overlay.cancels, 1)
    }

    function test_wobblyTapAndDiagonalNeverSeek() {
        drag(400, 200, 408, 206)
        compare(overlay.controlsVisible, true, "a wobble is a tap")
        drag(300, 100, 430, 215)
        untouched()
    }

    function test_edgesBelongToTheSystem_data() {
        return [
                    {
                        tag: "back from the left",
                        from: [6, 200],
                        to: [260, 200]
                    },
                    {
                        tag: "back from the right",
                        from: [794, 200],
                        to: [500, 200]
                    },
                    {
                        tag: "shade from the top",
                        from: [100, 6],
                        to: [100, 260]
                    }
                ]
    }

    function test_edgesBelongToTheSystem(data) {
        drag(data.from[0], data.from[1], data.to[0], data.to[1])
        untouched()
        compare(overlay.controlsVisible, false)
    }

    function test_sidesSetBrightnessAndVolume() {
        drag(100, 250, 104, 130)
        verify(device.brightness > 0.7)
        compare(device.volume, 0.5)
        drag(700, 130, 700, 330)
        verify(device.volume < 0.3)
        drag(400, 100, 400, 300)
        compare(overlay.previews, 0)
        compare(overlay.commits, 0)
        device.touchLevelsAvailable = false
        device.brightness = 0.5
        drag(100, 250, 100, 130)
        compare(device.brightness, 0.5)
    }

    function test_pinchFillsAndFitsWithoutSeeking() {
        const touch = touchEvent(glass)
        touch.press(0, glass, 350, 200).commit()
        touch.move(0, glass, 300, 200).commit()
        touch.stationary(0).press(1, glass, 450, 200).commit()
        for (let i = 1; i <= 8; ++i) {
            touch.move(0, glass, 300 - i * 12, 200).move(1, glass, 450 + i * 12, 200).commit()
        }
        tryCompare(overlay, "filled", true)
        touch.release(0, glass, 204, 200).release(1, glass, 546, 200).commit()
        compare(overlay.commits, 0)
        compare(overlay.controlsVisible, false)
        wait(50)
        touch.press(0, glass, 250, 200).press(1, glass, 550, 200).commit()
        for (let i = 1; i <= 8; ++i)
            touch.move(0, glass, 250 + i * 10, 200).move(1, glass, 550 - i * 10, 200).commit()
        tryCompare(overlay, "filled", false)
        touch.release(0, glass, 330, 200).release(1, glass, 470, 200).commit()
        compare(overlay.commits, 0)
    }

    function test_playerStaysUnderThePullingFinger() {
        overlay.canMinimize = true
        const touch = drag(400, 60, 400, 210, false)
        verify(Math.abs(surface.pullOffset - 135) <= 15, "150 px down moved it " + surface.pullOffset)
        touch.release(0, glass, 400, 210).commit()
        compare(overlay.exits, 1)
    }

    function test_musicIsPulledDownToTheMiniPlayer() {
        overlay.canMinimize = true
        drag(100, 60, 100, 90)
        compare(overlay.exits, 0, "a short pull springs back")
        tryCompare(surface, "pullOffset", 0)
        drag(400, 60, 400, 260)
        compare(overlay.exits, 1)
        compare(device.brightness, 0.5)
    }

    function test_controlsKeepTheirTouches() {
        drag(300, 360, 600, 360)
        untouched()
        tap(400, 360)
        compare(overlay.controlsVisible, false)
    }

    function test_liveWithoutSeekingOnlyToggles() {
        overlay.canSeek = false
        drag(300, 200, 500, 200)
        tap(700, 200)
        compare(overlay.controlsVisible, true)
        untouched()
    }
}
