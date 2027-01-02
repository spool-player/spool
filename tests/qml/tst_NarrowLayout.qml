import QtQuick
import QtQuick.Layouts
import QtTest
import Spool as Spool
import "../../qml/pages" as Pages
import "../../qml/pages/SettingsNavigation.js" as SettingsNavigation
import "../../qml/primitives" as Primitives
import "../../qml/browse" as Browse
import "../../qml/shell" as Shell
import "../../qml/theme" as ThemeModule
import "SurfaceTestUtils.js" as Utils
import "LayoutAuditUtils.js" as Audit
import "ScreenshotUtils.js" as Screenshots

TestCase {
    id: testCase
    name: "NarrowLayout"
    width: 1280
    height: 900
    visible: true
    when: windowShown

    property var activatedCalls: []

    // Grab the whole overlay, including the part beyond the test window.
    TestScreenshot {
        id: screenshot
    }

    QtObject {
        id: playerMock
        property bool sessionActive: true
        property bool visible: true
        property bool live: false
        property bool seekable: false
        property bool paused: false
        property bool seeking: false
        property bool bufferingShown: false
        property bool fileLoaded: true
        property bool backAllowed: true
        property bool muted: false
        property real volume: 80
        property string mediaKind: "video"
        property string title: "Horizon Drift"
        property double positionSeconds: 600
        property double durationSeconds: 5400
        property real effectivePlaybackSpeed: 1.0
        property int audioDelayMs: 0
        property int fileAudioDelayMs: 0
        property int subtitleDelayMs: 0
        property bool audioPassthroughEnabled: false
        property bool pictureModeAvailable: true
        property string pictureMode: "fit"
        property string playbackMethod: "Direct play"
        property string errorText: ""
        property bool debugOsdVisible: false
        property bool trickplayAvailable: false
        function setSubtitleSideClearance() {
        }
        function setSubtitleBottomClearance() {
        }
        property string activeSegmentType: ""
        property double activeSegmentEndSeconds: 0
        property bool hasChapters: true
        property int currentChapter: 0
        property var chapters: [
            {
                "title": "Opening Credits",
                "start": 0
            },
            {
                "title": "Arrival at Station",
                "start": 900
            },
            {
                "title": "Finale",
                "start": 4200
            }
        ]
        property var audioTracks: ["English 5.1", "Japanese 5.1"]
        property int selectedAudioIndex: 0
        property var subtitleTracks: ["Off", "English", "Spanish"]
        property int selectedSubtitleIndex: 1
        property int secondarySubtitleIndex: 0

        signal playbackStateChanged

        function seekAnchorSeconds() {
            return positionSeconds
        }
        function previewSeekBy(delta) {
            testCase.activatedCalls.push("seek:" + delta)
        }
        function seekBack() {
            testCase.activatedCalls.push("seekBack")
        }
        function seekForward() {
            testCase.activatedCalls.push("seekForward")
        }
        function seekTimeline(seconds) {
            positionSeconds = seconds
            testCase.activatedCalls.push("timeline:" + seconds)
        }
        function seek(seconds) {
            positionSeconds = seconds
            testCase.activatedCalls.push("seekTo:" + seconds)
        }
        function togglePause() {
            paused = !paused
            testCase.activatedCalls.push("pause")
        }
        function previousChapter() {
            testCase.activatedCalls.push("prevChapter")
        }
        function nextChapter() {
            testCase.activatedCalls.push("nextChapter")
        }
        function toggleMuted() {
            muted = !muted
            testCase.activatedCalls.push("mute")
        }
        function setVolume(v) {
            volume = v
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
        function setPictureMode(m) {
            pictureMode = m
        }
        function toggleDebugOsd() {
            debugOsdVisible = !debugOsdVisible
        }
        function stopWithReason(r) {
            testCase.activatedCalls.push("stop:" + r)
        }
        function releaseMpvKeys() {
        }
        function trickplayForSeconds() {
            return ({
                        available: false
                    })
        }
    }

    QtObject {
        id: queueMock
        signal queueChanged
        property int count: 4
        property int currentIndex: 1
        property bool canGoPrevious: true
        property bool canGoNext: true
        property bool hasPlaylistItems: false
        property string repeatMode: "RepeatNone"
        property var currentEntry: ({
                                        "itemType": "Episode",
                                        "title": "The Long Journey Through the Outer Reach of Andromeda",
                                        "seriesName": "Horizon Drift",
                                        "episodeCode": "S01E02",
                                        "albumArtist": "Klara Lindholm & the Chamber Ensemble",
                                        "album": "Nocturnes for an Empty Station",
                                        "year": 2025
                                    })
        function get(i) {
            return currentEntry
        }
    }

    QtObject {
        id: appMock
        property bool busy: false
        property string busyText: ""
        property var playbackAlternates: []
        property var upNextItem: ({
                                      "title": ""
                                  })
        property string upNextEpisodeCode: ""
        property real upNextProgress: 0
        property bool upNextHasCredits: false
        property real upNextRemainingSeconds: 0
        property string playingItemId: "acct:item-1"
        property var bufferingPrompt: ({})
        property string sleepTimerMode: "off"
        property int sleepTimerRemainingSeconds: 0

        function playQueuePrevious() {
            testCase.activatedCalls.push("prevQueue")
        }
        function playQueueNext() {
            testCase.activatedCalls.push("nextQueue")
        }
        function streamingQualityOptions() {
            return []
        }
        function setUpNextScrubbing() {
        }
        function setRepeatMode(m) {
            queueMock.repeatMode = m
        }
    }

    QtObject {
        id: groupMock
        property bool enabled: false
        property bool waitingForPlayback: false
        property bool loadingGroups: false
        property string repeatMode: "RepeatNone"
        property var groups: []
        signal groupChanged
        function refreshGroups() {
            testCase.activatedCalls.push("refreshGroups")
        }
    }

    QtObject {
        id: capabilitiesMock
        property bool liveTv: true
        property bool groupPlayback: true
        property bool streamQuality: true
        property bool segments: false
        signal changed
    }

    QtObject {
        id: settingsMock
        property var values: ({
                                  "playback/showVolumeSlider": true,
                                  // Not while a slow machine still measures them.
                                  "playback/controlFadeDelaySeconds": 3600,
                                  "providers/updates": "ask"
                              })
        property bool playerControlTooltipsEnabled: false
        property int audioDelayMs: 0
        property string audioDelayTargetLabel: "Speakers"
        property var activeAudioFilterNames: []
        property bool nightModeEnabled: false
        property bool nightModeAvailable: false
        property string redButtonAction: "none"
        property string greenButtonAction: "none"
        property string yellowButtonAction: "none"
        property string blueButtonAction: "none"
        function value(key) {
            return values[key]
        }
        function completePlayerControlTooltipSession() {
        }
    }

    QtObject {
        id: nativeWindowMock
        property bool fullScreen: false
        function toggleFullScreen() {
            fullScreen = !fullScreen
            testCase.activatedCalls.push("fullscreen")
        }
    }

    QtObject {
        id: sourcesMock
        signal alternatesChanged(var itemIds)
        signal sourceChoicesReady(int requestId, string itemId, var rows)
        function sourceNames() {
            return []
        }
        function requestSourceChoices() {
            return 0
        }
    }

    QtObject {
        id: remoteMock
        property bool available: true
        property string selectedTargetId: ""
    }

    QtObject {
        id: providersMock
        property var accounts: [
            {
                id: "acct-1",
                label: "Demo",
                providerName: "Jellyfin",
                capabilities: {
                    groupPlayback: true
                },
                running: true,
                enabled: true,
                needsSignIn: false,
                issues: []
            }
        ]
    }

    QtObject {
        id: storeMock
        property var updates: [
            {
                id: "example",
                name: "Example Media Provider",
                version: "0.2.5",
                notes: "Faster home screen loading and fixed episode artwork.",
                review: false,
                dismissed: false
            }
        ]
        function update(id) {
            testCase.activatedCalls.push("update:" + id)
        }
        function dismissUpdate(id) {
            testCase.activatedCalls.push("dismiss:" + id)
        }
    }

    ListModel {
        id: liveTvChannelsModel
    }

    ListModel {
        id: liveTvGuideModel
        function showViewport() {
        }
        function programmeAt(row, ms) {
            return {
                "id": "p-" + row,
                "title": "Global Evening Briefing with Extended Special Report",
                "startMs": ms - 600000,
                "endMs": ms + 1200000,
                "flags": []
            }
        }
        function adjacentProgramme() {
            return ({})
        }
    }

    QtObject {
        id: liveTvMock
        property string pendingNumber: ""
        function offers(itemId) {
            return itemId === "acct:item-1"
        }
        property var accounts: [
            {
                "id": "acct-1",
                "name": "Home TV",
                "server": "Home TV"
            },
            {
                "id": "acct-2",
                "name": "Cabin TV",
                "server": "Cabin TV"
            }
        ]
        property string accountId: "acct-1"
        property var channels: liveTvChannelsModel
        property var guide: liveTvGuideModel
        property bool loading: false
        property bool favoritesOnly: false
        property bool loadFailed: false
        property string loadError: ""
        property double guideEndMs: 0
        property var targetChannel: ({
                                         "channelNumber": "",
                                         "title": "",
                                         "airingTitle": "",
                                         "airingStartMs": 0,
                                         "airingEndMs": 0
                                     })
        signal numberNotFound
        function refresh() {
        }
        function refreshGuideRangeIfStale() {
        }
        function playChannel(idx) {
            testCase.activatedCalls.push("playChannel:" + idx)
        }
    }

    ListModel {
        id: homeRowModel
    }

    function populateModels() {
        liveTvChannelsModel.clear()
        liveTvGuideModel.clear()
        const now = Date.now()
        for (let i = 0; i < 4; ++i) {
            liveTvChannelsModel.append({
                                           "item": {
                                               "movieId": "acct:ch-" + i,
                                               "title": "Spool Ultra High Definition News Network International " + (i
                                                                                                                     + 1),
                                               "channelNumber": String(101 + i),
                                               "favorite": true,
                                               "airingTitle":
                                               "Global Evening Briefing and Deep-Space Telemetry Coverage",
                                               "airingStartMs": now - 600000,
                                               "airingEndMs": now + 1800000
                                           }
                                       })
            liveTvGuideModel.append({
                                        "programmes": []
                                    })
        }
        homeRowModel.clear()
        for (let j = 0; j < 4; ++j) {
            homeRowModel.append({
                                    "movieId": "acct:m-" + j,
                                    "title": "Horizon Drift Episode " + (j + 1),
                                    "subtitle": "2025",
                                    "itemType": "Episode",
                                    "resumeTicks": 0,
                                    "runtimeTicks": 100000000
                                })
        }
    }

    function initTestCase() {
        populateModels()
        SurfaceFixture.install("Player", playerMock)
        SurfaceFixture.install("PlayQueue", queueMock)
        SurfaceFixture.install("App", appMock)
        SurfaceFixture.install("Group", groupMock)
        SurfaceFixture.install("ProviderCapabilities", capabilitiesMock)
        SurfaceFixture.install("Settings", settingsMock)
        SurfaceFixture.install("NativeWindow", nativeWindowMock)
        SurfaceFixture.install("Sources", sourcesMock)
        SurfaceFixture.install("RemoteTargets", remoteMock)
        SurfaceFixture.install("Providers", providersMock)
        SurfaceFixture.install("Store", storeMock)
        SurfaceFixture.install("LiveTv", liveTvMock)
    }

    function init() {
        activatedCalls = []
        Audit.applyViewport(ThemeModule.Metrics, 1280, 900, 100, false)
        ThemeModule.Metrics.keyboardFocusActive = true
        ThemeModule.Theme.reducedMotion = true
        playerMock.live = false
        playerMock.effectivePlaybackSpeed = 1
        playerMock.mediaKind = "video"
        playerMock.hasChapters = true
        playerMock.paused = false
        playerMock.muted = false
        capabilitiesMock.groupPlayback = true
        capabilitiesMock.streamQuality = true
        liveTvMock.favoritesOnly = false
        liveTvMock.accounts = [
                    {
                        "id": "acct-1",
                        "name": "Home TV",
                        "server": "Home TV"
                    },
                    {
                        "id": "acct-2",
                        "name": "Cabin TV",
                        "server": "Cabin TV"
                    }
                ]
    }

    function cleanup() {
        Audit.applyViewport(ThemeModule.Metrics, 1920, 1080, 100, false)
    }

    Component {
        id: plainTexts
        Column {
            Primitives.AppText {
                text: "An error nobody gave a size"
            }
            Primitives.SecondaryText {
                text: "This library is empty."
            }
        }
    }

    // At 130 % on a television no text may be left at the system's size.
    function test_textWithoutASizeGrowsWithTheZoom() {
        const texts = createTemporaryObject(plainTexts, testCase)
        verify(texts)
        const heights = () => Array.from(texts.children).map(text => text.implicitHeight)
        const before = heights()
        Audit.applyViewport(ThemeModule.Metrics, 1280, 900, 130, false)
        tryVerify(() => heights().every((height, index) => height > before[index] * 1.2))
    }

    Component {
        id: overlayComponent
        Pages.PlayerOverlayPage {
            width: 412
            height: 915
            visible: true
            Rectangle {
                anchors.fill: parent
                z: -100
                color: "white"
            }
        }
    }

    Component {
        id: musicStageComponent
        Item {
            id: host
            width: 412
            height: 915
            property alias overlay: ov
            property alias stage: st
            Pages.PlayerOverlayPage {
                id: ov
                anchors.fill: parent
                visible: true
            }
            Pages.PlayerMusicStage {
                id: st
                anchors.fill: parent
                overlay: ov
            }
        }
    }

    Component {
        id: liveTvComponent
        Pages.LiveTvPage {
            width: 412
            height: 915
            tab: "channels"
        }
    }

    Component {
        id: techBarComponent
        Item {
            width: 412
            height: techBar.implicitHeight
            property alias bar: techBar
            Primitives.TechnicalDetailsBar {
                id: techBar
                anchors.right: parent.right
                anchors.bottom: parent.bottom
                width: parent.width
                height: implicitHeight
                info: ({
                           "date": "15 Jun 2025",
                           "runtime": "2:28",
                           "resolution": "4K UHD",
                           "hdr": "HDR10",
                           "audio": "ENG JPN 5.1 ×2",
                           "subs": "ENG SPA FRA"
                       })
            }
        }
    }

    Component {
        id: homeRowComponent
        Browse.RowStackView {
            width: 412
            height: 600
            sections: [
                {
                    "key": "continue",
                    "title": "Continue Watching",
                    "kind": "landscape",
                    "model": homeRowModel
                }
            ]
        }
    }

    Component {
        id: settingsRowsComponent
        ColumnLayout {
            id: col
            width: 412
            spacing: 12
            property alias sliderRow: sliderRow
            property alias toggleRow: toggleRow
            property alias selectRow: selectRow
            property alias textRow: textRow

            Primitives.SliderRow {
                id: sliderRow
                Layout.fillWidth: true
                title: "Vertical position"
                description: "Lower values move subtitles upward so they stay clear of player controls."
                from: 0
                to: 100
                step: 5
                value: 95
                unitText: "%"
            }
            Primitives.ToggleRow {
                id: toggleRow
                Layout.fillWidth: true
                title: "Override text colour"
                description: "Use the selected colour instead of authored text colours from the subtitle file."
                checked: true
            }
            Primitives.SelectRow {
                id: selectRow
                Layout.fillWidth: true
                title: "Text preset"
                description: "Choose a starting style for text subtitles across all playback sources."
                options: ["Classic", "Modern", "High contrast"]
                currentIndex: 0
            }
            Primitives.TextFieldRow {
                id: textRow
                Layout.fillWidth: true
                label: "Custom subtitle server endpoint"
                placeholderText: "https://subtitles.example.local"
            }
        }
    }

    Component {
        id: shellBottomComponent
        Item {
            id: frame
            width: 412
            height: 915
            property alias navBar: nav
            property alias updatePrompt: prompt
            property alias toast: toastLayer
            readonly property bool navAtBottom: ThemeModule.Metrics.lane(width) === "compact"
            readonly property real bottomChromeInset: navAtBottom ? nav.height : 0

            Shell.TopBar {
                id: nav
                anchors.left: parent.left
                anchors.right: parent.right
                y: frame.navAtBottom ? Math.max(0, parent.height - height) : 0
                height: ThemeModule.Metrics.topBarHeightPx
                edge: frame.navAtBottom ? "bottom" : "top"
                openFilesAvailable: true
            }
            Shell.ProviderUpdatePrompt {
                id: prompt
                anchors.left: parent.left
                anchors.right: parent.right
                anchors.bottom: parent.bottom
                anchors.bottomMargin: frame.bottomChromeInset + ThemeModule.Metrics.scaled(24)
                shown: true
                store: storeMock
                settings: settingsMock
            }
            Shell.ToastLayer {
                id: toastLayer
                anchors.fill: parent
                chromeInset: frame.bottomChromeInset
                cardTop: prompt.visible ? prompt.anchors.bottomMargin + prompt.height : 0
                menuTop: frame.navAtBottom && nav.moreMenuOpen ? frame.bottomChromeInset + nav.moreMenuHeight : 0
            }
        }
    }

    function test_timelineDragUsesTheClickPolicy() {
        const overlay = createTemporaryObject(overlayComponent, testCase)
        verify(overlay)
        const start = playerMock.positionSeconds
        overlay.dragSeekTo(15)
        verify(overlay.commitScrub())
        compare(activatedCalls, ["timeline:" + (start + 15)])
        overlay.seekTo(start)
        compare(activatedCalls, ["timeline:" + (start + 15), "seekTo:" + start])
    }

    function test_playerTransportAndChromeMatrix() {
        failOnWarning(/Binding loop/)
        const overlay = createTemporaryObject(overlayComponent, testCase)
        verify(overlay)
        overlay.controlsVisible = true
        const chrome = Utils.find(overlay, item => item.objectName === "playerHud")
        const bar = Utils.find(overlay, item => item.objectName === "playerTransportBar")
        verify(chrome && bar, "playerHud and playerTransportBar should exist")
        const seekBar = Utils.find(overlay, item => item.objectName === "playerSeekBar")
        verify(seekBar)

        for (const kind of ["video", "audio"]) {
            playerMock.mediaKind = kind
            for (const entry of Audit.MATRIX) {
                Audit.applyViewport(ThemeModule.Metrics, entry.w, entry.h, entry.s, false)
                overlay.width = entry.w
                overlay.height = entry.h
                overlay.controlsVisible = true
                settle(overlay)
                tryVerify(() => overlay.width === entry.w && overlay.height === entry.h && chrome.visible
                                && seekBar.width <= chrome.width + 1.0)
                verify(chrome.visible, "HUD hidden in " + kind + " mode at " + entry.w + "x" + entry.h + " @" + entry.s
                       + "%")
                verify(seekBar.width <= chrome.width + 1.0, "seekBar wider than HUD at " + entry.w + " @" + entry.s
                       + "%")
                const targets = overlay.barActions.map(a => bar.actionTarget(a)).filter(it => it && it.visible)
                verify(targets.length > 0, "no visible player actions at " + entry.w + " @" + entry.s + "%")
                tryVerify(() => Audit.auditTree(chrome, overlay, {
                                                    interactiveItems: targets
                                                }) === "")
                const err = Audit.auditTree(chrome, overlay, {
                                                interactiveItems: targets
                                            })
                compare(err, "", kind + " HUD failed at " + entry.w + "x" + entry.h + " @" + entry.s + "%: " + err)
            }
        }
    }

    function test_phoneTransportAboveQueueSheet() {
        const previousTouch = Spool.Platform.touchscreen
        try {
            Spool.Platform.touchscreen = true
            Audit.applyViewport(ThemeModule.Metrics, 412, 915, 100, true)
            ThemeModule.Metrics.mobileLayout = true
            ThemeModule.Metrics.baselinePx = 720
            const overlay = createTemporaryObject(overlayComponent, testCase)
            verify(overlay)
            overlay.openQueuePanel()
            const bar = Utils.find(overlay, item => item.objectName === "playerTransportBar")
            const sheet = Utils.find(overlay, item => item.objectName === "queuePanelSurface")
            verify(bar && sheet && sheet.sheet)
            const aboveQueue = () => {
                const controls = Audit.itemRect(bar, overlay)
                return bar.visible && controls.height > 0 && controls.y >= 0 && controls.bottom <= overlay.height
                        && controls.bottom <= Audit.itemRect(sheet, overlay).y
            }
            tryVerify(aboveQueue)
            // Simulate a queue long enough to pull up beyond its resting height.
            sheet.contentHeight = overlay.height
            tryVerify(() => sheet.lift > 0)
            sheet.pulled = -sheet.lift
            tryVerify(aboveQueue)
        } finally {
            Spool.Platform.touchscreen = previousTouch
        }
    }

    // A split screen has no room for both: the queue keeps rows to read.
    function test_queueSheetInAShortWindow_data() {
        return [
                    {
                        tag: "phone",
                        height: 915,
                        controls: true
                    },
                    {
                        tag: "half",
                        height: 440,
                        controls: false
                    },
                    {
                        tag: "third",
                        height: 330,
                        controls: false
                    }
                ]
    }

    function test_queueSheetInAShortWindow(data) {
        const previousTouch = Spool.Platform.touchscreen
        try {
            Spool.Platform.touchscreen = true
            Audit.applyViewport(ThemeModule.Metrics, 412, data.height, 100, true)
            ThemeModule.Metrics.mobileLayout = true
            ThemeModule.Metrics.baselinePx = 720
            const overlay = createTemporaryObject(overlayComponent, testCase, {
                                                      width: 412,
                                                      height: data.height
                                                  })
            overlay.openQueuePanel()
            const hud = Utils.find(overlay, item => item.objectName === "playerHud")
            const sheet = Utils.find(overlay, item => item.objectName === "queuePanelSurface")
            sheet.contentHeight = 900
            tryVerify(() => sheet.visible && sheet.slide === 0)
            verify(sheet.height >= data.height / 2)
            compare(hud.visible, data.controls)
        } finally {
            Spool.Platform.touchscreen = previousTouch
        }
    }

    // At 320 x 640 the controls with their two rows need just over half the
    // picture and, hidden, just under it: the queue must not hide and show
    // them in turn.
    function test_queueSheetOnANarrowPhoneSettles() {
        const previousTouch = Spool.Platform.touchscreen
        try {
            Spool.Platform.touchscreen = true
            Audit.applyViewport(ThemeModule.Metrics, 320, 640, 100, true)
            ThemeModule.Metrics.mobileLayout = true
            ThemeModule.Metrics.baselinePx = 720
            const overlay = createTemporaryObject(overlayComponent, testCase, {
                                                      "width": 320,
                                                      "height": 640
                                                  })
            const hud = Utils.find(overlay, item => item.objectName === "playerHud")
            const sheet = Utils.find(overlay, item => item.objectName === "queuePanelSurface")
            tryVerify(() => hud.visible && hud.height > 0)
            let changes = 0
            hud.visibleChanged.connect(() => ++changes)
            overlay.openQueuePanel()
            sheet.contentHeight = 900
            tryVerify(() => sheet.visible && sheet.slide === 0)
            wait(300)
            verify(changes <= 1, "the controls came and went " + changes + " times")
            verify(!hud.visible)
            verify(sheet.height >= 320)
        } finally {
            Spool.Platform.touchscreen = previousTouch
        }
    }

    // A phone on its side, 360 or 320 dp high: with two rows of controls the
    // title is level with Back.
    function test_titleClearsBackOnALowPhone_data() {
        return [
                    {
                        "tag": "800x360",
                        "width": 800,
                        "height": 360
                    },
                    {
                        "tag": "640x320",
                        "width": 640,
                        "height": 320
                    }
                ]
    }
    function test_titleClearsBackOnALowPhone(data) {
        const previousTouch = Spool.Platform.touchscreen
        try {
            Spool.Platform.touchscreen = true
            Audit.applyViewport(ThemeModule.Metrics, data.width, data.height, 100, true)
            ThemeModule.Metrics.mobileLayout = true
            ThemeModule.Metrics.baselinePx = 720
            const overlay = createTemporaryObject(overlayComponent, testCase, {
                                                      "width": data.width,
                                                      "height": data.height
                                                  })
            const back = Utils.find(overlay, item => item.objectName === "playerBackButton")
            const title = Utils.find(overlay, item => item.objectName === "playerTitle")
            tryVerify(() => back.visible && title.visible && title.width > 0)
            const apart = () => {
                const button = Audit.itemRect(back, overlay)
                const text = Audit.itemRect(title, overlay)
                return text.y >= button.bottom || text.x >= button.x + button.width
            }
            tryVerify(apart, 2000, "the title lies over Back")
            // The long title of this test is cut either way; it keeps most of the line.
            verify(title.width >= data.width / 2, String(title.width))
        } finally {
            Spool.Platform.touchscreen = previousTouch
        }
    }

    function test_playerTransportAt412And1440AndTouchFloor() {
        const overlay = createTemporaryObject(overlayComponent, testCase)
        verify(overlay)
        overlay.controlsVisible = true
        const bar = Utils.find(overlay, item => item.objectName === "playerTransportBar")
        const hud = Utils.find(overlay, item => item.objectName === "playerHud")
        verify(bar && hud)

        // 1440x900 @ 100%: single row with every action on one horizontal line.
        Audit.applyViewport(ThemeModule.Metrics, 1440, 900, 100, false)
        overlay.width = 1440
        overlay.height = 900
        tryVerify(() => bar.singleRow === true)
        compare(overlay.overflowUtilityActions.length, 0)
        let prevX = -1
        let firstY = -1
        for (const action of overlay.actions) {
            const target = bar.actionTarget(action)
            verify(target && target.visible, "missing single-row action " + action)
            const r = Audit.itemRect(target, overlay)
            if (firstY < 0)
                firstY = r.y
            verify(Math.abs(r.y - firstY) <= 1.0, action + " should share single row y")
            verify(r.x > prevX, action + " should be strictly to the right of predecessor")
            prevX = r.x + r.width - 1
        }
        // Check exact first-button x matches leading spacer + hud.x (unchanged baseline).
        const firstBtn = bar.actionTarget(overlay.actions[0])
        const expectedFirstX = hud.x + overlay.dp(8)
        verify(Math.abs(Audit.itemRect(firstBtn, overlay).x - expectedFirstX) <= 1.5,
               "first transport button shifted at 1440: got " + Audit.itemRect(firstBtn, overlay).x + " expected "
               + expectedFirstX)

        // 412x915 @ 100% and 150%: two rows, every action in overlay.actions is
        // either a visible target inside the window or in settings menu, and works.
        for (const scale of [100, 150]) {
            Audit.applyViewport(ThemeModule.Metrics, 412, 915, scale, false)
            overlay.width = 412
            overlay.height = 915
            overlay.controlsVisible = true
            tryVerify(() => bar.singleRow === false)
            verify(hud.visible, "controls must stay visible at 412 @" + scale + "%")

            const debugNames = overlay.debugOptions.map(entry => String(entry.action))
            for (const action of overlay.actions) {
                const target = bar.actionTarget(action)
                if (target && target.visible) {
                    const r = Audit.itemRect(target, overlay)
                    verify(r.x >= -1 && r.right <= overlay.width + 1, action + " clipped at 412 @" + scale + "%")
                } else {
                    verify(debugNames.indexOf(action) >= 0, action
                           + " disappeared from both bar and settings menu at 412 @" + scale + "%")
                }
            }

            // Never-leave actions stay on the bar.
            for (const pinned of ["pause", "subtitles", "audio", "fullscreen", "debug"]) {
                const pinnedTarget = bar.actionTarget(pinned)
                verify(pinnedTarget && pinnedTarget.visible, pinned + " must never leave the bar at 412 @" + scale
                       + "%")
            }

            // Remote Left/Right walks linearly through all visible bar actions across both rows.
            overlay.focusZone = "actions"
            overlay.actionIndex = 0
            for (let idx = 0; idx < overlay.barActions.length - 1; ++idx) {
                verify(overlay.routeKey(Qt.Key_Right, "press", false))
                verify(overlay.routeKey(Qt.Key_Right, "release", false))
                compare(overlay.actionIndex, idx + 1)
            }
            for (let idx = overlay.barActions.length - 1; idx > 0; --idx) {
                verify(overlay.routeKey(Qt.Key_Left, "press", false))
                verify(overlay.routeKey(Qt.Key_Left, "release", false))
                compare(overlay.actionIndex, idx - 1)
            }

            // Activate overflowed actions via settings menu.
            for (const over of overlay.overflowUtilityActions) {
                overlay.openMenu("debug")
                const menuIdx = overlay.debugOptions.findIndex(e => e.action === over)
                verify(menuIdx >= 0, "overflow action " + over + " not found in debugOptions")
                overlay.activateMenuItem(menuIdx)
                if (over === "queue") {
                    verify(overlay.queuePanelVisible)
                    overlay.closeQueuePanel()
                } else if (over === "chapters") {
                    verify(overlay.chaptersPanelVisible)
                    overlay.closeChaptersPanel()
                } else if (over === "syncplay") {
                    verify(overlay.syncPlayMenuOpen)
                    overlay.closeMenu()
                }
            }
        }

        // 320x700 @ 150% with coarsePointer: utility targets keep touch floor.
        Audit.applyViewport(ThemeModule.Metrics, 320, 700, 150, true)
        overlay.width = 320
        overlay.height = 700
        overlay.controlsVisible = true
        tryVerify(() => hud.visible && !bar.singleRow)
        for (const action of overlay.barUtilityActions) {
            const target = bar.actionTarget(action)
            verify(target && target.visible)
            verify(target.width >= ThemeModule.Metrics.touchTargetPx, "utility target " + action
                   + " shrank below touchTargetPx")
        }
    }

    function test_musicStageMatrixAndStacking() {
        playerMock.mediaKind = "audio"
        const host = createTemporaryObject(musicStageComponent, testCase)
        verify(host)
        const stage = host.stage
        const cover = Utils.find(stage, item => item.objectName === "musicStageCover")
        const textBlock = Utils.find(stage, item => item.objectName === "musicStageText")
        verify(cover && textBlock)

        for (const entry of Audit.MATRIX) {
            Audit.applyViewport(ThemeModule.Metrics, entry.w, entry.h, entry.s, false)
            host.width = entry.w
            host.height = entry.h
            settle(host)
            tryVerify(() => host.width === entry.w && host.height === entry.h)
            const err = Audit.auditTree(stage, host)
            compare(err, "", "MusicStage failed at " + entry.w + "x" + entry.h + " @" + entry.s + "%: " + err)
            if (entry.w <= 412) {
                verify(stage.stacked, "MusicStage should stack at " + entry.w + " @" + entry.s + "%")
                tryVerify(() => {
                    const cr = Audit.itemRect(cover, host)
                    const tr = Audit.itemRect(textBlock, host)
                    return tr.y >= cr.bottom - 1 && cr.height <= stage.stageHeight / 2 + 2
                }, 5000, "MusicStage stacked geometry mismatch at " + entry.w + "x" + entry.h + " @" + entry.s
                + "%: coverH=" + cover.height + " halfStage=" + (stage.stageHeight / 2))
            }
            if (entry.w >= 1440 || (entry.w === 915 && entry.s === 100)) {
                verify(!stage.stacked, "Wide/landscape MusicStage should stay side-by-side at " + entry.w + "x"
                       + entry.h)
            }
            if (entry.w === 412 && entry.s === 100)
                Screenshots.save(testCase, host, "after_music_stage_412_scale100")
            if (entry.w === 320 && entry.s === 150)
                Screenshots.save(testCase, host, "after_music_stage_320_scale150")
        }
    }

    function test_liveTvHeaderAndChannelRowsMatrix() {
        failOnWarning(/Binding loop/)
        const page = createTemporaryObject(liveTvComponent, testCase)
        verify(page)
        const guideBtn = findChild(page, "liveTvGuideTab")
        const channelsBtn = findChild(page, "liveTvChannelsTab")
        const favBtn = findChild(page, "liveTvFavorites")
        const list = findChild(page, "liveTvChannelList")
        verify(guideBtn && channelsBtn && favBtn && list)

        for (const entry of Audit.MATRIX) {
            Audit.applyViewport(ThemeModule.Metrics, entry.w, entry.h, entry.s, false)
            page.width = entry.w
            page.height = entry.h
            settle(page)
            tryVerify(() => page.width === entry.w && list.count > 0 && Audit.auditTree(page, page, {
                                                                                            interactiveItems: [guideBtn,
                                                                                                channelsBtn, favBtn]
                                                                                        }) === "", 5000,
            "LiveTvPage failed at " + entry.w + "x" + entry.h + " @" + entry.s + "%: " + Audit.auditTree(page, page, {
                                                                                                             interactiveItems:
                                                                                                                 [guideBtn,
                                                                                                                 channelsBtn,
                                                                                                                 favBtn]
                                                                                                         }))
            const err = Audit.auditTree(page, page, {
                                            interactiveItems: [guideBtn, channelsBtn, favBtn]
                                        })
            compare(err, "", "LiveTvPage failed at " + entry.w + "x" + entry.h + " @" + entry.s + "%: " + err)
            if (ThemeModule.Metrics.lane(entry.w) === "compact") {
                const titleItem = Utils.find(page, item => item.text === "Live TV")
                verify(titleItem)
                const titleRect = Audit.itemRect(titleItem, page)
                const btnRect = Audit.itemRect(guideBtn, page)
                verify(btnRect.y >= titleRect.bottom - 1, "Live TV buttons should sit below title on compact lane")
                // Labels on Guide, Channels and Favourites must stay whole (not truncated).
                for (const btn of [guideBtn, channelsBtn, favBtn]) {
                    const label = Utils.find(btn, item => item.text === btn.text && item.visible)
                    verify(label && !label.truncated, "Live TV button label truncated: " + btn.text + " at " + entry.w
                           + " @" + entry.s + "%")
                }
            }
            const firstRow = list.itemAtIndex(0)
            if (firstRow) {
                verify(firstRow.width <= list.width + 0.5, "Channel row wider than list at " + entry.w + " @" + entry.s
                       + "%")
                const rowErr = Audit.auditTree(firstRow, page)
                compare(rowErr, "", "Channel row overflow at " + entry.w + " @" + entry.s + "%: " + rowErr)
            }
            if (entry.w === 412 && entry.s === 100)
                Screenshots.save(testCase, page, "after_livetv_channels_412_scale100")
            if (entry.w === 320 && entry.s === 150)
                Screenshots.save(testCase, page, "after_livetv_channels_320_scale150")
        }
    }

    function test_technicalDetailsBarDropOrderAndMatrix() {
        const host = createTemporaryObject(techBarComponent, testCase)
        verify(host)
        const bar = host.bar
        const segDate = Utils.find(bar, item => item.objectName === "techSegDate")
        const segRuntime = Utils.find(bar, item => item.objectName === "techSegRuntime")
        const segResolution = Utils.find(bar, item => item.objectName === "techSegResolution")
        const segHdr = Utils.find(bar, item => item.objectName === "techSegHdr")
        const segAudio = Utils.find(bar, item => item.objectName === "techSegAudio")
        const segSubs = Utils.find(bar, item => item.objectName === "techSegSubs")
        verify(segDate && segRuntime && segResolution && segHdr && segAudio && segSubs)

        Audit.applyViewport(ThemeModule.Metrics, 412, 915, 100, false)
        const dropOrder = []
        const segments = [["date", segDate], ["runtime", segRuntime], ["subs", segSubs], ["audio", segAudio], ["hdr",
                                                                                                               segHdr], ["resolution",
                                                                                                                         segResolution]]
        for (let w = 700; w >= 40; w -= 4) {
            host.width = w
            tryVerify(() => Audit.auditTree(bar, host) === "", 5000, "TechnicalDetailsBar overflowed at width " + w
            + ": " + Audit.auditTree(bar, host))
            for (const pair of segments) {
                if (!pair[1].visible && dropOrder.indexOf(pair[0]) < 0)
                    dropOrder.push(pair[0])
            }
        }
        // Verify prefix drop order: date, runtime, subs, audio before hdr/resolution.
        compare(dropOrder.slice(0, 4), ["date", "runtime", "subs", "audio"], "unexpected drop order: " + JSON.stringify(
                    dropOrder))

        for (const entry of Audit.MATRIX) {
            Audit.applyViewport(ThemeModule.Metrics, entry.w, entry.h, entry.s, false)
            host.width = entry.w - ThemeModule.Metrics.pageMargin(entry.w)
            settle(host)
            tryVerify(() => Audit.auditTree(bar, host) === "", 5000, "TechnicalDetailsBar failed at " + entry.w + " @"
            + entry.s + "%: " + Audit.auditTree(bar, host))
        }
    }

    function test_homeLandscapeRowMatrix() {
        const stack = createTemporaryObject(homeRowComponent, testCase)
        verify(stack)
        for (const entry of Audit.MATRIX) {
            Audit.applyViewport(ThemeModule.Metrics, entry.w, entry.h, entry.s, false)
            const contentW = Math.max(1, entry.w - ThemeModule.Metrics.pageMargin(entry.w) * 2)
            stack.width = contentW
            stack.height = entry.h
            const row = Utils.find(stack, item => item.cardKind === "landscape")
            tryVerify(() => Utils.find(stack, item => item.cardKind === "landscape") !== null)
            const mediaRow = Utils.find(stack, item => item.cardKind === "landscape")
            verify(mediaRow.cardWidth <= contentW, "Landscape card " + mediaRow.cardWidth + " > contentWidth "
                   + contentW + " at " + entry.w + " @" + entry.s + "%")
            if (ThemeModule.Metrics.contentColumns(contentW) === 1) {
                compare(mediaRow.cardWidth, Math.floor(contentW),
                        "1-column landscape card should match contentWidth at " + entry.w + " @" + entry.s + "%")
            }
        }
    }

    function test_streamingMemoryOnFoldedPhone() {
        const col = createTemporaryObject(settingsRowsComponent, testCase)
        col.toggleRow.title = "Set my own memory limit"
        col.toggleRow.description = SettingsNavigation.cacheDescription(1024, 32)
        for (const zoom of [100, 150]) {
            Audit.applyViewport(ThemeModule.Metrics, 320, 700, zoom, true)
            ThemeModule.Metrics.mobileLayout = true
            ThemeModule.Metrics.baselinePx = 720
            col.width = 320 - 2 * ThemeModule.Metrics.pageMargin(320)
            settle(col)
            const row = col.toggleRow
            tryVerify(() => Boolean(Utils.find(row, item => item.visible && item.text === row.description &&
                                                            !item.truncated)))
            compare(Audit.auditTree(row, row, {}), "")
            screenshot.save(testCase, row, "cache-folded-" + zoom)
        }
    }

    function test_settingsRowsCompactAndMatrix() {
        const col = createTemporaryObject(settingsRowsComponent, testCase)
        verify(col)
        for (const entry of Audit.MATRIX) {
            Audit.applyViewport(ThemeModule.Metrics, entry.w, entry.h, entry.s, false)
            const contentW = Math.max(1, entry.w - ThemeModule.Metrics.pageMargin(entry.w) * 2)
            col.width = contentW
            settle(col)
            tryVerify(() => col.sliderRow.width === contentW && Audit.auditTree(col, col, {
                                                                                    checkVertical: false
                                                                                }) === "")
            const err = Audit.auditTree(col, col, {
                                            checkVertical: false
                                        })
            compare(err, "", "Settings rows overflowed at " + entry.w + " @" + entry.s + "%: " + err)
            if (ThemeModule.Metrics.lane(contentW) === "compact") {
                // SliderRow: trailing[0] stays the InlineSlider, description wraps in full, slider spans full width.
                const slider = col.sliderRow.trailing[0]
                verify(slider && slider.from !== undefined, "sliderRow.trailing[0] must remain the InlineSlider")
                const sliderDesc = Utils.find(col.sliderRow, item => item.text === col.sliderRow.description
                                                                     && item.visible)
                verify(sliderDesc && !sliderDesc.truncated, "SliderRow description truncated at " + entry.w + " @"
                       + entry.s + "%")
                const sr = Audit.itemRect(slider, col.sliderRow)
                const dr = Audit.itemRect(sliderDesc, col.sliderRow)
                verify(sr.y >= dr.bottom - 1, "Slider should sit below description on compact lane")
                verify(sr.width >= col.sliderRow.availableWidth - 4, "Slider should span full width on compact lane")

                // ToggleRow and SelectRow descriptions must not truncate on compact lane.
                const toggleDesc = Utils.find(col.toggleRow, item => item.text === col.toggleRow.description
                                                                     && item.visible)
                verify(toggleDesc && !toggleDesc.truncated, "ToggleRow description truncated at " + entry.w + " @"
                       + entry.s + "%")
                const selectDesc = Utils.find(col.selectRow, item => item.text === col.selectRow.description
                                                                     && item.visible)
                verify(selectDesc && !selectDesc.truncated, "SelectRow description truncated at " + entry.w + " @"
                       + entry.s + "%")
            }
        }
    }

    // Until its layouts have run, an item still holds its old size.
    function settle(item) {
        verify(waitForPolish(item.Window.window))
    }

    function resizePlayer(overlay, width, height, scale) {
        Audit.applyViewport(ThemeModule.Metrics, width, height, scale, false)
        overlay.width = width
        overlay.height = height
        overlay.controlsVisible = true
        settle(overlay)
    }

    function test_focusFollowsTheActionWhenTheBarReflows() {
        playerMock.mediaKind = "video"
        const overlay = createTemporaryObject(overlayComponent, testCase)
        verify(overlay)
        for (const action of ["debug", "fullscreen", "pause", "subtitles"]) {
            resizePlayer(overlay, 320, 915, 150)
            tryVerify(() => overlay.overflowUtilityActions.length > 0)
            overlay.focusZone = "actions"
            overlay.actionIndex = overlay.barActions.indexOf(action)
            resizePlayer(overlay, 1440, 900, 100)
            tryVerify(() => overlay.overflowUtilityActions.length === 0)
            compare(overlay.barActions[overlay.actionIndex], action)
            resizePlayer(overlay, 320, 915, 150)
            tryVerify(() => overlay.overflowUtilityActions.length > 0)
            compare(overlay.barActions[overlay.actionIndex], action)
        }
        // A button that folds away hands focus to the menu that now holds it.
        for (const folded of ["chapters", "prevChapter"]) {
            resizePlayer(overlay, 1440, 900, 100)
            tryVerify(() => overlay.overflowUtilityActions.length === 0)
            overlay.actionIndex = overlay.barActions.indexOf(folded)
            resizePlayer(overlay, 320, 915, 150)
            tryVerify(() => overlay.barActions.indexOf(folded) < 0)
            compare(overlay.barActions[overlay.actionIndex], folded === "chapters" ? "debug" : "pause")
        }
    }

    function test_chapterNeedsReadableSpace() {
        const overlay = createTemporaryObject(overlayComponent, testCase)
        resizePlayer(overlay, 360, 915, 150)
        const chapter = findChild(overlay, "seekChapterTitle")
        verify(!chapter.visible || chapter.width >= overlay.dp(72), "avoid a bare ellipsis beside the clock")
    }

    function test_durationAndSpeedTakePriorityOnPhone() {
        const overlay = createTemporaryObject(overlayComponent, testCase)
        playerMock.effectivePlaybackSpeed = 1.25
        for (const width of [320, 412]) {
            for (const scale of [100, 150]) {
                resizePlayer(overlay, width, 915, scale)
                const label = findChild(overlay, "seekDurationLabel")
                verify(label.text.includes("1:30:00") && label.text.includes("1.25×") && !label.truncated, width + " @"
                       + scale + "% " + label.text + " needs " + label.implicitWidth + " of " + label.width)
                if (width === 320) {
                    const chapter = findChild(overlay, "seekChapterTitle")
                    verify(!chapter.visible || !chapter.truncated)
                }
                screenshot.save(testCase, overlay, "ends-at-" + width + "-" + scale)
            }
        }
    }

    function test_everyPlayerTargetKeepsTheFloor() {
        const overlay = createTemporaryObject(overlayComponent, testCase)
        verify(overlay)
        const bar = Utils.find(overlay, item => item.objectName === "playerTransportBar")
        for (const kind of ["video", "audio", "live"]) {
            playerMock.live = kind === "live"
            playerMock.mediaKind = playerMock.live ? "video" : kind
            for (const width of [320, 360, 412]) {
                for (const scale of [100, 150]) {
                    resizePlayer(overlay, width, 915, scale)
                    if (playerMock.live)
                        verify(bar.actionTarget("guide"))
                    verify(bar.utilityPlan.spacing >= 4 && bar.transportSpacing >= 4, "leave space between targets")
                    verify(bar.minTargetSize >= 48)
                    if (playerMock.live && width === 320) {
                        // Five buttons and a volume button do not fit; the
                        // plan follows the bar once that has its width.
                        tryVerify(() => bar.width > 0 && bar.width < 308 && overlay.overflowUtilityActions.includes(
                                            "volume"), 5000, "bar " + bar.width + " " + JSON.stringify(bar.utilityPlan))
                        verify(overlay.debugOptions.some(entry => entry.action === "volume"),
                               "volume remains available in settings: " + JSON.stringify(bar.utilityPlan))
                    }
                    tryVerify(() => !bar.singleRow && overlay.barActions.every(action => {
                        const target = bar.actionTarget(action)
                        return target && target.width >= bar.minTargetSize && target.height >= bar.minTargetSize
                    }), 5000, kind + " target below 48 px at " + width + " @" + scale + "%")
                    screenshot.save(testCase, overlay, "player_" + kind + "_" + width + "_scale" + scale)
                }
            }
        }
        playerMock.mediaKind = "video"
    }

    function test_wideBarsKeepOneRowAndTheirHeight() {
        const overlay = createTemporaryObject(overlayComponent, testCase)
        verify(overlay)
        const bar = Utils.find(overlay, item => item.objectName === "playerTransportBar")
        const hud = Utils.find(overlay, item => item.objectName === "playerHud")
        for (const kind of ["video", "audio"]) {
            playerMock.mediaKind = kind
            for (const size of [[1440, 900], [1920, 1080]]) {
                resizePlayer(overlay, size[0], size[1], 100)
                tryVerify(() => bar.singleRow, 5000, kind + " bar split at " + size[0])
                tryCompare(hud, "height", overlay.dp(kind === "audio" ? 176 : 276))
                verify(overlay.barActions.every(action => bar.actionTarget(action).width <= bar.fullTarget))
                screenshot.save(testCase, overlay, "player_" + kind + "_" + size[0])
            }
        }
        playerMock.mediaKind = "video"
    }

    function test_toastClearsTheOpenMoreMenu() {
        const frame = createTemporaryObject(shellBottomComponent, testCase)
        verify(frame)
        Audit.applyViewport(ThemeModule.Metrics, 320, 700, 150, false)
        frame.width = 320
        frame.height = 700
        frame.updatePrompt.shown = false
        frame.toast.showAction("Example Media Provider updated to 0.2.5", "What's new", function () {}, 60000, true)
        const toastSurface = findChild(frame, "toastSurface")
        const menu = findChild(frame, "navMoreMenuPanel")
        verify(toastSurface && menu)
        tryVerify(() => toastSurface.visible && !frame.updatePrompt.visible && frame.navBar.overflowToMore)
        frame.navBar.openMoreMenu()
        tryVerify(() => menu.visible && menu.height >= menu.openHeight - 1 && menu.openHeight > 40)
        tryVerify(() => !Audit.rectsIntersect(Audit.itemRect(toastSurface, frame), Audit.itemRect(menu, frame), 0), 5000,
        "the toast covers the open menu")
        Screenshots.save(testCase, frame, "toast_above_more_menu")
        tryVerify(() => Audit.auditTree(toastSurface, frame) === "", 5000, "the toast does not fit")
    }

    function test_updatePromptAndToastNeverOverlapBottomBar() {
        const frame = createTemporaryObject(shellBottomComponent, testCase)
        verify(frame)
        frame.toast.showAction("Example Media Provider updated to 0.2.5", "What's new", function () {}, 60000, true)
        const card = findChild(frame, "providerUpdatePrompt")
        const toastSurface = findChild(frame, "toastSurface")
        verify(card && toastSurface)

        for (const entry of Audit.MATRIX) {
            Audit.applyViewport(ThemeModule.Metrics, entry.w, entry.h, entry.s, false)
            frame.width = entry.w
            frame.height = entry.h
            settle(frame)
            tryVerify(() => frame.width === entry.w && card.visible && toastSurface.visible && Audit.auditTree(
                                frame.updatePrompt, frame) === "" && Audit.auditTree(toastSurface, frame) === "")
            const promptErr = Audit.auditTree(frame.updatePrompt, frame)
            compare(promptErr, "", "ProviderUpdatePrompt failed at " + entry.w + "x" + entry.h + " @" + entry.s + "%: "
                    + promptErr)
            const toastErr = Audit.auditTree(toastSurface, frame)
            compare(toastErr, "", "ToastLayer failed at " + entry.w + "x" + entry.h + " @" + entry.s + "%: " + toastErr)

            const cardRect = Audit.itemRect(card, frame)
            const toastRect = Audit.itemRect(toastSurface, frame)
            const navRect = Audit.itemRect(frame.navBar, frame)

            verify(!Audit.rectsIntersect(toastRect, cardRect, 0), "Toast overlapped ProviderUpdatePrompt at " + entry.w
                   + "x" + entry.h + " @" + entry.s + "%")
            if (frame.navAtBottom) {
                verify(!Audit.rectsIntersect(toastRect, navRect, 0), "Toast overlapped bottom nav bar at " + entry.w
                       + "x" + entry.h + " @" + entry.s + "%")
                verify(!Audit.rectsIntersect(cardRect, navRect, 0),
                       "ProviderUpdatePrompt overlapped bottom nav bar at " + entry.w + "x" + entry.h + " @" + entry.s
                       + "%")
            }
            if (entry.w === 412 && entry.s === 150)
                Screenshots.save(testCase, frame, "after_update_prompt_toast_412_scale150")
            if (entry.w === 320 && entry.s === 150)
                Screenshots.save(testCase, frame, "after_update_prompt_toast_320_scale150")
        }
    }
}
