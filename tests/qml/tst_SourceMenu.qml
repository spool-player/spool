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
        id: app
        property bool busy: false
        property string playingItemId: "den:film"
        property var bufferingPrompt: ({})
        property real upNextRemainingSeconds: 0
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
        function loadDetailRows() {
        }
        function cancelDetailRequests() {
        }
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
        property bool nightModeEnabled: false
        property bool nightModeAvailable: false
    }

    QtObject {
        id: capabilities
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
        property var subtitleTracks: []
        property bool subtitleSearchAvailable: false
        property int selectedAudioIndex: -1
        property int selectedSubtitleIndex: -1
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
        id: itemState
        signal favoriteChanged(string itemId, bool favorite)
        signal playedChanged(string itemId, bool played)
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
        SurfaceFixture.install("App", app)
        SurfaceFixture.install("Content", content)
        SurfaceFixture.install("Browse", browse)
        SurfaceFixture.install("Settings", settings)
        SurfaceFixture.install("ItemState", itemState)
        SurfaceFixture.install("Router", router)
        SurfaceFixture.install("Player", player)
        SurfaceFixture.install("ProviderCapabilities", capabilities)
        SurfaceFixture.install("NativeWindow", nativeWindow)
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

    function test_subtitleSearchNeedsAnEligibleVideo() {
        const overlay = createTemporaryObject(overlayComponent, testCase)
        verify(overlay)
        player.subtitleTracks = ["Off"]
        overlay.openMenu("subtitles")
        compare(overlay.menuOptions.length, 1)
        player.subtitleSearchAvailable = true
        compare(overlay.menuOptions.length, 2)
        player.live = true
        compare(overlay.menuOptions.length, 1)
        player.live = false
        player.mediaKind = "audio"
        compare(overlay.menuOptions.length, 1)
        player.mediaKind = "video"
        player.subtitleSearchAvailable = false
        player.subtitleTracks = []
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
