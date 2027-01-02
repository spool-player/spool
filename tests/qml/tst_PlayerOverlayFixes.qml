import QtQuick
import QtTest
import Spool
import "../../qml/pages" as Pages
import "../../qml/shell" as Shell
import "../../qml/theme" as ThemeModule
import "qrc:/qt/qml/Spool/qml/theme" as PlayerTheme
import "SurfaceTestUtils.js" as Utils
import "ScreenshotUtils.js" as Screens

TestCase {
    id: testCase
    name: "PlayerOverlayFixes"
    when: windowShown
    visible: true
    width: 1440
    height: 900

    QtObject {
        id: sources
        property int requests: 0
        signal sourceChoicesReady(int requestId, string itemId, var rows)
        signal itemActionsReady(int requestId, var actions, string problem)
        signal capabilitySupportChanged(string accountId)
        function sourceNames() {
            return []
        }
        function requestSourceChoices() {
            return ++requests
        }
    }

    QtObject {
        id: app
        property bool busy: false
        property var playProblem: ({})
        property bool playbackTransition: false
        property bool playbackStarting: false
        property bool playbackRetrying: false
        property bool hasOneShotFiles: false
        property string busyText: ""
        property int retryCalls: 0
        function retryPlayback() {
            ++retryCalls
        }
        property var playbackAlternates: []
        property var upNextItem: ({
                                      "title": ""
                                  })
        property string upNextEpisodeCode: ""
        property real upNextProgress: 0
        property bool upNextHasCredits: false
        property string playingItemId: "mov-01"
        property var bufferingPrompt: ({})
        property real upNextRemainingSeconds: 0
        property string sleepTimerMode: "off"
        function setSleepTimerMinutes(minutes) {
            sleepTimerMode = minutes < 0 ? "afterCurrent" : minutes > 0 ? "timed" : "off"
            sleepTimerRemainingSeconds = Math.max(0, minutes * 60)
        }
        function extendSleepTimer() {
            sleepTimerRemainingSeconds += 900
        }
        property int sleepTimerRemainingSeconds: 0
        function streamingQualityOptions() {
            return []
        }
        function setUpNextScrubbing() {
        }
        property int queueSteps: 0
        function playQueuePrevious() {
            --queueSteps
        }
        function playQueueNext() {
            ++queueSteps
        }
        function playQueueItem() {
        }
        signal toastMessage(string message, bool isError)
        property int movedTo: -1
        function previewQueueMoveRange(first, count, to) {
            movedTo = to
            return true
        }
        function commitQueueMoveRange() {
        }
        function removeQueueItem() {
        }
        function playNextFromItem() {
        }
        function addToQueueFromItem() {
        }
        function queueEpisodicContainer() {
        }
    }

    QtObject {
        id: content
        property bool detailRowsBusy: false
        property var detailSeasons: null
        function loadDetailRowsNear() {
        }
        function loadDetailRows() {
        }
    }

    QtObject {
        id: home
        property var resumeItems: null
        property var nextUpItems: null
        property var latestLibraryRows: []
    }

    QtObject {
        id: settings
        property var settingsSchema: []
        property int subtitleLanguageIndex: 0
        property string subtitleAppearancePreset: ""
        property var values: ({
                                  "playback/showVolumeSlider": true
                              })
        property int audioDelayMs: 0
        property string audioDelayTargetLabel: "Global"
        property var activeAudioFilterNames: []
        property bool nightModeEnabled: false
        property bool nightModeAvailable: true
        property bool playerControlTooltipsEnabled: true
        property string redButtonAction: ""
        property string greenButtonAction: ""
        property string yellowButtonAction: ""
        property string blueButtonAction: ""
        function setNightModeEnabled(enabled) {
            nightModeEnabled = enabled
        }
        function setAudioDelayMs(ms) {
            audioDelayMs = ms
        }
        function completePlayerControlTooltipSession() {
        }
    }

    QtObject {
        id: capabilities
        property bool liveTv: true
        property bool streamQuality: true
        property bool segments: true
        property bool groupPlayback: false
    }

    QtObject {
        id: group
        property bool enabled: false
        property bool waitingForPlayback: false
        property bool followsGroup: true
        property real pendingSeekSeconds: -1
        property string groupState: ""
        property string groupStateReason: ""
        property string repeatMode: "RepeatNone"
        property bool shuffled: false
        property bool ignoreWait: false
        property bool busy: false
        property string groupId: ""
        property string groupName: ""
        property var groups: []
        property var seeks: []
        property var pauseRequests: []
        function requestPause(paused) {
            pauseRequests.push(paused)
        }
        function requestTogglePause() {
            pauseRequests.push("toggle")
        }
        function requestSeek(seconds) {
            seeks = seeks.concat([seconds])
        }
        signal groupChanged
        function refreshGroups() {
        }
    }

    QtObject {
        id: nativeWindow
        property bool fullScreen: false
        property bool hdrOutput: false
        property real hdrSdrWhiteNits: 203
        property int overlayX: 0
        property int overlayY: 0
        property int overlayWidth: 0
        property int overlayHeight: 0
        property real systemMemoryBytes: 0
        function toggleFullScreen() {
            fullScreen = !fullScreen
        }
        function setTitlebarVisible(visible) {
        }
    }

    QtObject {
        id: player
        property bool localPlaylist: false
        property bool hdrPlayback: false
        property int subtitleBottomClearance: 0
        property var subtitleSideClearance: [0, Qt.size(0, 0)]
        function setSubtitleSideClearance(panelWidth, backButton) {
            subtitleSideClearance = [panelWidth, backButton]
        }
        property rect subtitleMenu
        function setSubtitleBottomClearance(clearancePx, menu) {
            subtitleMenu = menu
            subtitleBottomClearance = clearancePx
        }
        property bool embeddedVideoOutput: false
        property double videoAspect: 16 / 9
        property var videoInsets: [0, 0, 0]
        function setVideoInsets(top, right, bottom) {
            videoInsets = [top, right, bottom]
        }
        property bool sessionActive: true
        property bool fileLoaded: true
        property bool live: false
        property bool seekable: true
        function seekAnchorSeconds() {
            return positionSeconds
        }
        function seekBack() {
            positionSeconds -= 10
        }
        function seekForward() {
            positionSeconds += 10
        }
        property bool paused: false
        property bool buffering: false
        property bool bufferingShown: false
        property bool seeking: false
        property bool backAllowed: true
        property string mediaKind: "video"
        property string title: "Horizon Drift"
        property string errorText: ""
        property string playbackMethod: "Direct play"
        property bool pictureModeAvailable: true
        property string pictureMode: "fit"
        property var subtitleTracks: ["Off", "English (English SDH) - Full Dialogue Subtitle Track - SRT",
            "Spanish - SRT"]
        property var audioTracks: ["English (English 5.1) - Movie Main Audio Track - AC3 5.1",
            "Japanese (Japanese Stereo) - Original Soundtrack - AAC 2.0"]
        property int selectedAudioIndex: 0
        property int selectedSubtitleIndex: 0
        property int secondarySubtitleIndex: 0
        property var chapters: [
            {
                "title": "Opening Credits",
                "start": 0
            },
            {
                "title": "Act I: The Arrival at Station Horizon",
                "start": 20
            },
            {
                "title": "Act II: Deep Space Drift",
                "start": 50
            }
        ]
        readonly property bool hasChapters: chapters.length > 1
        property int currentChapter: 0
        property bool trickplayAvailable: false
        property real volume: 100
        property bool muted: false
        property double positionSeconds: 15
        property double durationSeconds: 90
        property point bufferedRange: Qt.point(0, 0)
        property int samples: 0
        function requestBufferedRange() {
            ++samples
        }
        property double activeSegmentEndSeconds: 30
        property string activeSegmentType: "Intro"
        property real playbackSpeed: 1
        property real effectivePlaybackSpeed: 1
        property int subtitleDelayMs: 0
        property int fileAudioDelayMs: 0
        property int effectiveAudioDelayMs: 0
        property bool audioPassthroughEnabled: false
        property bool audioFilterBypassed: false
        property bool debugOsdVisible: false
        property double outputFps: 24
        property double containerFps: 24
        property int decoderDroppedFrames: 0
        property int outputDroppedFrames: 0
        property int delayedFrames: 0

        signal playbackStateChanged

        function releaseMpvKeys() {
        }
        function setPictureMode(mode) {
            pictureMode = mode
        }
        function selectSubtitle(idx) {
            selectedSubtitleIndex = idx
        }
        function canBeSecondSubtitle(index) {
            return true
        }
        function selectSecondarySubtitle(idx) {
            secondarySubtitleIndex = idx
        }
        function selectAudio(idx) {
            selectedAudioIndex = idx
        }
        function setFileAudioDelayMs(ms) {
            fileAudioDelayMs = ms
        }
        function setSubtitleDelayMs(ms) {
            subtitleDelayMs = ms
        }
        function setPlaybackSpeed(s) {
            playbackSpeed = s
            effectivePlaybackSpeed = s
        }
        function stepPlaybackSpeed(d) {
            playbackSpeed = Math.max(0.25, Math.min(4, playbackSpeed + d * 0.25))
            effectivePlaybackSpeed = playbackSpeed
            return playbackSpeed
        }
        function seek(s) {
            positionSeconds = s
        }
        function previewSeekBy(delta) {
            positionSeconds = Math.max(0, Math.min(durationSeconds, positionSeconds + delta))
        }
        function togglePause() {
            paused = !paused
        }
        function toggleMuted() {
            muted = !muted
        }
        function adjustVolume(delta) {
            volume = Math.max(0, Math.min(100, volume + delta))
        }
        function setVolume(v) {
            volume = v
        }
        function setLevelsForNow(v, silent) {
            volume = v
            muted = silent
        }
        signal titleReplaced
        signal seekRequested
        property int stopCalls: 0
        function stopWithReason() {
            ++stopCalls
        }
        function toggleDebugOsd() {
            debugOsdVisible = !debugOsdVisible
        }
        function trickplayForSeconds() {
            return {
                "available": false
            }
        }
    }

    QtObject {
        id: liveTv
        property bool hasPrevious: false
        property var previousChannel: ({})
        property bool waitingForChannels: false
        property int recalls: 0
        function lastChannel() {
            ++recalls
        }
        property var targetChannel: ({})
        property string pendingNumber: ""
        function offers(itemId) {
            return itemId === "mov-01"
        }
        signal numberNotFound(string number)
        function enterDigit(digit) {
            pendingNumber += digit
        }
        function enterSeparator() {
            pendingNumber += "."
        }
    }

    ListModel {
        id: playQueueOutline
        function rowForSourceRow(r) {
            return r
        }
        function sourceRowAt(r) {
            return r
        }
        function groupSpanAt() {
            return {
                "first": 0,
                "count": 1
            }
        }
        function toggleGroup() {
            return false
        }
    }

    QtObject {
        id: playQueue
        signal queueChanged
        property int count: 2
        property int currentIndex: 0
        property bool hasPlaylistItems: true
        property bool canGoPrevious: true
        property bool canGoNext: true
        property bool shuffled: false
        property string repeatMode: "RepeatNone"
        property var outline: playQueueOutline
        property var currentEntry: ({
                                        "movieId": "mov-01",
                                        "title": "Horizon Drift",
                                        "itemType": "Movie",
                                        "year": 2025,
                                        "director": "Sora Takahashi"
                                    })
    }

    QtObject {
        id: systemPerf
        property bool available: true
        property bool systemStatsAvailable: true
        property real systemCpuPercent: 10
        property real processCpuPercent: 5
        property real mpvCpuPercent: 2
        property real videoDecodeCpuPercent: 1
        property real audioDecodeCpuPercent: 0.5
        property real audioOutputCpuPercent: 0.5
        property real loadOne: 1
        property real loadFive: 1
        property real loadFifteen: 1
        property real processRssBytes: 104857600
        property real processAnonymousBytes: 52428800
        property real systemUsedBytes: 1073741824
        property real systemTotalBytes: 8589934592
        property real systemAvailableBytes: 7516192768
        function observe() {
        }
    }

    QtObject {
        id: inputLatency
        property bool enabled: false
        property real lastLatencyMs: 0
        property real worstLatencyMs: 0
        property real frameBudgetMs: 16.6
        property int lateCount: 0
        property int missedFrameCount: 0
        property int sampleCount: 0
        property string lastStage: ""
        property string lastRouteSample: ""
        function noteDelegate() {
        }
    }

    TestScreenshot {
        id: screenshot
    }

    Component {
        id: overlayComponent
        Pages.PlayerOverlayPage {
            width: testCase.width
            height: testCase.height
        }
    }

    Component {
        id: framedOverlayComponent
        Rectangle {
            property alias overlay: innerOverlay
            color: "#141820"
            Pages.PlayerOverlayPage {
                id: innerOverlay
                anchors.fill: parent
            }
        }
    }

    Component {
        id: diagnosticsComponent
        Shell.DiagnosticsOverlay {
            width: 1440
            height: 900
            route: "home"
        }
    }

    function initTestCase() {
        SurfaceFixture.install("Sources", sources)
        SurfaceFixture.install("App", app)
        SurfaceFixture.install("Content", content)
        SurfaceFixture.install("Home", home)
        SurfaceFixture.install("Settings", settings)
        SurfaceFixture.install("ProviderCapabilities", capabilities)
        SurfaceFixture.install("Group", group)
        SurfaceFixture.install("NativeWindow", nativeWindow)
        SurfaceFixture.install("Player", player)
        SurfaceFixture.install("LiveTv", liveTv)
        SurfaceFixture.install("PlayQueue", playQueue)
        SurfaceFixture.install("SystemPerformance", systemPerf)
        SurfaceFixture.install("InputLatency", inputLatency)
    }

    function init() {
        ThemeModule.Metrics.viewportWidth = 1440
        ThemeModule.Metrics.viewportHeight = 900
        ThemeModule.Metrics.zoomPercent = 100
        ThemeModule.Metrics.coarsePointer = false
        ThemeModule.Metrics.keyboardFocusActive = true
        const shrinks = testCase.width > 1440 || testCase.height > 900
        testCase.width = 1440
        testCase.height = 900
        // A large window can cover the display's own pointer. That pointer
        // leaves once the small window is shown, which would end the hover of
        // a simulated one: the second frame follows the compositor's answer.
        for (let frame = 0; shrinks && frame < 2; ++frame) {
            testCase.Window.window.update()
            verify(waitForRendering(testCase))
        }

        app.setSleepTimerMinutes(0)
        app.playingItemId = "mov-01"
        app.playbackTransition = false
        app.playbackRetrying = false
        app.hasOneShotFiles = false
        app.retryCalls = 0
        player.stopCalls = 0
        player.localPlaylist = false
        player.sessionActive = true
        capabilities.liveTv = true
        player.live = false
        player.seekable = true
        player.fileLoaded = true
        player.mediaKind = "video"
        player.title = "Horizon Drift"
        player.positionSeconds = 15
        player.bufferedRange = Qt.point(0, 0)
        player.samples = 0
        player.durationSeconds = 90
        player.activeSegmentEndSeconds = 30
        player.activeSegmentType = "Intro"
        player.chapters = [
                    {
                        "title": "Opening Credits",
                        "start": 0
                    },
                    {
                        "title": "Act I: The Arrival at Station Horizon",
                        "start": 20
                    },
                    {
                        "title": "Act II: Deep Space Drift",
                        "start": 50
                    }
                ]
        player.currentChapter = 0
        player.selectedAudioIndex = 0
        player.selectedSubtitleIndex = 0
        player.secondarySubtitleIndex = 0
        player.subtitleMenu = Qt.rect(0, 0, 0, 0)
        player.volume = 100
        player.muted = false
        player.audioPassthroughEnabled = false
        player.errorText = ""
        player.playbackSpeed = 1
        player.effectivePlaybackSpeed = 1
        player.debugOsdVisible = false
        liveTv.targetChannel = ({})
        liveTv.pendingNumber = ""
        liveTv.hasPrevious = false
        liveTv.previousChannel = ({})
        liveTv.waitingForChannels = false
        liveTv.recalls = 0
        playQueue.count = 2
        playQueue.canGoPrevious = true
        playQueue.canGoNext = true
        app.queueSteps = 0
        playQueue.shuffled = false
        capabilities.groupPlayback = false
        group.enabled = false
        playQueue.currentEntry = {
            "movieId": "mov-01",
            "title": "Horizon Drift",
            "itemType": "Movie",
            "year": 2025,
            "director": "Sora Takahashi"
        }
        settings.playerControlTooltipsEnabled = true
        settings.nightModeEnabled = false
        settings.nightModeAvailable = true
    }

    function rectIn(item, ancestor) {
        const origin = item.mapToItem(ancestor, 0, 0)
        return Qt.rect(origin.x, origin.y, item.width, item.height)
    }

    function rectsIntersect(a, b) {
        return a.width > 0 && a.height > 0 && b.width > 0 && b.height > 0 && a.x < b.x + b.width - 0.5 && a.x + a.width
                > b.x + 0.5 && a.y < b.y + b.height - 0.5 && a.y + a.height > b.y + 0.5
    }

    function test_menusAnchorToPressedButtonAboveSeekBarAndMiddleElide() {
        for (const vp of [
                 {
                     "w": 1440,
                     "h": 900
                 },
                 {
                     // Short and wide: the overlay's scale is at its smallest here.
                     w: 1280,
                     h: 600
                 },
                 {
                     "w": 915,
                     "h": 412
                 },
                 {
                     w: 915,
                     h: 412,
                     zoom: 150
                 },
                 {
                     w: 1280,
                     h: 720,
                     zoom: 150
                 },
                 {
                     w: 915,
                     h: 288,
                     zoom: 150
                 }
             ]) {
            ThemeModule.Metrics.zoomPercent = vp.zoom || 100
            ThemeModule.Metrics.viewportWidth = vp.w
            ThemeModule.Metrics.viewportHeight = vp.h
            testCase.width = vp.w
            testCase.height = vp.h
            const overlay = createTemporaryObject(overlayComponent, testCase)
            verify(overlay)
            overlay.controlsVisible = true
            verify(waitForPolish(overlay.Window.window))

            const bar = Utils.find(overlay, it => it.objectName === "playerTransportBar")
            const seekBar = Utils.find(overlay, it => it.objectName === "playerSeekBar")
            const menuPanel = Utils.find(overlay, it => it.objectName === "playerOptionMenu")
            verify(bar && seekBar && menuPanel)

            for (const kind of ["subtitles", "audio", "debug"]) {
                overlay.openMenu(kind)
                tryVerify(() => menuPanel.visible && menuPanel.width > 0 && menuPanel.height > 0)
                verify(waitForPolish(overlay.Window.window))

                const btn = bar.actionTarget(kind)
                verify(btn && btn.visible, "trigger button visible for " + kind + " at " + vp.w + "x" + vp.h)
                const btnRect = rectIn(btn, overlay)
                const menuRect = rectIn(menuPanel, overlay)
                const seekRect = rectIn(seekBar, overlay)

                const menuCenterX = menuRect.x + menuRect.width / 2
                const clampedLeft = menuRect.x <= overlay.dp(16) + 1.5
                const clampedRight = menuRect.x + menuRect.width >= overlay.width - overlay.dp(16) - 1.5
                verify((menuCenterX >= btnRect.x - 1 && menuCenterX <= btnRect.x + btnRect.width + 1) || clampedLeft
                       || clampedRight, kind + " menu center " + menuCenterX + " outside button [" + btnRect.x + ", " + (
                           btnRect.x + btnRect.width) + "] at " + vp.w + "x" + vp.h)
                verify(menuRect.y + menuRect.height <= seekRect.y + 1, kind + " menu bottom " + (menuRect.y
                                                                                                 + menuRect.height)
                       + " overlaps seekBar top " + seekRect.y + " at " + vp.w + "x" + vp.h)
                verify(!rectsIntersect(menuRect, btnRect), kind + " menu hides its own trigger button at " + vp.w + "x"
                       + vp.h)
                verify(menuRect.x >= 0 && menuRect.x + menuRect.width <= overlay.width + 1, kind
                       + " menu overflows horizontally at " + vp.w + "x" + vp.h)

                if (kind === "audio" && vp.w === 1440) {
                    const rowLabel = Utils.find(menuPanel, it => it.visible && it.text && String(it.text).indexOf(
                                                                     "English 5.1") >= 0)
                    verify(rowLabel, "audio row label found")
                    compare(rowLabel.elide, Text.ElideMiddle, "dropdown rows must elide in the middle")
                }
                if (kind === "debug" && vp.zoom && vp.w === 915) {
                    const list = Utils.list(menuPanel)
                    verify(list.height > 0 && list.contentHeight > list.height)
                    list.currentIndex = list.count - 1
                    tryVerify(() => list.contentY > 0)
                }
                if (kind === "debug" && vp.w >= 1280) {
                    const speedLabel = Utils.find(menuPanel, it => it.visible && it.text === "Playback speed")
                    verify(speedLabel, "Playback speed label found")
                    const speedRow = Utils.find(menuPanel, it => it.visible && it.stepperVisible === true)
                    verify(speedRow && !speedRow.stepperStacked, "A wide window keeps the speed buttons on the line")
                    verify(!speedLabel.truncated, "Playback speed must not truncate at " + vp.w + ": "
                           + speedLabel.width + " of " + speedLabel.implicitWidth)
                }
            }
            overlay.destroy()
        }
    }

    function test_signWhileOutOfData() {
        const overlay = createTemporaryObject(overlayComponent, testCase)
        const sign = Utils.find(overlay, it => it.objectName === "playbackBusyBadge")
        verify(!sign.visible)
        player.bufferingShown = true
        verify(sign.visible)
        compare(sign.message, "Buffering…")
        app.busy = true
        app.busyText = "Changing quality…"
        compare(sign.message, "Changing quality…", "what the viewer asked for comes first")
        app.busy = false
        app.busyText = ""
        player.bufferingShown = false
        verify(!sign.visible)
    }

    function test_groupSeekShowsWhoIsSlow() {
        capabilities.groupPlayback = group.enabled = player.paused = player.seeking = true
        group.groupState = "Waiting"
        group.groupStateReason = "Seek"
        try {
            const overlay = createTemporaryObject(overlayComponent, testCase)
            const sign = findChild(overlay, "playbackBusyBadge")
            tryVerify(() => sign.visible)
            compare(sign.message, "Buffering…")
            player.seeking = false
            compare(sign.message, "Waiting for the group")
            player.buffering = true
            group.groupStateReason = "Buffer"
            compare(sign.message, "Buffering…")
            player.buffering = false
            group.waitingForPlayback = true
            compare(sign.message, "Waiting for the group")
        } finally {
            player.paused = player.buffering = player.seeking = group.waitingForPlayback = false
            group.groupState = group.groupStateReason = ""
        }
    }

    function test_groupWaitSharesThePlaybackSign() {
        capabilities.groupPlayback = group.enabled = group.waitingForPlayback = player.paused = true
        group.groupState = "Waiting"
        group.groupStateReason = "Buffer"
        try {
            const overlay = createTemporaryObject(overlayComponent, testCase)
            const sign = findChild(overlay, "playbackBusyBadge")
            verify(!sign.visible && !overlay.syncPlayWaiting)
            wait(250)
            verify(!sign.visible, "brief seeks stay quiet")
            tryVerify(() => sign.visible && sign.waiting)
            compare(sign.message, "Waiting for the group")
            player.bufferingShown = true
            verify(!sign.waiting)
            compare(sign.message, "Buffering…")
            app.playProblem = {
                itemId: "mov-01"
            }
            verify(!sign.visible)
            app.playProblem = {}
            player.bufferingShown = group.waitingForPlayback = false
            group.groupStateReason = "Seek"
            verify(sign.visible && sign.waiting, "a group seek waits for every member to arrive")
            compare(sign.message, "Waiting for the group")
            group.groupState = "Paused"
            group.groupStateReason = "Pause"
            tryVerify(() => sign.visible)
            compare(sign.message, "Group paused")
            group.groupStateReason = "Ready"
            compare(sign.message, "Group paused")
            group.groupStateReason = ""
            compare(sign.message, "Group paused")
            group.followsGroup = false
            verify(!sign.visible)
            group.groupState = "Waiting"
            group.groupStateReason = "Seek"
            wait(600)
            verify(!overlay.syncPlayWaiting && !sign.visible, "another film is playing here")
        } finally {
            player.paused = player.bufferingShown = group.waitingForPlayback = false
            app.playProblem = {}
            group.followsGroup = true
            group.groupState = group.groupStateReason = ""
        }
    }

    function test_groupThumbFollowsPendingSeek() {
        capabilities.groupPlayback = group.enabled = true
        const overlay = createTemporaryObject(overlayComponent, testCase)
        overlay.showControls("timeline")
        group.pendingSeekSeconds = 75
        compare(overlay.positionSeconds(), 75)
        group.pendingSeekSeconds = -1
        compare(overlay.positionSeconds(), player.positionSeconds)
    }

    function test_seekWhileGroupPaused() {
        capabilities.groupPlayback = group.enabled = player.paused = true
        group.groupState = "Paused"
        try {
            const overlay = createTemporaryObject(overlayComponent, testCase)
            const sign = findChild(overlay, "playbackBusyBadge")
            tryVerify(() => sign.visible)
            compare(sign.message, "Group paused")
            group.groupStateReason = "Seek"
            group.groupState = "Waiting"
            verify(!sign.visible && !overlay.syncPlayWaiting)
            player.seeking = true
            wait(250)
            verify(!sign.visible)
            tryVerify(() => sign.visible)
            compare(sign.message, "Buffering…")
            player.seeking = false
            group.groupState = "Paused"
            verify(!sign.visible)
            tryVerify(() => sign.visible)
            compare(sign.message, "Group paused")
        } finally {
            player.paused = player.seeking = false
            group.groupState = group.groupStateReason = ""
        }
    }

    function test_groupPauseFades_data() {
        return [
                    {
                        tag: "video"
                    },
                    {
                        tag: "audio"
                    }
                ]
    }

    function test_groupPauseFades(data) {
        capabilities.groupPlayback = group.enabled = player.paused = true
        player.mediaKind = data.tag
        group.groupState = "Waiting"
        group.groupStateReason = "Pause"
        try {
            const overlay = createTemporaryObject(overlayComponent, testCase)
            compare(overlay.audioOnly, data.tag === "audio")
            overlay.controlsVisible = overlay.audioOnly
            const sign = findChild(overlay, "playbackBusyBadge")
            wait(200)
            verify(!sign.visible)
            tryVerify(() => sign.visible)
            compare(sign.message, "Group paused")
            group.groupState = "Paused"
            group.groupStateReason = "Ready"
            wait(2000)
            verify(sign.visible)
            tryVerify(() => !sign.visible, 3000)
            if (overlay.audioOnly) {
                verify(overlay.controlsVisible)
                return
            }
            overlay.controlsVisible = true
            verify(sign.visible)
            overlay.controlsVisible = false
            verify(!sign.visible)
        } finally {
            player.mediaKind = "video"
            player.paused = false
            group.groupState = group.groupStateReason = ""
        }
    }

    function test_groupWaitFits() {
        const before = [Platform.isTV, Platform.touchscreen, Platform.hasDesktopPointer]
        capabilities.groupPlayback = group.enabled = group.waitingForPlayback = player.paused = true
        try {
            for (const [name, w, h] of [["phone", 412, 915], ["landscape", 915, 412], ["tablet", 1024, 768], ["fold", 768,
                                                                                                              884], ["desktop",
                                                                                                                     1280, 800],
                                        ["tv", 1920, 1080]]) {
                Platform.isTV = name === "tv"
                Platform.hasDesktopPointer = name === "desktop"
                Platform.touchscreen = !Platform.isTV && !Platform.hasDesktopPointer
                for (const zoom of [100, 150]) {
                    timeProfile(w, h, zoom)
                    const frame = createTemporaryObject(framedOverlayComponent, testCase, {
                                                            width: w,
                                                            height: h
                                                        })
                    frame.overlay.controlsVisible = true
                    const ground = findChild(frame, "playbackBusyGround")
                    tryVerify(() => ground.visible)
                    const label = Utils.find(ground, it => it.text === "Waiting for the group")
                    if (Platform.isTV)
                        verify(label.font.pixelSize >= 24)
                    const hud = findChild(frame, "playerHud")
                    verify(waitForPolish(frame.Window.window))
                    verify(ground.visible && hud.visible && !label.truncated && label.lineCount === 1, name + zoom)
                    const bottom = ground.mapToItem(frame, 0, ground.height).y
                    verify(bottom <= h * 0.63 && bottom <= findChild(frame, "playerHudColumn").mapToItem(frame, 0, 0).y,
                           name + zoom + " at " + bottom)
                    screenshot.save(testCase, frame, "group-" + name + "-" + zoom)
                    const back = findChild(frame, "playerBackButton")
                    verify(frame.overlay.noticeLeft >= back.mapToItem(frame, back.width, 0).x)
                    const notice = Qt.rect(w - 180, frame.overlay.noticeTop + PlayerTheme.Metrics.pageMarginPx, 160,
                                           PlayerTheme.Metrics.controlHeightPx)
                    frame.overlay.notice = notice
                    verify(waitForPolish(frame.Window.window))
                    const right = ground.mapToItem(frame, ground.width, 0)
                    verify(ground.visible && (right.y >= notice.y + notice.height || right.x <= notice.x), name + zoom)
                    group.followsGroup = false
                    const metadata = Utils.find(frame, it => it.text === frame.overlay.overlayMetadataText)
                    verify(metadata.visible, "metadata survives a short window when playing alone")
                    group.followsGroup = true
                    frame.destroy()
                }
            }
        } finally {
            player.paused = group.waitingForPlayback = false
            Platform.isTV = before[0]
            Platform.touchscreen = before[1]
            Platform.hasDesktopPointer = before[2]
            timeProfile(1440, 900, 100)
            PlayerTheme.Metrics.keyboardFocusActive = true
        }
    }

    function test_busyTextHasItsOwnGround_data() {
        return [
                    {
                        tag: "phone",
                        width: 320,
                        height: 640
                    },
                    {
                        tag: "desktop",
                        width: 1280,
                        height: 720
                    },
                    {
                        tag: "tv",
                        width: 1920,
                        height: 1080
                    }
                ]
    }

    function test_busyTextHasItsOwnGround(data) {
        const overlay = createTemporaryObject(overlayComponent, testCase, {
                                                  width: data.width,
                                                  height: data.height
                                              })
        const ground = Utils.find(overlay, it => it.objectName === "playbackBusyGround")
        app.busy = true
        verify(!ground.visible, "nothing to say, nothing shown")
        for (const text of ["Buffering…", "Trying a compatible server stream…"]) {
            app.busyText = text
            verify(ground.visible)
            const label = Utils.find(ground, it => it.text === text)
            const left = label.mapToItem(ground, 0, 0)
            verify(left.x > 0 && left.y > 0 && left.x + label.width < ground.width && left.y + label.height
                   < ground.height, "the dark ground reaches past the text on every side")
            verify(label.paintedWidth <= label.width + 1)
            const place = ground.mapToItem(overlay, 0, 0)
            verify(place.x >= 0 && place.x + ground.width <= overlay.width, "all of it is on the screen")
        }
        app.busy = false
        app.busyText = ""
    }

    function test_chapterButtonsUseTheirTooltip() {
        const overlay = createTemporaryObject(overlayComponent, testCase)
        overlay.showControls("actions")
        const bar = findChild(overlay, "playerTransportBar")
        tryVerify(() => !!bar.actionTarget("prevChapter"))
        compare(bar.actionTarget("prevChapter").badge, "")
        compare(bar.actionTarget("nextChapter").badge, "")
    }

    function test_chapterFocusDuringRestart() {
        const overlay = createTemporaryObject(overlayComponent, testCase)
        overlay.showControls("actions")
        overlay.actionIndex = overlay.barActions.indexOf("chapters")
        overlay.openChaptersPanel()
        const list = Utils.find(overlay, it => it.objectName === "chapterList")
        tryVerify(() => list.activeFocus)
        list.currentIndex = 2
        capabilities.streamQuality = true
        overlay.openMenu("debug")
        chooseSetting(overlay, "quality")
        overlay.closeMenu()
        tryVerify(() => list.activeFocus)
        compare(list.currentIndex, 2)
        player.fileLoaded = false
        player.playbackStateChanged()
        verify(overlay.chaptersPanelVisible)
        compare(overlay.barActions[overlay.actionIndex], "chapters")
        player.fileLoaded = true
        player.playbackStateChanged()
        verify(overlay.chaptersPanelVisible)
        compare(list.currentIndex, 2)
        verify(list.activeFocus)
        const chapters = player.chapters
        overlay.openMenu("debug")
        player.chapters = []
        verify(!overlay.chaptersPanelVisible)
        player.chapters = chapters
        overlay.openMenu("subtitles")
        overlay.closeMenu()
        verify(!overlay.chaptersPanelVisible, "a forgotten row must not open the panel later")
    }

    function test_endedSkipCardReturnsToTimeline() {
        const overlay = createTemporaryObject(overlayComponent, testCase)
        overlay.showControls("skip")
        verify(overlay.segmentPromptVisible)
        player.activeSegmentEndSeconds = 0
        verify(!overlay.segmentPromptVisible)
        compare(overlay.focusZone, "timeline")
    }

    function test_reconnectRestoresOnlySameItemChapterFocus() {
        const overlay = createTemporaryObject(overlayComponent, testCase)
        const chapters = player.chapters
        const list = Utils.find(overlay, it => it.objectName === "chapterList")
        for (const same of [true, false]) {
            overlay.openChaptersPanel()
            tryVerify(() => list.activeFocus)
            list.currentIndex = 2
            app.playbackTransition = true
            player.sessionActive = false
            player.chapters = []
            overlay.visible = false
            wait(1)
            if (!same)
                app.playingItemId = "mov-02"
            overlay.visible = true
            player.sessionActive = true
            app.playbackTransition = false
            player.chapters = chapters
            wait(1)
            compare(overlay.chaptersPanelVisible, same)
            if (same) {
                tryVerify(() => list.activeFocus)
                compare(list.currentIndex, 2)
            }
        }
    }

    function test_queueMoveUndoneWhenPanelHidden() {
        const overlay = createTemporaryObject(overlayComponent, testCase)
        const queue = Utils.find(overlay, it => typeof it.beginGrab === "function")
        for (const target of ["audio", "browse", "reset"]) {
            overlay.openQueuePanel()
            verify(queue.beginGrab(0))
            verify(queue.previewMoveTo(1))
            compare(app.movedTo, 1)
            if (target === "audio")
                overlay.openMenu("audio")
            else if (target === "browse")
                overlay.openBrowsePanel()
            else
                overlay.resetForVisibility()
            verify(!queue.reordering)
            compare(app.movedTo, 0)
        }
    }

    function test_browseHoldStopsAtFirstRow() {
        const overlay = createTemporaryObject(overlayComponent, testCase)
        overlay.openQueuePanel()
        overlay.openBrowsePanel()
        tryVerify(() => overlay.browsePanel && overlay.browsePanel.visible)
        const list = Utils.find(overlay.browsePanel, it => it.moveRow !== undefined)
        tryVerify(() => list && list.count >= 2 && list.currentRow())
        verify(overlay.routeKey(Qt.Key_Down, "press", false))
        compare(list.currentIndex, 1)
        verify(overlay.routeKey(Qt.Key_Up, "press", false))
        verify(overlay.routeKey(Qt.Key_Up, "press", true))
        compare(list.currentIndex, 0)
        verify(overlay.browsePanelVisible)
        verify(overlay.routeKey(Qt.Key_Up, "release", false))
        verify(overlay.routeKey(Qt.Key_Up, "press", false))
        tryCompare(overlay, "browsePanelVisible", false)
    }

    function test_browseSurvivesMenuAndHiddenSkipLosesFocus() {
        const overlay = createTemporaryObject(overlayComponent, testCase)
        overlay.showControls("skip")
        verify(overlay.segmentPromptVisible)
        overlay.openMenu("audio")
        compare(overlay.focusZone, "actions")
        overlay.closeMenu()
        overlay.openQueuePanel()
        overlay.openBrowsePanel()
        tryVerify(() => overlay.browsePanel && overlay.browsePanel.visible)
        const surface = Utils.find(overlay.browsePanel, it => it.levels !== undefined)
        surface.push({
                         kind: "items",
                         title: "Folder",
                         model: []
                     })
        overlay.openMenu("audio")
        overlay.closeMenu()
        overlay.openQueuePanel()
        overlay.openBrowsePanel()
        const restored = Utils.find(overlay.browsePanel, it => it.levels !== undefined)
        compare(restored.levels.length, 2)
        compare(restored.level.title, "Folder")
    }

    function test_sideSheetsReserveControlColumnOpaqueGroundAndBrowseClose() {
        const overlay = createTemporaryObject(overlayComponent, testCase)
        verify(overlay)
        overlay.controlsVisible = true
        verify(waitForPolish(overlay.Window.window))

        const hud = Utils.find(overlay, it => it.objectName === "playerHud")
        const seekBar = Utils.find(overlay, it => it.objectName === "playerSeekBar")
        const bar = Utils.find(overlay, it => it.objectName === "playerTransportBar")
        verify(hud && seekBar && bar)

        // 1. Queue sheet
        overlay.openQueuePanel()
        tryVerify(() => overlay.queuePanelVisible)
        verify(waitForPolish(overlay.Window.window))
        const queueSurface = Utils.find(overlay, it => it.objectName === "queuePanelSurface")
        verify(queueSurface && queueSurface.visible, "queuePanelSurface found")
        compare(queueSurface.baseColor, ThemeModule.Theme.bgPanel, "queue sheet uses opaque Theme.bgPanel")
        verify(!rectsIntersect(rectIn(hud, overlay), rectIn(queueSurface, overlay)), "HUD intersects Queue sheet")
        verify(!overlay.segmentPromptVisible, "Skip intro hidden while Queue sheet is open")
        const addBtn = Utils.find(overlay, it => it.text === "Add to queue" && it.kind !== undefined)
        verify(addBtn, "Add to queue button found")
        compare(addBtn.kind, "secondary", "Add to queue button must be secondary, not accent fill")

        // 2. Browse sheet ("Add to queue")
        overlay.openBrowsePanel()
        tryVerify(() => overlay.browsePanelVisible && overlay.browsePanel && overlay.browsePanel.visible)
        verify(waitForPolish(overlay.Window.window))
        const browseSurface = Utils.find(overlay.browsePanel, it => it.objectName === "browsePanelSurface")
        verify(browseSurface && browseSurface.visible, "browsePanelSurface found")
        compare(browseSurface.baseColor, ThemeModule.Theme.bgPanel, "browse sheet uses opaque Theme.bgPanel")
        verify(!rectsIntersect(rectIn(hud, overlay), rectIn(browseSurface, overlay)), "HUD intersects Browse sheet")
        verify(!overlay.segmentPromptVisible, "Skip intro hidden while Browse sheet is open")
        const browseClose = Utils.find(overlay.browsePanel, it => it.objectName === "browseCloseButton")
        verify(browseClose && browseClose.visible, "Browse sheet has a pointer close button")
        // This click does not arrive on the Windows CI machine, probably because
        // its screen is narrower than this window. Other tests click there.
        if (Qt.platform.os === "windows")
            browseClose.clicked()
        else
            mouseClick(browseClose, browseClose.width / 2, browseClose.height / 2)
        tryCompare(overlay, "browsePanelVisible", false)

        overlay.closeQueuePanel()
        tryCompare(overlay, "queuePanelVisible", false)

        // 3. Chapters sheet
        overlay.openChaptersPanel()
        tryVerify(() => overlay.chaptersPanelVisible)
        verify(waitForPolish(overlay.Window.window))
        const chaptersSurface = Utils.find(overlay, it => it.objectName === "chaptersPanelSurface")
        verify(chaptersSurface && chaptersSurface.visible, "chaptersPanelSurface found")
        compare(chaptersSurface.baseColor, ThemeModule.Theme.bgPanel, "chapters sheet uses opaque Theme.bgPanel")
        verify(!rectsIntersect(rectIn(hud, overlay), rectIn(chaptersSurface, overlay)), "HUD intersects Chapters sheet")
        verify(!overlay.segmentPromptVisible, "Skip intro hidden while Chapters sheet is open")
    }

    function test_previousChannelInPlayerMenu() {
        const overlay = createTemporaryObject(overlayComponent, testCase)
        const previous = () => overlay.debugOptions.findIndex(o => o.action === "lastChannel")
        player.live = true
        compare(previous(), -1)
        liveTv.hasPrevious = true
        liveTv.previousChannel = {
            channelNumber: "5",
            title: "Horizon"
        }
        overlay.openMenu("debug")
        verify(previous() >= 0)
        compare(overlay.menuDetail(previous()), "5 · Horizon")
        verify(!findChild(overlay, "playerLiveBanner").visible, "the channel banner must not cover the menu")
        overlay.activateMenuItem(previous())
        compare(liveTv.recalls, 1)
        player.live = false
        compare(previous(), -1)
    }

    function test_liveChannelOffersNoSpeedRepeatOrShuffle() {
        const overlay = createTemporaryObject(overlayComponent, testCase)
        const offered = () => ["speed", "repeat", "shuffle"].filter(action => overlay.debugOptions.some(o => o.action
                                                                                                             === action))
        compare(offered(), ["speed", "repeat", "shuffle"])
        verify(overlay.playbackSpeedShortcutsEnabled)
        player.live = true
        compare(offered(), [])
        verify(!overlay.playbackSpeedShortcutsEnabled && !overlay.shuffleAvailable)
    }

    function test_channelKeyWaitsForTheLineup() {
        const overlay = createTemporaryObject(overlayComponent, testCase)
        player.live = true
        overlay.controlsVisible = false
        const banner = findChild(overlay, "playerLiveBanner")
        const waiting = findChild(banner, "liveWaiting")
        tryVerify(() => !banner.visible, 6000)
        liveTv.waitingForChannels = true
        verify(banner.visible && waiting.visible)
        compare(waiting.text, "Loading channels…")
        liveTv.waitingForChannels = false
        verify(!banner.visible)
    }

    function test_liveSessionClearsBackButtonAndHidesDurationAndEndsAt() {
        const now = Date.now()
        player.live = true
        player.title = "Spool News HD"
        player.durationSeconds = 6
        player.positionSeconds = 1
        player.chapters = []
        liveTv.targetChannel = {
            "channelNumber": "101",
            "title": "Spool News HD",
            "airingTitle": "Global Evening Briefing",
            "airingStartMs": now - 20 * 60 * 1000,
            "airingEndMs": now + 40 * 60 * 1000
        }

        const overlay = createTemporaryObject(overlayComponent, testCase)
        verify(overlay)
        overlay.controlsVisible = true
        verify(waitForPolish(overlay.Window.window))

        const backBtn = Utils.find(overlay, it => it.objectName === "playerBackButton")
        const banner = Utils.find(overlay, it => it.objectName === "playerLiveBanner")
        const seekBar = Utils.find(overlay, it => it.objectName === "playerSeekBar")
        const durationLabel = Utils.find(seekBar, it => it.objectName === "seekDurationLabel")
        verify(backBtn && banner && seekBar && durationLabel)
        verify(backBtn.visible && banner.visible)
        verify(!rectsIntersect(rectIn(backBtn, overlay), rectIn(banner, overlay)),
               "Live banner must not intersect Back button")
        compare(durationLabel.text, overlay.liveUntil, "only the programme end belongs on a live bar")
        verify(durationLabel.text.indexOf("until") >= 0, "Live bar with programme times shows until: "
               + durationLabel.text)
        compare(overlay.overlayTitle, "Global Evening Briefing", "Live title line shows programme title")

        // Without guide data the elapsed clock stays, with no duration or duplicate title.
        liveTv.targetChannel = {
            "channelNumber": "101",
            "title": "Spool News HD",
            "airingTitle": "",
            "airingStartMs": 0,
            "airingEndMs": 0
        }
        verify(seekBar.visible)
        compare(Utils.find(seekBar, it => it.objectName === "seekPositionLabel").text, "0:01")
        compare(durationLabel.text, "")
        compare(overlay.overlayTitle, "", "Live title line is empty when no programme title")
        liveTv.targetChannel = {}
        verify(!findChild(banner, "liveChannelName").visible, "a blank channel name takes no space")
    }

    function liveOverlay(seekable) {
        player.live = true
        player.seekable = seekable
        player.activeSegmentEndSeconds = 0
        player.chapters = []
        const now = Date.now()
        liveTv.targetChannel = {
            title: "Spool News HD",
            airingTitle: "News",
            airingStartMs: now - 60000,
            airingEndMs: now + 120000
        }
        const overlay = createTemporaryObject(overlayComponent, testCase)
        verify(overlay)
        overlay.hideControls()
        return overlay
    }

    function test_liveSubchannelNumber() {
        const overlay = liveOverlay(false)
        for (const key of [Qt.Key_1, Qt.Key_1, Qt.Key_Period, Qt.Key_1])
            verify(overlay.routeKey(key, "press", false, Qt.NoModifier))
        compare(liveTv.pendingNumber, "11.1")
    }

    function test_liveSeekableKeysButtonsAndRemoteReadout() {
        const overlay = liveOverlay(true)
        compare(overlay.actionIcon("back"), "replay_10")
        compare(overlay.actionIcon("forward"), "forward_10")
        verify(overlay.canPreviewSeek())
        verify(overlay.routeKey(Qt.Key_Right, "press", false, Qt.NoModifier))
        verify(overlay.scrubbing)
        compare(overlay.focusZone, "timeline")
        const label = Utils.find(overlay, it => it.objectName === "seekPositionLabel")
        compare(label.text, "Elapsed 0:25")
        verify(overlay.routeKey(Qt.Key_Right, "release", false, Qt.NoModifier))
        compare(player.positionSeconds, 25)
        overlay.showControls("actions")
        for (const action of ["back", "forward"]) {
            overlay.actionIndex = overlay.barActions.indexOf(action)
            verify(overlay.actionIndex >= 0)
            overlay.activateAction()
            compare(player.positionSeconds, action === "back" ? 15 : 25)
        }
        overlay.routeKey(Qt.Key_Up, "release", false, Qt.NoModifier)
        compare(overlay.focusZone, "timeline")
        overlay.showRemoteSeekPreview(45, true)
        compare(label.text, "Elapsed 0:45")
        player.seekable = false
        compare(overlay.focusZone, "actions")
    }

    function test_liveNotSeekableSkipsTimeline() {
        const overlay = liveOverlay(false)
        verify(!overlay.canPreviewSeek())
        verify(!overlay.barActions.includes("back") && !overlay.barActions.includes("forward"))
        player.fileLoaded = false
        verify(overlay.barActions.includes("back") && overlay.barActions.includes("forward"),
               "the row keeps its shape while a channel loads")
        player.fileLoaded = true
        overlay.routeKey(Qt.Key_Down, "release", false, Qt.NoModifier)
        compare(overlay.focusZone, "actions")
        compare(overlay.barActions[overlay.actionIndex], "pause")
        overlay.routeKey(Qt.Key_Up, "release", false, Qt.NoModifier)
        compare(overlay.focusZone, "back")
        overlay.showControls("timeline")
        compare(overlay.focusZone, "actions")
    }

    function test_programmeEndClearsBarAndBanner() {
        const overlay = liveOverlay(false)
        overlay.showControls("actions")
        const end = Utils.find(overlay, it => it.objectName === "seekDurationLabel")
        const airing = Utils.find(overlay, it => it.objectName === "liveAiringTitle")
        liveTv.targetChannel = Object.assign({}, liveTv.targetChannel, {
                                                 airingEndMs: Date.now() + 200
                                             })
        verify(end.text.includes("until") && airing.text.includes("until"))
        tryCompare(end, "text", "", 2000)
        verify(!airing.text.includes("until"))
        compare(Utils.find(overlay, it => it.objectName === "seekPositionLabel").text, "0:15")
        compare(Utils.find(overlay, it => it.objectName === "playerSeekBar").ratio, 0)
    }

    function test_audioQueueEnds() {
        player.mediaKind = "audio"
        playQueue.canGoPrevious = false
        const overlay = createTemporaryObject(overlayComponent, testCase)
        verify(overlay)
        overlay.showControls("actions")
        const bar = Utils.find(overlay, it => it.objectName === "playerTransportBar")
        tryVerify(() => bar.actionTarget("prevQueue") && bar.actionTarget("nextQueue"))
        compare(bar.actionTarget("prevQueue").enabled, false)
        compare(bar.actionTarget("nextQueue").enabled, true)
        verify(!overlay.barActions.includes("prevQueue"))
        overlay.actionIndex = overlay.barActions.indexOf("prevQueue")
        overlay.activateAction()
        compare(app.queueSteps, 0)
        playQueue.canGoPrevious = true
        playQueue.canGoNext = false
        compare(bar.actionTarget("prevQueue").enabled, true)
        compare(bar.actionTarget("nextQueue").enabled, false)
        verify(!overlay.barActions.includes("nextQueue"))
        overlay.actionIndex = overlay.barActions.indexOf("nextQueue")
        overlay.activateAction()
        compare(app.queueSteps, 0)
        overlay.actionIndex = overlay.barActions.indexOf("prevQueue")
        overlay.activateAction()
        compare(app.queueSteps, -1)
    }

    function test_audioModeHasNoEpBadgeNoFullscreenAndChaptersOnlyWhenPresent() {
        player.mediaKind = "audio"
        player.chapters = []
        playQueue.currentEntry = {
            "movieId": "aud-01",
            "title": "Prelude for Rain",
            "itemType": "Audio"
        }

        const overlay = createTemporaryObject(overlayComponent, testCase)
        verify(overlay)
        overlay.controlsVisible = true
        waitForRendering(overlay)

        verify(overlay.utilityActions.indexOf("chapters") < 0, "song without chapters must not offer chapters action")
        verify(overlay.utilityActions.indexOf("fullscreen") < 0, "audio mode must not offer fullscreen action")

        const bar = Utils.find(overlay, it => it.objectName === "playerTransportBar")
        const seekBar = Utils.find(overlay, it => it.objectName === "playerSeekBar")
        verify(bar && seekBar)
        const prevBtn = bar.actionTarget("prevQueue")
        const nextBtn = bar.actionTarget("nextQueue")
        verify(prevBtn && nextBtn)
        compare(prevBtn.badge, "", "audio prevQueue must not show EP badge")
        compare(nextBtn.badge, "", "audio nextQueue must not show EP badge")
        compare(Utils.find(seekBar, it => it.objectName === "seekChapterTitle").text, "")

        // Audiobook with real chapters still gets Chapters, but still no Fullscreen or EP badge
        player.chapters = [
                    {
                        "title": "Chapter 1",
                        "start": 0
                    },
                    {
                        "title": "Chapter 2",
                        "start": 300
                    }
                ]
        verify(overlay.utilityActions.indexOf("chapters") >= 0, "audiobook with chapters keeps chapters action")
        verify(overlay.utilityActions.indexOf("fullscreen") < 0, "audiobook still omits fullscreen action")
    }

    function test_audioSyncFocusRingAndSuppressedTooltips() {
        const overlay = createTemporaryObject(overlayComponent, testCase)
        verify(overlay)
        overlay.controlsVisible = true
        overlay.focusZone = "actions"
        overlay.actionIndex = overlay.barActions.indexOf("debug")
        verify(waitForPolish(overlay.Window.window))

        const bar = Utils.find(overlay, it => it.objectName === "playerTransportBar")
        const settingsBtn = bar.actionTarget("debug")
        verify(settingsBtn)
        const tooltip = Utils.find(settingsBtn, it => it.objectName === "actionTooltip")
        verify(tooltip, "actionTooltip exists on transport button")
        verify(tooltip.visible, "tooltip shows on focused button when no modal is open")

        overlay.openAudioSync()
        tryVerify(() => overlay.audioSyncVisible)
        verify(waitForPolish(overlay.Window.window))
        verify(!tooltip.visible, "transport tooltip must not show while audio sync panel is open")

        const thisFileRing = Utils.find(overlay, it => it.objectName === "audioSyncFocusRing_audioFile")
        const step10Ring = Utils.find(overlay, it => it.objectName === "audioSyncFocusRing_step2")
        verify(thisFileRing && step10Ring, "audio sync focus rings exist")

        // Initial row is "target" with "This file" selected AND focused; "10 ms" is selected only.
        compare(overlay.audioSyncRow, "target")
        verify(thisFileRing.visible, "focused & selected control exposes focus ring")
        compare(thisFileRing.border.width, ThemeModule.Theme.focusBorderWidth)
        compare(thisFileRing.border.color, ThemeModule.Theme.accent)
        verify(!step10Ring.visible, "selected-only control must NOT expose focus ring")

        // Move focus down to "delay", then down to "step"
        overlay.handleAudioSyncKey(Qt.Key_Down)
        compare(overlay.audioSyncRow, "delay")
        verify(!thisFileRing.visible, "unfocused selected target loses focus ring")
        const visibleRings = () => Utils.all(overlay, it => it.visible && it.objectName.startsWith(
                                                                "audioSyncFocusRing_"))
        compare(visibleRings().length, 1)
        const delayRing = visibleRings()[0]
        verify(delayRing.parent.Accessible.focused)
        verify(delayRing.Accessible.ignored)

        overlay.handleAudioSyncKey(Qt.Key_Down)
        compare(overlay.audioSyncRow, "step")
        verify(!delayRing.visible)
        compare(visibleRings().length, 1)
        verify(step10Ring.visible, "focused step control exposes focus ring")
        verify(!thisFileRing.visible)
    }

    function test_contrastGroundOnBackAndDiagnosticsPositioning() {
        const overlay = createTemporaryObject(overlayComponent, testCase)
        verify(overlay)
        overlay.controlsVisible = true
        verify(waitForPolish(overlay.Window.window))

        const backBtn = Utils.find(overlay, it => it.objectName === "playerBackButton")
        verify(backBtn)
        compare(backBtn.color, Qt.color("#C8101010"), "Back button gets SourceBadge overlay pill ground")

        const trickplayFrame = Utils.find(overlay, it => it.objectName === "trickplayFrame")
        const captionPill = Utils.find(overlay, it => it.objectName === "trickplayCaptionPill")
        const captionLabel = Utils.find(overlay, it => it.objectName === "trickplayPositionLabel")
        verify(trickplayFrame && captionPill && captionLabel)
        compare(captionPill.parent, trickplayFrame, "Trickplay caption pill sits inside preview frame")
        compare(captionPill.color, Qt.color("#C8101010"), "Trickplay caption pill uses SourceBadge overlay ground")

        const diag = createTemporaryObject(diagnosticsComponent, testCase)
        verify(diag)
        const panel = Utils.find(diag, it => it.objectName === "diagnosticsPanel")
        verify(panel)
        diag.topInset = 62
        diag.anchorBottom = false
        verify(panel.y >= 62, "Diagnostics sits below top navigation bar")

        diag.anchorBottom = true
        diag.bottomInset = 200
        verify(panel.y + panel.height <= diag.height - 200, "Diagnostics moves to bottom-right above controls")
    }

    function fitPointerViewport(preferredWidth = 960) {
        // Desktop runners can clamp the Quick Test window below 1440 x 900.
        testCase.width = Math.min(preferredWidth, testCase.Window.window.width)
        testCase.height = Math.min(600, testCase.Window.window.height)
        ThemeModule.Metrics.viewportWidth = testCase.width
        ThemeModule.Metrics.viewportHeight = testCase.height
    }

    // In a group the server moves everyone, this player included. One that
    // seeks by itself is pulled back.
    function test_doubleTapInAGroupAsksTheGroup() {
        capabilities.groupPlayback = true
        group.enabled = true
        group.seeks = []
        try {
            const overlay = createTemporaryObject(overlayComponent, testCase)
            verify(overlay)
            overlay.touchSkip(10, 10)
            overlay.touchSkip(10, 20)
            compare(player.positionSeconds, 15, "nothing moves before the group does")
            compare(group.seeks, [25, 35], "a further tap adds to one still on its way")
            player.positionSeconds = 35
            overlay.touchSkip(-10, -10)
            compare(group.seeks, [25, 35, 25])
        } finally {
            capabilities.groupPlayback = false
            group.enabled = false
        }
    }

    // Dragged past either end of the film and back, the finger is over the
    // place it started from again.
    function test_scrubPastTheEndsComesBack() {
        const overlay = createTemporaryObject(overlayComponent, testCase)
        verify(overlay)
        overlay.dragSeekTo(-40)
        compare(overlay.scrubSeconds, 0)
        overlay.dragSeekTo(0)
        compare(overlay.scrubSeconds, 15)
        overlay.dragSeekTo(200)
        compare(overlay.scrubSeconds, 90)
        overlay.dragSeekTo(5)
        compare(overlay.scrubSeconds, 20)
        overlay.cancelSeekPreview()
        compare(overlay.scrubbing, false)
    }

    // The player guards against a second Back for a moment after a start. That
    // must not hold off one that calls off a film nobody has seen yet.
    function test_backDuringAStart_data() {
        return [
                    {
                        tag: "phone, still starting",
                        phone: true,
                        starting: true,
                        stops: 1
                    },
                    {
                        tag: "phone, just started",
                        phone: true,
                        starting: false,
                        stops: 1
                    },
                    {
                        tag: "television, still starting",
                        phone: false,
                        starting: true,
                        stops: 1
                    },
                    {
                        tag: "television, still starting under its controls",
                        phone: false,
                        starting: true,
                        controls: true,
                        stops: 1
                    },
                    {
                        tag: "television, fresh Back after the first picture",
                        phone: false,
                        starting: false,
                        stops: 1
                    },
                    {
                        tag: "television, controls raised after the first picture",
                        phone: false,
                        starting: false,
                        controls: true,
                        stops: 0
                    }
                ]
    }

    function test_backDuringAStart(data) {
        const previousTouch = Platform.touchscreen
        const previousTv = Platform.isTV
        try {
            Platform.touchscreen = data.phone
            Platform.isTV = !data.phone
            player.backAllowed = false
            app.playbackStarting = data.starting
            const overlay = createTemporaryObject(overlayComponent, testCase)
            verify(overlay)
            if (data.controls)
                overlay.showControls("actions")
            else
                overlay.hideControls()
            player.stopCalls = 0
            verify(overlay.back(), "Back is the player's either way")
            compare(player.stopCalls, data.stops)
        } finally {
            Platform.touchscreen = previousTouch
            Platform.isTV = previousTv
            player.backAllowed = true
            app.playbackStarting = false
        }
    }

    // On a desktop Escape and the mouse's Back keep waiting out the guard, as
    // they always have.
    function test_tvBackMinimizesMusicWithControlsShowing() {
        const oldTv = Platform.isTV
        const oldKind = player.mediaKind
        try {
            Platform.isTV = true
            player.mediaKind = "audio"
            const overlay = createTemporaryObject(overlayComponent, testCase, {
                                                      canMinimize: true
                                                  })
            let minimized = 0
            overlay.minimizeRequested.connect(() => ++minimized)
            overlay.showControls("actions")
            player.stopCalls = 0
            verify(overlay.back())
            compare(minimized, 1)
            compare(player.stopCalls, 0)
        } finally {
            Platform.isTV = oldTv
            player.mediaKind = oldKind
        }
    }

    function test_desktopBackWaitsForTheGuard() {
        const before = [Platform.touchscreen, Platform.isTV]
        try {
            Platform.touchscreen = Platform.isTV = false
            player.backAllowed = false
            app.playbackStarting = true
            const overlay = createTemporaryObject(overlayComponent, testCase)
            verify(overlay)
            player.stopCalls = 0
            verify(overlay.back())
            compare(player.stopCalls, 0)
            player.backAllowed = true
            verify(overlay.back())
            compare(player.stopCalls, 1)
        } finally {
            Platform.touchscreen = before[0]
            Platform.isTV = before[1]
            player.backAllowed = true
            app.playbackStarting = false
        }
    }

    function test_backEndsADragForGood() {
        const previousTouch = Platform.touchscreen
        try {
            Platform.touchscreen = true
            const overlay = createTemporaryObject(overlayComponent, testCase)
            verify(overlay)
            overlay.hideControls()
            verify(waitForPolish(overlay.Window.window))
            const before = player.positionSeconds
            const touch = touchEvent(overlay)
            touch.press(0, overlay, 500, 300).commit()
            for (let x = 520; x <= 700; x += 20) {
                touch.move(0, overlay, x, 300).commit()
                wait(20)
            }
            tryCompare(overlay, "scrubbing", true)
            verify(overlay.back())
            compare(overlay.scrubbing, false)
            for (let x = 720; x <= 860; x += 20) {
                touch.move(0, overlay, x, 300).commit()
                wait(20)
            }
            compare(overlay.scrubbing, false, "the finger brings nothing back")
            touch.release(0, overlay, 860, 300).commit()
            compare(player.positionSeconds, before)
        } finally {
            Platform.touchscreen = previousTouch
        }
    }

    function test_skipSaysWhatWasLeft() {
        const before = player.positionSeconds
        const length = player.durationSeconds
        try {
            player.durationSeconds = 6
            player.positionSeconds = 1
            const overlay = createTemporaryObject(overlayComponent, testCase)
            verify(overlay)
            compare(overlay.touchSkip(10, 10), 5)
        } finally {
            player.durationSeconds = length
            player.positionSeconds = before
        }
    }

    // The surface that reads swipes on the picture covers the whole player. A
    // finger on a button must still reach the button.
    function test_touchReachesTheButtonsOverThePicture() {
        const previousTv = Platform.isTV
        const previousTouch = Platform.touchscreen
        try {
            Platform.isTV = false
            Platform.touchscreen = true
            ThemeModule.Metrics.coarsePointer = true
            fitPointerViewport(412)
            const overlay = createTemporaryObject(overlayComponent, testCase)
            verify(overlay)
            verify(findChild(overlay, "playerTouchSurface").enabled)
            overlay.showControlsFromPointer()
            verify(waitForPolish(overlay.Window.window))
            const settingsButton = findChild(overlay, "playerSettingsButton")
            verify(settingsButton && settingsButton.visible)
            const touch = touchEvent(settingsButton)
            touch.press(0, settingsButton).commit()
            wait(30)
            touch.release(0, settingsButton).commit()
            tryCompare(overlay, "menuKind", "debug")
            compare(overlay.controlsVisible, true)
        } finally {
            Platform.isTV = previousTv
            Platform.touchscreen = previousTouch
            ThemeModule.Metrics.coarsePointer = false
        }
    }

    function test_gesturesWhileNothingMoves_data() {
        return [
                    {
                        tag: "out of data",
                        loaded: true
                    },
                    {
                        tag: "loading",
                        loaded: false
                    }
                ]
    }

    // A film that waits for data, or has yet to open, can still be sent
    // elsewhere, over the sign that says so as well.
    function test_gesturesWhileNothingMoves(data) {
        const before = [Platform.isTV, Platform.touchscreen, player.positionSeconds]
        try {
            Platform.isTV = false
            Platform.touchscreen = true
            ThemeModule.Metrics.coarsePointer = true
            fitPointerViewport(412)
            const overlay = createTemporaryObject(overlayComponent, testCase)
            verify(overlay)
            player.positionSeconds = 20
            player.fileLoaded = data.loaded
            player.bufferingShown = data.loaded
            app.busy = !data.loaded
            overlay.hideControls()
            verify(waitForPolish(overlay.Window.window))
            verify(Utils.find(overlay, it => it.objectName === "playbackBusyBadge").visible)

            const touch = touchEvent(overlay)
            const y = overlay.height / 2
            for (let tap = 0; tap < 2; ++tap) {
                touch.press(0, overlay, overlay.width * 0.85, y).commit()
                touch.release(0, overlay, overlay.width * 0.85, y).commit()
            }
            compare(player.positionSeconds, 30, "a double tap skips")

            touch.press(0, overlay, overlay.width / 2, y).commit()
            for (let step = 1; step <= 8; ++step) {
                touch.move(0, overlay, overlay.width / 2 + step * 16, y).commit()
                wait(10)
            }
            verify(overlay.scrubbing, "a finger across the sign seeks")
            touch.release(0, overlay, overlay.width / 2 + 128, y).commit()
            verify(!overlay.scrubbing)
            verify(player.positionSeconds > 35, "to where it was lifted")
        } finally {
            player.fileLoaded = true
            player.bufferingShown = false
            app.busy = false
            Platform.isTV = before[0]
            Platform.touchscreen = before[1]
            player.positionSeconds = before[2]
            ThemeModule.Metrics.coarsePointer = false
        }
    }

    function test_settingsMenuScroll_data() {
        return [
                    {
                        tag: "phone"
                    },
                    {
                        tag: "tv"
                    },
                    {
                        tag: "desktop"
                    }
                ]
    }

    function test_settingsMenuScroll(data) {
        const previousTv = Platform.isTV
        const previousTouch = Platform.touchscreen
        try {
            Platform.isTV = data.tag === "tv"
            Platform.touchscreen = data.tag === "phone"
            ThemeModule.Metrics.coarsePointer = Platform.touchscreen
            fitPointerViewport(Platform.touchscreen ? 412 : 960)
            const overlay = createTemporaryObject(overlayComponent, testCase)
            verify(overlay)
            overlay.openMenu("debug")
            const view = Utils.list(findChild(overlay, "playerOptionMenu"))
            verify(view)
            verify(waitForPolish(overlay.Window.window))
            verify(view.contentHeight > view.height)

            // A stationary pointer must not take focus as rows scroll beneath it.
            const x = view.width / 3
            mouseMove(view, x, 10)
            for (let i = 0; i < view.count; ++i) {
                if (i > 0)
                    verify(overlay.routeKey(Qt.Key_Down, "press", false))
                verify(waitForPolish(overlay.Window.window))
                compare(view.currentIndex, i)
                const row = rectIn(view.currentItem, view)
                verify(row.y >= -1 && row.y + row.height <= view.height + 1, "row " + i + " is fully visible")
            }
            // ListView refines its origin as it loads the taller stepper rows.
            for (let notch = 0; notch < view.count && !view.atYBeginning; ++notch) {
                mouseWheel(view, x, view.height / 2, 0, 120)
                wait(120)
            }
            tryVerify(() => view.atYBeginning, 2000, "wheel returns to the first row")

            const touch = touchEvent(view)
            for (let drag = 0; drag < 6 && !view.atYEnd; ++drag) {
                touch.press(0, view, x, view.height - 10).commit()
                for (let step = 1; step <= 6; ++step) {
                    wait(16)
                    touch.move(0, view, x, view.height - 10 - (view.height - 20) * step / 6).commit()
                }
                touch.release(0, view, x, 10).commit()
                tryVerify(() => !view.moving)
            }
            verify(view.atYEnd, "touch reaches the last row")
            compare(overlay.menuKind, "debug")
        } finally {
            Platform.isTV = previousTv
            Platform.touchscreen = previousTouch
        }
    }

    function test_volumeAndMuteRowsOnTouchAndTvOnly() {
        const previousTv = Platform.isTV
        const previousTouch = Platform.touchscreen
        try {
            // Desktop: volume stays in transport bar, not duplicated in settings menu.
            Platform.isTV = false
            Platform.touchscreen = false
            const desktopOverlay = createTemporaryObject(overlayComponent, testCase)
            verify(desktopOverlay)
            verify(!desktopOverlay.debugOptions.some(o => o.action === "volume" || o.action === "mute"),
                   "desktop menu must not show Volume or Mute rows")

            // Touch: Volume stepper (0..100 step 5) + Mute toggle with "App volume".
            testCase.width = 412
            testCase.height = 915
            ThemeModule.Metrics.viewportWidth = 412
            ThemeModule.Metrics.viewportHeight = 915
            ThemeModule.Metrics.zoomPercent = 150
            ThemeModule.Metrics.coarsePointer = true
            Platform.isTV = false
            Platform.touchscreen = true
            const touchOverlay = createTemporaryObject(overlayComponent, testCase)
            verify(touchOverlay)
            touchOverlay.openMenu("debug")
            tryVerify(() => touchOverlay.menuKind === "debug")
            const volumeIdx = touchOverlay.debugOptions.findIndex(o => o.action === "volume")
            const muteIdx = touchOverlay.debugOptions.findIndex(o => o.action === "mute")
            verify(volumeIdx >= 0 && muteIdx >= 0, "touch menu must expose Volume and Mute rows")
            compare(touchOverlay.menuDetail(volumeIdx), "App volume")
            compare(touchOverlay.menuDetail(muteIdx), "Off")

            verify(waitForPolish(touchOverlay.Window.window))
            const menuPanel = Utils.find(touchOverlay, it => it.objectName === "playerOptionMenu")
            verify(menuPanel)
            const menuList = Utils.list(menuPanel)
            verify(menuList)
            menuList.currentIndex = volumeIdx
            menuList.positionViewAtIndex(volumeIdx, ListView.Contain)
            verify(waitForPolish(touchOverlay.Window.window))
            const volRow = menuList.itemAtIndex(volumeIdx)
            verify(volRow && volRow.stepperVisible)
            for (const action of ["speed", "volume"]) {
                const row = menuList.itemAtIndex(touchOverlay.debugOptions.findIndex(o => o.action === action))
                for (const name of ["menuRowStepperDecrease", "menuRowStepperIncrease"]) {
                    const button = findChild(row, name)
                    const target = Math.max(48, touchOverlay.dp(48))
                    verify(button.width >= target && button.height >= target, action
                           + " touch target must be at least 48 dp")
                    verify(row.stepperPillHeight >= target, action + " pill must be at least 48 dp")
                }
            }
            const speedLabel = Utils.find(menuPanel, it => it.visible && it.text === "Playback speed")
            verify(speedLabel && !speedLabel.truncated, "stack the stepper before truncating Playback speed")
            compare(volRow.stepperText, "100%")
            volRow.decreaseRequested()
            compare(player.volume, 95)
            compare(volRow.stepperText, "95%")
            volRow.increaseRequested()
            compare(player.volume, 100)
            // Clamps at 100 and 0.
            volRow.increaseRequested()
            compare(player.volume, 100)
            player.volume = 0
            volRow.decreaseRequested()
            compare(player.volume, 0)

            touchOverlay.activateMenuItem(muteIdx)
            verify(player.muted, "activating Mute toggles player.muted on")
            verify(touchOverlay.menuItemSelected(muteIdx))
            compare(touchOverlay.menuDetail(muteIdx), "On")
            touchOverlay.activateMenuItem(muteIdx)
            verify(!player.muted, "activating Mute toggles player.muted off")

            // TV remote: Left/Right on Volume steps by 5; OK on Mute toggles mute.
            testCase.width = 1440
            testCase.height = 900
            ThemeModule.Metrics.viewportWidth = 1440
            ThemeModule.Metrics.viewportHeight = 900
            ThemeModule.Metrics.zoomPercent = 100
            ThemeModule.Metrics.coarsePointer = false
            Platform.isTV = true
            Platform.touchscreen = false
            player.volume = 50
            player.muted = false
            const tvOverlay = createTemporaryObject(overlayComponent, testCase)
            verify(tvOverlay)
            tvOverlay.openMenu("debug")
            tryVerify(() => tvOverlay.menuKind === "debug")
            const tvMenuPanel = Utils.find(tvOverlay, it => it.objectName === "playerOptionMenu")
            const tvList = Utils.list(tvMenuPanel)
            const tvVolIdx = tvOverlay.debugOptions.findIndex(o => o.action === "volume")
            const tvMuteIdx = tvOverlay.debugOptions.findIndex(o => o.action === "mute")
            verify(tvVolIdx >= 0 && tvMuteIdx >= 0, "TV menu must expose Volume and Mute rows")
            tvList.currentIndex = tvVolIdx
            verify(tvOverlay.routeKey(Qt.Key_Left, "press", false))
            compare(player.volume, 45)
            verify(tvOverlay.routeKey(Qt.Key_Right, "press", false))
            compare(player.volume, 50)
            tvList.currentIndex = tvMuteIdx
            tvOverlay.activate()
            verify(player.muted)

            // Hidden when audio passthrough bypasses mpv software gain.
            player.audioPassthroughEnabled = true
            verify(!tvOverlay.debugOptions.some(o => o.action === "volume" || o.action === "mute"),
                   "passthrough must hide Volume and Mute rows")
        } finally {
            Platform.isTV = previousTv
            Platform.touchscreen = previousTouch
        }
    }

    function test_shuffleRowInMenuAndHiddenWhenSingleOrGroup() {
        const overlay = createTemporaryObject(overlayComponent, testCase)
        verify(overlay)
        overlay.openMenu("debug")
        tryVerify(() => overlay.menuKind === "debug")

        const repeatIdx = overlay.debugOptions.findIndex(o => o.action === "repeat")
        const shuffleIdx = overlay.debugOptions.findIndex(o => o.action === "shuffle")
        verify(repeatIdx >= 0 && shuffleIdx === repeatIdx + 1, "Shuffle row sits beside Repeat")
        compare(overlay.menuDetail(shuffleIdx), "Off")
        verify(!overlay.menuItemSelected(shuffleIdx))

        overlay.activateMenuItem(shuffleIdx)
        verify(playQueue.shuffled, "activating Shuffle turns PlayQueue.shuffled on")
        compare(overlay.menuDetail(shuffleIdx), "On")
        verify(overlay.menuItemSelected(shuffleIdx))

        overlay.activateMenuItem(shuffleIdx)
        verify(!playQueue.shuffled, "activating Shuffle again turns PlayQueue.shuffled off")

        player.localPlaylist = true
        verify(!overlay.debugOptions.some(o => o.action === "shuffle" || o.action === "repeat"))
        verify(overlay.debugOptions.some(o => o.action === "sleep" && o.enabled))
        verify(!overlay.shuffleAvailable)
        player.localPlaylist = false

        // Single-item queue hides Shuffle.
        playQueue.count = 1
        verify(!overlay.debugOptions.some(o => o.action === "shuffle"), "single-item queue hides Shuffle")

        // Group session hides Shuffle even with multiple items.
        playQueue.count = 3
        capabilities.groupPlayback = true
        group.enabled = true
        verify(!overlay.debugOptions.some(o => o.action === "shuffle"), "group session hides Shuffle")
    }

    function test_beginningWhileWaitingForAnotherMember() {
        capabilities.groupPlayback = true
        group.enabled = true
        group.waitingForPlayback = true
        player.paused = true
        group.seeks = []
        group.pauseRequests = []
        try {
            const overlay = createTemporaryObject(overlayComponent, testCase)
            tryVerify(() => overlay.syncPlayWaiting)
            overlay.openMenu("debug")
            overlay.activateMenuItem(overlay.menuOptions.findIndex(o => o.action === "beginning"))
            compare(group.seeks, [0])
            compare(group.pauseRequests, [false], "a toggle would pause everyone during a wait")
        } finally {
            group.waitingForPlayback = player.paused = false
        }
    }

    Component {
        id: routedPlayer
        Shell.KeyRouter {
            anchors.fill: parent
            activeTarget: page
            textInputActive: Window.activeFocusItem instanceof TextInput
            Shell.VideoSurface {
                id: page
                active: player.sessionActive
                anchors.fill: parent
            }
        }
    }

    function test_webOSSeekTapsCommitOnRelease() {
        const router = createTemporaryObject(routedPlayer, testCase, {
                                                 webOsScanCodes: true
                                             })
        const overlay = router.activeTarget.requireOverlay()
        overlay.showControls("timeline")
        const event = {
            key: Qt.Key_Right,
            modifiers: Qt.NoModifier,
            isAutoRepeat: false
        }
        for (let i = 0; i < 3; ++i) {
            const before = player.positionSeconds
            verify(router.dispatch(event, "press"))
            verify(router.dispatch(event, "release"))
            compare(player.positionSeconds, before + 10)
            verify(!overlay.scrubbing)
        }
    }

    function test_musicFirst() {
        failOnWarning(/TypeError/)
        player.mediaKind = "audio"
        player.sessionActive = false
        const page = createTemporaryObject(routedPlayer, testCase).activeTarget
        page.active = true
        verify(page.overlay !== null)
    }

    function test_pictureClearOfPanel_data() {
        const wide = {
            touch: true,
            w: 1280,
            h: 800
        }
        const phone = {
            touch: true,
            w: 412,
            h: 900
        }
        const desktop = {
            touch: false,
            w: 1920,
            h: 1080
        }
        return [
                    {
                        tag: "queue, desktop",
                        screen: desktop,
                        open: "openQueuePanel",
                        surface: "queuePanelSurface"
                    },
                    {
                        tag: "chapters, tablet",
                        screen: wide,
                        open: "openChaptersPanel",
                        surface: "chaptersPanelSurface"
                    },
                    {
                        tag: "chapters, phone",
                        screen: phone,
                        open: "openChaptersPanel",
                        surface: "chaptersPanelSurface"
                    },
                    {
                        tag: "settings, tablet",
                        screen: wide,
                        open: "openMenu",
                        surface: "playerOptionMenu"
                    },
                    {
                        tag: "settings, phone",
                        screen: phone,
                        open: "openMenu",
                        surface: "playerOptionMenu"
                    },
                    {
                        tag: "short menu",
                        screen: desktop,
                        open: "openMenu",
                        surface: ""
                    },
                    {
                        tag: "television",
                        screen: desktop,
                        tv: true,
                        open: "openChaptersPanel",
                        surface: ""
                    },
                    {
                        tag: "drawn by the system",
                        screen: wide,
                        direct: true,
                        open: "openChaptersPanel",
                        surface: ""
                    },
                    {
                        tag: "no room beside it",
                        screen: {
                            touch: false,
                            w: 412,
                            h: 900
                        },
                        open: "openChaptersPanel",
                        surface: ""
                    }
                ]
    }

    function videoOf(page) {
        return Array.from(page.children).find(child => String(child).includes("MpvVideoItem"))
    }

    function test_pictureClearOfPanel(data) {
        const before = [Platform.touchscreen, Platform.isTV]
        try {
            Platform.touchscreen = data.screen.touch
            Platform.isTV = Boolean(data.tv)
            player.embeddedVideoOutput = !data.direct
            timeProfile(data.screen.w, data.screen.h, 100)
            const page = createTemporaryObject(routedPlayer, testCase).activeTarget
            const overlay = page.requireOverlay()
            const video = videoOf(page)
            const whole = Qt.rect(0, 0, page.width, page.height)
            compare(rectIn(video, page), whole)
            overlay[data.open](data.open === "openMenu" ? "debug" : undefined)
            if (data.surface) {
                // A frame can arrive before the first tick or after the entire move.
                // Sample the 200 ms animation halfway, before yielding to Qt.
                SurfaceFixture.advanceAnimations(100)
                verify(page.videoShare !== Qt.rect(0, 0, 1, 1) && page.videoShare !== overlay.videoPlace.area,
                       "it moves, and does not jump")

            }
            waitForRendering(overlay)
            if (!data.surface) {
                wait(300)
                compare(rectIn(video, page), whole)
                return
            }
            let surface = findChild(overlay, data.surface)
            verify(surface.visible)
            const settled = () => {
                // A sheet also meets the picture while it is still off screen.
                if (page.videoShare !== overlay.videoPlace.area)
                    return false
                surface = findChild(overlay, data.surface)
                const panel = rectIn(surface, page)
                const back = rectIn(findChild(overlay, "playerBackButton"), page)
                const gap = surface.sheet ? 0 : page.width - panel.x - panel.width
                if (surface.sheet)
                    return video.width === page.width && video.y + video.height === panel.y && (video.y === 0
                                                                                                || video.y >= back.y
                                                                                                + back.height)
                return video.x === gap && video.x + video.width === panel.x - gap && video.y + video.height / 2 <= page.height
                        / 2
            }
            tryVerify(settled, 2000, "the picture stands in the middle of what is free")
            compare(player.videoInsets, [video.y, page.width - video.width, page.height - video.y - video.height])
            if (surface.sheet) {
                // From a phone held upright to one on its side.
                timeProfile(data.screen.h, data.screen.w, 100)
                tryVerify(settled)
            }
            overlay.back()
            tryVerify(() => rectIn(video, page) === Qt.rect(0, 0, page.width, page.height))
        } finally {
            Platform.touchscreen = before[0]
            Platform.isTV = before[1]
            player.embeddedVideoOutput = false
            timeProfile(1440, 900, 100)
            PlayerTheme.Metrics.keyboardFocusActive = true
        }
    }

    function test_pictureStaysFittedFromQueueToBrowse() {
        const touch = Platform.touchscreen
        try {
            Platform.touchscreen = false
            player.embeddedVideoOutput = true
            ThemeModule.Theme.reducedMotion = PlayerTheme.Theme.reducedMotion = true
            timeProfile(640, 480, 100)
            const page = createTemporaryObject(routedPlayer, testCase).activeTarget
            const overlay = page.requireOverlay()
            const video = videoOf(page)
            overlay.openQueuePanel()
            verify(waitForPolish(overlay.Window.window))
            const beside = video.width
            verify(beside < page.width / 2, "the picture makes room for the queue")
            overlay.openBrowsePanel()
            verify(waitForPolish(overlay.Window.window))
            verify(video.width <= beside, "and for the wider panel to add from")
            overlay.back()
            verify(!overlay.browsePanelVisible && overlay.queuePanelVisible)
            compare(video.width, beside, "and still on the way back")
        } finally {
            player.embeddedVideoOutput = false
            ThemeModule.Theme.reducedMotion = PlayerTheme.Theme.reducedMotion = false
            Platform.touchscreen = touch
            timeProfile(1440, 900, 100)
            PlayerTheme.Metrics.keyboardFocusActive = true
        }
    }

    function test_pictureShapesAboveSheet() {
        const touch = Platform.touchscreen
        try {
            Platform.touchscreen = true
            player.embeddedVideoOutput = true
            ThemeModule.Theme.reducedMotion = PlayerTheme.Theme.reducedMotion = true
            timeProfile(412, 900, 100)
            const page = createTemporaryObject(routedPlayer, testCase).activeTarget
            const overlay = page.requireOverlay()
            const video = videoOf(page)
            overlay.openMenu("debug")
            const sheet = findChild(overlay, "playerOptionMenu")
            const back = findChild(overlay, "playerBackButton")
            const reaches = under => {
                const top = under ? video.y - rectIn(back, page).y - back.height : video.y
                return top >= 0 && top < 20 && video.y + video.height === rectIn(sheet, page).y
            }
            // One that would reach under the button begins below it.
            player.videoAspect = 4 / 3
            tryVerify(() => sheet.height > page.height / 2 && reaches(true))
            // Lower ones and upright ones do not meet it: the middle of all of it.
            player.videoAspect = 2.4
            verify(video.y === 0 && reaches(false))
            player.videoAspect = 9 / 16
            verify(video.y === 0 && reaches(false))
        } finally {
            player.videoAspect = 16 / 9
            player.embeddedVideoOutput = false
            ThemeModule.Theme.reducedMotion = PlayerTheme.Theme.reducedMotion = false
            Platform.touchscreen = touch
            timeProfile(1440, 900, 100)
            PlayerTheme.Metrics.keyboardFocusActive = true
        }
    }

    // Only a picture that makes room is there to be watched.
    function test_sheetDimsWhatStaysUnderIt_data() {
        return [
                    {
                        tag: "picture",
                        embedded: true,
                        kind: "video"
                    },
                    {
                        tag: "drawn by the system",
                        embedded: false,
                        kind: "video"
                    },
                    {
                        tag: "music",
                        embedded: false,
                        kind: "audio"
                    }
                ]
    }

    function test_sheetDimsWhatStaysUnderIt(data) {
        const touch = Platform.touchscreen
        try {
            Platform.touchscreen = true
            player.embeddedVideoOutput = data.embedded
            player.mediaKind = data.kind
            timeProfile(412, 900, 100)
            const overlay = createTemporaryObject(overlayComponent, testCase)
            overlay.openChaptersPanel()
            compare(findChild(overlay, "panelScrim").color.a > 0, !data.embedded)
            overlay.openMenu("debug")
            compare(findChild(overlay, "menuSheetScrim").color.a > 0, !data.embedded)
        } finally {
            player.embeddedVideoOutput = false
            player.mediaKind = "video"
            Platform.touchscreen = touch
            timeProfile(1440, 900, 100)
            PlayerTheme.Metrics.keyboardFocusActive = true
        }
    }

    function test_shadowLeavesPictureAlone() {
        const touch = Platform.touchscreen
        try {
            Platform.touchscreen = true
            player.embeddedVideoOutput = true
            timeProfile(1280, 800, 100)
            const overlay = createTemporaryObject(overlayComponent, testCase)
            const shadow = findChild(overlay, "playerHudShadow")
            overlay.showControls("timeline")
            verify(shadow.visible)
            overlay.openMenu("debug")
            verify(overlay.controlsVisible && !shadow.visible, "the controls stand below the picture")
            // A phone on its side has no room for both.
            timeProfile(900, 412, 100)
            verify(shadow.visible)
        } finally {
            player.videoAspect = 16 / 9
            player.embeddedVideoOutput = false
            Platform.touchscreen = touch
            timeProfile(1440, 900, 100)
            PlayerTheme.Metrics.keyboardFocusActive = true
        }
    }

    function test_leaveNumberField_data() {
        return [
                    {
                        tag: "enter"
                    },
                    {
                        tag: "digits"
                    },
                    {
                        tag: "label"
                    },
                    {
                        tag: "screen reader"
                    }
                ]
    }

    function test_leaveNumberField(data) {
        player.positionSeconds = 0
        player.durationSeconds = 4000
        const overlay = createTemporaryObject(routedPlayer, testCase).activeTarget.requireOverlay()
        Utils.fitToWindow(overlay)
        overlay.openMenu("goTo")
        const menu = Utils.list(findChild(overlay, "playerOptionMenu"))
        tryVerify(() => menu.itemAtIndex(3) !== null)
        verify(waitForPolish(menu.Window.window))
        const minutes = menu.itemAtIndex(1)
        if (data.tag === "screen reader") {
            minutes.Accessible.pressAction()
            compare(menu.currentIndex, 1)
            return
        }
        const input = findChild(minutes, "menuRowStepperInput")
        mouseClick(input)
        waitForRendering(overlay)
        verify(input.activeFocus, "the video surface leaves focus in the field")
        keyClick(Qt.Key_3)
        keyClick(Qt.Key_0)
        compare(overlay.jumpTime[1], 30)
        verify(input.activeFocus)
        if (data.tag === "label")
            mouseClick(menu.itemAtIndex(2), 20, 15)
        else
            keyClick(Qt.Key_Down)
        compare(menu.currentIndex, 2)
        verify(!input.activeFocus, "the previous number releases the keyboard")
        if (data.tag === "enter") {
            keyClick(Qt.Key_Down)
            compare(menu.currentIndex, 3)
            keyClick(Qt.Key_Return)
            compare(player.positionSeconds, 1800)
        } else {
            keyClick(Qt.Key_1)
            keyClick(Qt.Key_5)
            compare(overlay.jumpTime, [0, 30, 15])
            compare(menu.currentIndex, 3)
        }
    }

    function test_stepWhileEditingSpeed_data() {
        return [
                    {
                        tag: "focused",
                        invalid: false
                    },
                    {
                        tag: "refused",
                        invalid: true
                    }
                ]
    }

    function test_stepWhileEditingSpeed(data) {
        const overlay = createTemporaryObject(routedPlayer, testCase).activeTarget.requireOverlay()
        overlay.openMenu("debug")
        const menu = Utils.list(findChild(overlay, "playerOptionMenu"))
        const index = overlay.debugOptions.findIndex(o => o.action === "speed")
        verify(waitForPolish(menu.Window.window))
        menu.currentIndex = index
        menu.positionViewAtIndex(index, ListView.Contain)
        verify(waitForPolish(menu.Window.window))
        const row = menu.itemAtIndex(index)
        const input = findChild(row, "menuRowStepperInput")
        mouseClick(input)
        waitForRendering(overlay)
        verify(input.activeFocus)
        if (data.invalid) {
            input.selectAll()
            keyClick(Qt.Key_9)
            keyClick(Qt.Key_Return)
            verify(row.stepperInvalid)
        }
        mouseClick(findChild(row, "menuRowStepperIncrease"))
        compare(player.playbackSpeed, 1.25)
        verify(!row.stepperInvalid)
        compare(row.stepperEditText, "1.25")
        verify(!input.activeFocus)
        compare(input.text, "1.25")
        keyClick(Qt.Key_Return)
        compare(player.playbackSpeed, 1.25)
        mouseClick(input)
        mouseClick(findChild(row, "menuRowStepperDecrease"))
        compare(input.text, "1.00")
    }

    function test_goToTime() {
        const overlay = createTemporaryObject(overlayComponent, testCase)
        player.durationSeconds = 4000
        function openTime() {
            overlay.openMenu("debug")
            const row = overlay.menuOptions.findIndex(o => o.action === "goTo")
            verify(row >= 0)
            overlay.activateMenuItem(row)
            tryCompare(overlay, "menuKind", "goTo")
            wait(1)
        }
        openTime()
        for (const digit of "010230")
            verify(overlay.routeKey(Qt.Key_0 + Number(digit), "press", false, Qt.NoModifier))
        overlay.activate()
        compare(player.positionSeconds, 3750)
        openTime()
        overlay.routeKey(Qt.Key_Right, "press", false)
        overlay.routeKey(Qt.Key_Right, "press", true)
        compare(overlay.jumpTime[0], 3, "a held arrow keeps stepping")
        for (let i = 0; i < 3; ++i)
            overlay.routeKey(Qt.Key_Down, "press", false)
        overlay.activate()
        compare(player.positionSeconds, 4000)
        overlay.openMenu("debug")
        player.paused = true
        overlay.activateMenuItem(overlay.menuOptions.findIndex(o => o.action === "beginning"))
        verify(!player.paused)
        compare(player.positionSeconds, 0)
        player.live = true
        verify(overlay.canSeek)
        verify(!overlay.debugOptions.some(o => ["goTo", "beginning"].includes(o.action)))
        player.seekable = false
        verify(!overlay.debugOptions.some(o => ["goTo", "beginning"].includes(o.action)))
    }

    function test_goToShortTitle() {
        const overlay = createTemporaryObject(overlayComponent, testCase)
        overlay.openMenu("goTo")
        compare(overlay.menuOptions.length, 3)
        const menu = Utils.list(findChild(overlay, "playerOptionMenu"))
        tryVerify(() => menu.itemAtIndex(2) !== null)
        compare(menu.itemAtIndex(0).label, "Minutes")
        for (const digit of "0245")
            overlay.routeKey(Qt.Key_0 + Number(digit), "press", false)
        compare(menu.currentIndex, 2)
        compare(menu.itemAtIndex(2).text, "Go to 1:30")
        compare(menu.itemAtIndex(2).kind, "primary")
        overlay.activate()
        compare(player.positionSeconds, 90)
    }

    function timeProfile(w, h, zoom) {
        // The test page is on disk, the chrome comes from Spool's QML resources.
        for (const metrics of [ThemeModule.Metrics, PlayerTheme.Metrics]) {
            metrics.viewportWidth = testCase.width = w
            metrics.viewportHeight = testCase.height = h
            metrics.baselinePx = Platform.touchscreen ? 720 : 1440
            metrics.zoomPercent = zoom
            metrics.coarsePointer = metrics.mobileLayout = Boolean(Platform.touchscreen)
            metrics.keyboardFocusActive = Platform.isTV
        }
    }

    function tapNumber(field) {
        const touch = touchEvent(field)
        touch.press(0, field).commit()
        wait(30)
        touch.release(0, field).commit()
    }

    function test_goToByTouch_data() {
        return [
                    {
                        tag: "phone",
                        touch: true
                    },
                    {
                        tag: "desktop",
                        touch: false
                    }
                ]
    }

    function test_goToByTouch(data) {
        const previous = Platform.touchscreen
        try {
            Platform.touchscreen = data.touch
            timeProfile(data.touch ? 412 : 1280, data.touch ? 915 : 800, data.touch ? 130 : 100)
            const overlay = createTemporaryObject(overlayComponent, testCase)
            Utils.fitToWindow(overlay)
            player.durationSeconds = 7200
            overlay.openMenu("goTo")
            const menu = Utils.list(findChild(overlay, "playerOptionMenu"))
            tryVerify(() => menu.itemAtIndex(3) !== null)
            verify(waitForPolish(menu.Window.window))
            waitForRendering(menu)
            // On its way up, Go is still below the edge.
            tryCompare(findChild(overlay, "playerOptionMenu"), "sheetOffset", 0)
            const go = menu.itemAtIndex(3)
            verify(go.y + go.height <= menu.contentY + menu.height + 1, "Go fits without scrolling")
            const plus = findChild(menu.itemAtIndex(1), "menuRowStepperIncrease")
            if (data.touch)
                verify(plus.width >= 48 && plus.height >= 48)
            mouseClick(plus)
            compare(overlay.jumpTime[1], 1)
            menu.currentIndex = 0
            const minutes = menu.itemAtIndex(1)
            mouseClick(minutes, 24, minutes.height / 3)
            compare(menu.currentIndex, 1)
            const field = findChild(minutes, "menuRowStepperInput")
            verify(field && field.visible)
            if (data.touch)
                verify(field.width >= 48 && field.height >= 48)
            verify(field.inputMethodHints & Qt.ImhDigitsOnly)
            menu.currentIndex = 0
            if (data.touch)
                tapNumber(field)
            else
                mouseClick(field)
            tryCompare(menu, "currentIndex", 1)
            tryVerify(() => field.activeFocus && field.selectedText === "01")
            keyClick(Qt.Key_3)
            keyClick(Qt.Key_0)
            compare(overlay.jumpTime[1], 30)
            mouseClick(menu.itemAtIndex(3))
            tryCompare(player, "positionSeconds", 1815)
        } finally {
            Platform.touchscreen = previous
            timeProfile(1440, 900, 100)
            PlayerTheme.Metrics.keyboardFocusActive = true
        }
    }

    function test_bufferedRange() {
        const overlay = createTemporaryObject(overlayComponent, testCase)
        overlay.showControls("timeline")
        const range = findChild(overlay, "bufferedRange")
        verify(range && !range.visible)
        player.bufferedRange = Qt.point(6, 45)
        tryVerify(() => range.visible)
        const behind = findChild(range, "cachedBehind")
        const ahead = findChild(range, "cachedAhead")
        verify(behind && ahead)
        compare(range.y, 0)
        compare(range.height, range.parent.height)
        compare(behind.radius, range.parent.radius)
        compare(ahead.radius, range.parent.radius)
        compare(ahead.color, PlayerTheme.Theme.textSecondary)
        fuzzyCompare(ahead.opacity, 0.62, 0.01)
        const accent = PlayerTheme.Theme.accent
        verify(behind.color.r > accent.r && behind.color.g > accent.g && behind.color.b > accent.b)
        const check = (start, end, position) => {
            verify(range.visible)
            fuzzyCompare(range.x, range.parent.width * start / 90, 1)
            fuzzyCompare(range.x + range.width, range.parent.width * end / 90, 1)
            const split = Math.max(start, Math.min(position, end))
            fuzzyCompare(behind.width, range.parent.width * (split - start) / 90, 1)
            fuzzyCompare(ahead.x, behind.width, 1)
            fuzzyCompare(ahead.width + behind.width, range.width, 1)
        }
        check(6, 45, 15)
        overlay.dragSeekTo(-12)
        check(6, 45, 3)
        overlay.cancelSeekPreview()
        player.positionSeconds = 34
        player.paused = true
        check(6, 45, 34)
        player.bufferingShown = true
        player.positionSeconds = 71
        check(6, 45, 71)
        player.bufferedRange = Qt.point(69, 95)
        check(69, 90, 71)
        player.bufferingShown = player.paused = false
        check(69, 90, 71)
        player.bufferedRange = Qt.point(0, 0)
        verify(!range.visible)
    }

    function test_bufferSamplesOnlyWithControls() {
        const overlay = createTemporaryObject(overlayComponent, testCase)
        overlay.showControls("timeline")
        const timer = findChild(overlay, "bufferSample")
        verify(timer && timer.running && timer.interval >= 500)
        tryVerify(() => player.samples > 0)
        overlay.controlsVisible = false
        verify(!timer.running)
        player.live = true
        overlay.showControls("timeline")
        verify(!timer.running)
    }

    function test_sleepChoicesAndRunningTimer() {
        const overlay = createTemporaryObject(overlayComponent, testCase)
        overlay.openMenu("sleep")
        compare(overlay.menuOptions.map(o => o.label), ["End of this item", "15 minutes", "30 minutes", "45 minutes",
                                                        "60 minutes", "90 minutes", "2 hours", "3 hours", "4 hours"])
        overlay.activateMenuItem(8)
        compare(app.sleepTimerRemainingSeconds, 14400)
        app.sleepTimerRemainingSeconds -= 12
        overlay.openMenu("sleep")
        compare(overlay.menuOptions.map(o => o.label), ["Add 15 minutes", "Turn off"])
        compare(overlay.menuDetail(0), "3:59:48 remaining")
        overlay.activateMenuItem(0)
        compare(app.sleepTimerRemainingSeconds, 15288)
        overlay.openMenu("sleep")
        waitForRendering(overlay)
        verify(overlay.routeKey(Qt.Key_Down, "press", false))
        // AppController notifies the mode and remaining time together every second.
        app.sleepTimerRemainingSeconds--
        app.sleepTimerModeChanged()
        compare(overlay.menuDetail(0), "4:14:47 remaining")
        waitForRendering(overlay)
        overlay.activate()
        compare(app.sleepTimerMode, "off")
        overlay.openMenu("sleep")
        overlay.activateMenuItem(0)
        compare(app.sleepTimerMode, "afterCurrent")
        overlay.openMenu("sleep")
        compare(overlay.menuOptions.map(o => o.label), ["Turn off"])
        overlay.activateMenuItem(0)
        compare(app.sleepTimerMode, "off")
    }

    function test_colourKeys() {
        const overlay = createTemporaryObject(overlayComponent, testCase)
        const trigger = (key, setting, action) => {
            settings[setting] = action
            overlay.routeKey(key, "press", false)
            overlay.routeKey(key, "release", false)
            settings[setting] = ""
        }
        trigger(Qt.Key_Red, "redButtonAction", "mute")
        verify(player.muted)
        player.audioPassthroughEnabled = true
        trigger(Qt.Key_Red, "redButtonAction", "mute")
        verify(player.muted)
        trigger(Qt.Key_Green, "greenButtonAction", "showInfo")
        verify(player.debugOsdVisible)
        trigger(Qt.Key_Green, "greenButtonAction", "showInfo")
        trigger(Qt.Key_Yellow, "yellowButtonAction", "sleep")
        compare(overlay.menuKind, "sleep")
        overlay.closeMenu()
        capabilities.groupPlayback = true
        group.enabled = true
        trigger(Qt.Key_Yellow, "yellowButtonAction", "sleep")
        compare(overlay.menuKind, "")
        trigger(Qt.Key_Blue, "blueButtonAction", "subtitleSettings")
        verify(overlay.subtitleSettingsVisible)
    }

    function test_touchFullscreenNeedsDesktopWindow() {
        const touch = Platform.touchscreen
        const desktop = Platform.hasDesktopPointer
        try {
            Platform.touchscreen = true
            Platform.hasDesktopPointer = true
            const overlay = createTemporaryObject(overlayComponent, testCase)
            overlay.actionIndex = overlay.barActions.indexOf("fullscreen")
            verify(overlay.actionIndex >= 0)
            overlay.activateAction()
            verify(nativeWindow.fullScreen)
            verify(overlay.back())
            verify(!nativeWindow.fullScreen)
            Platform.hasDesktopPointer = false
            verify(!overlay.utilityActions.includes("fullscreen"))
            overlay.toggleFullScreen()
            verify(!nativeWindow.fullScreen)
        } finally {
            Platform.touchscreen = touch
            Platform.hasDesktopPointer = desktop
            nativeWindow.fullScreen = false
        }
    }

    function test_noGuideWithoutLiveTv() {
        capabilities.liveTv = false
        player.live = true
        const overlay = createTemporaryObject(overlayComponent, testCase)
        let requests = 0
        overlay.guideRequested.connect(() => ++requests)
        settings.redButtonAction = "guide"
        overlay.routeKey(Qt.Key_Red, "press", false)
        overlay.routeKey(Qt.Key_Red, "release", false)
        settings.redButtonAction = ""
        compare(requests, 0)
        verify(!overlay.utilityActions.includes("guide"))
    }

    function test_guideFollowsThePlayingAccount() {
        player.live = true
        const overlay = createTemporaryObject(overlayComponent, testCase)
        verify(overlay.utilityActions.includes("guide"))
        // Another account has Live TV, but this live stream has no guide.
        app.playingItemId = "other:stream"
        verify(!overlay.utilityActions.includes("guide"))
        let requests = 0
        overlay.guideRequested.connect(() => ++requests)
        settings.redButtonAction = "guide"
        overlay.routeKey(Qt.Key_Red, "press", false)
        overlay.routeKey(Qt.Key_Red, "release", false)
        settings.redButtonAction = ""
        compare(requests, 0)
    }

    function test_liveGuideTargetAndColorKeyAction() {
        fitPointerViewport()
        const overlay = createTemporaryObject(overlayComponent, testCase)
        verify(overlay)
        overlay.controlsVisible = true
        verify(waitForPolish(overlay.Window.window))

        const bar = Utils.find(overlay, it => it.objectName === "playerTransportBar")
        verify(bar)
        // Regular film: no Guide button in utility actions.
        verify(overlay.utilityActions.indexOf("guide") < 0, "film must not show Guide utility action")
        verify(!bar.actionTarget("guide"))

        // Live channel: Guide target present with live_tv glyph and activates guideRequested.
        let guideRequests = 0
        overlay.guideRequested.connect(() => ++guideRequests)
        player.live = true
        verify(waitForPolish(overlay.Window.window))
        verify(overlay.utilityActions.indexOf("guide") >= 0, "live session exposes Guide utility action")
        compare(overlay.actionIcon("guide"), "live_tv")
        compare(overlay.actionTooltip("guide"), "Guide")
        // Switching to live rebuilds the row. A delegate can exist before
        // the layout has assigned its hit area.
        tryVerify(() => {
            const button = bar.actionTarget("guide")
            return button && button.visible && button.width > 0 && button.height > 0
        }, 5000, "transport bar lays out Guide on a live stream")
        const guideBtn = bar.actionTarget("guide")

        // Remote focus + OK triggers guideRequested.
        overlay.focusZone = "actions"
        overlay.actionIndex = overlay.barActions.indexOf("guide")
        overlay.activate()
        compare(guideRequests, 1)

        // Touch/mouse tap triggers guideRequested.
        mouseClick(guideBtn, guideBtn.width / 2, guideBtn.height / 2)
        compare(guideRequests, 2)

        // Colour key mapped to "guide" triggers guideRequested.
        settings.redButtonAction = "guide"
        overlay.controlsVisible = false
        verify(overlay.routeKey(Qt.Key_Red, "press", false))
        verify(overlay.routeKey(Qt.Key_Red, "release", false))
        compare(guideRequests, 3)
        settings.redButtonAction = ""
    }

    function test_renderErrorPinsControlsAndFocusesRetry() {
        fitPointerViewport()
        const previousTv = Platform.isTV
        const previousTouch = Platform.touchscreen
        Platform.isTV = true
        Platform.touchscreen = false
        try {
            const overlay = createTemporaryObject(overlayComponent, testCase)
            verify(overlay)
            overlay.controlsVisible = false
            waitForRendering(overlay)

            // Setting an error pins controls, focuses "Try again", and prevents fade-out.
            player.errorText = "Video output failed."
            verify(waitForPolish(overlay.Window.window))
            verify(overlay.isPinned(), "error state must pin controls")
            verify(overlay.controlsVisible, "error state must reveal controls")
            verify(!overlay.hideControls(), "autohide must not dismiss controls while error is shown")
            compare(overlay.focusZone, "errorRetry")

            const errText = Utils.find(overlay, it => it.objectName === "playerErrorText")
            const retryBtn = Utils.find(overlay, it => it.objectName === "playerRetryButton")
            const retryingLbl = Utils.find(overlay, it => it.objectName === "playerRetryingLabel")
            verify(errText && errText.visible && errText.text === "Video output failed.")
            verify(retryBtn && retryBtn.visible, "Try again button must be visible on error")
            compare(retryBtn.text, "Try again")
            verify(retryBtn.mapToItem(errText, 0, 0).x <= errText.implicitWidth + overlay.dp(32),
                   "keep the retry action next to the error on a wide screen")
            verify(retryBtn.focused, "Try again button must be focused when error appears")
            verify(!retryingLbl || !retryingLbl.visible)

            // Activating via remote OK calls App.retryPlayback().
            overlay.activate()
            compare(app.retryCalls, 1)

            // Tapping / clicking Try again also calls App.retryPlayback().
            mouseClick(retryBtn, retryBtn.width / 2, retryBtn.height / 2)
            compare(app.retryCalls, 2)

            // A render error can keep the player open during a manual retry.
            app.playbackRetrying = true
            verify(waitForPolish(overlay.Window.window))
            verify(!retryBtn.visible, "Try again button must hide during automatic retry")
            verify(retryingLbl && retryingLbl.visible, "Trying again... label must show during automatic retry")
            compare(retryingLbl.text, "Trying again…")
            overlay.activate()
            compare(app.retryCalls, 2, "activating while auto-retrying must not double-retry")

            // A retry that fails before replacing the surface restores focus.
            app.playbackRetrying = false
            verify(waitForPolish(overlay.Window.window))
            verify(retryBtn.visible && retryBtn.focused)
            compare(overlay.focusZone, "errorRetry")

            // Back still leaves playback even though controls are pinned by the error.
            verify(overlay.back())
            compare(player.stopCalls, 1)
        } finally {
            Platform.isTV = previousTv
            Platform.touchscreen = previousTouch
        }
    }

    function test_groupDriftDoesNotAnnounceSpeed() {
        capabilities.groupPlayback = true
        group.enabled = true
        const overlay = createTemporaryObject(overlayComponent, testCase, {
                                                  width: 1280,
                                                  height: 720
                                              })
        player.effectivePlaybackSpeed = 1.03
        const feedback = findChild(overlay, "playerSpeedFeedback")
        verify(feedback && !feedback.visible)
        overlay.controlsVisible = true
        const clock = findChild(overlay, "seekDurationLabel")
        tryVerify(() => clock.text.includes("Ends at"))
        verify(!clock.text.includes("×"), "nobody chose " + clock.text)
        player.effectivePlaybackSpeed = 1
        verify(!feedback.visible)
        player.effectivePlaybackSpeed = 1.03
        group.enabled = false
        tryVerify(() => clock.text.includes("1.03×"), 1000, "outside a group somebody did")
    }

    function test_renderErrorKeepsLentFileOpenUntilBack() {
        app.hasOneShotFiles = true
        const overlay = createTemporaryObject(overlayComponent, testCase)
        overlay.controlsVisible = false
        player.errorText = "Video output failed."
        verify(overlay.controlsVisible && overlay.isPinned())
        verify(!findChild(overlay, "playerRetryButton").visible)
        verify(overlay.focusZone !== "errorRetry")
        const error = findChild(overlay, "playerErrorText")
        verify(error.visible && error.text.includes("Open it again from the other app"))
        overlay.retryPlayback()
        compare(app.retryCalls, 0)
        compare(player.stopCalls, 0)
        verify(overlay.back())
        compare(player.stopCalls, 1)
    }

    function test_renderErrorHasNoSoloRetryInGroup() {
        capabilities.groupPlayback = true
        group.enabled = true
        const overlay = createTemporaryObject(overlayComponent, testCase)
        player.errorText = "Video output failed."
        verify(overlay.hasError && overlay.isPinned())
        verify(!overlay.retryButtonVisible)
        verify(overlay.focusZone !== "errorRetry")
        overlay.retryPlayback()
        compare(app.retryCalls, 0)
    }

    function test_speedToastFromMenuAndSeekBarSpeedIndicator() {
        const overlay = createTemporaryObject(overlayComponent, testCase)
        verify(overlay)
        overlay.controlsVisible = true
        waitForRendering(overlay)

        const seekBar = Utils.find(overlay, it => it.objectName === "playerSeekBar")
        const durationLabel = Utils.find(seekBar, it => it.objectName === "seekDurationLabel")
        verify(seekBar && durationLabel)
        // At 1x speed, duration label carries no speed indicator.
        verify(durationLabel.text.indexOf("×") < 0, "1x playback must not show a speed badge in seek label")

        // Open settings menu (which disables keyboard speed shortcuts) and step speed to 1.25x.
        overlay.openMenu("debug")
        tryVerify(() => overlay.menuKind === "debug")
        verify(!overlay.playbackSpeedShortcutsEnabled, "shortcuts are disabled while menu is open")

        overlay.adjustPlaybackSpeed(1)
        compare(player.effectivePlaybackSpeed, 1.25)
        verify(waitForPolish(overlay.Window.window))

        const speedToast = Utils.find(overlay, it => it.objectName === "playerSpeedFeedback")
        verify(speedToast && speedToast.visible, "speed toast must appear even when shortcuts are disabled")
        verify(Utils.text(speedToast, "Playback speed 1.25×"), "speed toast reports 1.25×")
        verify(durationLabel.text.indexOf("1.25×") >= 0, "seek bar time label must carry 1.25× while speed is not 1x: "
               + durationLabel.text)

        // Direct text entry in menu also updates toast and seek bar label.
        verify(overlay.applyPlaybackSpeedText("1.5"))
        compare(player.effectivePlaybackSpeed, 1.5)
        verify(speedToast.visible)
        verify(Utils.text(speedToast, "Playback speed 1.50×"))
        verify(durationLabel.text.indexOf("1.5×") >= 0, "seek bar time label carries 1.5×: " + durationLabel.text)

        // Returning to 1x removes speed from seek bar label, while still showing toast.
        overlay.applyPlaybackSpeedText("1")
        compare(player.effectivePlaybackSpeed, 1)
        verify(speedToast.visible)
        verify(Utils.text(speedToast, "Playback speed 1.00×"))
        verify(durationLabel.text.indexOf("×") < 0, "returning to 1x removes speed indicator from seek label")
    }

    function test_captureBufferedRange() {
        if (!TestScreenshots.directory)
            return
        const before = [Platform.isTV, Platform.touchscreen, Platform.hasDesktopPointer]
        const accent = PlayerTheme.Theme.accentIndex
        const sizes = [Screens.sizes[0], Screens.sizes[2],
                       {
                           name: "desktop",
                           width: 1440,
                           height: 900,
                           touch: false
                       }
              ]
        try {
            for (const size of sizes) {
                Platform.isTV = size.name === "tv"
                Platform.touchscreen = size.touch
                Platform.hasDesktopPointer = size.name === "desktop"
                timeProfile(size.width, size.height, 100)
                player.activeSegmentType = ""
                player.paused = true
                const frame = createTemporaryObject(framedOverlayComponent, testCase, {
                                                        width: size.width,
                                                        height: size.height
                                                    })
                const bar = findChild(frame, "playerSeekBar")
                for (const light of [false, true]) {
                    PlayerTheme.Theme.accentIndex = light ? 1 : 0
                    frame.color = light ? "#f6f1ea" : "#141820"
                    const capture = (phase, at, start, end, busy) => {
                        frame.overlay.showControls("timeline")
                        player.positionSeconds = at
                        player.bufferedRange = Qt.point(start, end)
                        player.bufferingShown = Boolean(busy)
                        tryCompare(bar, "position", at)
                        tryVerify(() => findChild(bar, "bufferedRange").visible)
                        screenshot.save(testCase, frame, "cache-" + size.name + (light ? "-light-" : "-dark-") + phase)
                    }
                    capture("start", 0, 0, 31)
                    capture("inside-before", 31, 12, 58)
                    capture("inside-during", 45, 12, 58, true)
                    capture("inside-after", 45, 12, 58)
                    capture("outside-before", 45, 12, 58)
                    capture("outside-during", 73, 12, 58, true)
                    capture("outside-after", 73, 68, 86)
                    capture("end", 90, 62, 90)
                }
                frame.destroy()
            }
        } finally {
            PlayerTheme.Theme.accentIndex = accent
            Platform.isTV = before[0]
            Platform.touchscreen = before[1]
            Platform.hasDesktopPointer = before[2]
            timeProfile(1440, 900, 100)
            PlayerTheme.Metrics.keyboardFocusActive = true
        }
    }

    function test_capturePreviousChannel() {
        if (!TestScreenshots.directory)
            return
        const before = [Platform.isTV, Platform.touchscreen, Platform.hasDesktopPointer]
        try {
            player.live = true
            liveTv.hasPrevious = true
            liveTv.previousChannel = {
                channelNumber: "5",
                title: "Horizon"
            }
            for (const size of [Screens.sizes[0], Screens.sizes[2]]) {
                Platform.isTV = !size.touch
                Platform.touchscreen = size.touch
                Platform.hasDesktopPointer = false
                timeProfile(size.width, size.height, 100)
                const frame = createTemporaryObject(framedOverlayComponent, testCase, {
                                                        width: size.width,
                                                        height: size.height
                                                    })
                frame.overlay.openMenu("debug")
                tryVerify(() => Utils.list(findChild(frame, "playerOptionMenu")).itemAtIndex(0))
                screenshot.save(testCase, frame, "previous-" + size.name)
                frame.destroy()
            }
        } finally {
            Platform.isTV = before[0]
            Platform.touchscreen = before[1]
            Platform.hasDesktopPointer = before[2]
            timeProfile(1440, 900, 100)
            PlayerTheme.Metrics.keyboardFocusActive = true
        }
    }

    function test_captureGoTo() {
        if (!TestScreenshots.directory)
            return
        const before = [Platform.isTV, Platform.touchscreen, Platform.hasDesktopPointer]
        try {
            for (const [w, h, zoom] of [[412, 915, 100], [412, 915, 150], [1280, 800, 100], [1920, 1080, 100]]) {
                Platform.isTV = w === 1920
                Platform.touchscreen = w === 412
                Platform.hasDesktopPointer = w === 1280
                timeProfile(w, h, zoom)
                player.durationSeconds = 7200
                player.positionSeconds = 3750
                const frame = createTemporaryObject(framedOverlayComponent, testCase, {
                                                        width: w,
                                                        height: h
                                                    })
                frame.overlay.openMenu("goTo")
                const menu = Utils.list(findChild(frame, "playerOptionMenu"))
                tryVerify(() => menu.itemAtIndex(3) !== null)
                waitForRendering(frame)
                if (Platform.touchscreen && zoom === 100) {
                    const field = findChild(menu.itemAtIndex(1), "menuRowStepperInput")
                    tapNumber(field)
                    tryVerify(() => field.activeFocus)
                    compare(menu.currentIndex, 1)
                }
                screenshot.save(testCase, frame, "r2-go-to-" + w + "-" + zoom)
                frame.destroy()
            }
        } finally {
            Platform.isTV = before[0]
            Platform.touchscreen = before[1]
            Platform.hasDesktopPointer = before[2]
            timeProfile(1440, 900, 100)
            PlayerTheme.Metrics.keyboardFocusActive = true
        }
    }

    function test_captureTouchRemoteScreenshots() {
        if (!TestScreenshots.directory)
            return
        const previousTv = Platform.isTV
        const previousTouch = Platform.touchscreen
        const previousDesktop = Platform.hasDesktopPointer
        const previousZoom = ThemeModule.Metrics.zoomPercent
        const previousW = testCase.width
        const previousH = testCase.height

        function capture(name, w, h, zoom, isTv, isTouch, setupFn) {
            Platform.isTV = isTv
            Platform.touchscreen = isTouch
            Platform.hasDesktopPointer = !isTv && !isTouch
            ThemeModule.Metrics.viewportWidth = w
            ThemeModule.Metrics.viewportHeight = h
            ThemeModule.Metrics.zoomPercent = zoom
            ThemeModule.Metrics.coarsePointer = isTouch
            const frame = createTemporaryObject(framedOverlayComponent, testCase, {
                                                    "width": w,
                                                    "height": h
                                                })
            verify(frame)
            setupFn(frame.overlay)
            waitForRendering(frame)
            screenshot.save(testCase, frame, name)
            frame.destroy()
        }

        try {
            // Item 2 & 3: Touch & TV settings menus with Volume, Mute, Shuffle
            capture("menu-touch-412x915", 412, 915, 100, false, true, function (ov) {
                player.volume = 80
                player.muted = false
                playQueue.count = 4
                playQueue.shuffled = true
                ov.openMenu("debug")
            })
            capture("menu-touch-412x915-150", 412, 915, 150, false, true, function (ov) {
                player.volume = 80
                player.muted = true
                playQueue.count = 4
                playQueue.shuffled = true
                ov.openMenu("debug")
            })
            capture("menu-tv-1920x1080", 1920, 1080, 100, true, false, function (ov) {
                player.volume = 65
                player.muted = false
                playQueue.count = 4
                playQueue.shuffled = false
                ov.openMenu("debug")
            })
            capture("menu-tv-1920x1080-150", 1920, 1080, 150, true, false, function (ov) {
                player.volume = 65
                player.muted = true
                playQueue.count = 4
                playQueue.shuffled = true
                ov.openMenu("debug")
            })

            for (const tv of [false, true]) {
                const name = tv ? "sleep-tv-1920x1080" : "sleep-phone-412x915"
                capture(name, tv ? 1920 : 412, tv ? 1080 : 915, 100, tv, !tv, ov => ov.openMenu("sleep"))
                capture(name + "-end", tv ? 1920 : 412, tv ? 1080 : 915, 100, tv, !tv, ov => {
                    ov.openMenu("sleep")
                    waitForRendering(ov)
                    for (let i = 1; i < ov.menuOptions.length; ++i)
                        verify(ov.routeKey(Qt.Key_Down, "press", false))
                })
                app.setSleepTimerMinutes(240)
                capture(name + "-running", tv ? 1920 : 412, tv ? 1080 : 915, 100, tv, !tv, ov => ov.openMenu("sleep"))
                app.setSleepTimerMinutes(0)
            }

            // Item 4: Live TV Guide button in transport bar
            capture("live-guide-412x915", 412, 915, 100, false, true, function (ov) {
                player.live = true
                player.seekable = false
                ov.controlsVisible = true
                ov.focusZone = "actions"
                ov.actionIndex = ov.barActions.indexOf("guide")
            })
            capture("live-guide-1440x900", 1440, 900, 100, false, false, function (ov) {
                player.live = true
                player.seekable = false
                ov.controlsVisible = true
                ov.focusZone = "actions"
                ov.actionIndex = ov.barActions.indexOf("guide")
            })
            capture("live-guide-1920x1080", 1920, 1080, 100, true, false, function (ov) {
                player.live = true
                player.seekable = false
                ov.controlsVisible = true
                ov.focusZone = "actions"
                ov.actionIndex = ov.barActions.indexOf("guide")
            })

            // Item 5: Error pinned with focused Try again + auto-retrying state
            player.live = false
            player.seekable = true
            capture("error-retry-412x915", 412, 915, 100, false, true, function (ov) {
                app.playbackRetrying = false
                player.errorText = "Video output failed."
            })
            capture("error-retry-1440x900", 1440, 900, 100, false, false, function (ov) {
                app.playbackRetrying = false
                player.errorText = "Video output failed."
            })
            capture("error-retry-1440x900-150", 1440, 900, 150, false, false, function (ov) {
                app.playbackRetrying = false
                player.errorText = "Video output failed."
            })
            capture("error-retry-1920x1080", 1920, 1080, 100, true, false, function (ov) {
                app.playbackRetrying = false
                player.errorText = "Video output failed."
            })
            capture("error-retrying-1440x900", 1440, 900, 100, false, false, function (ov) {
                app.playbackRetrying = true
                player.errorText = "Video output failed."
            })

            // Item 6: Speed toast + seek bar speed badge
            app.playbackRetrying = false
            player.errorText = ""
            capture("speed-412x915", 412, 915, 100, false, true, function (ov) {
                ov.controlsVisible = true
                ov.adjustPlaybackSpeed(1)
            })
            capture("speed-1440x900", 1440, 900, 100, false, false, function (ov) {
                player.playbackSpeed = 1
                player.effectivePlaybackSpeed = 1
                ov.controlsVisible = true
                ov.adjustPlaybackSpeed(1)
            })
            capture("speed-1440x900-150", 1440, 900, 150, false, false, function (ov) {
                player.playbackSpeed = 1
                player.effectivePlaybackSpeed = 1
                ov.controlsVisible = true
                ov.adjustPlaybackSpeed(1)
            })
        } finally {
            Platform.isTV = previousTv
            Platform.touchscreen = previousTouch
            Platform.hasDesktopPointer = previousDesktop
            ThemeModule.Metrics.zoomPercent = previousZoom
            ThemeModule.Metrics.viewportWidth = previousW
            ThemeModule.Metrics.viewportHeight = previousH
            ThemeModule.Metrics.coarsePointer = false
            player.errorText = ""
            app.playbackRetrying = false
            player.live = false
            player.seekable = true
            player.playbackSpeed = 1
            player.effectivePlaybackSpeed = 1
        }
    }

    function test_controlsLiftAndRestoreSubtitleClearance() {
        player.subtitleBottomClearance = 0
        const overlay = createTemporaryObject(overlayComponent, testCase, {
                                                  width: 400,
                                                  height: 920
                                              })
        verify(overlay)
        overlay.controlsVisible = false
        verify(waitForPolish(overlay.Window.window))
        compare(player.subtitleBottomClearance, 0, "hidden controls leave subtitles at resting position")

        overlay.controlsVisible = true
        verify(waitForPolish(overlay.Window.window))
        verify(player.subtitleBottomClearance > 150, "visible controls push HUD clearance to player (got "
               + player.subtitleBottomClearance + ")")

        overlay.subtitleSettingsVisible = true
        verify(waitForPolish(overlay.Window.window))
        compare(player.subtitleBottomClearance, 0, "subtitle settings preview clears HUD lift")

        overlay.subtitleSettingsVisible = false
        verify(waitForPolish(overlay.Window.window))
        verify(player.subtitleBottomClearance > 150, "closing subtitle settings restores HUD lift")

        overlay.controlsVisible = false
        verify(waitForPolish(overlay.Window.window))
        compare(player.subtitleBottomClearance, 0, "hiding controls restores resting subtitle position")

        overlay.controlsVisible = true
        verify(player.subtitleBottomClearance > 150)
        overlay.visible = false
        compare(player.subtitleBottomClearance, 0, "leaving the player takes the lift along")
        overlay.visible = true
        verify(player.subtitleBottomClearance > 150, "the next film starts with its controls up")
        const wasTv = Platform.isTV
        Platform.isTV = true
        const onTv = player.subtitleBottomClearance
        Platform.isTV = wasTv
        compare(onTv, 0, "a television leaves its subtitles where they are")
    }

    function test_trackPopupClearsTextOnly_data() {
        return [
                    {
                        tag: "audio",
                        kind: "audio"
                    },
                    {
                        tag: "subtitles",
                        kind: "subtitles"
                    },
                    {
                        tag: "television",
                        kind: "audio",
                        tv: true
                    }
                ]
    }

    function test_trackPopupClearsTextOnly(data) {
        const wasTv = Platform.isTV
        try {
            Platform.isTV = !!data.tv
            player.embeddedVideoOutput = !data.tv
            timeProfile(data.tv ? 1920 : 1280, data.tv ? 1080 : 800, 100)
            const page = createTemporaryObject(routedPlayer, testCase).activeTarget
            const overlay = page.requireOverlay()
            overlay.controlsVisible = true
            waitForRendering(overlay)
            const area = overlay.videoPlace.area
            const resting = overlay.subtitleBottomClearance
            overlay.openMenu(data.kind)
            const menu = findChild(overlay, "playerOptionMenu")
            tryVerify(() => menu.visible && menu.height > 0)
            waitForRendering(overlay)
            compare(overlay.videoPlace.area, area)
            compare(player.subtitleBottomClearance, resting)
            compare(player.subtitleMenu, rectIn(menu, page))
            overlay.back()
            tryCompare(player, "subtitleBottomClearance", resting)
            tryCompare(player, "subtitleMenu", Qt.rect(0, 0, 0, 0))
        } finally {
            Platform.isTV = wasTv
            player.embeddedVideoOutput = false
        }
    }

    function test_repositionOnlyCoveredTvSubtitles() {
        const wasTv = Platform.isTV
        const wasWeb = Platform.isWebOS
        try {
            Platform.isTV = true
            Platform.isWebOS = true
            player.selectedSubtitleIndex = 1
            player.embeddedVideoOutput = false
            timeProfile(1920, 1080, 100)
            const page = createTemporaryObject(routedPlayer, testCase).activeTarget
            const overlay = page.requireOverlay()
            overlay.openMenu("debug")
            const menu = findChild(overlay, "playerOptionMenu")
            tryVerify(() => menu.visible && menu.height > 0)
            const box = rectIn(menu, page)
            verify(!findChild(overlay, "playerHudShadow").visible)
            verify(!findChild(overlay, "playerHud").visible)
            compare(player.subtitleMenu.height, 0, "mpv keeps drawing at the original position")
            const below = Qt.rect(560, box.bottom + 12, 800, 160)
            compare(page.placeSubtitle(below), below)
            const sign = Qt.rect(100, box.y + 40, 220, 80)
            compare(page.placeSubtitle(sign), sign)
            const signAndDialogue = Qt.rect(300, 60, 1300, below.bottom - 60)
            compare(page.placeSubtitle(signAndDialogue), signAndDialogue)
            const touched = Qt.rect(560, box.bottom - 12, 800, 160)
            compare(page.placeSubtitle(touched), Qt.rect(560, box.bottom, 800, 160))
            const high = Qt.rect(560, box.y - 65, 800, 80)
            compare(page.placeSubtitle(high).bottom, box.y)
            const large = page.placeSubtitle(Qt.rect(210, 620, 1500, 400))
            verify(large.y >= box.bottom && large.bottom <= page.height)
            compare(large.width / large.height, 1500 / 400)
            player.secondarySubtitleIndex = 2
            compare(player.subtitleMenu, box, "mpv places a pair of languages separately")
            compare(page.placeSubtitle(touched), touched)
            player.secondarySubtitleIndex = 0
            overlay.back()
            compare(page.placeSubtitle(touched), touched)
        } finally {
            Platform.isTV = wasTv
            Platform.isWebOS = wasWeb
        }
    }

    function test_televisionTextClearOfPanel_data() {
        return [
                    {
                        tag: "settings at 150",
                        open: "openMenu",
                        surface: "playerOptionMenu",
                        zoom: 150
                    },
                    {
                        tag: "queue",
                        open: "openQueuePanel",
                        surface: "queuePanelSurface"
                    },
                    {
                        tag: "chapters",
                        open: "openChaptersPanel",
                        surface: "chaptersPanelSurface"
                    },
                    {
                        tag: "settings",
                        open: "openMenu",
                        surface: "playerOptionMenu"
                    }
                ]
    }

    function test_televisionTextClearOfPanel(data) {
        const wasTv = Platform.isTV
        try {
            Platform.isTV = true
            timeProfile(1920, 1080, data.zoom ?? 100)
            const page = createTemporaryObject(routedPlayer, testCase).activeTarget
            const overlay = page.requireOverlay()
            overlay.controlsVisible = true
            overlay[data.open](data.open === "openMenu" ? "debug" : undefined)
            waitForRendering(overlay)
            const panel = rectIn(findChild(overlay, data.surface), page)
            const [side, back] = player.subtitleSideClearance
            const bottom = page.height - player.subtitleBottomClearance
            if (data.open === "openMenu") {
                compare(side, 0)
                compare(bottom, page.height, "the menu leaves the usual baseline available")
                compare(player.subtitleMenu, panel)
            } else {
                compare(player.subtitleMenu.height, 0, "beside a panel the controls are the limit")
                verify(side >= page.width - panel.x && side < page.width * 0.4, "beside the panel: " + side)
                verify(bottom <= rectIn(findChild(overlay, "playerHud"), page).y, "and above the controls")
            }
            overlay.back()
            tryVerify(() => player.subtitleSideClearance[0] === 0 && player.subtitleBottomClearance === 0, 2000,
            "back in its place")
        } finally {
            Platform.isTV = wasTv
        }
    }

    function test_secondSubtitleLearnsWhereBackIs() {
        const overlay = createTemporaryObject(overlayComponent, testCase)
        overlay.controlsVisible = true
        const back = rectIn(findChild(overlay, "playerBackButton"), overlay)
        const reach = player.subtitleSideClearance[1]
        verify(back.width > 0 && reach.width > back.x + back.width && reach.height >= back.y + back.height, reach
               + " for " + back)
        overlay.controlsVisible = false
        compare(player.subtitleSideClearance[1], Qt.size(0, 0))
    }

    function test_restingPointerDoesNotHighlightControlsWhilePanelIsOpen() {
        const previousPointer = Metrics.pointerActive
        Metrics.pointerActive = true
        try {
            const overlay = createTemporaryObject(overlayComponent, testCase, {
                                                      width: 850,
                                                      height: 760
                                                  })
            verify(overlay)
            Utils.fitToWindow(overlay)
            overlay.controlsVisible = true
            overlay.focusZone = "actions"
            overlay.actionIndex = overlay.barActions.indexOf("queue")
            verify(waitForPolish(overlay.Window.window))

            const bar = Utils.find(overlay, it => it.objectName === "playerTransportBar")
            const fsBtn = bar.actionTarget("fullscreen")
            const backBtn = Utils.find(overlay, it => it.objectName === "playerBackButton")
            verify(fsBtn && backBtn)

            mouseMove(fsBtn, fsBtn.width / 2, fsBtn.height / 2)
            waitForRendering(overlay)
            compare(fsBtn.emphasized, true, "pointer over transport button highlights it while no panel is open")

            overlay.queuePanelVisible = true
            waitForRendering(overlay)
            compare(fsBtn.emphasized, false, "resting pointer must not highlight transport button while panel is open")
            compare(fsBtn.border.width, 0)

            mouseMove(backBtn, backBtn.width / 2, backBtn.height / 2)
            waitForRendering(overlay)
            compare(backBtn.highlighted, false, "resting pointer must not highlight back button while panel is open")

            overlay.queuePanelVisible = false
            waitForRendering(overlay)
            compare(backBtn.highlighted, true, "closing panel restores pointer highlight")
        } finally {
            Metrics.pointerActive = previousPointer
        }
    }

    function test_backLeavesOneMenuLevel_data() {
        return [
                    {
                        tag: "sleep timer"
                    },
                    {
                        tag: "quality, opened over Chapters"
                    }
                ]
    }

    function test_backLeavesOneMenuLevel(data) {
        const action = data.tag === "sleep timer" ? "sleep" : "quality"
        capabilities.streamQuality = true
        const overlay = createTemporaryObject(overlayComponent, testCase)
        if (action === "quality")
            overlay.openChaptersPanel()
        overlay.openMenu("debug")
        const row = overlay.debugOptions.findIndex(o => o.action === action)
        verify(row >= 0)
        overlay.activateMenuItem(row)
        compare(overlay.menuKind, action)
        overlay.back()
        compare(overlay.menuKind, "debug")
        tryCompare(Utils.list(findChild(overlay, "playerOptionMenu")), "currentIndex", row)
        overlay.back()
        compare(overlay.menuKind, "")
        compare(overlay.chaptersPanelVisible, action === "quality")
    }

    QtObject {
        id: noProviders
        property var accounts: []
    }

    function chooseSetting(overlay, action) {
        const row = overlay.debugOptions.findIndex(option => option.action === action)
        verify(row >= 0, action)
        overlay.activateMenuItem(row)
        compare(overlay.menuKind, action)
    }

    function test_backForgetsAMenuThatWasLeft() {
        capabilities.groupPlayback = true
        SurfaceFixture.install("Providers", noProviders)
        const overlay = createTemporaryObject(overlayComponent, testCase)
        overlay.openMenu("debug")
        chooseSetting(overlay, "sleep")
        overlay.activateMenuItem(1)
        compare(overlay.menuKind, "")
        overlay.openSyncPlayMenu()
        verify(overlay.isMenuOpen())
        overlay.back()
        compare(overlay.menuKind, "", "Watch together was not opened from the settings")
        verify(!overlay.isMenuOpen())
    }

    function test_backFindsTheRowAfterAFold() {
        const overlay = createTemporaryObject(overlayComponent, testCase)
        overlay.openMenu("debug")
        const rows = overlay.debugOptions.length
        chooseSetting(overlay, "repeat")
        testCase.width = 330
        tryVerify(() => overlay.debugOptions.length > rows)
        overlay.back()
        const list = Utils.list(findChild(overlay, "playerOptionMenu"))
        tryVerify(() => overlay.debugOptions[list.currentIndex]?.action === "repeat")
    }

    function test_backKeepsTheChosenChapter() {
        const overlay = createTemporaryObject(overlayComponent, testCase)
        overlay.openChaptersPanel(2)
        const list = findChild(overlay, "chapterList")
        tryCompare(list, "currentIndex", 2)
        overlay.openMenu("debug")
        chooseSetting(overlay, "sleep")
        overlay.back()
        overlay.back()
        verify(overlay.chaptersPanelVisible)
        tryCompare(list, "currentIndex", 2)
    }

    // Both theme singletons: this file's own and the one behind the player.
    function onTouchScreen(width, height, check) {
        const previousTouch = Platform.touchscreen
        const themes = [ThemeModule.Metrics, PlayerTheme.Metrics]
        const before = themes.map(metrics => ({
            width: metrics.viewportWidth,
            height: metrics.viewportHeight,
            touch: false
        }))
        try {
            Platform.touchscreen = true
            testCase.width = width
            testCase.height = height
            for (const metrics of themes)
                Screens.applySize(metrics, {
                                      width: width,
                                      height: height,
                                      touch: true
                                  })
            check(themes)
        } finally {
            Platform.touchscreen = previousTouch
            themes.forEach((metrics, index) => Screens.applySize(metrics, before[index]))
        }
    }

    Component {
        id: insetOverlayComponent
        Pages.PlayerOverlayPage {
            width: testCase.width
            height: testCase.height
            SafeArea.additionalMargins.right: 60
        }
    }

    // A camera beside the picture took its room twice from the controls.
    function test_controlsReachThePanelBesideACamera() {
        onTouchScreen(1000, 760, () => {
            const overlay = createTemporaryObject(insetOverlayComponent, testCase)
            const hud = findChild(overlay, "playerHud")
            for (const panel of [["queuePanelSurface", () => overlay.openQueuePanel()], ["playerOptionMenu", ()
                                                                                         => overlay.openMenu(
                                                                                                "debug")]]) {
                panel[1]()
                const surface = Utils.find(overlay, it => it.objectName === panel[0] && it.visible)
                tryVerify(() => {
                    const gap = rectIn(surface, overlay).x - rectIn(hud, overlay).right
                    return gap >= 0 && gap <= overlay.dp(20) + 2
                }, 5000, panel[0])
            }
        })
    }

    function test_settingsFitWhereItIsTight_data() {
        return [
                    {
                        tag: "phone on its side",
                        width: 915,
                        height: 412
                    },
                    {
                        tag: "unfolded, upright",
                        width: 791,
                        height: 1047
                    }
                ]
    }

    function test_settingsFitWhereItIsTight(data) {
        onTouchScreen(data.width, data.height, () => {
            const overlay = createTemporaryObject(overlayComponent, testCase)
            overlay.openMenu("debug")
            const menu = findChild(overlay, "playerOptionMenu")
            const list = Utils.list(menu)
            const whole = row => {
                const item = list.itemAtIndex(row)
                return item && item.y - list.originY + item.height <= list.height + 1
            }
            tryVerify(() => whole(5), 5000, "six rows")
            for (let row = 0; row < 6; ++row) {
                const item = list.itemAtIndex(row)
                verify(!item.stepperStacked, item.label)
                verify(item.height >= 48)
            }
            const close = Utils.find(menu, it => it.objectName === "panelCloseButton" && it.visible)
            verify(close && close.width >= 48 && close.height >= 48)
            mouseClick(close)
            compare(overlay.menuKind, "")
        })
    }

    function test_sheetsLeaveThePictureUntilPulledUp() {
        onTouchScreen(412, 915, () => {
            const overlay = createTemporaryObject(overlayComponent, testCase)
            overlay.openChaptersPanel()
            const chapters = findChild(overlay, "chaptersPanelSurface")
            const list = findChild(overlay, "chapterList")
            tryVerify(() => chapters.pulled === 0 && list.height > 0 && list.height >= list.contentHeight - 1)
            verify(chapters.height < testCase.height * 0.5, "three chapters")
            compare(Math.round(rectIn(chapters, overlay).bottom), testCase.height)

            const many = []
            for (let i = 0; i < 30; ++i)
                many.push({
                              "title": "Chapter " + i,
                              "start": i
                          })
            player.chapters = many
            tryVerify(() => Math.abs(chapters.height - testCase.height * 0.6) < 2)
            const top = rectIn(chapters, overlay).y
            mouseDrag(overlay, 200, top + 12, 0, -160, Qt.LeftButton, Qt.NoModifier, 20)
            tryVerify(() => Math.abs(chapters.height - testCase.height * 0.85) < 2, 5000, "pulled up")
            compare(Math.round(rectIn(chapters, overlay).bottom), testCase.height)

            overlay.openMenu("debug")
            const menu = findChild(overlay, "playerOptionMenu")
            tryVerify(() => menu.sheetOffset === 0 && Math.abs(menu.height - testCase.height * 0.6) < 2)
            const touch = touchEvent(overlay)
            const y = menu.mapToItem(overlay, 0, 0).y + 12
            touch.press(0, overlay, 200, y).commit()
            for (let step = 1; step <= 8; ++step) {
                wait(16)
                touch.move(0, overlay, 200, y - step * 20).commit()
            }
            touch.release(0, overlay, 200, y - 160).commit()
            tryVerify(() => Math.abs(menu.height - testCase.height * 0.85) < 2, 5000, "pulled up")
            compare(overlay.menuKind, "debug")
        })
    }

    function test_panelsBelongToTheEdgeUnderAFinger_data() {
        return [
                    {
                        tag: "unfolded",
                        width: 850,
                        height: 760,
                        sheet: false
                    },
                    {
                        tag: "phone on its side",
                        width: 915,
                        height: 412,
                        sheet: false
                    },
                    {
                        tag: "phone",
                        width: 412,
                        height: 915,
                        sheet: true
                    }
                ]
    }

    function test_panelsBelongToTheEdgeUnderAFinger(data) {
        onTouchScreen(data.width, data.height, themes => {
            const overlay = createTemporaryObject(overlayComponent, testCase)
            for (const panel of [["queuePanelSurface", () => overlay.openQueuePanel()], ["chaptersPanelSurface", ()
                                                                                         => overlay.openChaptersPanel()],
                                 ["playerOptionMenu", () => overlay.openMenu("debug")]]) {
                panel[1]()
                const surface = Utils.find(overlay, it => it.objectName === panel[0] && it.visible)
                verify(surface, panel[0])
                tryVerify(() => {
                    const area = rectIn(surface, overlay)
                    return Math.round(area.x + area.width) === data.width && Math.round(area.y + area.height)
                            === data.height && (data.sheet ? Math.round(area.x) === 0 && area.y > 0 : Math.round(
                                                                 area.y) === 0 && area.x > data.width / 2)
                }, 5000, panel[0])
            }
            overlay.back()
            compare(overlay.menuKind, "")
            verify(overlay.chaptersPanelVisible, "the menu came from Chapters")
            overlay.back()
            let gear = null
            tryVerify(() => {
                gear = Utils.find(overlay, it => it.objectName === "playerSettingsButton" && it.visible)
                return gear !== null
            })
            overlay.focusZone = "actions"
            overlay.actionIndex = gear.globalIndex
            verify(overlay.controlsVisible && !gear.emphasized, "no ring after a tap")
            for (const metrics of themes)
                metrics.keyboardFocusActive = true
            verify(gear.emphasized)
        })
    }
}
