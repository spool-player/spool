pragma ComponentBehavior: Bound

import QtQuick
import QtTest
import Spool
import "../../qml/shell" as Shell
import "../../qml/theme"

TestCase {
    id: testCase
    name: "MiniPlayerBar"
    width: 960
    height: 640
    visible: true
    when: windowShown

    readonly property string sampleCover:
        "data:image/png;base64,iVBORw0KGgoAAAANSUhEUgAAAAEAAAABCAIAAACQd1PeAAAADElEQVQI12PocFkFAALOAXd9ePsRAAAAAElFTkSuQmCC"
    readonly property string longTitle: "A particularly long title that needs to be shortened in the mini-player"
    readonly property string longTarget: "The living room television at the other end of the house"
    readonly property alias localController: player
    readonly property alias remoteController: remote

    QtObject {
        id: player
        property bool visible: false
        property string mediaKind: "none"
        property bool fileLoaded: false
        property string title: ""
        property string errorText: ""
        property bool paused: false
        property bool bufferingShown: false
        property bool seekable: true
        property bool embeddedVideoOutput: false
        property bool live: false
        property real durationSeconds: 120
        property real positionSeconds: 30
        property bool trickplayAvailable: false
        property var seeks: []
        property var timelineSeeks: []
        function seekTimeline(seconds) {
            timelineSeeks = timelineSeeks.concat([seconds])
        }
        function seek(seconds) {
            seeks = seeks.concat([seconds])
        }
    }

    QtObject {
        id: remote
        property string selectedTargetId: ""
        property var selectedTarget: ({})
        property var state: ({})
        property string problem: ""
        property bool busy: false
        property bool commandBusy: false
        property string runtimeTicks: "1000000000"
        property string positionTicks: "200000000"
        function seekRelativeMs(delta) {
            sent = sent.concat([delta])
        }
        property bool seekBlocked: false
        property bool trickplayAvailable: true
        property real previewAt: -1
        function trickplayForSeconds(seconds) {
            previewAt = seconds
            return {
                available: false
            }
        }
        property var sent: []
        function send(command) {
            sent = sent.concat([command.action === "seek" ? command.positionTicks : command.action])
        }
        function disconnectTarget() {
            selectedTargetId = ""
            selectedTarget = ({})
            state = ({})
            problem = ""
        }
    }

    Component {
        id: barComponent

        Shell.KeyRouter {
            id: fixture
            width: 900
            height: 600
            property real safeBottom: 0
            property real keyboardHeight: 0
            property real navHeight: 58
            property bool bottomNav: false
            property alias bar: miniPlayer
            property alias nav: nav
            property alias browsingArea: browsingArea
            property int localExpansions: 0
            property int remoteExpansions: 0
            property int localToggles: 0
            property int localRetries: 0
            property int localStops: 0
            property int localSkip: 0
            activeTarget: miniPlayer.activeFocus ? miniPlayer : null

            Item {
                id: content
                anchors.fill: parent
                anchors.bottomMargin: fixture.safeBottom + fixture.keyboardHeight

                Item {
                    id: nav
                    y: fixture.bottomNav ? parent.height - height : 0
                    width: parent.width
                    height: fixture.navHeight
                }

                Item {
                    id: browsingArea
                    y: fixture.bottomNav ? 0 : nav.height
                    width: parent.width
                    height: Math.max(0, parent.height - nav.height - miniPlayer.height)
                }

                Shell.MiniPlayerBar {
                    id: miniPlayer
                    anchors.left: parent.left
                    anchors.right: parent.right
                    bottomInset: fixture.bottomNav ? nav.height : 0
                    keyboardVisible: fixture.keyboardHeight > 0
                    player: testCase.localController
                    remote: testCase.remoteController
                    localItem: ({
                                    title: "Blue in Green",
                                    albumArtist: "Miles Davis",
                                    album: "Kind of Blue"
                                })
                    onExpandLocalRequested: ++fixture.localExpansions
                    onExpandRemoteRequested: ++fixture.remoteExpansions
                    onToggleLocalRequested: {
                        ++fixture.localToggles
                        player.paused = !player.paused
                    }
                    onRetryLocalRequested: ++fixture.localRetries
                    onSkipLocalRequested: seconds => fixture.localSkip += seconds
                    onStopLocalRequested: {
                        ++fixture.localStops
                        testCase.endLocal()
                    }
                }
            }
        }
    }

    function init() {
        endLocal()
        player.title = ""
        player.errorText = ""
        player.paused = false
        player.bufferingShown = false
        player.live = false
        remote.disconnectTarget()
        remote.busy = false
        remote.commandBusy = false
        remote.sent = []
        remote.previewAt = -1
        player.seeks = []
        player.timelineSeeks = []
        Metrics.pixelsPerMm = 3.8
        Metrics.baselinePx = 1440
        Metrics.viewportWidth = 1200
        Metrics.viewportHeight = 720
        Metrics.zoomPercent = 100
        Metrics.mobileLayout = false
        Metrics.coarsePointer = false
        Metrics.keyboardFocusActive = true
        failOnWarning(/.*/)
    }

    function startLocal(kind = "audio") {
        player.title = "Blue in Green"
        player.mediaKind = kind
        player.visible = true
        player.fileLoaded = true
    }

    function endLocal() {
        player.fileLoaded = false
        player.visible = false
        player.mediaKind = "none"
    }

    function selectRemote(state, commands = ["pause", "unpause", "stop"]) {
        remote.selectedTargetId = "account/target"
        remote.selectedTarget = ({
                                     name: testCase.longTarget
                                 })
        remote.state = ({
                            state: state,
                            title: testCase.longTitle,
                            commands: commands
                        })
    }

    function createFixture(properties) {
        const fixture = createTemporaryObject(barComponent, testCase, properties || {})
        verify(fixture)
        return fixture
    }

    function test_trackChange_data() {
        const cases = []
        for (const type of ["Audio", "AudioBook"])
            for (const w of [360, 384, 400, 412, 440, 480, 520])
                cases.push({
                               tag: type + w,
                               w,
                               type
                           })
        return cases
    }

    function test_trackChange(data) {
        Metrics.mobileLayout = Metrics.coarsePointer = true
        Metrics.baselinePx = 720
        Metrics.pixelsPerMm = 6.3
        Metrics.viewportWidth = data.w
        const fixture = createFixture({
                                          width: data.w
                                      })
        const bar = fixture.bar
        bar.queue = {
            canGoNext: true,
            canGoPrevious: true
        }
        bar.localItem = {
            itemType: data.type
        }
        startLocal()
        verify(bar.minimizeLocal())
        const steps = []
        bar.stepLocalRequested.connect(direction => steps.push(direction))
        const pair = data.type === "Audio" ? ["Next", "Previous"] : ["Back", "Forward"]
        for (const name of pair.concat(["Toggle", "Stop"])) {
            player.fileLoaded = true
            verify(waitForPolish(bar.Window.window))
            const button = findChild(bar, "miniPlayer" + name)
            if (name === "Stop" && !button.visible)
                continue
            verify(button.visible, name)
            verify(button.width >= 44 && button.height >= 44)
            verify(findChild(bar, "miniPlayerTitle").width >= 90)
            const at = button.mapToItem(bar, button.width / 2, button.height / 2)
            mouseClick(bar, at.x, at.y)
            if (name === "Stop") {
                startLocal()
                verify(bar.minimizeLocal())
            }
            player.fileLoaded = false
            verify(waitForPolish(bar.Window.window))
            const before = [fixture.localStops, fixture.localToggles, fixture.localSkip, steps.length]
            mouseClick(bar, at.x, at.y)
            compare(fixture.localExpansions, 0, name)
            compare(fixture.localStops, before[0] + (name === "Stop" ? 1 : 0), name)
            compare(fixture.localToggles, before[1] + (name === "Toggle" && bar.canToggle ? 1 : 0), name)
            compare(fixture.localSkip, before[2], name)
            if (name !== "Next" && name !== "Previous")
                compare(steps.length, before[3], name)
            else if (steps.length > before[3])
                compare(steps[before[3]], name === "Next" ? 1 : -1)
            if (name !== "Stop")
                verify(button.visible && button.contains(button.mapFromItem(bar, at.x, at.y)), name)
        }
    }

    function test_loadingAndNarrowingMoveFocusToPlay() {
        const fixture = createFixture()
        const bar = fixture.bar
        bar.localItem = {
            itemType: "AudioBook"
        }
        startLocal()
        verify(bar.minimizeLocal())
        verify(waitForPolish(bar.Window.window))
        const forward = findChild(bar, "miniPlayerForward")
        const toggle = findChild(bar, "miniPlayerToggle")
        forward.forceActiveFocus()
        keyClick(Qt.Key_Return)
        compare(fixture.localSkip, 10)
        player.fileLoaded = false
        verify(waitForPolish(bar.Window.window))
        keyClick(Qt.Key_Return)
        compare(fixture.localExpansions, 0)
        verify(toggle.activeFocus)
        player.fileLoaded = true
        const stop = findChild(bar, "miniPlayerStop")
        stop.forceActiveFocus()
        fixture.width = 320
        tryVerify(() => !stop.visible && toggle.activeFocus)
        keyClick(Qt.Key_Enter)
        compare(fixture.localExpansions, 0)
    }

    function test_gestureEdgesAndReturn() {
        Metrics.mobileLayout = Metrics.coarsePointer = true
        const bar = createFixture({
                                      width: 360
                                  }).bar
        selectRemote("playing", ["seek", "pause"])
        verify(waitForPolish(bar.Window.window))
        const track = findChild(bar, "miniPlayerSeek")
        const y = track.height / 2
        mousePress(track, 100, y)
        mouseMove(track, 150, y - track.height - 3)
        mouseMove(track, 160, y)
        mouseRelease(track, 160, y)
        compare(remote.sent.length, 1)
    }

    function test_systemGestureMargins() {
        Metrics.mobileLayout = Metrics.coarsePointer = true
        const bar = createFixture({
                                      width: 360
                                  }).bar
        selectRemote("playing", ["seek", "pause"])
        verify(waitForPolish(bar.Window.window))
        const track = findChild(bar, "miniPlayerSeek")
        verify(track.x >= 24 && track.x + track.width <= bar.width - 24)
        mouseClick(bar, 10, track.height / 2)
        mouseClick(bar, bar.width - 10, track.height / 2)
        compare(remote.sent.length, 0)
        const thumb = findChild(bar, "miniPlayerThumb")
        mousePress(track, 100, track.height / 2)
        for (const x of [0, track.width]) {
            mouseMove(track, x, track.height / 2)
            verify(thumb.x >= 0 && thumb.x + thumb.width <= track.width)
        }
        mouseRelease(track, track.width, track.height / 2)
        bar.gestureInsets = Qt.point(30, 40)
        compare(track.x, 30)
        compare(track.width, bar.width - 70)
        bar.anchors.leftMargin = 70
        compare(track.x, 0)
        compare(track.width, bar.width - 40)
    }

    function test_desktopLocalTransport() {
        const fixture = createFixture()
        const bar = fixture.bar
        startLocal()
        verify(bar.canMinimize)
        verify(bar.playerExpanded)
        verify(!bar.visible)
        verify(bar.minimizeLocal())
        tryVerify(() => bar.visible)
        verify(!bar.playerExpanded)
        compare(bar.title, "Blue in Green")
        compare(bar.subtitle, "Miles Davis · Kind of Blue")
        compare(bar.y + bar.height, fixture.height)
        compare(fixture.browsingArea.y + fixture.browsingArea.height, bar.y)
        compare(fixture.nav.y, 0)
        verify(waitForPolish(bar.Window.window))
        const cover = findChild(bar, "miniPlayerArtwork")
        verify(cover.visible)
        compare(cover.fallbackIcon, "music_note")

        const toggle = findChild(bar, "miniPlayerToggle")
        const stop = findChild(bar, "miniPlayerStop")
        const expand = findChild(bar, "miniPlayerExpand")
        mouseClick(toggle)
        compare(fixture.localToggles, 1)
        compare(toggle.iconName, "play_arrow")
        mouseClick(toggle)
        compare(fixture.localToggles, 2)
        compare(toggle.iconName, "pause")
        compare(fixture.localExpansions, 0)
        mouseClick(expand, 8, expand.height / 2)
        compare(fixture.localExpansions, 1)
        verify(bar.playerExpanded)
        compare(bar.height, 0)
        verify(player.fileLoaded)

        verify(bar.minimizeLocal())
        waitForPolish(bar)
        mouseClick(stop)
        compare(fixture.localStops, 1)
        compare(fixture.localExpansions, 1)
        tryCompare(bar, "height", 0)
    }

    function test_queueGapPreservesMinimizedAudio() {
        const bar = createFixture().bar
        startLocal()
        verify(bar.minimizeLocal())
        const oldHeight = bar.height
        endLocal()
        bar.playbackTransition = true
        wait(0)
        verify(bar.localMinimized)
        compare(bar.height, oldHeight)
        compare(bar.subtitle, "Starting…")
        verify(!bar.canToggle)
        verify(bar.canStop)

        startLocal()
        player.title = "All Blues"
        bar.playbackTransition = false
        player.bufferingShown = true
        tryCompare(bar, "title", "All Blues")
        compare(bar.subtitle, "Buffering…")
        compare(bar.height, oldHeight)
        verify(!bar.playerExpanded)

        endLocal()
        bar.playbackTransition = true
        startLocal("video")
        bar.playbackTransition = false
        wait(0)
        verify(bar.localMinimized && bar.visible && !bar.playerExpanded, "a film after a song stays in the bar")
    }

    function test_narrowMobileElidesWithoutCoveringNavigation() {
        Metrics.viewportWidth = 320
        Metrics.viewportHeight = 640
        Metrics.zoomPercent = 180
        Metrics.mobileLayout = true
        Metrics.coarsePointer = true
        const fixture = createFixture({
                                          width: 320,
                                          height: 640,
                                          safeBottom: 19,
                                          bottomNav: true
                                      })
        selectRemote("playing")
        const bar = fixture.bar
        const title = findChild(bar, "miniPlayerTitle")
        const subtitle = findChild(bar, "miniPlayerSubtitle")
        const expand = findChild(bar, "miniPlayerExpand")
        const toggle = findChild(bar, "miniPlayerToggle")
        const stop = findChild(bar, "miniPlayerStop")
        const target = findChild(bar, "miniPlayerTarget")
        tryCompare(title, "truncated", true)
        tryCompare(subtitle, "truncated", true)
        verify(title.width > 0)
        verify(subtitle.width > 0)
        verify(target.visible)
        compare(bar.y + bar.height, fixture.nav.y)
        compare(fixture.browsingArea.height, bar.y)
        compare(fixture.nav.y + fixture.nav.height, fixture.height - fixture.safeBottom)
        verify(expand.x + expand.width <= toggle.x)
        verify(toggle.x + toggle.width <= stop.x)
        verify(stop.x + stop.width <= bar.width)
        verify(toggle.width >= Metrics.touchTargetPx)
        verify(stop.width >= Metrics.touchTargetPx)
        verify(toggle.height >= Metrics.touchTargetPx)
        verify(stop.height >= Metrics.touchTargetPx)
    }

    function test_skipLayoutAndProgress() {
        Metrics.mobileLayout = true
        Metrics.coarsePointer = true
        Metrics.baselinePx = 720
        Metrics.pixelsPerMm = 6.3
        const fixture = createFixture()
        const bar = fixture.bar
        selectRemote("playing", ["seek", "pause", "stop"])
        const back = findChild(bar, "miniPlayerBack")
        const forward = findChild(bar, "miniPlayerForward")
        const toggle = findChild(bar, "miniPlayerToggle")
        const stop = findChild(bar, "miniPlayerStop")
        const title = findChild(bar, "miniPlayerTitle")
        const expand = findChild(bar, "miniPlayerExpand")
        const line = findChild(bar, "miniPlayerProgress")
        verify(back && forward && line)
        for (const size of [[384, 900], [412, 915], [915, 412], [1047, 790], [790, 1047], [1280, 800], [1920, 1080]]) {
            Metrics.viewportWidth = fixture.width = size[0]
            Metrics.viewportHeight = fixture.height = size[1]
            verify(waitForPolish(bar.Window.window))
            verify(title.width >= Metrics.scaled(100))
            verify(title.height >= title.contentHeight)
            compare(stop.visible, size[0] >= 790)
            let right = 0
            for (const control of [expand, back, toggle, forward, stop].filter(button => button.visible)) {
                verify(control.width >= Metrics.touchTargetPx && control.height >= Metrics.touchTargetPx)
                verify(control.x >= right && control.x + control.width <= bar.width)
                right = control.x + control.width
            }
            fuzzyCompare(line.width, line.parent.width * 0.2, 1)
        }
        fixture.width = 412
        fixture.height = testCase.height
        Metrics.viewportWidth = 412
        Metrics.viewportHeight = 915
        verify(waitForPolish(bar.Window.window))
        remote.busy = true
        mouseClick(forward)
        mouseClick(forward)
        mouseClick(back)
        compare(remote.sent, [10000, 10000, -10000])
        remote.busy = false
        expand.forceActiveFocus()
        keyClick(Qt.Key_Right)
        verify(back.activeFocus)
        keyClick(Qt.Key_Return)
        compare(remote.sent[3], -10000)
        startLocal()
        verify(bar.minimizeLocal())
        waitForPolish(bar)
        fuzzyCompare(line.width, line.parent.width / 4, 1)
        mouseClick(back)
        compare(fixture.localSkip, -10)
        mouseClick(forward)
        compare(fixture.localSkip, 0)
    }

    function test_scrubRemoteAndLocal() {
        Metrics.mobileLayout = Metrics.coarsePointer = true
        const fixture = createFixture({
                                          width: 360,
                                          bottomNav: true,
                                          safeBottom: 20
                                      })
        const bar = fixture.bar
        selectRemote("playing", ["seek", "pause"])
        const line = findChild(bar, "miniPlayerProgress")
        verify(waitForPolish(bar.Window.window))
        verify(line.height >= 6)
        const track = findChild(bar, "miniPlayerSeek")
        verify(track && track.height >= Metrics.touchTargetPx)
        verify(track.mapToItem(fixture, 0, 0).y >= fixture.browsingArea.height)
        verify(track.mapToItem(findChild(bar, "miniPlayerToggle"), 0, track.height).y <= 0)
        const y = track.height / 2
        mousePress(track, track.width / 4, y)
        mouseMove(track, track.width * 0.75, y)
        tryCompare(remote, "previewAt", 75)
        remote.positionTicks = "300000000"
        compare(bar.progress, 0.75)
        remote.positionTicks = "200000000"
        const bubble = findChild(bar, "miniPlayerPreview")
        verify(bubble.visible && bubble.x >= 0 && bubble.x + bubble.width <= track.width)
        compare(remote.sent.length, 0)
        mouseRelease(track, track.width * 0.75, y)
        compare(remote.sent, ["750000000"])
        mouseClick(track, track.width / 4, y)
        compare(remote.sent, ["750000000", "250000000"])
        mousePress(track, track.width / 4, y)
        mouseMove(track, 100, -100)
        mouseRelease(track, 100, -100)
        compare(remote.sent.length, 2)
        mousePress(track, track.width / 4, y)
        remote.state = Object.assign({}, remote.state, {
                                         itemId: "another"
                                     })
        mouseRelease(track, track.width / 2, y)
        compare(remote.sent.length, 2)
        startLocal()
        verify(bar.minimizeLocal())
        const touch = touchEvent(track)
        touch.press(0, track, 30, y).commit()
        touch.move(0, track, track.width / 2, y).commit()
        tryVerify(() => bubble.visible)
        compare(player.timelineSeeks.length, 0)
        compare(player.seeks.length, 0)
        touch.release(0, track, track.width / 2, y).commit()
        tryCompare(player, "timelineSeeks", [60])
        compare(player.seeks, [])
        compare(fixture.localExpansions, 0)
        const groupSeeks = []
        bar.group = {
            pendingSeekSeconds: -1,
            requestSeek: seconds => {
                groupSeeks.push(seconds)
                bar.group = {
                    pendingSeekSeconds: seconds
                }
            }
        }
        mouseClick(track, track.width * 0.75, y)
        compare(groupSeeks, [90])
        compare(bar.progress, 0.75)
        compare(player.timelineSeeks, [60])
        compare(player.seeks, [])
    }

    function test_musicKeepsTrackPairWhileBuffering() {
        const bar = createFixture().bar
        selectRemote("playing", ["previous", "next", "seek", "pause"])
        remote.state = Object.assign({}, remote.state, {
                                         item: {
                                             type: "Audio"
                                         }
                                     })
        verify(waitForPolish(bar.Window.window))
        for (const name of ["Previous", "Toggle", "Next"]) {
            const button = findChild(bar, "miniPlayer" + name)
            verify(button && button.visible, name)
            mouseClick(button)
        }
        compare(remote.sent, ["previous", "pause", "next"])
        const next = findChild(bar, "miniPlayerNext")
        const at = next.x
        remote.state = Object.assign({}, remote.state, {
                                         state: "buffering",
                                         commands: []
                                     })
        verify(waitForPolish(bar.Window.window))
        verify(next.visible && !next.enabled)
        compare(next.x, at)
        verify(!findChild(bar, "miniPlayerForward").visible)
    }

    function test_keyboardAvoidance() {
        const fixture = createFixture({
                                          width: 360,
                                          height: 600,
                                          bottomNav: true,
                                          safeBottom: 20
                                      })
        const bar = fixture.bar
        startLocal()
        verify(bar.minimizeLocal())
        const height = bar.height
        fixture.keyboardHeight = 240
        verify(!bar.visible)
        compare(bar.height, 0)
        verify(bar.localMinimized)
        compare(fixture.browsingArea.height, fixture.nav.y)
        compare(fixture.nav.y + fixture.nav.height, fixture.height - fixture.keyboardHeight - fixture.safeBottom)
        fixture.keyboardHeight = 0
        verify(bar.visible)
        compare(bar.height, height)
        compare(bar.y + bar.height, fixture.nav.y)
    }

    function test_remoteArtworkIndicatorAndTransport() {
        const fixture = createFixture()
        const bar = fixture.bar
        selectRemote("playing")
        remote.state = Object.assign({
                                         artwork: testCase.sampleCover
                                     }, remote.state)
        const artwork = findChild(bar, "miniPlayerArtwork")
        tryCompare(artwork, "artworkReady", true)
        verify(!artwork.showingFallback)
        compare(artwork.imageUrl, testCase.sampleCover)
        compare(bar.title, testCase.longTitle)
        compare(bar.subtitle, testCase.longTarget)
        verify(findChild(bar, "miniPlayerTarget").visible)
        const toggle = findChild(bar, "miniPlayerToggle")
        const stop = findChild(bar, "miniPlayerStop")
        tryVerify(() => toggle.x > 0 && stop.x > toggle.x)
        mouseClick(toggle)
        compare(remote.sent, ["pause"])
        selectRemote("paused")
        compare(toggle.iconName, "play_arrow")
        mouseClick(toggle)
        compare(remote.sent, ["pause", "unpause"])
        mouseClick(stop)
        compare(remote.sent, ["pause", "unpause", "stop"])
        compare(fixture.remoteExpansions, 0)
        mouseClick(findChild(bar, "miniPlayerExpand"))
        compare(fixture.remoteExpansions, 1)
        compare(fixture.localExpansions, 0)
    }

    function test_remoteCapabilitiesAndRecovery() {
        const bar = createFixture().bar
        const toggle = findChild(bar, "miniPlayerToggle")
        const stop = findChild(bar, "miniPlayerStop")
        selectRemote("buffering", ["pause"])
        verify(bar.visible)
        verify(bar.subtitle.endsWith("Buffering…"))
        verify(toggle.enabled)
        verify(!stop.enabled)
        remote.busy = true
        verify(toggle.enabled)
        remote.commandBusy = true
        verify(toggle.enabled)
        selectRemote("playing")
        verify(toggle.enabled)
        verify(stop.enabled)
        remote.commandBusy = false
        verify(toggle.enabled)
        verify(stop.enabled)
        remote.busy = false
        selectRemote("stopped")
        compare(bar.height, 0)

        remote.disconnectTarget()
        remote.problem = "Lost the playback device"
        verify(bar.visible)
        verify(!findChild(bar, "miniPlayerTarget").visible)
        compare(bar.title, remote.problem)
        compare(stop.iconName, "close")
        verify(stop.enabled)
        waitForPolish(bar)
        mouseClick(stop)
        compare(remote.problem, "")
        verify(!bar.visible)
        compare(remote.sent.length, 0)
    }

    function test_remoteCommandKeepsFocus() {
        const bar = createFixture().bar
        selectRemote("playing", ["previous", "next", "pause", "stop"])
        remote.state = Object.assign({
                                         item: {
                                             type: "Audio"
                                         }
                                     }, remote.state)
        for (const name of ["Previous", "Next", "Toggle", "Stop"]) {
            const button = findChild(bar, "miniPlayer" + name)
            button.forceActiveFocus()
            verify(button.activeFocus)
            remote.commandBusy = true
            verify(button.activeFocus && button.enabled, name)
            remote.commandBusy = false
        }
    }

    function test_trackEndFocus() {
        const bar = createFixture().bar
        startLocal()
        bar.localItem = {
            itemType: "Audio"
        }
        verify(bar.minimizeLocal())
        const middle = {
            hasMultipleMusicTracks: true,
            canGoNext: true,
            canGoPrevious: true
        }
        for (const next of [true, false]) {
            bar.queue = middle
            const button = findChild(bar, next ? "miniPlayerNext" : "miniPlayerPrevious")
            button.forceActiveFocus()
            verify(button.activeFocus)
            bar.queue = {
                hasMultipleMusicTracks: true,
                canGoNext: !next,
                canGoPrevious: next
            }
            verify(!button.enabled)
            const toggle = findChild(bar, "miniPlayerToggle")
            verify(toggle.activeFocus)
            player.fileLoaded = false
            verify(toggle.activeFocus && toggle.enabled, "keep Pause while the next song loads")
            player.fileLoaded = true
        }
    }

    function test_keyboardTransport() {
        const fixture = createFixture()
        const bar = fixture.bar
        selectRemote("playing", ["stop"])
        const expand = findChild(bar, "miniPlayerExpand")
        const stop = findChild(bar, "miniPlayerStop")
        expand.forceActiveFocus()
        verify(expand.activeFocus)
        keyClick(Qt.Key_Right)
        verify(stop.activeFocus)
        keyClick(Qt.Key_Return)
        compare(remote.sent, ["stop"])
        keyClick(Qt.Key_Left)
        verify(expand.activeFocus)
        keyClick(Qt.Key_Return)
        compare(fixture.remoteExpansions, 1)
    }

    function test_trackButtons_data() {
        return [
                    {
                        tag: "album",
                        type: "Audio",
                        tracks: true
                    },
                    {
                        tag: "single",
                        type: "Audio",
                        tracks: true,
                        missing: "both"
                    },
                    {
                        tag: "podcast",
                        type: "Audio",
                        runtimeTicks: 18000000000
                    },
                    {
                        tag: "book",
                        type: "AudioBook"
                    },
                    {
                        tag: "group button dispatch",
                        type: "Audio",
                        tracks: true,
                        group: true
                    },
                    {
                        tag: "remote",
                        type: "Audio",
                        remote: true,
                        tracks: true
                    },
                    {
                        tag: "remote book",
                        remote: true,
                        type: "AudioBook"
                    },
                    {
                        tag: "remote first",
                        type: "Audio",
                        tracks: true,
                        missing: "previous",
                        remote: true
                    },
                    {
                        tag: "remote last",
                        type: "Audio",
                        tracks: true,
                        missing: "next",
                        remote: true
                    },
                    {
                        tag: "remote seek",
                        tracks: true,
                        type: "Audio",
                        missing: "both",
                        remote: true
                    },
                    {
                        tag: "remote unknown type",
                        remote: true
                    }
                ]
    }

    function test_trackButtons(data) {
        Metrics.mobileLayout = true
        Metrics.coarsePointer = true
        Metrics.viewportWidth = 320
        Metrics.viewportHeight = 800
        const fixture = createFixture({
                                          width: 320
                                      })
        const bar = fixture.bar
        const steps = []
        if (data.remote) {
            selectRemote("playing", data.missing === "both" ? ["seek", "pause"] : ["previous", "next", "seek", "pause"].filter(
                                                                  c => c !== data.missing))
            if (data.type)
                remote.state = Object.assign({
                                                 item: {
                                                     type: data.type
                                                 }
                                             }, remote.state)
        } else {
            startLocal()
            bar.localItem = {
                itemType: data.type,
                runtimeTicks: data.runtimeTicks
            }
            bar.queue = {
                canGoPrevious: data.missing !== "both",
                canGoNext: data.missing !== "both"
            }
            bar.stepLocalRequested.connect(direction => steps.push(direction))
            if (data.group)
                bar.group = {
                    requestPreviousItem: () => steps.push("previous"),
                    requestNextItem: () => steps.push("next")
                }
            verify(bar.minimizeLocal())
        }
        verify(waitForPolish(bar.Window.window))
        const skipBack = findChild(bar, "miniPlayerBack")
        const skipAhead = findChild(bar, "miniPlayerForward")
        compare(skipBack.visible, !data.tracks)
        compare(skipAhead.visible, !data.tracks)
        compare(skipBack.iconName, "replay_10")
        compare(skipAhead.iconName, "forward_10")
        verify(!findChild(bar, "miniPlayerStop").visible)
        compare(findChild(bar, "miniPlayerPrevious").visible, Boolean(data.tracks))
        compare(findChild(bar, "miniPlayerNext").visible, Boolean(data.tracks))
        const back = data.tracks ? findChild(bar, "miniPlayerPrevious") : skipBack
        const next = data.tracks ? findChild(bar, "miniPlayerNext") : skipAhead
        verify(back.visible && next.visible)
        compare(back.enabled, data.missing !== "previous" && data.missing !== "both")
        compare(next.enabled, data.missing !== "next" && data.missing !== "both")
        compare(back.iconName, data.tracks ? "skip_previous" : "replay_10")
        compare(next.iconName, data.tracks ? "skip_next" : "forward_10")
        const toggle = findChild(bar, "miniPlayerToggle")
        const title = findChild(bar, "miniPlayerTitle")
        tryVerify(() => title.width > 0 && title.mapToItem(back, title.width, 0).x <= 0)
        verify(back.x + back.width <= toggle.x && toggle.x + toggle.width <= next.x)
        mouseClick(back)
        if (!data.tracks && !data.remote)
            compare(fixture.localSkip, -10)
        mouseClick(next)
        compare(fixture.localSkip, 0)
        if (data.missing === "both")
            compare(data.remote ? remote.sent : steps, [])
        else if (data.remote)
            compare(remote.sent, data.tracks ? ["previous", "next"].filter(c => c !== data.missing) : [-10000, 10000])
        else
            compare(steps, data.group ? ["previous", "next"] : data.tracks ? [-1, 1] : [])
    }

    function test_liveVideoLeavesSeekKeysAlone() {
        const fixture = createFixture()
        player.live = true
        startLocal("video")
        verify(fixture.bar.minimizeLocal(true))
        verify(!fixture.bar.canSeek)
        verify(!fixture.bar.mediaKey(Qt.Key_AudioForward))
        verify(!fixture.bar.mediaKey(Qt.Key_AudioRewind))
        compare(fixture.localSkip, 0)
    }

    function test_liveAudio() {
        const bar = createFixture().bar
        startLocal()
        player.live = true
        verify(bar.minimizeLocal())
        verify(bar.visible)
        compare(findChild(bar, "miniPlayerSeek").height, 0)
        bar.isTV = true
        verify(!bar.canMinimize && bar.playerExpanded)
    }

    function test_filmGoesOnInTheBar_data() {
        return [
                    {
                        tag: "folded",
                        width: 345
                    },
                    {
                        tag: "phone",
                        width: 412
                    },
                    {
                        tag: "desktop",
                        width: 1200,
                        roomy: true
                    },
                    {
                        tag: "tv",
                        width: 1200,
                        roomy: true,
                        isTV: true
                    }
                ]
    }

    function test_filmGoesOnInTheBar(data) {
        const fixture = createFixture({
                                          width: data.width,
                                          height: 720
                                      })
        const bar = fixture.bar
        bar.isTV = Boolean(data.isTV)
        bar.localItem = {
            title: "The Crossing",
            itemType: "Episode",
            seriesName: "Harbour",
            episodeCode: "S02E03"
        }
        startLocal("video")
        player.title = "The Crossing"
        player.embeddedVideoOutput = true
        verify(bar.canMinimize && !bar.backMinimizes)
        verify(bar.minimizeLocal())
        verify(bar.visible && !bar.playerExpanded && bar.showVideo)
        compare(bar.subtitle, "Harbour · S02E03")
        verify(waitForPolish(bar.Window.window))
        // The picture stays inside the bar and clear of the seek strip, the title and the buttons.
        verify(bar.picture.y >= bar.seekHeight && bar.picture.y + bar.picture.height <= bar.height)
        const title = findChild(bar, "miniPlayerTitle")
        const stop = findChild(bar, "miniPlayerStop")
        verify(title.mapToItem(bar, 0, 0).x >= bar.picture.x + bar.picture.width)
        verify(title.width >= Metrics.scaled(60), "the title keeps " + title.width)
        const forward = findChild(bar, "miniPlayerForward")
        verify(findChild(bar, "miniPlayerBack").visible && forward.visible)
        verify(forward.mapToItem(bar, forward.width, 0).x <= bar.width)
        compare(stop.visible, Boolean(data.roomy))
        compare(bar.videoRoom > 0, Boolean(data.roomy))

        const artwork = findChild(bar, "miniPlayerArtwork")
        verify(!artwork.visible)
        bar.pictureCovered = true
        verify(!bar.showVideo, "a menu over the bar is not covered by the picture")
        bar.pictureCovered = false
        player.embeddedVideoOutput = false
        verify(!bar.showVideo)
        tryVerify(() => artwork.width === bar.pictureWidth)

        // The next one in the queue stays in the bar, also a song after a film.
        bar.playbackTransition = true
        endLocal()
        wait(0)
        verify(bar.localMinimized && bar.visible)
        startLocal("video")
        bar.playbackTransition = false
        wait(0)
        verify(bar.localMinimized && !bar.playerExpanded)
        startLocal("audio")
        wait(0)
        verify(bar.localMinimized && !bar.playerExpanded)
        startLocal("video")
        mouseClick(findChild(bar, "miniPlayerExpand"))
        compare(fixture.localExpansions, 1)
        compare(fixture.localToggles + fixture.localStops, 0)
        verify(bar.playerExpanded)
    }

    function test_failureStandsInTheBar() {
        const fixture = createFixture({
                                          width: 412,
                                          height: 600
                                      })
        const bar = fixture.bar
        startLocal("video")
        player.embeddedVideoOutput = true
        verify(bar.minimizeLocal() && bar.showVideo)
        const button = findChild(bar, "miniPlayerToggle")
        player.errorText = "Could not draw the picture"
        verify(!bar.showVideo, "a picture that stands still is not shown")
        compare(bar.subtitle, "The picture stopped.")
        verify(button.enabled)
        compare(button.accessibleName, "Try again")
        verify(waitForPolish(bar.Window.window))
        mouseClick(button)
        compare(fixture.localRetries, 1)
        compare(fixture.localToggles, 0)
        bar.retrying = true
        compare(bar.subtitle, "Trying again…")
        bar.retrying = false
        // A file that cannot be opened again offers nothing it cannot do.
        bar.canRetry = false
        compare(button.accessibleName, "Pause playback")
        player.errorText = ""
        verify(bar.showVideo)
        verify(bar.subtitle !== "The picture stopped.")
    }

    function test_connecting() {
        const bar = createFixture().bar
        bar.isTV = true
        remote.busy = true
        selectRemote("")
        verify(bar.visible)
        compare(bar.subtitle, "Connecting…")
        selectRemote("playing")
        compare(bar.subtitle, longTarget)
    }

    function test_tvSizeAndCue() {
        Metrics.viewportWidth = 1280
        const bar = createFixture().bar
        bar.isTV = true
        startLocal()
        verify(bar.minimizeLocal())
        verify(waitForPolish(bar.Window.window))
        const title = findChild(bar, "miniPlayerTitle")
        const toggle = findChild(bar, "miniPlayerToggle")
        const progress = findChild(bar, "miniPlayerProgress")
        const expand = findChild(bar, "miniPlayerExpand")
        verify(title.font.pixelSize >= 18 && toggle.width >= 47)
        verify(toggle.contentItem.children[0].iconSize >= 36)
        verify(progress.height >= 4 && expand.background.mapToItem(bar, 0, 0).y > progress.height)
        bar.focusTitle()
        tryCompare(expand, "activeFocus", true)
        const cue = findChild(bar, "miniPlayerCue")
        verify(cue && cue.visible)
        keyClick(Qt.Key_Right)
        tryCompare(cue, "visible", false)
    }

    function test_hiddenStates() {
        const fixture = createFixture()
        const bar = fixture.bar
        verify(!bar.visible)
        compare(bar.height, 0)
        verify(!bar.minimizeLocal())
        selectRemote("stopped")
        verify(!bar.visible)
        selectRemote("playing")
        verify(bar.visible)
        bar.isTV = true
        verify(bar.visible)
        startLocal()
        player.live = true
        verify(!bar.canMinimize && !bar.visible)
        player.live = false
        verify(bar.canMinimize)
        verify(bar.minimizeLocal())
        verify(!bar.playerExpanded && bar.visible && !bar.remoteShown)
        endLocal()
        tryVerify(() => !bar.localMinimized && bar.remoteShown)

        bar.isTV = false
        bar.browsing = false
        verify(!bar.visible)
        bar.browsing = true
        bar.remoteControlsOpen = true
        verify(!bar.visible)
        bar.remoteControlsOpen = false
        verify(bar.visible)
        startLocal("video")
        player.live = true
        verify(!bar.canMinimize)
        verify(!bar.visible)
        compare(bar.height, 0)

        player.live = false
        player.mediaKind = "audio"
        verify(bar.minimizeLocal())
        verify(bar.visible)
        verify(!bar.remoteShown)
        bar.remoteControlsOpen = true
        verify(bar.visible)
        fixture.visible = false
        verify(!bar.visible)
        compare(bar.height, 0)
    }
}
