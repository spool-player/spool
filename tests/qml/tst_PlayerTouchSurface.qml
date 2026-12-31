import QtQuick
import QtTest
import "../../qml/pages" as Pages
import "../../qml/theme" as ThemeModule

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
        property bool modalOpen: false
        property bool dialogOpen: false
        // How much film there is to skip into.
        property int left: 1000
        property real preview: 0
        property int previews: 0
        property int commits: 0
        property int cancels: 0
        property int skipped: 0
        property int exits: 0
        property var filled: null
        property bool appVolumeAvailable: true
        readonly property var player: speaker

        function hideControls() {
            controlsVisible = false
        }
        function showControlsFromPointer() {
            controlsVisible = true
        }
        function dragSeekTo(offset) {
            preview = offset
            previews++
        }
        function commitSeekPreview() {
            commits++
        }
        function cancelSeekPreview() {
            cancels++
        }
        property int runTotal: 0
        function touchSkip(delta, total) {
            skipped += delta
            runTotal = total
            return Math.min(left, Math.abs(total))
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
        // What the phone's own slider says until the app asks for something else.
        readonly property real systemBrightness: 0.5
        property real ownScreenBrightness: -1
        readonly property real brightness: screenBrightness()
        function screenBrightness() {
            return ownScreenBrightness < 0 ? systemBrightness : ownScreenBrightness
        }
        function setScreenBrightness(value) {
            ownScreenBrightness = value
        }
    }

    // The app's own volume: the phone's is not a film's to change.
    QtObject {
        id: speaker
        property int volume: 50
        property bool muted: false
        // One signal for both, as the player has.
        onMutedChanged: volumeChanged()
        signal titleReplaced
        signal seekRequested
        signal volumeRequested
        function setLevelsForNow(level, silent) {
            muted = silent
            volume = level
        }
        function setVolume(value) {
            volumeRequested()
            volume = value
        }
        function setMuted(value) {
            volumeRequested()
            muted = value
        }
    }

    // The glass stays where it is; the player under the finger moves with it.
    Item {
        id: glass
        width: parent.width
        height: parent.height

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
        overlay.canMinimize = overlay.audioOnly = false
        overlay.modalOpen = overlay.dialogOpen = false
        overlay.left = 1000
        overlay.controlsVisible = false
        overlay.preview = overlay.previews = overlay.commits = overlay.cancels = overlay.skipped = overlay.exits = 0
        overlay.filled = null
        device.touchLevelsAvailable = true
        device.ownScreenBrightness = -1
        speaker.volume = 50
        speaker.muted = false
        surface.visible = true
        glass.width = testCase.width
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
        compare(device.ownScreenBrightness, -1)
        compare(speaker.volume, 50)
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
        compare(overlay.runTotal, 20)
        wait(300)
        compare(overlay.controlsVisible, false, "skipping leaves the picture clear")
        wait(500)
        tap(100, 200)
        tap(100, 200)
        compare(overlay.skipped, 10)
    }

    function test_secondTapCountsFromWhenItLands() {
        tap(700, 200)
        wait(120)
        const touch = touchEvent(glass)
        touch.press(0, glass, 700, 200).commit()
        wait(200)
        compare(overlay.controlsVisible, false, "the first tap waits for the second to lift")
        touch.release(0, glass, 700, 200).commit()
        compare(overlay.skipped, 10)
        wait(300)
        compare(overlay.controlsVisible, false)
    }

    function test_pinchForgetsTheTapBeforeIt() {
        tap(700, 200)
        const touch = touchEvent(glass)
        touch.press(0, glass, 350, 200).press(1, glass, 450, 200).commit()
        wait(20)
        touch.release(0, glass, 350, 200).release(1, glass, 450, 200).commit()
        wait(350)
        compare(overlay.controlsVisible, false)
        untouched()
    }

    function test_tapsOnDifferentSidesAreNotADoubleTap() {
        tap(100, 200)
        tap(700, 200)
        compare(overlay.skipped, 0)
    }

    function test_dragAcrossSeeksOnceOnRelease() {
        const touch = drag(300, 200, 500, 205, false)
        // 200 px, less the stretch that made it a drag, at 0.25 s each.
        compare(overlay.preview, (200 - surface.slop * 2) * surface.secondsPerPixel)
        compare(overlay.commits, 0)
        touch.release(0, glass, 500, 205).commit()
        compare(overlay.commits, 1)
        compare(overlay.controlsVisible, false)
    }

    function test_dragBackToTheStartSeeksNowhere_data() {
        return [
                    {
                        tag: "forward and back",
                        out: 500
                    },
                    {
                        tag: "backward and forth",
                        out: 100
                    }
                ]
    }

    function test_dragBackToTheStartSeeksNowhere(data) {
        const touch = drag(300, 200, data.out, 200, false)
        verify(Math.abs(overlay.preview) > 20)
        for (let i = 1; i <= 10; ++i) {
            const x = data.out + (300 - data.out) * i / 10
            touch.move(0, glass, x, 200).commit()
            arrive(x, 200)
        }
        compare(overlay.preview, 0, "back under the place it went down")
        touch.release(0, glass, 300, 200).commit()
        compare(overlay.commits, 0)
        compare(overlay.cancels, 1)
    }

    // The system need not send a move for where the finger lifts.
    function test_liftingWhereItBeganSeeksNowhere() {
        const touch = drag(300, 200, 500, 200, false)
        verify(overlay.preview > 20)
        touch.release(0, glass, 300, 200).commit()
        compare(overlay.commits, 0)
        compare(overlay.cancels, 1)
    }

    function test_liftingFurtherOnSeeksToThere() {
        const touch = drag(300, 200, 440, 200, false)
        touch.release(0, glass, 500, 200).commit()
        compare(overlay.preview, (200 - surface.slop * 2) * surface.secondsPerPixel)
        compare(overlay.commits, 1)
    }

    function test_newerThingsEndTheDrag_data() {
        const what = [
                  {
                      name: "a panel of the player",
                      act: () => overlay.modalOpen = true
                  },
                  {
                      name: "a dialog over the player",
                      act: () => overlay.dialogOpen = true
                  },
                  {
                      name: "another title",
                      act: () => speaker.titleReplaced()
                  },
                  {
                      name: "a remote",
                      act: gesture => {
                          if (gesture === "volume")
                              speaker.setVolume(80)
                          else
                              speaker.seekRequested()
                      }
                  },
                  {
                      name: "a remote's mute",
                      only: "volume",
                      act: () => speaker.setMuted(true)
                  },
                  {
                      name: "a remote that wants what it is now",
                      only: "volume",
                      act: () => speaker.setVolume(speaker.volume)
                  },
                  {
                      name: "the player's own core",
                      only: "volume",
                      act: () => speaker.volume = 80
                  }
              ]
        const rows = []
        for (const gesture of ["seek", "volume"])
            for (const entry of what)
                if (!entry.only || entry.only === gesture)
                    rows.push({
                                  tag: gesture + ", " + entry.name,
                                  gesture: gesture,
                                  act: entry.act
                              })
        return rows
    }

    // Nothing is put back, and what the finger does afterwards means nothing.
    function test_newerThingsEndTheDrag(data) {
        const seek = data.gesture === "seek"
        const from = seek ? [300, 200] : [700, 250]
        const to = seek ? [450, 200] : [700, 200]
        const touch = drag(from[0], from[1], to[0], to[1], false)
        compare(surface.gesture, data.gesture)
        data.act(data.gesture)
        const volume = speaker.volume
        const muted = speaker.muted
        const previews = overlay.previews
        verify(seek || volume !== 50)
        for (let i = 1; i <= 5; ++i) {
            touch.move(0, glass, to[0] + (seek ? i * 20 : 0), to[1] - (seek ? 0 : i * 20)).commit()
            wait(10)
        }
        touch.release(0, glass, to[0] + (seek ? 100 : 0), to[1] - (seek ? 0 : 100)).commit()
        compare(overlay.commits, 0)
        compare(overlay.previews, previews)
        compare(overlay.cancels, seek ? 1 : 0)
        compare(speaker.volume, volume)
        compare(speaker.muted, muted)
        compare(overlay.controlsVisible, false, "nor is it a tap")
    }

    // The first of two taps was meant for the film before.
    function test_aNewTitleForgetsTheTapBefore() {
        tap(700, 200)
        speaker.titleReplaced()
        tap(700, 200)
        compare(overlay.skipped, 0, "one tap on the new film")
        tryCompare(overlay, "controlsVisible", true)
        overlay.controlsVisible = false
        tap(700, 200)
        tap(700, 200)
        compare(overlay.skipped, 10)
        speaker.titleReplaced()
        tap(700, 200)
        compare(overlay.skipped, 10, "nor does it go on with the skips")
    }

    function test_aQuickFingerCountsFromItsFirstMove_data() {
        return [
                    {
                        tag: "brightness",
                        x: 100,
                        level: () => Math.round(device.brightness * 100)
                    },
                    {
                        tag: "volume",
                        x: 700,
                        level: () => speaker.volume
                    }
                ]
    }

    // One move each way: down makes it quieter at once, and back where the
    // finger went down it is as loud as it was, never louder.
    function test_aQuickFingerCountsFromItsFirstMove(data) {
        const range = surface.height * 0.7
        const touch = testCase.touchEvent(glass)
        touch.press(0, glass, data.x, 150).commit()
        touch.move(0, glass, data.x, 290).commit()
        arrive(data.x, 290)
        compare(data.level(), Math.round(50 - (140 - surface.slop) / range * 100))
        touch.move(0, glass, data.x, 150).commit()
        arrive(data.x, 150)
        compare(data.level(), 50)
        touch.move(0, glass, data.x, 80).commit()
        arrive(data.x, 80)
        compare(data.level(), Math.round(50 + (70 - surface.slop) / range * 100), "above it, louder")
        touch.release(0, glass, data.x, 150).commit()
        compare(data.level(), 50)
    }

    function test_aLevelKeepsTheWholeWay_data() {
        const rows = []
        for (const what of ["brightness", "volume"])
            for (const from of [20, 95])
                rows.push({
                              tag: what + " at " + from,
                              x: what === "volume" ? 700 : 100,
                              from: from,
                              level: () => what === "volume" ? speaker.volume : Math.round(device.brightness * 100)
                          })
        return rows
    }

    // Past either end the finger still travels: it has to come all the way
    // back before the level moves again, and ends where it began.
    function test_aLevelKeepsTheWholeWay(data) {
        speaker.volume = data.from
        device.ownScreenBrightness = data.from / 100
        const range = surface.height * 0.7
        const low = data.from < 50
        const start = low ? 150 : 250
        const far = low ? 330 : 70
        const touch = testCase.touchEvent(glass)
        touch.press(0, glass, data.x, start).commit()
        touch.move(0, glass, data.x, far).commit()
        arrive(data.x, far)
        compare(data.level(), low ? 0 : 100)
        const partly = start + (low ? 1 : -1) * (surface.slop + range * 0.02)
        touch.move(0, glass, data.x, partly).commit()
        arrive(data.x, partly)
        compare(data.level(), data.from + (low ? -2 : 2))
        touch.move(0, glass, data.x, start).commit()
        arrive(data.x, start)
        compare(data.level(), data.from)
        touch.release(0, glass, data.x, start).commit()
        compare(data.level(), data.from)
    }

    function test_aQuickSeekCountsFromItsFirstMove() {
        const touch = testCase.touchEvent(glass)
        touch.press(0, glass, 300, 200).commit()
        touch.move(0, glass, 500, 200).commit()
        arrive(500, 200)
        touch.release(0, glass, 500, 200).commit()
        compare(overlay.preview, (200 - surface.slop * 2) * surface.secondsPerPixel)
        compare(overlay.commits, 1)
    }

    function test_shortFilmSaysHowFarItWent() {
        overlay.left = 5
        const label = findChild(surface, "playerTouchFeedback")
        tap(700, 200)
        tap(700, 200)
        compare(label.label, "5 seconds")
        tap(700, 200)
        compare(label.label, "5 seconds", "there is no more to skip")
    }

    // A quick finger is reported a little further on than it is, and then put
    // right. At the end of the scale that must not take anything back.
    function test_fullStaysFullWhenTheFingerSettles() {
        const touch = drag(700, 330, 700, 40, false)
        tryCompare(speaker, "volume", 100)
        touch.move(0, glass, 700, 45).commit()
        wait(20)
        touch.release(0, glass, 700, 48).commit()
        compare(speaker.volume, 100)
        const back = drag(700, 100, 700, 330, false)
        tryVerify(() => speaker.volume < 50, 1000, "coming back down still lowers it")
        back.release(0, glass, 700, 330).commit()
    }

    function test_volumeSaysWhoseItIs() {
        const label = findChild(surface, "playerTouchFeedback")
        const hint = findChild(surface, "playerTouchHint")
        const touch = drag(700, 250, 700, 220, false)
        compare(label.label, "Player volume")
        compare(hint.visible, false)
        touch.move(0, glass, 700, 40).commit()
        tryCompare(speaker, "volume", 100)
        compare(hint.visible, true, "the phone's own keys go louder")
        verify(hint.font.pixelSize < ThemeModule.Metrics.bodySizePx, "smaller than what it is a hint to")
        verify(label.width <= 344, "it fits a folded phone")
        touch.release(0, glass, 700, 40).commit()
        compare(speaker.volume, 100)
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
        compare(speaker.volume, 50)
        drag(700, 130, 700, 330)
        verify(speaker.volume < 30)
        drag(400, 100, 400, 300)
        compare(overlay.previews, 0)
        compare(overlay.commits, 0)
        device.touchLevelsAvailable = false
        device.ownScreenBrightness = -1
        drag(100, 250, 100, 130)
        compare(device.ownScreenBrightness, -1)
    }

    function test_secondFingerPutsALevelBack_data() {
        return [
                    {
                        tag: "brightness",
                        x: 100
                    },
                    {
                        tag: "volume",
                        x: 700
                    }
                ]
    }

    function test_secondFingerPutsALevelBack(data) {
        speaker.muted = true
        const touch = drag(data.x, 250, data.x, 130, false)
        verify(device.ownScreenBrightness > 0.7 || speaker.volume > 20)
        compare(speaker.muted, data.tag === "brightness", "turning it up is asking to hear it")
        touch.stationary(0).press(1, glass, 400, 200).commit()
        wait(20)
        compare(device.ownScreenBrightness, -1, "the phone's own brightness again")
        compare(speaker.volume, 50)
        compare(speaker.muted, true)
        touch.release(0, glass, data.x, 130).release(1, glass, 400, 200).commit()
        compare(device.ownScreenBrightness, -1)
        compare(speaker.volume, 50)
    }

    // The controls come up with the scrub, beneath the finger, and are no
    // longer picture.
    function test_secondFingerEndsAScrubOverTheControls() {
        const touch = drag(300, 300, 500, 345, false)
        compare(surface.gesture, "seek")
        touch.stationary(0).press(1, glass, 400, 150).commit()
        wait(20)
        compare(overlay.cancels, 1, "no scrub is left behind")
        touch.release(1, glass, 400, 150).commit()
        touch.release(0, glass, 500, 345).commit()
        compare(overlay.commits, 0)
        tap(400, 200)
        compare(overlay.controlsVisible, true, "the next touch starts afresh")
    }

    function test_pinchFromTheSystemEdgeIsNotOurs() {
        const touch = touchEvent(glass)
        touch.press(0, glass, 300, 200).press(1, glass, 794, 200).commit()
        for (let i = 1; i <= 8; ++i)
            touch.move(0, glass, 300 - i * 12, 200).move(1, glass, 794, 200).commit()
        wait(30)
        touch.release(0, glass, 204, 200).release(1, glass, 794, 200).commit()
        compare(overlay.filled, null)
    }

    function test_interruptedScrubIsDropped_data() {
        return [
                    {
                        tag: "folded",
                        interrupt: () => glass.width = 500
                    },
                    {
                        tag: "hidden",
                        interrupt: () => surface.visible = false
                    }
                ]
    }

    function test_interruptedScrubIsDropped(data) {
        const touch = drag(300, 200, 480, 200, false)
        compare(surface.gesture, "seek")
        data.interrupt()
        compare(overlay.cancels, 1)
        touch.move(0, glass, 420, 200).commit()
        wait(20)
        touch.release(0, glass, 420, 200).commit()
        compare(overlay.commits, 0)
        compare(overlay.previews > 0 && overlay.cancels === 1, true)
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

    function test_aFilmIsPulledDownBetweenItsLevels() {
        overlay.canMinimize = true
        drag(100, 60, 100, 260)
        verify(device.ownScreenBrightness >= 0)
        drag(700, 60, 700, 260)
        verify(speaker.volume < 50)
        compare(overlay.exits, 0, "the sides keep brightness and volume")
        drag(400, 60, 400, 260)
        compare(overlay.exits, 1)
    }

    function test_musicIsPulledDownToTheMiniPlayer() {
        overlay.canMinimize = overlay.audioOnly = true
        drag(100, 60, 100, 90)
        compare(overlay.exits, 0, "a short pull springs back")
        tap(400, 200)
        compare(surface.pullOffset, 0, "touching it on the way back does not strand it")
        tryCompare(surface, "pullOffset", 0)
        drag(400, 60, 400, 260)
        compare(overlay.exits, 1)
        compare(device.ownScreenBrightness, -1)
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
