import QtQuick
import QtTest
import "../../qml/pages" as Pages
import "SurfaceTestUtils.js" as Utils

// The real details page's source menu, with the hub and the app as fixtures:
// rows that arrive copy by copy keep the highlight on the copy it was on, and
// the copy chosen resumes from the progress the page showed.
TestCase {
    id: testCase
    name: "SourceMenu"
    width: 1280
    height: 900
    visible: true
    when: windowShown

    readonly property var named: [row("den:film", "Den"), row("loft:film", "Loft"), row("addon:film", "Add-on")]
    property var page
    property var plays: []

    function row(itemId, name, quality) {
        return {
            "itemId": itemId,
            "name": name,
            "quality": quality || "",
            "problem": ""
        }
    }

    QtObject {
        id: sources
        property int requests: 0
        signal alternatesChanged(var itemIds)
        signal sourceChoicesReady(int requestId, string itemId, var rows)
        signal itemActionsReady(int requestId, var actions, string problem)
        signal capabilitySupportChanged(string accountId)
        function alternatesOf(itemId) {
            const ids = testCase.named.map(entry => entry.itemId)
            return ids.indexOf(itemId) >= 0 ? ids : []
        }
        function sourceNames(itemId) {
            return testCase.named
        }
        function requestSourceChoices(itemId) {
            return ++requests
        }
        function answer(rows) {
            sourceChoicesReady(requests, "den:film", rows)
        }
        function collectionEditingAvailable() {
            return false
        }
        function requestItemActions() {
            return -1
        }
        function cancelItemActions() {
        }
    }

    QtObject {
        id: downloads
        property bool supported: false
        property bool enabled: false
        property var jobs: []
    }

    QtObject {
        id: app
        property bool busy: false
        property string busyText: ""
        property var playbackAlternates: []
        property var upNextItem: ({
                                      "title": ""
                                  })
        property string upNextEpisodeCode: ""
        property real upNextProgress: 0
        property bool upNextHasCredits: false
        property string playingItemId: "den:film"
        property var bufferingPrompt: ({})
        property real upNextRemainingSeconds: 0
        property string chosenQuality: "Original"
        property var versions: []
        function versionInfo() {
            return {
                "sameCut": true,
                "runtimeTicks": 60000000000,
                "playActionLabel": "Resume"
            }
        }
        function versionRows() {
            return versions
        }
        function selectVersion(id, file, playing, fromStart) {
            testCase.plays.push([id, file, playing, fromStart])
        }
        function streamingQualityOptions() {
            return [
                        {
                            "label": "Auto",
                            "selected": false
                        },
                        {
                            "label": chosenQuality,
                            "selected": true
                        }
                    ]
        }
        function switchPlaybackSource(itemId) {
            testCase.plays.push(["switchPlaybackSource", itemId])
        }
        function playItemId(itemId, fromStart) {
            testCase.plays.push(["playItemId", itemId, fromStart])
        }
        function playItemIdFrom(itemId, positionTicks, runtimeTicks) {
            testCase.plays.push(["playItemIdFrom", itemId, positionTicks, runtimeTicks])
        }
        function playFromModel(model, index, fromStart) {
            testCase.plays.push(["playFromModel", index, fromStart])
        }
    }

    QtObject {
        id: content
        property var detailItem: ({})
        property bool detailItemBusy: false
        property bool detailRowsBusy: false
        property var detailSeasons: null
        property var detailSeasonOptions: null
        property var detailSimilarItems: null
        property var detailTrailers: null
        property var detailExtras: null
        property int detailContextInitialIndex: -1
        signal detailRowsChanged
        function detailMediaInfo() {
            return null
        }
        function loadItemDetail() {
        }
        function loadDetailRowsNear() {
        }
        function loadDetailRows() {
        }
        function cancelDetailRequests() {
        }
    }

    QtObject {
        id: home
        property var resumeItems: null
        property var nextUpItems: null
        property var latestLibraryRows: []
    }

    QtObject {
        id: browse
        property var items: null
        property string containerId: ""
        property string title: ""
    }

    QtObject {
        id: settings
        property var values: ({})
        property int audioDelayMs: 0
        property string audioDelayTargetLabel: "Speakers"
        property var activeAudioFilterNames: []
        property bool nightModeEnabled: false
        property bool nightModeAvailable: false
    }

    QtObject {
        id: capabilities
        property bool streamQuality: false
        property bool segments: false
        property bool groupPlayback: false
    }

    QtObject {
        id: nativeWindow
        property real systemMemoryBytes: 0
    }

    QtObject {
        id: player
        property bool sessionActive: true
        property bool live: false
        property bool paused: false
        property bool seeking: false
        property string mediaKind: "video"
        property var audioTracks: []
        property bool hasChapters: false
        property bool bufferingShown: false
        property var chapters: []
        property bool trickplayAvailable: false
        property real volume: 80
        signal playbackStateChanged
        property string title: "The Glass Estuary"
        property string errorText: ""
        readonly property string playbackMethod: conversionExplanation || "Repackaged"
        property string conversionExplanation: ""
        property bool pictureModeAvailable: true
        property string pictureMode: "fit"
        property var subtitleTracks: ["Off", "English - PGS", "French - SRT", "Spanish - DVD"]
        property int secondarySubtitleIndex: 0
        property int leftOutSubtitle: -1
        function releaseMpvKeys() {
        }
        function setSubtitleSideClearance() {
        }
        function setSubtitleBottomClearance() {
        }
        function setPictureMode(mode) {
            pictureMode = mode
        }
        function canBeSecondSubtitle(index) {
            return index !== leftOutSubtitle
        }
        function selectSecondarySubtitle(index) {
            secondarySubtitleIndex = index
        }
        property int selectedAudioIndex: -1
        property int selectedSubtitleIndex: 1
        property double positionSeconds: 60
        property double durationSeconds: 6000
        property double activeSegmentEndSeconds: 0
        property string activeSegmentType: ""
        property real playbackSpeed: 1
        property real effectivePlaybackSpeed: 1
        property int subtitleDelayMs: 0
        property int fileAudioDelayMs: 0
        property bool audioPassthroughEnabled: false
        property bool debugOsdVisible: false
    }

    QtObject {
        id: liveTv
        property var targetChannel: ({})
        property string pendingNumber: ""
        signal numberNotFound(string number)
    }

    QtObject {
        id: itemState
        function setFavorite() {
        }
        function setPlayed() {
        }
    }

    QtObject {
        id: shellFixture
        property string route: "itemDetails"
        property var routeArgs: ({})
        property var detailLayoutMemory: ({})
        function rememberDetailLayout() {
        }
    }

    QtObject {
        id: router
        signal routeChanged
    }

    Component {
        id: overlayComponent
        Pages.PlayerOverlayPage {
            width: testCase.width
            height: testCase.height
        }
    }

    Component {
        id: pageComponent
        Pages.ItemDetailsPage {
            width: testCase.width
            height: testCase.height
            shell: shellFixture
        }
    }

    function initTestCase() {
        SurfaceFixture.install("Sources", sources)
        SurfaceFixture.install("Downloads", downloads)
        SurfaceFixture.install("App", app)
        SurfaceFixture.install("Content", content)
        SurfaceFixture.install("Browse", browse)
        SurfaceFixture.install("Home", home)
        SurfaceFixture.install("Settings", settings)
        SurfaceFixture.install("ItemState", itemState)
        SurfaceFixture.install("Router", router)
        SurfaceFixture.install("Player", player)
        SurfaceFixture.install("LiveTv", liveTv)
        SurfaceFixture.install("ProviderCapabilities", capabilities)
        SurfaceFixture.install("NativeWindow", nativeWindow)
    }

    function test_hidingPlayerDismissesQueueBrowser() {
        const overlay = createTemporaryObject(overlayComponent, testCase)
        verify(overlay)
        overlay.openQueuePanel()
        overlay.openBrowsePanel()
        tryVerify(() => overlay.browsePanel && overlay.browsePanel.visible)
        overlay.visible = false
        overlay.visible = true
        tryVerify(() => !overlay.queuePanelVisible)
        verify(!overlay.browsePanelVisible)
        verify(!overlay.browsePanel)
        compare(overlay.focusZone, "timeline")
    }

    function test_qualityDetail() {
        const overlay = createTemporaryObject(overlayComponent, testCase)
        const action = name => overlay.debugOptions.findIndex(row => row.action === name)
        const reason = "Converted: can't play DTS audio"
        try {
            capabilities.streamQuality = true
            overlay.openMenu("debug")
            verify(action("quality") >= 0)
            compare(overlay.menuDetail(action("quality")), "Original")
            compare(overlay.menuDetail(action("stats")), "")
            for (const method of ["Converted", "Repackaged"]) {
                player.conversionExplanation = method
                compare(overlay.menuDetail(action("quality")), "Original · " + method)
            }
            player.conversionExplanation = reason
            const qualityRow = () => Utils.find(overlay, item => item.rowDebugAction === "quality")
            tryVerify(() => qualityRow() && qualityRow().detail === "Original · " + reason)
            overlay.closeMenu()
            overlay.width = 412
            app.chosenQuality = "1080p HD · 20 Mbps"
            overlay.openMenu("debug")
            tryVerify(() => qualityRow() && qualityRow().detail === reason)
            const text = Utils.text(qualityRow(), reason)
            verify(text && !text.truncated)
            player.conversionExplanation = ""
            tryCompare(qualityRow(), "detail", app.chosenQuality)
            player.conversionExplanation = reason
            capabilities.streamQuality = false
            compare(action("quality"), -1)
            compare(overlay.menuDetail(action("stats")), reason)
        } finally {
            capabilities.streamQuality = false
            player.conversionExplanation = ""
            app.chosenQuality = "Original"
        }
    }

    function test_playerOptions() {
        const primary = player.selectedSubtitleIndex
        const secondary = player.secondarySubtitleIndex
        const overlay = createTemporaryObject(overlayComponent, testCase)
        verify(overlay)
        const findAction = action => overlay.debugOptions.findIndex(row => row.action === action)
        player.pictureModeAvailable = false
        player.selectedSubtitleIndex = 0
        compare(findAction("picture"), -1)
        compare(findAction("secondary"), -1)
        player.pictureModeAvailable = true
        player.selectedSubtitleIndex = 1
        player.pictureMode = "stretch"
        player.secondarySubtitleIndex = 3
        overlay.openMenu("debug")
        const menu = Utils.find(overlay, item => typeof item.clampEnabled === "function" && item.count
                                                 === overlay.debugOptions.length)
        verify(menu)
        const chooseWithRemote = action => {
            const index = findAction(action)
            verify(index > 0)
            tryCompare(menu, "currentIndex", 0)
            for (let i = 0; i < index; ++i)
                overlay.routeKey(Qt.Key_Down, "press", false)
            compare(menu.currentIndex, index)
            overlay.activate()
            compare(overlay.menuKind, action)
        }
        compare(overlay.menuDetail(findAction("stats")), "Repackaged")
        chooseWithRemote("picture")
        tryCompare(menu, "currentIndex", 2)
        verify(overlay.menuItemSelected(2))
        tryVerify(() => menu.currentItem && menu.currentItem.Accessible.focused)
        compare(menu.currentItem.Accessible.name, "Stretch")
        verify(menu.currentItem.Accessible.checked)
        overlay.routeKey(Qt.Key_Up, "press", false)
        overlay.activate()
        compare(player.pictureMode, "fill")
        compare(overlay.menuKind, "")
        overlay.openMenu("debug")
        chooseWithRemote("secondary")
        compare(overlay.menuOptions.map(choice => choice.track), [0, 2, 3])
        tryCompare(menu, "currentIndex", 2)
        verify(overlay.menuItemSelected(2))
        tryVerify(() => menu.currentItem && menu.currentItem.Accessible.focused)
        compare(menu.currentItem.Accessible.name, "Spanish - DVD")
        overlay.routeKey(Qt.Key_Up, "press", false)
        overlay.activate()
        compare(player.secondarySubtitleIndex, 2)
        compare(player.selectedSubtitleIndex, 1)
        compare(overlay.menuKind, "")
        overlay.openMenu("secondary")
        tryCompare(menu, "currentIndex", 1)
        overlay.routeKey(Qt.Key_Up, "press", false)
        overlay.activate()
        compare(player.secondarySubtitleIndex, 0)
        player.leftOutSubtitle = 2
        compare(overlay.secondSubtitleChoices.map(choice => choice.track), [0, 3])
        player.leftOutSubtitle = -1
        player.selectedSubtitleIndex = primary
        player.secondarySubtitleIndex = secondary
        player.pictureMode = "fit"
    }

    function openPage(progress) {
        plays = []
        const film = {
            "movieId": "den:film",
            "itemType": "Movie",
            "title": "The Film",
            "playable": true,
            "runtimeTicks": 60000000000
        }
        if (progress)
            film.resumeTicks = 15000000000
        content.detailItem = film
        shellFixture.routeArgs = {
            "itemId": "den:film",
            "snapshot": film
        }
        page = createTemporaryObject(pageComponent, testCase)
        verify(page)
        tryVerify(() => page.chooseSource)
        // The names show at once; the ranked rows answer later.
        compare(page.sourceEntries.map(entry => entry.itemId), named.map(entry => entry.itemId))
    }

    function openMenu(fromStart) {
        page.activatePrimary(fromStart)
        tryVerify(() => page.sourcePickerList && page.sourcePickerList.activeFocus)
    }

    function press(key) {
        page.routeKey(key, "press", false)
        page.routeKey(key, "release", false)
    }

    function highlighted() {
        return page.sourceEntries[page.sourcePickerList.currentIndex].itemId
    }

    function test_highlightFollowsItsCopyAsEachCopyAnswers() {
        openPage(false)
        openMenu(false)
        press(Qt.Key_Down)
        compare(highlighted(), "loft:film")

        // Each copy's details reorder the rows as they arrive; the highlight
        // stays on the loft wherever it moves.
        sources.answer([row("addon:film", "Add-on", "4K"), row("den:film", "Den"), row("loft:film", "Loft")])
        compare(highlighted(), "loft:film")
        sources.answer([row("loft:film", "Loft", "4K · HDR10"), row("addon:film", "Add-on", "4K"), row("den:film", "Den",
                                                                                                       "1080p")])
        compare(page.sourcePickerList.currentIndex, 0)
        compare(highlighted(), "loft:film")

        page.activate()
        compare(plays, [["playItemId", "loft:film", false]])
    }

    function test_anotherCopyResumesFromTheProgressShown() {
        openPage(true)
        verify(page.hasProgress)
        openMenu(false)
        press(Qt.Key_Down)
        page.activate()
        // The page's progress and length go with it, so the other copy starts
        // at the same point of its own length.
        compare(plays, [["playItemIdFrom", "loft:film", 15000000000, 60000000000]])
    }

    function test_theShownCopyAndStartingOverPlayAsBefore() {
        openPage(true)
        openMenu(false)
        page.activate()
        compare(plays, [["playItemId", "den:film", false]])

        plays = []
        openMenu(true)
        press(Qt.Key_Down)
        page.activate()
        compare(plays, [["playItemId", "loft:film", true]])
    }

    function test_accountAndVersionSections() {
        openPage(true)
        app.versions = [
                    {
                        "name": "Automatic",
                        "file": "",
                        "selected": true
                    },
                    {
                        "name": "A very long file name ending in 4K",
                        "file": "wide"
                    }
                ]
        try {
            content.detailItem = Object.assign({}, content.detailItem, {
                                                   "mediaSources": [
                                                       {},
                                                       {}
                                                   ]
                                               })
            tryVerify(() => page.versions.length === 2)
            compare(page.primaryLabel(), "Resume")
            openMenu(false)
            tryVerify(() => page.sourceEntries.some(entry => entry.section))
            compare(page.sourceEntries.filter(entry => entry.section).length, 1)
            compare(highlighted(), "den:film")
            for (let i = 0; i < named.length; ++i)
                press(Qt.Key_Down)
            const list = page.sourcePickerList
            tryVerify(() => list.currentItem && list.currentItem.label === "Automatic")
            verify(list.currentItem.checked)
            press(Qt.Key_Down)
            tryVerify(() => list.currentItem && list.currentItem.labelElide === Text.ElideMiddle)
        } finally {
            app.versions = []
        }
    }

    function test_playerVersion() {
        plays = []
        app.versions = [
                    {
                        "name": "Automatic",
                        "itemId": "den:film",
                        "file": "",
                        "quality": "HD"
                    },
                    {
                        "name": "UHD",
                        "itemId": "den:film",
                        "file": "wide",
                        "selected": true,
                        "playing": true,
                        "quality": "4K"
                    },
                    {
                        "name": "HD",
                        "itemId": "den:film",
                        "file": "small",
                        "quality": "1080p"
                    }
                ]
        try {
            const overlay = createTemporaryObject(overlayComponent, testCase)
            verify(overlay)
            tryVerify(() => overlay.debugOptions.some(row => row.action === "version"))
            overlay.openMenu("version")
            tryVerify(() => overlay.menuOptions.length === 3 && overlay.menuItemSelected(1))
            compare(overlay.menuDetail(0), "HD")
            compare(overlay.menuDetail(1), "Playing · 4K")
            const menu = Utils.find(overlay, item => typeof item.clampEnabled === "function" && item.count === 3)
            tryCompare(menu, "currentIndex", 1)
            overlay.routeKey(Qt.Key_Up, "press", false)
            overlay.activate()
            compare(plays, [["den:film", "", true, false]])
        } finally {
            app.versions = []
        }
    }

    function test_playerHighlightFollowsItsCopyAsEachCopyAnswers() {
        plays = []
        const overlay = createTemporaryObject(overlayComponent, testCase)
        verify(overlay)
        overlay.openMenu("source")
        // Answers can land in the same turn as the menu opening, before its
        // highlight does; it still ends on the copy playing.
        sources.answer([row("addon:film", "Add-on", "4K"), row("den:film", "Den"), row("loft:film", "Loft")])
        sources.answer([row("loft:film", "Loft", "4K"), row("addon:film", "Add-on", "4K"), row("den:film", "Den")])
        const menu = Utils.find(overlay, item => typeof item.clampEnabled === "function" && item.count === 3)
        verify(menu)
        const highlightedOption = () => overlay.sourceOptions[menu.currentIndex].itemId
        tryCompare(menu, "currentIndex", 2)
        compare(highlightedOption(), "den:film")

        // Rows reorder twice in one turn after the person moved: the
        // highlight stays on the copy they moved to.
        overlay.routeKey(Qt.Key_Up, "press", false)
        compare(highlightedOption(), "addon:film")
        sources.answer([row("den:film", "Den", "1080p"), row("loft:film", "Loft", "4K"), row("addon:film", "Add-on",
                                                                                             "4K")])
        sources.answer([row("addon:film", "Add-on", "4K"), row("den:film", "Den", "1080p"), row("loft:film", "Loft",
                                                                                                "720p")])

        wait(0)
        compare(highlightedOption(), "addon:film")
        overlay.activate()
        compare(plays, [["switchPlaybackSource", "addon:film"]])
    }
}
