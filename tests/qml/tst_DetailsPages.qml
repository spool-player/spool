import QtQuick
import QtTest
import Spool
import "../../qml/pages" as Pages
import "../../qml/primitives" as Primitives
import "../../qml/primitives/ItemTypes.js" as ItemTypes
import "../../qml/shell/RoutePolicy.js" as RoutePolicy
import "../../qml/theme" as ThemeModule
import "ScreenshotUtils.js" as Screenshots
import "SurfaceTestUtils.js" as Utils

TestCase {
    id: testCase
    name: "DetailsPages"
    width: 1440
    height: 900
    visible: true
    when: windowShown

    property var page
    property var personPage
    property var plays: []
    property var seriesOpens: []
    property var personOpens: []
    property var detailOpens: []
    property var collectionOpens: []
    property string collectionOwner: ""
    property var menus: []
    property var stateWrites: []

    QtObject {
        id: sources
        signal alternatesChanged(var itemIds)
        signal sourceChoicesReady(int requestId, string itemId, var rows)
        signal itemActionsReady(int requestId, var actions, string problem)
        signal capabilitySupportChanged(string accountId)
        function alternatesOf() {
            return []
        }
        function sourceNames() {
            return []
        }
        function requestSourceChoices() {
            return 0
        }
        property var versions: []
        signal downloadSupportReady(string id)
        function downloadOptions() {
            return versions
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
        property bool supported: true
        property bool enabled: true
        property bool askDestination: false
        property var jobs: []
        function statusFor(itemId, covered) {
            return jobs.find(job => job.itemId === itemId || covered.includes(job.itemId)) || ({})
        }
        function start(itemId, option) {
            testCase.plays.push(["download", itemId, option.label])
        }
    }

    QtObject {
        id: app
        property bool busy: false
        function playModel(model, shuffled) {
            testCase.plays.push(["playModel", model ? model.count : 0, Boolean(shuffled)])
        }
        function playFromModel(model, index, fromStart) {
            testCase.plays.push(["playFromModel", index, Boolean(fromStart)])
        }
        signal playbackSourcesChanged
        function playsFromDevice(itemId) {
            return itemId === "01234567:detail-film"
        }
        function playNextFromItem(item) {
            testCase.plays.push(["playNext", item.movieId])
        }
        function queueEpisodicContainer(seriesId, seasonId, next) {
            testCase.plays.push(["queueContainer", seriesId, seasonId, next])
        }
        function playItemId(itemId, fromStart) {
            testCase.plays.push(["playItemId", itemId, Boolean(fromStart)])
        }
        function playItemIdFrom(itemId, positionTicks, runtimeTicks) {
            testCase.plays.push(["playItemIdFrom", itemId, positionTicks, runtimeTicks])
        }
        function playEpisodicContainer(seriesId, seasonId) {
            testCase.plays.push(["playEpisodicContainer", seriesId, seasonId])
        }
        function openNamedCollection(kind, name, collectionType, itemId) {
            testCase.collectionOpens.push([kind, name])
            testCase.collectionOwner = itemId
        }
    }

    ListModel {
        id: seasonsModel
    }

    ListModel {
        id: seasonOptionsModel
    }

    ListModel {
        id: similarModel
    }

    ListModel {
        id: trailersModel
    }

    ListModel {
        id: extrasModel
    }

    QtObject {
        id: content
        property var detailItem: ({})
        property bool detailItemBusy: false
        property bool detailRowsBusy: false
        property var detailSeasons: seasonsModel
        property var detailSeasonOptions: seasonOptionsModel
        property var detailSimilarItems: similarModel
        property var detailTrailers: trailersModel
        property var detailExtras: extrasModel
        property string episodePlayLabel: ""
        property int detailContextInitialIndex: 0
        property int detailContextTotal: 0
        property int nearestRow: -1
        property var personItemRows: []
        property bool personItemsBusy: false
        property string personItemsError: ""
        property int personLoads: 0
        property var detailInfo: null
        property var itemInfoById: ({})
        signal detailRowsChanged
        function detailMediaInfo() {
            return detailInfo
        }
        function mediaInfoForItem(item) {
            const id = String(item && item.movieId || "")
            return itemInfoById[id] || null
        }
        function loadItemDetail() {
        }
        function loadDetailRowsNear(index) {
            nearestRow = Math.max(nearestRow, index)
        }
        // The rest of a long collection, a page each time somebody asks.
        property var laterPages: []
        property int pagesAsked: 0
        function loadDetailRowsPast(index) {
            if (laterPages.length === 0)
                return false
            ++pagesAsked
            return true
        }
        function answerPage() {
            const ids = laterPages[0]
            laterPages = laterPages.slice(1)
            ids.forEach(id => seasonsModel.append(testCase.card(id, "Movie")))
            detailRowsChanged()
        }
        function loadDetailRows() {
        }
        function cancelDetailRequests() {
        }
        function loadPersonItems() {
            ++personLoads
        }
        function cancelPersonRequests() {
        }
    }

    // The listing behind the page, as the browse session's model.
    QtObject {
        id: listing
        property var rows: []
        readonly property int count: rows.length
        signal dataChanged(var first, var last)
        function get(index) {
            return rows[index]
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
        property int uiScalePercent: 100
    }

    QtObject {
        id: itemState
        function setFavorite(itemId, value) {
            testCase.stateWrites.push(["favorite", itemId, value])
        }
        function clearProgress(itemId, covered) {
            testCase.stateWrites.push(["clear", itemId, covered || []])
        }
        function setPlayed(itemId, value) {
            testCase.stateWrites.push(["played", itemId, value])
        }
    }

    QtObject {
        id: router
        signal routeChanged
        // As RouterController: kept with the frame on screen, unannounced.
        property var kept: ({})
        function checkpoint(args) {
            Object.assign(kept, args)
        }
    }

    QtObject {
        id: nativeWindow
        property real systemMemoryBytes: 0
    }

    QtObject {
        id: shellFixture
        property string route: "itemDetails"
        property var routeArgs: ({})
        property var detailLayoutMemory: ({})
        property bool somethingPlays: false
        function rememberDetailLayout() {
        }
        function focusNavBar() {
        }
        function openSeriesDetails(seriesId, seriesTitle, returnRoute) {
            testCase.seriesOpens.push([seriesId, seriesTitle, returnRoute])
        }
        function openDetailsAt(model, index, source, returnRoute) {
            testCase.detailOpens.push([index, source, returnRoute])
        }
        function openPerson(person) {
            testCase.personOpens.push(person)
            route = "personDetails"
            routeArgs = {
                "personId": String(person && person.id || ""),
                "personName": String(person && person.name || "Person"),
                "personRole": String(person && person.role || ""),
                "personType": String(person && person.type || "Person"),
                "personImageTag": String(person && person.imageTag || "")
            }
        }
        function openDownloads(itemId) {
            testCase.plays.push(["openDownloads", itemId])
        }
        function openItemMenu(item, anchor, context) {
            testCase.menus.push(context)
            return true
        }
        property var left: []
        function show(nextRoute, args) {
            router.kept = Object.assign({}, args)
            routeArgs = args
            route = nextRoute
            router.routeChanged()
        }
        // As AppShell: the page on screen says where it is left.
        function pushRoute(nextRoute, args) {
            const leaving = route === "personDetails" ? testCase.personPage : testCase.page
            if (leaving && leaving.rememberPlace)
                leaving.rememberPlace()
            left.push({
                          "route": route,
                          "args": Object.assign({}, routeArgs, router.kept)
                      })
            show(nextRoute, args || {})
        }
        function pop() {
            const frame = left.pop()
            show(frame.route, frame.args)
        }
    }

    Component {
        id: detailsComponent
        Pages.ItemDetailsPage {
            width: testCase.width
            height: testCase.height
            shell: shellFixture
        }
    }

    Component {
        id: personComponent
        Pages.PersonDetailsPage {
            width: testCase.width
            height: testCase.height
            shell: shellFixture
        }
    }

    Component {
        id: iconButtonComponent
        Primitives.IconButton {
            iconName: "visibility_off"
            chromeless: true
        }
    }

    Component {
        id: mediaListRowComponent
        Primitives.MediaListRow {
            ReaderView {
                id: testReader
            }
            readerActive: testReader.active
            width: 600
        }
    }

    function initTestCase() {
        SurfaceFixture.install("Sources", sources)
        SurfaceFixture.install("Downloads", downloads)
        SurfaceFixture.install("App", app)
        SurfaceFixture.install("Content", content)
        SurfaceFixture.install("Browse", browse)
        SurfaceFixture.install("Settings", settings)
        SurfaceFixture.install("ItemState", itemState)
        SurfaceFixture.install("Router", router)
        SurfaceFixture.install("NativeWindow", nativeWindow)
    }

    function init() {
        failOnWarning(/Binding loop detected/)
        ThemeModule.Theme.reducedMotion = true
        ThemeModule.Theme.technicalMetadataMode = "Always"
        ThemeModule.Metrics.keyboardFocusActive = true
        ThemeModule.Metrics.mobileLayout = false
        ThemeModule.Metrics.coarsePointer = false
        ThemeModule.Metrics.zoomPercent = 100
        ThemeModule.Metrics.viewportWidth = 1440
        ThemeModule.Metrics.viewportHeight = 900
        testCase.width = 1440
        testCase.height = 900
        plays = []
        sources.versions = []
        downloads.jobs = []
        downloads.enabled = true
        seriesOpens = []
        personOpens = []
        detailOpens = []
        collectionOpens = []
        menus = []
        stateWrites = []
        listing.rows = []
        browse.items = null
        browse.containerId = ""
        shellFixture.left = []
        router.kept = ({})
        seasonsModel.clear()
        seasonOptionsModel.clear()
        similarModel.clear()
        trailersModel.clear()
        extrasModel.clear()
        content.detailItem = ({})
        content.detailItemBusy = false
        content.detailRowsBusy = false
        content.detailInfo = null
        content.itemInfoById = ({})
        content.personItemRows = []
        content.personItemsBusy = false
        content.personItemsError = ""
        shellFixture.route = "itemDetails"
        shellFixture.routeArgs = ({})
        page = null
        personPage = null
    }

    function setViewport(w, h, zoom) {
        ThemeModule.Metrics.zoomPercent = zoom || 100
        ThemeModule.Metrics.viewportWidth = w
        ThemeModule.Metrics.viewportHeight = h
        testCase.width = w
        testCase.height = h
        if (page) {
            page.width = w
            page.height = h
        }
    }

    function openDetails(item, w, h, zoom) {
        setViewport(w || 1440, h || 900, zoom || 100)
        content.detailItem = item
        shellFixture.route = "itemDetails"
        shellFixture.routeArgs = {
            "itemId": String(item.movieId || ""),
            "itemType": String(item.itemType || ""),
            "title": String(item.title || ""),
            "seriesId": String(item.seriesId || ""),
            "seriesName": String(item.seriesName || ""),
            "seasonId": String(item.seasonId || ""),
            "snapshot": item
        }
        page = createTemporaryObject(detailsComponent, testCase, {
                                         "width": testCase.width,
                                         "height": testCase.height
                                     })
        verify(page)
        page.forceActiveFocus()
        tryVerify(() => {
            if (page.width !== testCase.width || page.height !== testCase.height)
                return false
            const actions = page.orderedActions()
            return actions.length === 0 || actions[0].activeFocus
        })
        return page
    }

    function test_holdStopsAtOverflowEdges() {
        openDetails({
                        movieId: "01234567:film",
                        itemType: "Movie",
                        title: "Film"
                    })
        for (const key of [Qt.Key_Down, Qt.Key_Up]) {
            page.toggleOverflow()
            tryVerify(() => page.focusZone === "overflow" && page.overflowOptions().length > 1)
            const last = page.overflowOptions().length - 1
            page.focusOverflow(key === Qt.Key_Down ? 0 : last)
            for (let i = 0; i <= last; ++i)
                verify(page.routeKey(key, "press", true))
            compare(page.focusZone, "overflow")
            compare(page.overflowIndex, key === Qt.Key_Down ? last : 0)
            page.routeKey(key, "release", false)
            verify(page.routeKey(key, "press", false))
            verify(!page.overflowOpen)
        }
    }

    function test_noWatchMarks_data() {
        return [
                    {
                        tag: "Playlist"
                    },
                    {
                        tag: "Person"
                    }
                ]
    }

    function test_noWatchMarks(data) {
        openDetails({
                        movieId: "entry",
                        itemType: data.tag,
                        title: data.tag
                    })
        verify(!page.canMarkWatched)
        page.toggleOverflow()
        tryCompare(page, "focusZone", "overflow")
        verify(!page.overflowOptions().some(option => option.label.startsWith("Mark ")))
    }

    function test_progressMenu() {
        openDetails({
                        "movieId": "film",
                        "itemType": "Movie",
                        "title": "Film",
                        "resumeTicks": 1200000000
                    })
        page.toggleOverflow()
        tryCompare(page, "focusZone", "overflow")
        const options = page.overflowOptions()
        compare(options.slice(0, 2).map(option => option.label), ["Mark watched", "Clear progress"])
        page.focusOverflow(1)
        page.activate()
        compare(stateWrites, [["clear", "film", []]])
        verify(!page.overflowOpen)
    }

    function test_actionsFollowTheItem() {
        const film = values => Object.assign({
                                                 "movieId": "film",
                                                 "itemType": "Movie",
                                                 "title": "Film",
                                                 "played": false,
                                                 "favorite": false
                                             }, values)
        const offers = (played, favorite, message) => {
            stateWrites = []
            findChild(page, "detailPlayedAction").activated()
            page.toggleFavorite()
            compare(stateWrites, [["played", "film", !played], ["favorite", "film", !favorite]], message)
            compare(findChild(page, "detailPlayedAction").label, played ? "Mark unwatched" : "Mark watched")
            const labels = page.orderedActions().map(action => action.label)
            verify(labels.includes(favorite ? "Remove favourite" : "Add favourite"), message)
        }
        openDetails(film({}))
        offers(false, false, "as loaded")
        content.detailItem = film({
                                      "played": true,
                                      "favorite": true
                                  })
        offers(true, true, "after a change on another device")

        // Its full details could not be loaded: the row it was opened from is all there is.
        page.destroy()
        listing.rows = [film({})]
        content.detailItem = ({})
        shellFixture.routeArgs = {
            "model": listing,
            "itemId": "film",
            "itemType": "Movie",
            "focusIndex": 0
        }
        page = createTemporaryObject(detailsComponent, testCase)
        offers(false, false, "from its row")
        // As the app's own models say it: the row is a new copy, and nothing else tells.
        listing.rows[0] = film({
                                   "played": true,
                                   "favorite": true
                               })
        listing.dataChanged({
                                "row": 0
                            }, {
                                "row": 0
                            })
        offers(true, true, "after a change to that row")
    }

    function press(target, key) {
        target.routeKey(key, "press", false)
        target.routeKey(key, "release", false)
    }

    function allItems(rootItem, predicate, out) {
        const result = out || []
        if (!rootItem)
            return result
        if (predicate(rootItem))
            result.push(rootItem)
        const kids = rootItem.children || []
        for (let i = 0; i < kids.length; ++i)
            allItems(kids[i], predicate, result)
        return result
    }

    function visibleTexts(rootItem) {
        return allItems(rootItem, item => item.visible && item.text !== undefined && typeof item.text === "string"
                                          && item.text.length > 0 && item.opacity > 0)
    }

    function test_queueWhileSomethingPlays() {
        const film = {
            movieId: "film",
            itemType: "Movie",
            title: "Film",
            playable: true
        }
        openDetails(film)
        const next = findChild(page, "detailPlayNextAction")
        const last = findChild(page, "detailAddToQueueAction")
        verify(!next.visible && !last.visible)
        shellFixture.somethingPlays = true
        try {
            verify(next.visible && last.visible)
            const actions = page.orderedActions()
            verify(actions.includes(next) && actions.includes(last))
            compare(actions[0].objectName, "detailPrimaryAction")
            plays = []
            page.focusActionIndex(actions.indexOf(next))
            page.activate()
            compare(plays, [["playNext", "film"]])
            page.destroy()
            openDetails({
                            movieId: "show",
                            itemType: "Series",
                            title: "Show"
                        })
            plays = []
            const whole = findChild(page, "detailAddToQueueAction")
            tryVerify(() => whole.visible && whole.width > 0)
            page.focusActionIndex(page.orderedActions().indexOf(whole))
            page.activate()
            compare(plays, [["queueContainer", "show", "", false]])
            page.destroy()
            // The server's answer about a season may leave its series out.
            const season = {
                movieId: "season",
                itemType: "Season",
                title: "Season 1",
                seriesId: "show"
            }
            openDetails(season)
            content.detailItem = {
                movieId: "season",
                itemType: "Season",
                title: "Season 1"
            }
            plays = []
            for (const name of ["detailPlayNextAction", "detailAddToQueueAction"]) {
                const button = findChild(page, name)
                tryVerify(() => button.visible && button.width > 0)
                page.focusActionIndex(page.orderedActions().indexOf(button))
                page.activate()
            }
            compare(plays, [["queueContainer", "show", "season", true], ["queueContainer", "show", "season", false]])
        } finally {
            shellFixture.somethingPlays = false
        }
    }

    function test_technicalDetailsShowUnlessHidden_data() {
        return [
                    {
                        tag: "Always",
                        shown: true
                    },
                    {
                        tag: "On details only",
                        shown: true
                    },
                    {
                        tag: "Hidden",
                        shown: false
                    }
                ]
    }
    function test_technicalDetailsShowUnlessHidden(data) {
        ThemeModule.Theme.technicalMetadataMode = data.tag
        content.detailInfo = {
            "resolution": "4K UHD",
            "videoCodec": "HEVC"
        }
        openDetails({
                        "movieId": "film",
                        "itemType": "Movie",
                        "title": "Film",
                        "playable": true
                    })
        const bar = findChild(page, "detailTechnicalBar")
        verify(bar)
        compare(bar.visible, data.shown)
    }

    // Pinned over a touch screen it cut the names of the cast in half.
    function test_technicalDetailsScrollOnAHandset() {
        ThemeModule.Metrics.mobileLayout = true
        content.detailInfo = {
            "resolution": "4K UHD",
            "videoCodec": "HEVC"
        }
        openDetails({
                        "movieId": "film",
                        "itemType": "Movie",
                        "title": "Film",
                        "playable": true
                    }, 412, 915)
        const bar = findChild(page, "detailTechnicalBar")
        tryVerify(() => bar.visible && bar.width > 0)
        const flick = findChild(page, "detailHeroCopy").parent.parent.parent.parent
        verify(flick.contentY !== undefined)
        const top = bar.mapToItem(page, 0, 0).y
        flick.contentHeight = flick.height + 200
        flick.contentY = 60
        tryVerify(() => Math.round(top - bar.mapToItem(page, 0, 0).y) === 60)
    }

    function test_technicalDetailsDropNothingOnAPhone_data() {
        const usual = {
            "runtime": "2 h 40 min",
            "resolution": "SD",
            "audio": "ENG DEU 2.0 \u00d72",
            "subs": "ENG DEU"
        }
        const many = {
            "date": "15 Jun 2025",
            "runtime": "2 h 40 min",
            "resolution": "4K UHD",
            "hdr": "Dolby Vision",
            "audio": "ENG DEU FRA SPA ITA JPN KOR POR 7.1 \u00d78",
            "subs": "ENG DEU FRA SPA ITA JPN KOR POR NLD SWE NOR DAN FIN POL"
        }
        const data = []
        for (const width of [360, 384, 412])
            for (const [name, info] of [["usual", usual], ["many languages", many]])
                for (const type of ["Movie", "Episode"])
                    data.push({
                                  "tag": [width, name, type].join(" "),
                                  "width": width,
                                  "info": info,
                                  "type": type
                              })
        return data
    }

    // Length, resolution, sound and subtitles: where they do not fit on one
    // line they take another, from the left, and none of them goes missing.
    function test_technicalDetailsDropNothingOnAPhone(data) {
        ThemeModule.Metrics.mobileLayout = ThemeModule.Metrics.coarsePointer = true
        content.detailInfo = data.info
        openDetails({
                        "movieId": "film",
                        "itemType": data.type,
                        "title": "Film",
                        "seriesId": "01234567:series",
                        "seriesName": "Harbour Lights",
                        "seasonId": "01234567:season",
                        "playable": true
                    }, data.width, 800)
        const bar = findChild(page, "detailTechnicalBar")
        tryVerify(() => bar.visible && bar.width > 0)
        verify(waitForPolish(page.Window.window))
        const names = {
            "date": "techSegDate",
            "runtime": "techSegRuntime",
            "resolution": "techSegResolution",
            "hdr": "techSegHdr",
            "audio": "techSegAudio",
            "subs": "techSegSubs"
        }
        const left = page.contentMargin
        const right = data.width - page.contentMargin
        let first = true
        for (const key in names) {
            if (!data.info[key])
                continue
            const segment = Utils.find(bar, item => item.objectName === names[key])
            verify(segment.visible, key + " is missing")
            const at = segment.mapToItem(page, 0, 0)
            verify(at.x >= left - 0.5 && at.x + segment.width <= right + 0.5, key + " lies from " + at.x + " to " + (
                       at.x + segment.width))
            verify(at.y >= bar.mapToItem(page, 0, 0).y && at.y + segment.height <= bar.mapToItem(page, 0, bar.height).y
                   + 0.5, key + " leaves the line's own room")
            if (first)
                fuzzyCompare(at.x, left, 1, "the line starts at the left")
            first = false
        }
        const cut = Utils.find(bar, item => item.truncated === true && item.visible)
        verify(!cut, "cut short: " + (cut ? cut.text : ""))
    }

    function test_oneCopyInAPlaylistIsNotTakenForAnother() {
        const copy = entry => {
            return {
                "movieId": "film",
                "itemType": "Movie",
                "title": "Film",
                "playable": true,
                "playlistItemId": entry
            }
        }
        const menuPlace = () => {
            menus = []
            verify(page.longPress())
            return [menus[0].containerId, menus[0].entryId]
        }
        const plays = () => {
            testCase.plays = []
            page.activatePrimary(false)
            return testCase.plays
        }
        listing.rows = [copy("first"), copy("second")]
        browse.items = listing
        browse.containerId = "list"
        openDetails(copy("second"))
        shellFixture.routeArgs = RoutePolicy.detailsRouteAt(listing, 1, "movies", "libraryGrid", "libraryGrid", null,
                                                            browse)

        // The full details know the film, not its place in a list.
        content.detailItem = {
            "movieId": "film",
            "itemType": "Movie",
            "title": "Film",
            "playable": true
        }
        compare(menuPlace(), ["list", "second"])
        compare(plays(), [["playFromModel", 1, false]])

        testCase.plays = []
        listing.rows = [copy("first"), copy("second"),
                        {
                            "movieId": "film-4k",
                            "itemType": "Movie",
                            "playlistItemId": "third"
                        }
                ]
        page.selectSource({
                              "itemId": "film-4k"
                          })
        compare(testCase.plays, [["playFromModel", 2, false]], "another version chosen here has its own row")

        listing.rows = [copy("first")]
        compare(menuPlace(), ["", "second"], "a copy that has gone offers no removal, and never its twin's")
        compare(plays(), [["playItemId", "film", false]])

        // Same number of rows, so nothing announces that they are others.
        listing.rows = [copy("first"), copy("second")]
        compare(menuPlace(), ["list", "second"])
        listing.rows = [copy("first"), copy("third")]
        compare(menuPlace(), ["", "second"])

        listing.rows = [copy("second")]
        browse.containerId = "other-list"
        compare(menuPlace(), ["", "second"], "another list on the shared grid is not the one it came from")
        compare(plays(), [["playItemId", "film", false]])
    }

    function chipFilm() {
        return {
            "movieId": "film",
            "itemType": "Movie",
            "title": "Film",
            "playable": true,
            "genres": ["Drama", "Comedy"],
            "studios": ["Fixture Pictures"]
        }
    }
    function selectedChips() {
        return allItems(page, item => item.visible && item.selected === true && typeof item.text === "string").map(item
                                                                                                                   => item.text)
    }

    function test_backFromAChipReturnsToIt_data() {
        return [
                    {
                        tag: "resident page",
                        rebuilt: false
                    },
                    {
                        tag: "rebuilt page",
                        rebuilt: true
                    }
                ]
    }
    function test_backFromAChipReturnsToIt(data) {
        openDetails(chipFilm())
        press(page, Qt.Key_Down)
        compare(page.focusZone, "metadata")
        page.activate()
        press(page, Qt.Key_Right)
        compare(selectedChips(), ["Comedy"])
        page.activate()
        compare(collectionOpens, [["genre", "Comedy"]])
        compare(collectionOwner, "film", "a genre is opened for the account of its title")
        compare(shellFixture.route, "libraryGrid")
        compare(shellFixture.left.length, 1, "the title stays behind the genre's grid")

        if (data.rebuilt) {
            page.destroy()
            wait(0)
            content.detailItem = ({})
            content.detailItemBusy = true
            shellFixture.pop()
            page = createTemporaryObject(detailsComponent, testCase)
            page.forceActiveFocus()
            tryVerify(() => page.orderedActions()[0].activeFocus)
            content.detailItem = chipFilm()
            content.detailItemBusy = false
        } else {
            shellFixture.pop()
        }
        tryVerify(() => page.focusZone === "metadata" && selectedChips().join() === "Comedy")
        page.activate()
        compare(collectionOpens.length, 2)
        compare(collectionOpens[1], ["genre", "Comedy"], "the chip has the focus, not just its look")

        shellFixture.pop()
        tryVerify(() => page.focusZone === "metadata")
        verify(!page.routeKey(Qt.Key_Back, "press", false) && !page.back(), "Back carries on past the title")
        press(page, Qt.Key_Left)
        compare(selectedChips(), ["Drama"])
        verify(page.back(), "Back first leaves chips the viewer has moved between")

        // Only the visit that opened the chip comes back to it.
        shellFixture.pushRoute("playerStandIn")
        shellFixture.pop()
        tryVerify(() => page.focusZone === "actions")
        compare(selectedChips(), [])
    }

    function test_chipThatOpensNothingIsNotReturnedTo() {
        const film = chipFilm()
        film.people = [
                    {
                        "name": "Uncredited",
                        "type": "Director"
                    }
                ]
        openDetails(film)
        const chip = visibleTexts(page).find(item => item.text === "Uncredited")
        verify(chip)
        mouseClick(chip)
        compare(shellFixture.route, "itemDetails")
        verify(!router.kept.rowKey)
    }

    function test_backFromATappedChipReturnsToIt() {
        openDetails(chipFilm())
        const chip = visibleTexts(page).find(item => item.text === "Fixture Pictures")
        verify(chip)
        mouseClick(chip)
        compare(collectionOpens, [["studio", "Fixture Pictures"]])
        shellFixture.pop()
        tryVerify(() => page.focusZone === "metadata" && selectedChips().join() === "Fixture Pictures")
    }

    function card(id, type) {
        return {
            "movieId": id,
            "id": id,
            "itemType": type,
            "type": type,
            "title": id,
            "name": id,
            "playable": true
        }
    }

    // What the server answers for the title on screen, details before rows.
    function answerTitle(id, ids, zone) {
        const model = zone === "context" ? seasonsModel : zone === "extras" ? extrasModel : similarModel
        const film = Object.assign(chipFilm(), card(id, zone === "context" ? "Season" : "Movie"))
        film.people = zone === "people" ? ids.map(name => card(name, "Actor")) : []
        content.detailItem = film
        content.detailItemBusy = false
        if (zone !== "people")
            ids.forEach(row => model.append(card(row, "Movie")))
        content.detailRowsBusy = false
        content.detailRowsChanged()
        return film
    }

    function clearTitle() {
        content.detailItem = ({})
        content.detailItemBusy = content.detailRowsBusy = true
        seasonsModel.clear()
        extrasModel.clear()
        similarModel.clear()
        content.detailRowsChanged()
    }

    function titleArgs(id, zone) {
        return {
            "itemId": id,
            "itemType": zone === "context" ? "Season" : "Movie",
            "title": id
        }
    }

    function checkPlace(zone, index, message) {
        tryVerify(() => page.focusZone === zone && page[zone + "Row"].currentIndex === index, 5000, message)
        verify(page[zone + "Row"].activeFocus, "the card has the focus, not just its row's place")
        const row = page[zone + "Row"]
        tryVerify(() => row.mapToItem(page, 0, 0).y < page.height && row.mapToItem(page, 0, 0).y + row.height > 0, 5000,
        "and is on screen")
    }

    function test_backReturnsToTheCardThatLedAway_data() {
        const ids = ["a", "b", "c", "d", "e", "f"]
        const rows = []
        for (const zone of ["similar", "people", "context", "extras"])
            for (const rebuilt of [false, true])
                rows.push({
                              tag: zone + (rebuilt ? ", rebuilt page" : ""),
                              zone: zone,
                              rebuilt: rebuilt,
                              back: ids,
                              expected: 4
                          })
        return rows.concat([
                               {
                                   tag: "the row has changed",
                                   zone: "similar",
                                   rebuilt: false,
                                   back: ["e", "a", "b", "c"],
                                   expected: 0
                               },
                               {
                                   tag: "the title has gone",
                                   zone: "similar",
                                   rebuilt: false,
                                   back: ["a", "b", "c"],
                                   expected: 2
                               }
                           ])
    }
    function test_backReturnsToTheCardThatLedAway(data) {
        const ids = ["a", "b", "c", "d", "e", "f"]
        clearTitle()
        openDetails(answerTitle("film", ids, data.zone))
        tryVerify(() => page[data.zone + "Row"] && page[data.zone + "Row"].count === 6)
        page.focusNamedZone(data.zone)
        page[data.zone + "Row"].currentIndex = 4

        // A title opened anew starts on Play, also when it is the same page.
        shellFixture.pushRoute("itemDetails", titleArgs("other", data.zone))
        clearTitle()
        wait(0)
        answerTitle("other", ids, data.zone)
        tryVerify(() => page.focusZone === "actions" && page.orderedActions()[0].activeFocus)
        compare(page[data.zone + "Row"].currentIndex, 0)

        clearTitle()
        if (data.rebuilt)
            page.destroy()
        wait(0)
        shellFixture.pop()
        if (data.rebuilt) {
            page = createTemporaryObject(detailsComponent, testCase)
            page.forceActiveFocus()
        }
        wait(0)
        answerTitle("film", data.back, data.zone)
        checkPlace(data.zone, data.expected, "Back finds the card")
        wait(0)
        // It is there once: what the row does later is not the way back.
        page.focusDefaultAction()
        content.detailRowsChanged()
        wait(0)
        compare(page.focusZone, "actions")
    }

    function test_backReadsOnToTheCardThatLedAway_data() {
        return [
                    {
                        tag: "to its page",
                        moves: ""
                    },
                    {
                        tag: "until a key",
                        moves: "key"
                    },
                    {
                        tag: "until a finger",
                        moves: "finger"
                    },
                    {
                        tag: "to the end",
                        moves: "",
                        gone: true
                    }
                ]
    }
    function test_backReadsOnToTheCardThatLedAway(data) {
        const pages = [["a", "b", "c"], ["d", "e", "f"], data.gone ? ["g"] : ["g", "h", "i"]]
        clearTitle()
        openDetails(answerTitle("film", pages[0].concat(pages[1], ["g", "h", "i"]), "context"))
        tryVerify(() => page.contextRow && page.contextRow.count === 9)
        page.focusNamedZone("context")
        page.contextRow.currentIndex = 7
        shellFixture.pushRoute("itemDetails", titleArgs("other", "context"))
        clearTitle()
        wait(0)
        answerTitle("other", ["x"], "context")
        clearTitle()
        content.laterPages = pages.slice(1)
        content.pagesAsked = 0
        shellFixture.pop()
        wait(0)
        answerTitle("film", pages[0], "context")
        tryVerify(() => content.pagesAsked > 0, 5000, "the next page is asked for")
        verify(page.focusZone !== "context", "no other card stands in for it")
        content.answerPage()
        wait(50)
        const asked = content.pagesAsked
        verify(asked > 1, "and the one after")
        if (data.moves === "key")
            press(page, Qt.Key_Right)
        else if (data.moves === "finger") {
            const touch = touchEvent(page.contextRow)
            touch.press(0, page.contextRow, 300, page.contextRow.height / 2).commit()
            for (let x = 280; x >= 100; x -= 20)
                touch.move(0, page.contextRow, x, page.contextRow.height / 2).commit()
            touch.release(0, page.contextRow, 100, page.contextRow.height / 2).commit()
        }
        content.answerPage()
        if (data.moves) {
            wait(100)
            compare(content.pagesAsked, asked)
            verify(page.focusZone !== "context", "somebody who has moved on is left there")
        } else {
            checkPlace("context", data.gone ? 6 : 7, "Back finds the card")
        }
    }

    function test_theSameTitleTwiceKeepsTwoPlaces() {
        const ids = ["a", "b", "c", "d", "e", "f"]
        clearTitle()
        openDetails(answerTitle("film", ids, "similar"))
        tryVerify(() => page.similarRow && page.similarRow.count === 6)
        for (const [next, index] of [["other", 1], ["film", 2], ["other", 5]]) {
            page.focusNamedZone("similar")
            page.similarRow.currentIndex = index
            shellFixture.pushRoute("itemDetails", titleArgs(next, "similar"))
            clearTitle()
            wait(0)
            answerTitle(next, ids, "similar")
            tryVerify(() => page.focusZone === "actions")
        }
        for (const [title, index] of [["film", 5], ["other", 2], ["film", 1]]) {
            clearTitle()
            shellFixture.pop()
            compare(shellFixture.routeArgs.itemId, title)
            answerTitle(title, ids, "similar")
            checkPlace("similar", index)
        }
    }

    function test_aKeyEndsTheWayBack() {
        const ids = ["a", "b", "c", "d", "e", "f"]
        clearTitle()
        openDetails(answerTitle("film", ids, "similar"))
        tryVerify(() => page.similarRow && page.similarRow.count === 6)
        page.focusNamedZone("similar")
        page.similarRow.currentIndex = 4
        shellFixture.pushRoute("itemDetails", titleArgs("other", "similar"))
        clearTitle()
        wait(0)
        answerTitle("other", ids, "similar")
        clearTitle()
        shellFixture.pop()
        wait(0)
        verify(router.kept.rowKey === "", "the place is taken")
        press(page, Qt.Key_Right)
        answerTitle("film", ids, "similar")
        wait(50)
        verify(page.focusZone !== "similar", "somebody who has moved on is left there")
    }

    function test_closingAnExtraReturnsToIt() {
        clearTitle()
        openDetails(answerTitle("film", ["a", "b", "c"], "extras"))
        tryVerify(() => page.extrasRow && page.extrasRow.count === 3)
        page.focusNamedZone("extras")
        page.extrasRow.currentIndex = 1
        page.playRelatedMedia(content.detailExtras, 1)
        compare(plays, [["playFromModel", 1, false]])
        page.focusDefaultAction()
        verify(page.returnFromPlayback("c"), "the one the player went on to")
        checkPlace("extras", 2)
        verify(!page.returnFromPlayback("film"), "a title played from elsewhere is the shell's to show")
    }

    function creditRow(title, ids) {
        const model = Qt.createQmlObject("import QtQuick; ListModel {}", testCase)
        ids.forEach(row => model.append(card(row, "Movie")))
        return {
            "key": title,
            "title": title,
            "kind": "poster",
            "model": model
        }
    }

    function test_backReturnsToAPersonsTitle_data() {
        return [
                    {
                        tag: "resident page",
                        rebuilt: false
                    },
                    {
                        tag: "rebuilt page",
                        rebuilt: true
                    }
                ]
    }
    function test_backReturnsToAPersonsTitle(data) {
        const credits = () => [creditRow("Movies", ["a", "b", "c", "d"]), creditRow("Shows", ["e", "f", "g"])]
        shellFixture.show("personDetails", {
                              "personId": "someone"
                          })
        personPage = createTemporaryObject(personComponent, testCase)
        personPage.forceActiveFocus()
        const rowsOf = target => findChild(target, "personCredits")
        content.personItemRows = credits()
        tryCompare(rowsOf(personPage), "currentSection", 0)
        press(personPage, Qt.Key_Down)
        tryCompare(rowsOf(personPage), "currentSection", 1)
        tryVerify(() => rowsOf(personPage).currentRow().activeFocus)
        verify(waitForPolish(personPage.Window.window))
        press(personPage, Qt.Key_Right)
        press(personPage, Qt.Key_Right)
        compare(personPage.currentMediaItem().movieId, "g")

        shellFixture.pushRoute("itemDetails", titleArgs("g", "similar"))
        if (data.rebuilt) {
            personPage.destroy()
            wait(0)
        }
        content.personItemRows = []
        shellFixture.pop()
        if (data.rebuilt)
            personPage = createTemporaryObject(personComponent, testCase)
        personPage.forceActiveFocus()
        wait(0)
        content.personItemRows = credits()
        tryVerify(() => String(personPage.currentMediaItem().movieId || "") === "g")
        verify(waitForPolish(personPage.Window.window))
        compare(personPage.currentMediaItem().movieId, "g", "and stays there")

        shellFixture.show("personDetails", {
                              "personId": "another"
                          })
        content.personItemRows = []
        wait(0)
        content.personItemRows = credits()
        tryVerify(() => personPage.currentMediaItem().movieId === "a", 5000,
        "another person's page starts at its first title")
    }

    // An earlier row goes, and the title with it: its own row is still there.
    function test_aPersonsRowIsKnownByMoreThanItsNumber() {
        shellFixture.show("personDetails", {
                              "personId": "someone"
                          })
        personPage = createTemporaryObject(personComponent, testCase)
        personPage.forceActiveFocus()
        const list = findChild(personPage, "personCredits")
        content.personItemRows = [creditRow("Season 1", ["a", "b"]), creditRow("Season 2", ["c", "d"]), creditRow("Season 3",
                                                                                                                  ["e", "f"])]
        tryCompare(list, "currentSection", 0)
        press(personPage, Qt.Key_Down)
        tryVerify(() => list.currentSection === 1 && list.currentRow().activeFocus)
        verify(waitForPolish(personPage.Window.window))
        press(personPage, Qt.Key_Right)
        compare(personPage.currentMediaItem().movieId, "d")
        shellFixture.pushRoute("itemDetails", titleArgs("d", "similar"))
        content.personItemRows = []
        shellFixture.pop()
        personPage.forceActiveFocus()
        wait(0)
        content.personItemRows = [creditRow("Season 2", ["c"]), creditRow("Season 3", ["e", "f"])]
        wait(50)
        compare(personPage.currentMediaItem().movieId, "c")
    }

    function test_personPageSaysWhatFailed() {
        shellFixture.show("personDetails", {
                              "personId": "someone"
                          })
        personPage = createTemporaryObject(personComponent, testCase)
        personPage.forceActiveFocus()
        tryVerify(() => content.personLoads > 0)
        content.personItemsError = "The server did not answer."
        const placeholder = findChild(personPage, "personErrorPlaceholder")
        verify(placeholder && placeholder.visible)
        compare(placeholder.detail, "The server did not answer.")
        verify(!visibleTexts(personPage).some(item => item.text === "No items"), "an error is not an empty answer")
        const retry = findChild(personPage, "personRetryButton")
        tryVerify(() => retry.activeFocus, 5000, "the remote is on Try again")
        const loads = content.personLoads
        personPage.activate()
        compare(content.personLoads, loads + 1)
        content.personItemsError = ""
        verify(!placeholder.visible)
        content.personItemRows = [creditRow("Movies", ["a", "b"])]
        tryVerify(() => String(personPage.currentMediaItem().movieId || "") === "a" && !retry.activeFocus)
        verify(waitForPolish(personPage.Window.window))
        press(personPage, Qt.Key_Right)
        compare(personPage.currentMediaItem().movieId, "b", "the titles have the focus again")
    }

    function test_typeLabelsCoverProviderSchemaAndPassThroughUnknown() {
        const schemaTypes = ["Movie", "Series", "Season", "Episode", "Audio", "MusicAlbum", "MusicArtist", "Playlist",
                             "BoxSet", "Folder", "Video", "MusicVideo", "Book", "Photo", "PhotoAlbum", "TvChannel",
                             "TvProgram"]
        for (const type of schemaTypes) {
            const words = ItemTypes.label(type)
            verify(words.length > 0, type + " must map to a label")
            verify(!/[a-z][A-Z]/.test(words), type + " must map to words, not CamelCase: " + words)
        }
        compare(ItemTypes.label("Movie"), "Film")
        compare(ItemTypes.label("MusicAlbum"), "Album")
        compare(ItemTypes.label("BoxSet"), "Collection")
        compare(ItemTypes.label("MusicArtist"), "Artist")
        compare(ItemTypes.label("Audio"), "Track")
        compare(ItemTypes.label("Series"), "Series")
        compare(ItemTypes.label("Season"), "Season")
        compare(ItemTypes.label("Episode"), "Episode")
        compare(ItemTypes.label("Playlist"), "Playlist")
        compare(ItemTypes.label("CustomMysteryKind"), "CustomMysteryKind")
        compare(ItemTypes.label(""), "")

        for (const watchable of ["Movie", "Episode", "Video", "MusicVideo", "Series", "Season", "BoxSet"])
            verify(ItemTypes.supportsWatchedState(watchable), watchable + " should support watched state")
        for (const nonWatchable of ["MusicAlbum", "Audio", "MusicArtist", "Playlist", "Folder", "Book", "Photo",
                                    "PhotoAlbum", "TvChannel", "TvProgram"])
            verify(!ItemTypes.supportsWatchedState(nonWatchable), nonWatchable + " must not support watched state")
    }

    function test_albumDetailsTracksListAndNoPlayedAction() {
        seasonsModel.append({
                                "movieId": "01234567:detail-track-1",
                                "itemType": "Audio",
                                "title": "Prelude for Rain",
                                "albumArtist": "Klara Lin",
                                "episodeNumber": 1,
                                "runtimeTicks": 1200000000,
                                "year": 2025,
                                "albumId": "01234567:detail-album",
                                "albumPrimaryImageTag": "cover",
                                "playable": true
                            })
        seasonsModel.append({
                                "movieId": "01234567:detail-track-2",
                                "itemType": "Audio",
                                "title": "Still Water",
                                "albumArtist": "Guest Duo",
                                "episodeNumber": 2,
                                "runtimeTicks": 2250000000,
                                "year": 2025,
                                "albumId": "01234567:detail-album",
                                "albumPrimaryImageTag": "cover",
                                "playable": true
                            })
        const album = {
            "movieId": "01234567:detail-album",
            "itemType": "MusicAlbum",
            "title": "Nocturnes in Glass",
            "albumArtist": "Klara Lin",
            "year": 2025,
            "posterTag": "cover",
            "playable": false
        }
        openDetails(album, 1440, 900, 100)
        compare(page.metadataLine(), "2025 / Album")

        const playedBtn = findChild(page, "detailPlayedAction")
        verify(playedBtn !== null)
        compare(playedBtn.visible, false)

        // Remote Down from actions enters the tracks list at track 0, and a
        // second Down steps vertically to track 1.
        press(page, Qt.Key_Down)
        let trackRows = []
        tryVerify(() => {
            trackRows = allItems(page, item => item.objectName === "albumTrackRow" && item.visible)
            return page.focusZone === "context" && trackRows.length === 2 && trackRows[1].y > trackRows[0].y
        }, 2000, "album tracks must be stacked vertically")
        compare(trackRows[0].kind, "square")
        compare(trackRows[1].kind, "square")

        const firstRowTexts = visibleTexts(trackRows[0]).map(t => t.text)
        verify(firstRowTexts.indexOf("1") >= 0 || firstRowTexts.indexOf("01") >= 0, "first track shows track number")
        verify(firstRowTexts.indexOf("Prelude for Rain") >= 0, "first track shows title")
        verify(firstRowTexts.indexOf("2:00") >= 0, "first track shows length")
        verify(firstRowTexts.indexOf("2025") < 0, "album track must not show year as subtitle")
        verify(firstRowTexts.indexOf("Klara Lin") < 0, "same album artist should not repeat on every track")

        const secondRowTexts = visibleTexts(trackRows[1]).map(t => t.text)
        verify(secondRowTexts.indexOf("2") >= 0 || secondRowTexts.indexOf("02") >= 0, "second track shows track number")
        verify(secondRowTexts.indexOf("Still Water") >= 0, "second track shows title")
        verify(secondRowTexts.indexOf("3:45") >= 0, "second track shows length")
        verify(secondRowTexts.indexOf("Guest Duo") >= 0, "differing track artist must be shown")

        press(page, Qt.Key_Down)
        compare(page.contextRow.currentIndex, 1)
        page.activate()
        compare(plays, [["playFromModel", 1, false]])
        press(page, Qt.Key_Up)
        compare(page.contextRow.currentIndex, 0)
        press(page, Qt.Key_Up)
        compare(page.focusZone, "actions")

        // A film still offers the played action and shows "Film", a collection shows "Collection".
        page.destroy()
        openDetails({
                        "movieId": "01234567:detail-film",
                        "itemType": "Movie",
                        "title": "Horizon Drift",
                        "year": 2025,
                        "posterTag": "poster",
                        "backdropTag": "backdrop",
                        "playable": true
                    }, 1440, 900, 100)
        compare(page.metadataLine(), "2025 / Film")
        const filmPlayed = findChild(page, "detailPlayedAction")
        verify(filmPlayed !== null && filmPlayed.visible)

        page.destroy()
        openDetails({
                        "movieId": "01234567:detail-boxset",
                        "itemType": "BoxSet",
                        "title": "Essential Sci-Fi",
                        "year": 2024,
                        "posterTag": "poster",
                        "playable": false
                    }, 1440, 900, 100)
        compare(page.metadataLine(), "2024 / Collection")
        const boxPlayed = findChild(page, "detailPlayedAction")
        verify(boxPlayed !== null && boxPlayed.visible)
    }

    function downloadFilm() {
        return {
            "movieId": "01234567:detail-film",
            "itemType": "Movie",
            "title": "Fallen Garden",
            "playable": true
        }
    }

    // The icons stay together: beside Play where a phone has the room, else
    // under it.
    function test_phoneActionsShareALine_data() {
        return [
                    {
                        tag: "season, 412",
                        type: "Season",
                        width: 412,
                        oneLine: true
                    },
                    {
                        tag: "episode, 384",
                        type: "Episode",
                        width: 384,
                        oneLine: true
                    },
                    {
                        tag: "begun episode, 412",
                        type: "Episode",
                        width: 412,
                        begun: true,
                        oneLine: true
                    },
                    {
                        tag: "begun episode, 360",
                        type: "Episode",
                        width: 360,
                        begun: true,
                        oneLine: false
                    },
                    {
                        tag: "season, 320",
                        type: "Season",
                        width: 320,
                        oneLine: false
                    }
                ]
    }
    function test_phoneActionsShareALine(data) {
        ThemeModule.Metrics.mobileLayout = true
        ThemeModule.Metrics.coarsePointer = true
        const baseline = ThemeModule.Metrics.baselinePx
        ThemeModule.Metrics.baselinePx = 640
        sources.versions = [
                    {
                        label: "Original"
                    }
                ]
        openDetails({
                        "movieId": "01234567:phone",
                        "itemType": data.type,
                        "title": "Harbor Lights",
                        "seriesId": "01234567:series",
                        "seriesName": "Harbor Lights TV",
                        "seasonId": "01234567:season",
                        "playable": true,
                        "playActionLabel": data.begun ? "Resume" : "Play",
                        "resumeTicks": data.begun ? 6000000000 : 0,
                        "runtimeTicks": 15000000000
                    }, data.width, 800)
        const play = findChild(page, "detailPrimaryAction")
        tryVerify(() => findChild(page, "detailDownloadAction").visible)
        const icons = page.orderedActions().filter(action => action.iconRatio !== undefined)
        compare(icons.length, 4)
        verify(waitForPolish(page.Window.window))
        const place = action => action.mapToItem(page, 0, 0)
        tryVerify(() => icons.every(icon => Math.abs(place(icon).y - place(icons[0]).y) < 1), 1000,
        "no icon stands alone")
        for (let i = 1; i < icons.length; ++i)
            compare(place(icons[i]).x - place(icons[i - 1]).x, 48)
        verify(play.width >= play.implicitWidth, "Play has room for its text, got " + play.width)
        const right = place(icons[3]).x + icons[3].width
        verify(right <= data.width - page.contentMargin + 0.5, "the last icon ends at " + right)
        if (data.oneLine) {
            compare(place(play).y, place(icons[0]).y)
            fuzzyCompare(right, data.width - page.contentMargin, 1, "Play takes what the icons leave")
        } else {
            verify(place(icons[0]).y >= place(play).y + play.height, "Play has a line of its own")
        }
        const restart = findChild(page, "detailRestartAction")
        compare(restart.visible, Boolean(data.begun))
        if (data.begun)
            verify(place(restart).y >= place(play).y + play.height, "the longer action stands under them")
        ThemeModule.Metrics.baselinePx = baseline
    }

    function test_downloadButton() {
        openDetails(downloadFilm())
        const button = findChild(page, "detailDownloadAction")
        verify(!button.visible, "a source without downloads offers none")

        sources.versions = [
                    {
                        label: "Original"
                    }
                ]
        tryVerify(() => button.visible)
        compare(button.accessibleName, "Download")
        const actions = page.orderedActions()
        compare(actions.indexOf(button), actions.length - 2, "the next stop after favourite, before More")
        page.focusActionIndex(actions.indexOf(button))
        page.activate()
        compare(plays, [["download", "01234567:detail-film", "Original"]], "one version starts at once")
        plays = []
        content.detailItem = Object.assign(downloadFilm(), {
                                               mediaSources: [
                                                   {
                                                       size: 2147483648
                                                   }
                                               ]
                                           })
        tryVerify(() => page.item.mediaSources?.length === 1)
        page.activateDownload()
        compare(plays, [["openDownloads", "01234567:detail-film"]], "show the known size before saving")
        content.detailItem = downloadFilm()

        plays = []
        downloads.askDestination = true
        page.activate()
        compare(plays, [["openDownloads", "01234567:detail-film"]], "a phone first asks where downloads go")
        downloads.askDestination = false

        plays = []
        sources.versions = [
                    {
                        label: "Original"
                    },
                    {
                        label: "Converted"
                    }
                ]
        verify(waitForPolish(page.Window.window))
        mouseClick(button)
        compare(plays, [["openDownloads", "01234567:detail-film"]], "several versions are asked about")

        downloads.enabled = false
        verify(!button.visible, "downloads turned off")
    }

    // The page of a series becomes the page of its season.
    function test_downloadKeepsItsPlaceWhenThePageChangesTitle() {
        sources.versions = [
                    {
                        label: "Original"
                    }
                ]
        openDetails({
                        "movieId": "01234567:show",
                        "itemType": "Series",
                        "title": "Orbital Watch",
                        "playable": false
                    }, 412, 915)
        verify(waitForPolish(page.Window.window))
        const season = {
            "movieId": "01234567:season",
            "itemType": "Season",
            "title": "Season 1",
            "seriesId": "01234567:show",
            "seriesName": "Orbital Watch",
            "playable": false
        }
        content.detailItem = season
        shellFixture.routeArgs = {
            "itemId": season.movieId,
            "itemType": season.itemType,
            "title": season.title,
            "seriesId": season.seriesId,
            "seriesName": season.seriesName,
            "seasonId": "",
            "snapshot": season
        }
        const button = findChild(page, "detailDownloadAction")
        tryVerify(() => button.visible)
        verify(waitForPolish(page.Window.window))
        const heading = findChild(page, "detailTitle")
        compare(heading.text, "Season 1")
        verify(heading.visible && !heading.truncated && heading.contentWidth > 40 && heading.width <= page.width,
               "the season's name is there to read")
        const places = page.orderedActions().map(action => action.mapToItem(page, 0, 0))
        for (let index = 1; index < places.length; ++index)
            verify(places[index].x > places[index - 1].x || places[index].y > places[index - 1].y,
                   "every action has a place of its own")
    }

    function test_downloadSeasonAndSeries() {
        sources.versions = [
                    {
                        label: "Original"
                    }
                ]
        openDetails({
                        "movieId": "01234567:season",
                        "itemType": "Season",
                        "title": "Season 1",
                        "seriesId": "01234567:show",
                        "playable": false
                    })
        const button = findChild(page, "detailDownloadAction")
        verify(button.visible)
        compare(button.accessibleName, "Download season")
        mouseClick(button)
        compare(plays, [["openDownloads", "01234567:season"]], "a season is counted before it starts")

        plays = []
        page.destroy()
        openDetails({
                        "movieId": "01234567:show",
                        "itemType": "Series",
                        "title": "Orbital Watch",
                        "playable": false
                    })
        verify(!findChild(page, "detailDownloadAction").visible)
        page.toggleOverflow()
        const all = findChild(page, "detailDownloadAllAction")
        verify(all.visible)
        page.focusOverflow(page.overflowOptions().indexOf(all))
        page.activate()
        compare(plays, [["openDownloads", "01234567:show"]])
        verify(!page.overflowOpen)
    }

    function test_playsFromDevice_data() {
        return [
                    {
                        tag: "phone",
                        size: Screenshots.sizes[0]
                    },
                    {
                        tag: "tv",
                        size: Screenshots.sizes[2]
                    }
                ]
    }

    function test_playsFromDevice(data) {
        const size = data.size
        const baseline = ThemeModule.Metrics.baselinePx
        const film = Object.assign(downloadFilm(), {
                                       year: 2026,
                                       runtimeTicks: 54000000000,
                                       resumeTicks: 12000000000,
                                       playActionLabel: "Resume",
                                       overview: "A gardener returns to the orchard where she grew up."
                                   })
        downloads.jobs = [
                    {
                        id: "job",
                        itemId: film.movieId,
                        state: "complete"
                    }
                ]
        openDetails(film, size.width, size.height)
        Screenshots.applySize(ThemeModule.Metrics, size, testCase)
        const note = findChild(page, "detailPlaysFromDevice")
        tryVerify(() => note.visible && note.height > 0)
        compare(note.text, "20 min of 1 h 30 min / 1 h 10 min left / Plays from this device")
        Screenshots.save(testCase, page, size.name)
        Screenshots.resetMetrics(ThemeModule.Metrics, testCase)
        ThemeModule.Metrics.baselinePx = baseline
    }

    function test_downloadButtonStates_data() {
        return [
                    {
                        tag: "queued",
                        icon: "downloading",
                        name: "Waiting to download"
                    },
                    {
                        tag: "no connection",
                        state: "queued",
                        waiting: "network",
                        icon: "downloading",
                        name: "Waiting for a connection"
                    },
                    {
                        tag: "mobile data",
                        state: "queued",
                        waiting: "wifi",
                        icon: "downloading",
                        name: "Waiting for Wi-Fi without a data limit"
                    },
                    {
                        tag: "preparing",
                        icon: "downloading",
                        name: "Preparing download"
                    },
                    {
                        tag: "downloading",
                        icon: "downloading",
                        name: "Downloading, 42%"
                    },
                    {
                        tag: "paused",
                        icon: "pause_circle",
                        name: "Download paused"
                    },
                    {
                        tag: "failed",
                        icon: "error",
                        name: "Download failed",
                        color: ThemeModule.Theme.errorText
                    },
                    {
                        tag: "complete",
                        icon: "download_done",
                        name: "Downloaded",
                        color: ThemeModule.Theme.accent
                    }
                ]
    }
    function test_downloadButtonStates(data) {
        // A finished file stays reachable with downloads turned off.
        downloads.enabled = false
        downloads.jobs = [
                    {
                        id: "job",
                        itemId: "01234567:detail-film",
                        state: data.state || data.tag,
                        waiting: data.waiting || "",
                        received: 42,
                        total: 100
                    }
                ]
        openDetails(downloadFilm())
        const button = findChild(page, "detailDownloadAction")
        verify(button.visible)
        compare(button.iconName, data.icon)
        compare(button.accessibleName, data.name)
        if (data.color)
            compare(button.iconColor, data.color)
        compare(findChild(page, "detailPlaysFromDevice").visible, data.tag === "complete")
        if (data.tag === "complete")
            compare(findChild(page, "detailPlaysFromDevice").text, "Plays from this device")
        page.activateDownload()
        compare(plays, [["openDownloads", "01234567:detail-film"]])
    }

    // The backdrop of a source that sends its token as a header has no
    // address Qt can load.
    function test_protectedBackdropLoads() {
        const film = {
            "movieId": "01234567:protected-film",
            "itemType": "Movie",
            "title": "Horizon Drift",
            "posterTag": "poster",
            "backdropTag": "backdrop",
            "playable": true
        }
        const lanes = [
                  {
                      "w": 1440,
                      "h": 900,
                      "art": "detailBackdrop"
                  },
                  {
                      "w": 412,
                      "h": 915,
                      "art": "detailCompactArt"
                  }
              ]
        for (const lane of lanes) {
            openDetails(film, lane.w, lane.h, 100)
            const picture = findChild(page, lane.art)
            verify(picture)
            tryCompare(picture, "status", Image.Ready)
            page.destroy()
        }
    }

    function test_artworkVisibleOnEveryLane() {
        const film = {
            "movieId": "01234567:detail-movie",
            "itemType": "Movie",
            "title": "Horizon Drift",
            "year": 2025,
            "posterTag": "poster",
            "backdropTag": "backdrop",
            "playable": true
        }

        // Compact lane (412x915): a loaded item with no artwork shows no empty header.
        const bareFilm = {
            "movieId": "01234567:detail-bare",
            "itemType": "Movie",
            "title": "Horizon Drift",
            "year": 2025,
            "playable": true
        }
        openDetails(bareFilm, 412, 915, 100)
        const compactArt = findChild(page, "detailCompactHeader")
        const titleItem = findChild(page, "detailTitle")
        verify(compactArt !== null)
        compare(compactArt.visible, false, "loaded item with no artwork must not show an empty compact header")
        compare(compactArt.height, 0)
        verify(titleItem !== null)
        verify(titleItem.mapToItem(page, 0, 0).y < 80, "title must start at the top when no artwork exists")
        page.destroy()

        // Compact lane (412x915): while details are still loading, space stays reserved and art arrival does not shift the title.
        setViewport(412, 915, 100)
        content.detailItem = ({})
        content.detailItemBusy = true
        shellFixture.route = "itemDetails"
        shellFixture.routeArgs = {
            "itemId": bareFilm.movieId,
            "itemType": bareFilm.itemType,
            "title": bareFilm.title,
            "snapshot": bareFilm
        }
        page = createTemporaryObject(detailsComponent, testCase, {
                                         "width": testCase.width,
                                         "height": testCase.height
                                     })
        verify(page)
        page.forceActiveFocus()
        const loadingHeader = findChild(page, "detailCompactHeader")
        const loadingTitle = findChild(page, "detailTitle")
        verify(loadingHeader !== null && loadingHeader.visible)
        compare(loadingHeader.width, 412)
        compare(loadingHeader.height, Math.round(412 * 9 / 16))
        verify(loadingTitle !== null)
        const titleYBefore = loadingTitle.mapToItem(page, 0, 0).y
        content.detailItem = Object.assign({}, bareFilm, {
                                               "backdropTag": "backdrop",
                                               "posterTag": "poster"
                                           })
        content.detailItemBusy = false
        tryVerify(() => page.compactHeaderArt.length > 0)
        verify(loadingHeader.visible)
        compare(loadingTitle.mapToItem(page, 0, 0).y, titleYBefore)
        page.destroy()

        // Compact lane (412x915): when pending details settle with no artwork, the reserved header collapses.
        setViewport(412, 915, 100)
        content.detailItem = ({})
        content.detailItemBusy = true
        shellFixture.route = "itemDetails"
        shellFixture.routeArgs = {
            "itemId": bareFilm.movieId,
            "itemType": bareFilm.itemType,
            "title": bareFilm.title,
            "snapshot": bareFilm
        }
        page = createTemporaryObject(detailsComponent, testCase, {
                                         "width": testCase.width,
                                         "height": testCase.height
                                     })
        verify(page)
        const pendingHeader = findChild(page, "detailCompactHeader")
        const pendingTitle = findChild(page, "detailTitle")
        verify(pendingHeader !== null && pendingHeader.visible)
        content.detailItem = bareFilm
        content.detailItemBusy = false
        tryCompare(pendingHeader, "visible", false)
        verify(pendingTitle.mapToItem(page, 0, 0).y < 80)
        page.destroy()

        // Regular lanes: tablet (1024x768), phone landscape (915x412), desktop 150% (1440x900 @ 150).
        const regularCases = [
                  {
                      "w": 1024,
                      "h": 768,
                      "zoom": 100
                  },
                  {
                      "w": 915,
                      "h": 412,
                      "zoom": 100
                  },
                  {
                      "w": 1440,
                      "h": 900,
                      "zoom": 150
                  }
              ]
        for (const viewport of regularCases) {
            openDetails(film, viewport.w, viewport.h, viewport.zoom)
            const sideArt = findChild(page, "detailStillCard")
            verify(sideArt !== null && sideArt.visible, viewport.w + "x" + viewport.h + "@" + viewport.zoom
                   + " must show side art")

            verify(sideArt.width > 0 && sideArt.height > 0, "side art must have non-zero size")
            page.destroy()
        }

        // Wide 1440x900 @ 100%.
        openDetails(film, 1440, 900, 100)
        const desktopArt = findChild(page, "detailStillCard")
        verify(desktopArt !== null && desktopArt.visible && desktopArt.width > 0 && desktopArt.height > 0)
        page.destroy()

        // Wide 1920x1080 @ 100%: the picture leaves the height to the copy.
        openDetails(film, 1920, 1080, 100)
        const widePanel = findChild(page, "detailStillPanel")
        const wideCard = findChild(page, "detailStillCard")
        const wideCopy = findChild(page, "detailHeroCopy")
        verify(widePanel !== null && widePanel.visible)
        verify(wideCard !== null && wideCard.visible)
        verify(wideCopy !== null)
        compare(wideCopy.width, 1264)
        compare(widePanel.width, 540)
        compare(wideCard.height, 304)

        // It ends at the page margin however wide the window is, and stays
        // clear of the copy.
        for (const wide of [[1920, 1080, 100], [1920, 1080, 130], [1440, 900, 100], [2560, 1440, 100]]) {
            page.destroy()
            openDetails(film, wide[0], wide[1], wide[2])
            const panel = findChild(page, "detailStillPanel")
            const copy = findChild(page, "detailHeroCopy")
            const name = wide.join(" ")
            tryVerify(() => panel.visible && panel.width > 0, 1000, name)
            verify(Math.abs(panel.x + panel.width - (wide[0] - page.contentMargin)) <= 1, name
                   + ": the picture ends at " + (panel.x + panel.width))
            verify(panel.x >= copy.x + copy.width + page.sideArtGap, name + ": the picture starts at " + panel.x)
        }
    }

    function test_episodeDetailsSingleHeadingAndFocusableBreadcrumbs() {
        seasonOptionsModel.append({
                                      "movieId": "01234567:detail-s1",
                                      "itemType": "Season",
                                      "title": "Season 1"
                                  })
        seasonOptionsModel.append({
                                      "movieId": "01234567:detail-s2",
                                      "itemType": "Season",
                                      "title": "Season 2"
                                  })
        const episode = {
            "movieId": "01234567:detail-ep1",
            "itemType": "Episode",
            "title": "Winter Crossing",
            "seriesId": "01234567:detail-series",
            "seriesName": "Harbor Line",
            "seasonId": "01234567:detail-s1",
            "seasonNumber": 1,
            "episodeNumber": 1,
            "thumbTag": "thumb",
            "playable": true
        }
        openDetails(episode, 1440, 900, 100)

        const titleItem = findChild(page, "detailTitle")
        const seriesLink = findChild(page, "detailSeriesLink")
        const seasonLink = findChild(page, "detailSeasonLink")
        verify(titleItem !== null && titleItem.visible)
        verify(seriesLink !== null && seriesLink.visible)
        verify(seasonLink !== null && seasonLink.visible)

        // Exactly one heading-sized text in the hero; series and season links are body-sized on one line above title.
        const heroTexts = visibleTexts(findChild(page, "detailHeroCopy"))
        const headings = heroTexts.filter(t => t.font && t.font.pixelSize >= page.detailTitlePx - 1)
        compare(headings.length, 1, "episode page must have exactly one heading-sized text")
        compare(headings[0], titleItem)

        const seriesTop = seriesLink.mapToItem(page, 0, 0).y
        const seasonTop = seasonLink.mapToItem(page, 0, 0).y
        const titleTop = titleItem.mapToItem(page, 0, 0).y
        verify(Math.abs(seriesTop - seasonTop) <= 4, "series and season links sit on one line")
        verify(seriesTop < titleTop && seasonTop < titleTop, "breadcrumbs sit above the episode title")

        // Remote reaches both links and activates them.
        page.focusDefaultAction()
        press(page, Qt.Key_Up)
        verify(seriesLink.activeFocus || seasonLink.activeFocus, "Up from actions reaches breadcrumb links")
        if (seasonLink.activeFocus)
            press(page, Qt.Key_Left)
        verify(seriesLink.activeFocus, "seriesLink is focusable")
        page.activate()
        compare(seriesOpens.length, 1)
        compare(seriesOpens[0][0], "01234567:detail-series")

        press(page, Qt.Key_Right)
        verify(seasonLink.activeFocus, "seasonLink is focusable via Right")
        page.activate()
        tryCompare(page, "seasonPickerOpen", true)

        // Title line wrap limits: 4 on wide, 3 on compact & regular.
        compare(titleItem.maximumLineCount, 4)
        setViewport(1024, 768, 100)
        compare(titleItem.maximumLineCount, 3)
        setViewport(412, 915, 100)
        compare(titleItem.maximumLineCount, 3)

        // Resident page reuse: switching from a Movie (breadcrumbs hidden) back
        // to an Episode must reveal both breadcrumb links without a visibility deadlock.
        const film = {
            "movieId": "01234567:detail-film-reuse",
            "itemType": "Movie",
            "title": "Horizon Drift",
            "playable": true
        }
        content.detailItem = film
        shellFixture.routeArgs = {
            "itemId": film.movieId,
            "itemType": "Movie",
            "title": film.title,
            "snapshot": film
        }
        tryCompare(seriesLink, "visible", false)
        compare(seasonLink.visible, false)

        content.detailItem = episode
        shellFixture.routeArgs = {
            "itemId": episode.movieId,
            "itemType": "Episode",
            "title": episode.title,
            "seriesId": episode.seriesId,
            "seriesName": episode.seriesName,
            "seasonId": episode.seasonId,
            "snapshot": episode
        }
        tryCompare(seriesLink, "visible", true)
        compare(seasonLink.visible, true)
    }

    function test_personPageOpenedFromCastCardKeepsSamePortrait() {
        const movieWithCast = ArtworkModel.get(0)
        verify(movieWithCast.people && movieWithCast.people.length > 0)
        const person = movieWithCast.people[0]
        const cardUrl = Art.url(person, "poster")
        verify(cardUrl.length > 0, "cast card portrait URL must resolve")

        openDetails(movieWithCast, 1440, 900, 100)
        page.focusNamedZone("people")
        tryVerify(() => page.peopleRow !== null && page.peopleRow.count > 0)
        page.openPerson(person)
        compare(personOpens.length, 1)

        personPage = createTemporaryObject(personComponent, testCase, {
                                               "width": 1440,
                                               "height": 900
                                           })
        verify(personPage)
        const portraitCard = findChild(personPage, "personPortraitCard")
        verify(portraitCard !== null)
        compare(portraitCard.imageUrl, cardUrl)

        // Keeps the same portrait after credits arrive.
        content.personItemsBusy = false
        content.personItemRows = []
        compare(portraitCard.imageUrl, cardUrl)
    }

    // A first load: the page stands with what its card knew, then the details
    // arrive. `rich` fills every kind of box and three lines of description;
    // an album without it has its genre and nothing else.
    function loadDetails(type, rich) {
        const id = "01234567:detail-" + type
        const lines
              = "A lighthouse keeper finds a letter meant for somebody else, and follows it along the coast, through three towns that would rather forget him. "
        const people = [1, 2, 3].map(index => ({
            "id": "actor-" + index,
            "name": "Ines Marlow",
            "role": "The Keeper",
            "type": "Actor"
        }))
        const crew = ["Director", "Writer"].map(kind => ({
            "id": kind,
            "name": "Tomas Reed",
            "type": kind
        }))
        const known = {
            "movieId": id,
            "itemType": type,
            "title": "The Crossing",
            "year": 2002,
            "posterTag": "poster",
            "backdropTag": "backdrop",
            "playable": type === "Movie" || type === "Episode"
        }
        if (known.playable)
            Object.assign(known, {
                              "runtimeTicks": 1200000000,
                              "resumeTicks": 600000000
                          })
        if (type === "Season" || type === "Episode")
            Object.assign(known, {
                              "seriesId": "01234567:detail-series",
                              "seriesName": "Harbour Lights",
                              "seasonId": "01234567:detail-season",
                              "seasonNumber": 1,
                              "episodeNumber": 2
                          })
        content.detailInfo = {
            "resolution": "4K UHD",
            "runtime": "1:30"
        }
        content.detailItem = ({})
        content.detailItemBusy = true
        shellFixture.routeArgs = {
            "itemId": id,
            "itemType": type,
            "title": known.title,
            "snapshot": known
        }
        page = createTemporaryObject(detailsComponent, testCase, {
                                         "width": testCase.width,
                                         "height": testCase.height
                                     })
        verify(page)
        page.forceActiveFocus()
        return Object.assign({}, known, {
                                 "overview": rich ? lines + lines + lines.slice(0, 60) : type === "MusicAlbum" ? "" :
                                                                                                                 lines.slice(
                                                                                                                     0, 80),
                                 "genres": ["Drama", "Mystery"],
                                 "studios": rich || type !== "MusicAlbum" ? ["Northlight Pictures"] : [],
                                 "people": rich ? people.concat(crew) : people
                             })
    }

    function castRow() {
        return Utils.find(page, item => item.objectName === "mediaRow" && item.visible && item.title === "Cast & crew")
    }

    function topOf(item) {
        return item.mapToItem(page, 0, 0).y
    }

    function test_rowsFollowTheBoxes_data() {
        const views = [["television", 1920, 1018, 100, false], ["television-130", 1920, 1000, 130, false], ["desktop", 1440,
                                                                                                            838, 100, false],
                       ["tablet", 1200, 800, 100, true], ["unfolded", 670, 832, 100, true], ["phone", 412, 820, 100,
                                                                                             true]]
        const data = []
        for (const [name, width, height, zoom, touch] of views)
            for (const type of ["Movie", "Series", "Season", "Episode", "MusicAlbum"])
                for (const rich of [false, true])
                    data.push({
                                  "tag": [name, type, rich ? "rich" : "plain"].join(" "),
                                  "width": width,
                                  "height": height,
                                  "zoom": zoom,
                                  "touch": touch,
                                  "type": type,
                                  "rich": rich
                              })
        return data
    }

    // Whatever was held for boxes that did not come, and however tall the
    // picture beside them, the rows stand one row's distance below them.
    function test_rowsFollowTheBoxes(data) {
        ThemeModule.Metrics.mobileLayout = ThemeModule.Metrics.coarsePointer = data.touch
        setViewport(data.width, data.height, data.zoom)
        const loaded = loadDetails(data.type, data.rich)
        tryVerify(() => castRow() || data.type === "Season" || data.type === "MusicAlbum")
        const seen = []
        const look = () => {
            const row = page && castRow()
            if (row && seen[seen.length - 1] !== Math.round(topOf(row)))
                seen.push(Math.round(topOf(row)))
        }
        const window = testCase.Window.window
        window.frameSwapped.connect(look)
        content.detailItem = loaded
        content.detailItemBusy = false
        const boxes = Utils.find(page, item => item.hasRows !== undefined)
        tryVerify(() => boxes.hasRows && castRow() !== null)
        waitForRendering(page)
        const gap = () => topOf(castRow()) - topOf(boxes) - boxes.height
        tryVerify(() => Math.abs(gap() - ThemeModule.Metrics.sectionGapPx) <= 1, 1000, "the gap is " + gap())
        window.frameSwapped.disconnect(look)
        verify(seen.length <= 2, "the row moved more than once: " + seen)
    }

    function test_castNamesFitOnATelevision_data() {
        return [
                    {
                        "tag": "film",
                        "type": "Movie"
                    },
                    {
                        "tag": "series",
                        "type": "Series"
                    },
                    {
                        "tag": "episode",
                        "type": "Episode"
                    },
                    {
                        "tag": "album",
                        "type": "MusicAlbum"
                    }
                ]
    }

    // 1920x1080 less the bar at the top, with every kind of box.
    function test_castNamesFitOnATelevision(data) {
        setViewport(1920, 1080, 100)
        page = null
        testCase.height = 1080 - ThemeModule.Metrics.topBarHeightPx
        const loaded = loadDetails(data.type, true)
        content.detailItem = loaded
        content.detailItemBusy = false
        tryVerify(() => castRow() !== null && Utils.text(castRow(), "The Keeper") !== null)
        const role = Utils.text(castRow(), "The Keeper")
        const bar = findChild(page, "detailTechnicalBar")
        tryCompare(bar, "visible", data.type !== "Series")
        const room = () => page.height - (bar.visible ? bar.height : 0) - topOf(role) - role.height
        tryVerify(() => room() >= 0, 1000, "the role ends " + -room() + " below the page")
    }

    // The seasons can be there, and walked into, before the details are.
    function test_lateBoxesLeaveTheFocusedRowInPlace() {
        setViewport(1440, 838, 100)
        for (let number = 1; number <= 3; ++number)
            seasonsModel.append(card("01234567:detail-season-" + number, "Season"))
        const loaded = loadDetails("Series", false)
        content.detailRowsChanged()
        tryVerify(() => page.contextCount === 3)
        page.focusNamedZone("context")
        const row = Utils.find(page, item => item.objectName === "mediaRow" && item.visible && item.activeFocus)
        verify(row !== null)
        waitForRendering(page)
        wait(50)
        const before = topOf(row)
        content.detailItem = loaded
        content.detailItemBusy = false
        const boxes = Utils.find(page, item => item.hasRows !== undefined)
        tryVerify(() => boxes.hasRows)
        waitForRendering(page)
        verify(row.activeFocus)
        compare(Math.round(topOf(row)), Math.round(before))
        // Nothing stays behind once the viewer is back at the top.
        page.focusActionRow()
        const gap = () => topOf(row) - topOf(boxes) - boxes.height
        tryVerify(() => Math.abs(gap() - ThemeModule.Metrics.sectionGapPx) <= 1, 1000, "the gap is " + gap())
    }

    function test_progressSingleTechnicalStripAndIconButtonFocusRing() {
        similarModel.append({
                                "movieId": "01234567:detail-similar-1",
                                "itemType": "Movie",
                                "title": "Glass Harbor",
                                "year": 2023,
                                "posterTag": "poster",
                                "playable": true
                            })
        content.detailInfo = {
            "date": "15 Jun 2025",
            "runtime": "1:30",
            "resolution": "4K UHD",
            "hdr": "HDR10"
        }
        content.itemInfoById = {
            "01234567:detail-similar-1": {
                "resolution": "1080p",
                "runtime": "1:45"
            }
        }
        const resumingFilm = {
            "movieId": "01234567:detail-resuming",
            "itemType": "Movie",
            "title": "Horizon Drift",
            "year": 2025,
            "runtimeTicks": 1200000000,
            "resumeTicks": 600000000,
            "posterTag": "poster",
            "backdropTag": "backdrop",
            "playable": true
        }

        // Wide lane (side art shown): progress appears once, under artwork, NOT under Resume.
        openDetails(resumingFilm, 1440, 900, 100)
        const progressLabelsWide = visibleTexts(page).filter(t => t.text.indexOf("1 min of 2 min") >= 0)
        compare(progressLabelsWide.length, 1, "progress must appear only once when artwork is shown")

        // Technical strip shows page's film on actions and follows focused item in More Like This.
        const techBar = findChild(page, "detailTechnicalBar")
        verify(techBar !== null && techBar.visible)
        compare(techBar.info.resolution, "4K UHD")

        page.focusNamedZone("similar")
        tryVerify(() => page.focusZone === "similar" && techBar.visible && techBar.info && techBar.info.resolution
                        === "1080p")

        // Compact lane (no side art progress bar): progress appears once, under Resume.
        setViewport(412, 915, 100)
        page.focusDefaultAction()
        const progressLabelsCompact = visibleTexts(page).filter(t => t.text.indexOf("1 min of 2 min") >= 0)
        compare(progressLabelsCompact.length, 1, "progress must appear once under Resume when side art is hidden")

        // IconButton: focused shows accent focus ring even when chromeless; unselected icon is not accent, selected stays accent.
        const iconBtn = createTemporaryObject(iconButtonComponent, testCase)
        verify(iconBtn)
        iconBtn.forceActiveFocus()
        tryCompare(iconBtn, "activeFocus", true)
        verify(iconBtn.background.border.width >= ThemeModule.Theme.focusBorderWidth,
               "focused IconButton must show focus ring even when chromeless")
        compare(iconBtn.background.border.color, ThemeModule.Theme.accent)
        const glyph = Utils.find(iconBtn.contentItem, item => item.iconColor !== undefined)
        verify(glyph !== null)
        verify(glyph.iconColor !== ThemeModule.Theme.accent,
               "focused unselected IconButton must not tint icon like selected 'on' state")

        iconBtn.selected = true
        compare(glyph.iconColor, ThemeModule.Theme.accent)
    }

    // The menu is a sheet on a phone. Thrown away, it must take the keyboard's
    // place in it along, and a short one must still reach its last row.
    function test_overflowSheetLeavesNothingBehind() {
        ThemeModule.Metrics.mobileLayout = true
        ThemeModule.Metrics.coarsePointer = true
        const links = []
        for (let i = 0; i < 12; ++i)
            links.push({
                           "name": "Site " + i,
                           "url": "https://example.invalid/" + i
                       })
        openDetails({
                        "movieId": "01234567:detail-links",
                        "itemType": "Movie",
                        "title": "Horizon Drift",
                        "externalUrls": links,
                        "playable": true
                    }, 412, 500, 100)
        page.toggleOverflow()
        tryCompare(page, "focusZone", "overflow")
        const scroller = findChild(page, "detailOverflowScroller") || findChild(testCase, "detailOverflowScroller")
        verify(scroller)
        tryVerify(() => scroller.height > 0 && scroller.contentHeight > scroller.height)
        compare(scroller.interactive, true)
        const options = page.overflowOptions()
        page.focusOverflow(options.length - 1)
        const last = options[options.length - 1]
        const bottom = last.mapToItem(scroller, 0, last.height).y
        verify(bottom <= scroller.height + 0.5, "the last row ends at " + bottom + " of " + scroller.height)

        // What cannot be taken back is last on a phone, and where it was for a
        // remote or a mouse.
        page.providerActions = [
                    {
                        id: "delete",
                        label: "Delete from server"
                    },
                    {
                        id: "like",
                        label: "Like"
                    }
                ]
        const labels = () => page.overflowOptions().map(option => option.label)
        compare(labels().filter(label => label !== "Like").pop(), "Delete from server")
        verify(labels().indexOf("Like") < labels().indexOf("Media info"))
        compare(page.overflowOptions().pop().destructive, true)
        ThemeModule.Metrics.mobileLayout = false
        verify(labels().indexOf("Delete from server") < labels().indexOf("Like"))
        verify(page.overflowOptions().every(option => !option.destructive))
        ThemeModule.Metrics.mobileLayout = true

        let panel = scroller
        while (panel && panel.sheetDismissed === undefined)
            panel = panel.parent
        verify(panel)
        panel.sheetDismissed()
        compare(page.overflowOpen, false)
        compare(page.focusZone, "actions")

        // Choosing puts it away as much as dismissing does, and Enter is then
        // the button's again.
        page.toggleOverflow()
        tryCompare(page, "focusZone", "overflow")
        page.overflowOptions().find(option => option.label === "Media info").activated()
        compare(page.overflowOpen, false)
        compare(page.focusZone, "actions")
        page.toggleOverflow()
        page.closeOverflow()
        wait(0)
        compare(page.focusZone, "actions", "opening it a moment ago changes nothing later")
    }

    function detailsFlickable(rootPage) {
        const flicks = allItems(rootPage, item => item.contentY !== undefined && item.contentHeight !== undefined
                                                  && item.flicking !== undefined)
        return flicks.length > 0 ? flicks[0] : null
    }

    function focusedTrackRow(rootPage, trackIndex) {
        const rows = allItems(rootPage, item => item.objectName === "albumTrackRow" && item.visible)
        for (let i = 0; i < rows.length; ++i) {
            if (rows[i].item && String(rows[i].item.movieId || "") === "01234567:detail-track-" + trackIndex)
                return rows[i]
        }
        return null
    }

    function test_albumTracksEntryScrollsFocusedRowIntoViewOnAllLanes() {
        for (let i = 0; i < 60; ++i) {
            seasonsModel.append({
                                    "movieId": "01234567:detail-track-" + i,
                                    "itemType": "Audio",
                                    "title": "Track " + (i + 1),
                                    "albumArtist": "Klara Lin",
                                    "episodeNumber": i + 1,
                                    "runtimeTicks": 1800000000,
                                    "year": 2025,
                                    "albumId": "01234567:detail-album",
                                    "albumPrimaryImageTag": "cover",
                                    "playable": true
                                })
        }
        similarModel.append({
                                "movieId": "01234567:detail-similar-album",
                                "itemType": "MusicAlbum",
                                "title": "Related Album",
                                "year": 2024,
                                "posterTag": "cover",
                                "playable": false
                            })
        const album = {
            "movieId": "01234567:detail-album",
            "itemType": "MusicAlbum",
            "title": "Long Concert",
            "albumArtist": "Klara Lin",
            "year": 2025,
            "posterTag": "cover",
            "playable": false
        }
        const lanes = [
                  {
                      "w": 412,
                      "h": 915,
                      "name": "compact"
                  },
                  {
                      "w": 1024,
                      "h": 768,
                      "name": "regular"
                  },
                  {
                      "w": 1440,
                      "h": 900,
                      "name": "wide"
                  }
              ]
        for (const viewport of lanes) {
            openDetails(album, viewport.w, viewport.h, 100)
            const flick = detailsFlickable(page)
            verify(flick !== null)
            // Materialise rows once so we can set remembered indices cleanly.
            press(page, Qt.Key_Down)
            tryVerify(() => page.focusZone === "context" && page.contextRow !== null)

            for (const remembered of [0, 30, 59]) {
                // Enter from above (actions row at top of page).
                page.contextRow.currentIndex = remembered
                page.focusDefaultAction()
                tryVerify(() => page.focusZone === "actions" && flick.contentY <= 1)
                press(page, Qt.Key_Down)
                let row = null
                tryVerify(() => {
                    if (page.focusZone !== "context" || page.contextRow.currentIndex !== remembered)
                        return false
                    row = focusedTrackRow(page, remembered)
                    if (!row || row.height <= 0)
                        return false
                    const rect = row.mapToItem(flick, 0, 0)
                    return rect.y >= -1 && rect.y + row.height <= flick.height + 1
                }, 2000, viewport.name + " from above index " + remembered + " must be fully visible")

                // Enter from below (similar row below the track list).
                page.focusNamedZone("similar")
                tryVerify(() => page.focusZone === "similar" && flick.contentY > 100, 2000, viewport.name
                + " entering similar below tracks must scroll down")
                press(page, Qt.Key_Up)
                row = null
                tryVerify(() => {
                    if (page.focusZone !== "context" || page.contextRow.currentIndex !== remembered)
                        return false
                    row = focusedTrackRow(page, remembered)
                    if (!row || row.height <= 0)
                        return false
                    const rect = row.mapToItem(flick, 0, 0)
                    return rect.y >= -1 && rect.y + row.height <= flick.height + 1
                }, 2000, viewport.name + " from below index " + remembered + " must be fully visible")
            }
            page.destroy()
        }
    }

    // The controller loads the next page as the last rows come into view.
    function test_longListsTellWhichRowIsShown_data() {
        return [
                    {
                        tag: "collection",
                        type: "BoxSet",
                        child: "Movie",
                        title: "Collection"
                    },
                    {
                        tag: "album",
                        type: "MusicAlbum",
                        child: "Audio",
                        title: "Tracks"
                    }
                ]
    }

    function test_longListsTellWhichRowIsShown(data) {
        for (let i = 0; i < 60; ++i)
            seasonsModel.append({
                                    "movieId": "01234567:detail-track-" + i,
                                    "itemType": data.child,
                                    "title": "Title " + (i + 1),
                                    "year": 2025,
                                    "playable": true
                                })
        content.detailContextTotal = 250
        content.nearestRow = -1
        openDetails({
                        "movieId": "01234567:detail-long",
                        "itemType": data.type,
                        "title": "Long List",
                        "playable": false
                    }, 1024, 768, 100)
        compare(page.contextRowTitle(), data.title + " · 250")
        press(page, Qt.Key_Down)
        tryVerify(() => page.focusZone === "context" && page.contextRow !== null)
        tryVerify(() => content.nearestRow >= 0 && content.nearestRow < 30)
        page.contextRow.currentIndex = 59
        if (data.type === "MusicAlbum")
            page.contextRow.positionCurrentTrackRow()
        tryVerify(() => content.nearestRow >= 59)
        content.detailContextTotal = 0
        compare(page.contextRowTitle(), data.title, "no count is shown while it is not known")
    }

    function test_technicalStripScrollAndFocusThroughRowsNoBindingLoop() {
        similarModel.append({
                                "movieId": "01234567:detail-sim-1",
                                "itemType": "Movie",
                                "title": "SIM1",
                                "year": 2023,
                                "posterTag": "poster",
                                "playable": true
                            })
        similarModel.append({
                                "movieId": "01234567:detail-sim-2",
                                "itemType": "Movie",
                                "title": "SIM2",
                                "year": 2024,
                                "posterTag": "poster",
                                "playable": true
                            })
        trailersModel.append({
                                 "movieId": "01234567:detail-trailer-1",
                                 "itemType": "Video",
                                 "title": "Official Trailer",
                                 "year": 2025,
                                 "thumbTag": "thumb",
                                 "playable": true
                             })
        content.detailInfo = {
            "resolution": "4K UHD",
            "hdr": "HDR10"
        }
        content.itemInfoById = {
            "01234567:detail-sim-1": {
                "resolution": "1080p"
            },
            "01234567:detail-sim-2": {
                "resolution": "720p"
            }
        }
        const film = {
            "movieId": "01234567:detail-loop-film",
            "itemType": "Movie",
            "title": "Horizon Drift",
            "year": 2025,
            "overview":
            "A long multi-line overview describing an expedition across distant seas, strange weather, quiet harbors, and forgotten lighthouses along the northern coast.",
            "genres": ["Drama", "Sci-Fi"],
            "studios": ["Northlight Pictures"],
            "people": [
                {
                    "id": "01234567:dir-1",
                    "name": "Avery Chen",
                    "type": "Director",
                    "role": ""
                },
                {
                    "id": "01234567:wri-1",
                    "name": "Samira Patel",
                    "type": "Writer",
                    "role": ""
                }
            ],
            "posterTag": "poster",
            "backdropTag": "backdrop",
            "playable": true
        }
        // Compact height keeps rows below initial fold until scrolled in.
        openDetails(film, 412, 420, 100)
        const flick = detailsFlickable(page)
        const techBar = findChild(page, "detailTechnicalBar")
        verify(flick !== null && techBar !== null)
        tryVerify(() => techBar.visible && techBar.info && techBar.info.resolution === "4K UHD")
        compare(page.similarRow, null, "rows should start unmaterialised below the fold")

        // Scroll rows into view naturally (without forcing the loader), then step back
        // to the activation boundary so toggling the technical bar exercises the
        // flick height -> loader active -> focused item chain.
        tryVerify(() => {
            flick.contentY = Math.max(0, flick.contentHeight - flick.height)
            return page.trailersRow !== null && page.similarRow !== null
        })

        const loader = page.similarRow.parent ? page.similarRow.parent.parent : null
        verify(loader !== null)
        // Focus trailers (bar hidden, full viewport height), then scroll right to the
        // band where bar visibility changes flick.height * 1.5 across loader.y, and move
        // focus into similar (bar becomes visible -> shrinks flick.height).
        page.trailersRow.forceActiveFocus()
        tryVerify(() => page.focusZone === "trailers" && !techBar.visible)
        const boundaryY = Math.max(0, loader.y - page.height * 1.5 + 20)
        flick.contentY = Math.min(Math.max(0, flick.contentHeight - flick.height), boundaryY)
        tryVerify(() => page.similarRow !== null)

        page.similarRow.forceActiveFocus()
        tryVerify(() => page.focusZone === "similar" && techBar.visible && techBar.info.resolution === "1080p")

        press(page, Qt.Key_Right)
        tryVerify(() => page.similarRow.currentIndex === 1 && techBar.visible && techBar.info.resolution === "720p")

        press(page, Qt.Key_Up)
        tryVerify(() => page.focusZone === "trailers" && !techBar.visible)

        press(page, Qt.Key_Up)
        tryVerify(() => page.focusZone === "people" && !techBar.visible)

        press(page, Qt.Key_Up)
        tryVerify(() => page.focusZone === "metadata" && techBar.visible && techBar.info.resolution === "4K UHD")

        press(page, Qt.Key_Up)
        tryVerify(() => page.focusZone === "actions" && techBar.visible && techBar.info.resolution === "4K UHD")
    }

    function test_albumTracksVirtualized300TracksAndRowsBelowReachable() {
        for (let i = 0; i < 300; ++i) {
            seasonsModel.append({
                                    "movieId": "01234567:detail-track-" + i,
                                    "itemType": "Audio",
                                    "title": "Track " + (i + 1),
                                    "albumArtist": "Klara Lin",
                                    "episodeNumber": i + 1,
                                    "runtimeTicks": 1800000000,
                                    "year": 2025,
                                    "albumId": "01234567:detail-big-album",
                                    "albumPrimaryImageTag": "cover",
                                    "playable": true
                                })
        }
        similarModel.append({
                                "movieId": "01234567:detail-below-1",
                                "itemType": "MusicAlbum",
                                "title": "Next Album",
                                "year": 2025,
                                "posterTag": "cover",
                                "playable": false
                            })
        const album = {
            "movieId": "01234567:detail-big-album",
            "itemType": "MusicAlbum",
            "title": "Complete Anthology",
            "albumArtist": "Klara Lin",
            "year": 2025,
            "posterTag": "cover",
            "playable": false
        }
        openDetails(album, 1440, 900, 100)
        const flick = detailsFlickable(page)
        verify(flick !== null)

        press(page, Qt.Key_Down)
        tryVerify(() => page.focusZone === "context" && focusedTrackRow(page, 0) !== null)
        const initialDelegates = allItems(page, item => item.objectName === "albumTrackRow").length
        verify(initialDelegates > 0 && initialDelegates < 60, "300-track album must virtualise delegates (got "
               + initialDelegates + ")")

        // Scroll to the middle of the album: track 150 appears, delegate count stays bounded.
        flick.contentY = Math.round(flick.contentHeight * 0.5)
        tryVerify(() => focusedTrackRow(page, 150) !== null)
        const midDelegates = allItems(page, item => item.objectName === "albumTrackRow").length
        verify(midDelegates > 0 && midDelegates < 60, "middle viewport must keep delegates bounded (got "
               + midDelegates + ")")

        // Navigate to the final track, verify it is visible and Down reaches the row below.
        page.contextRow.currentIndex = 299
        page.focusNamedZone("context")
        tryVerify(() => {
            const last = focusedTrackRow(page, 299)
            if (!last)
                return false
            const rect = last.mapToItem(flick, 0, 0)
            return rect.y >= -1 && rect.y + last.height <= flick.height + 1
        }, 2000, "final track must be scrolled fully into view")
        const endDelegates = allItems(page, item => item.objectName === "albumTrackRow").length
        verify(endDelegates > 0 && endDelegates < 60, "end viewport must keep delegates bounded (got " + endDelegates
               + ")")

        press(page, Qt.Key_Down)
        tryVerify(() => {
            if (page.focusZone !== "similar" || !page.similarRow || !page.similarRow.activeFocus)
                return false
            const simRect = page.similarRow.mapToItem(flick, 0, 0)
            return simRect.y < flick.height && simRect.y + page.similarRow.height > 0
        }, 2000, "row below 300 tracks must stay reachable and scroll into view")
    }

    function test_albumFocusSurvivesRemovedTracksAndLaneChange() {
        for (let i = 0; i < 60; ++i) {
            seasonsModel.append({
                                    "movieId": "01234567:detail-track-" + i,
                                    "itemType": "Audio",
                                    "title": "Track " + (i + 1),
                                    "episodeNumber": i + 1,
                                    "runtimeTicks": 1800000000,
                                    "playable": true
                                })
        }
        const album = {
            "movieId": "01234567:detail-shrinking-album",
            "itemType": "MusicAlbum",
            "title": "Shrinking Album",
            "year": 2025,
            "playable": false
        }
        openDetails(album, 412, 915, 100)
        // The first load starts the selection at the first track.
        tryVerify(() => page.loadedDetailKey.length > 0)
        const flick = detailsFlickable(page)
        const focusedRowVisible = index => {
            const row = focusedTrackRow(page, index)
            if (!row || !row.highlighted)
                return false
            const y = row.mapToItem(flick, 0, 0).y
            return y >= -1 && y + row.height <= flick.height + 1
        }
        press(page, Qt.Key_Down)
        tryVerify(() => page.focusZone === "context" && focusedRowVisible(0))
        page.contextRow.currentIndex = 45
        page.focusNamedZone("context")
        tryVerify(() => focusedRowVisible(45))

        // Let the scroll from focusing the row run before the layout changes.
        wait(0)
        setViewport(1024, 768, 100)
        verify(waitForPolish(page.Window.window))
        tryVerify(() => focusedRowVisible(45), 2000, "focused track must stay in view after a lane change")

        seasonsModel.remove(12, 48)
        compare(page.contextRow.currentIndex, 11)
        tryVerify(() => focusedRowVisible(11), 2000, "focus must move to the last remaining track")
        press(page, Qt.Key_Up)
        tryVerify(() => focusedRowVisible(10))
    }

    function test_multiDiscAlbumShowsDiscNumbersAndSingleDiscOmitsThem() {
        // Single-disc album with seasonNumber === 1 must not prefix "1-".
        for (let i = 1; i <= 2; ++i) {
            seasonsModel.append({
                                    "movieId": "01234567:detail-single-" + i,
                                    "itemType": "Audio",
                                    "title": "Single Track " + i,
                                    "albumArtist": "Klara Lin",
                                    "seasonNumber": 1,
                                    "episodeNumber": i,
                                    "runtimeTicks": 1800000000,
                                    "playable": true
                                })
        }
        const album = {
            "movieId": "01234567:detail-disc-album",
            "itemType": "MusicAlbum",
            "title": "Double Concerto",
            "albumArtist": "Klara Lin",
            "year": 2025,
            "posterTag": "cover",
            "playable": false
        }
        openDetails(album, 1440, 900, 100)
        press(page, Qt.Key_Down)
        let rows = []
        tryVerify(() => {
            rows = allItems(page, item => item.objectName === "albumTrackRow" && item.visible)
            return rows.length === 2
        })
        compare(rows[0].leadingText, "1")
        compare(rows[1].leadingText, "2")
        page.destroy()

        // Two-disc album: tracks carry disc numbers in seasonNumber (1 and 2).
        seasonsModel.clear()
        const multiTracks = [
                  {
                      "id": "d1t1",
                      "disc": 1,
                      "track": 1,
                      "title": "Opening"
                  },
                  {
                      "id": "d1t2",
                      "disc": 1,
                      "track": 2,
                      "title": "Interlude"
                  },
                  {
                      "id": "d2t1",
                      "disc": 2,
                      "track": 1,
                      "title": "Second Movement"
                  },
                  {
                      "id": "d2t2",
                      "disc": 2,
                      "track": 2,
                      "title": "Finale"
                  }
              ]
        for (const t of multiTracks) {
            seasonsModel.append({
                                    "movieId": "01234567:detail-" + t.id,
                                    "itemType": "Audio",
                                    "title": t.title,
                                    "albumArtist": "Klara Lin",
                                    "seasonNumber": t.disc,
                                    "episodeNumber": t.track,
                                    "runtimeTicks": 1800000000,
                                    "playable": true
                                })
        }
        openDetails(album, 1440, 900, 100)
        press(page, Qt.Key_Down)
        tryVerify(() => {
            rows = allItems(page, item => item.objectName === "albumTrackRow" && item.visible)
            return rows.length === 4
        })
        rows.sort((a, b) => a.y - b.y)
        compare(rows[0].leadingText, "1-1")
        compare(rows[1].leadingText, "1-2")
        compare(rows[2].leadingText, "2-1")
        compare(rows[3].leadingText, "2-2")
    }

    function test_libraryListRowShowsTrackYear() {
        const audioItem = {
            "movieId": "01234567:detail-audio-row",
            "itemType": "Audio",
            "title": "Prelude for Rain",
            "year": 2025
        }
        const row = createTemporaryObject(mediaListRowComponent, testCase, {
                                              "item": audioItem,
                                              "kind": "square"
                                          })
        verify(row !== null)
        compare(row.subtitleText(), "2025")
        compare(accessibilityProbe.inspect(row).childCount, 0)
        row.current = true
        row.downloadMark = "done"
        compare(accessibilityProbe.inspect(row).name, "Prelude for Rain · 2025 · Playing · Downloaded")
        row.item = {
            title: "First Light",
            itemType: "Episode",
            seriesName: "Harbour",
            episodeCode: "S01E01",
            played: true
        }
        row.current = false
        row.downloadMark = ""
        compare(accessibilityProbe.inspect(row).name, "First Light · Harbour · S01E01 · Watched")
        row.item = audioItem
        const texts = visibleTexts(row).map(t => t.text)
        verify(texts.indexOf("2025") >= 0, "library list view track row must show its year")

        row.suppressDefaultSubtitle = true
        compare(row.subtitleText(), "")
    }

    function test_seasonDetailsShowsWrappedHeadingAndPickerLink() {
        seasonOptionsModel.append({
                                      "movieId": "01234567:detail-s1",
                                      "itemType": "Season",
                                      "title": "Season 1: The Northern Coastal Spur Beyond the Strait"
                                  })
        seasonOptionsModel.append({
                                      "movieId": "01234567:detail-s2",
                                      "itemType": "Season",
                                      "title": "Season 2"
                                  })
        const season = {
            "movieId": "01234567:detail-s1",
            "itemType": "Season",
            "title": "Season 1: The Northern Coastal Spur Beyond the Strait",
            "seriesId": "01234567:detail-series",
            "seriesName": "Harbor Line: An Unusually Long Multi-Part Documentary Series",
            "seasonNumber": 1,
            "year": 2023,
            "overview": "Season 1 overview.",
            "posterTag": "poster",
            "playable": true
        }
        openDetails(season, 400, 920, 100)

        for (const vp of [[400, 920], [850, 760], [1920, 1080]]) {
            setViewport(vp[0], vp[1], 100)
            verify(waitForPolish(page.Window.window))
            const seriesLink = findChild(page, "detailSeriesLink")
            const seasonLink = findChild(page, "detailSeasonLink")
            verify(seriesLink !== null && seriesLink.visible, "series link visible at " + vp[0] + "x" + vp[1])
            verify(seasonLink !== null && seasonLink.visible, "season heading link visible at " + vp[0] + "x" + vp[1])
            verify(seasonLink.width > 40 && seasonLink.width <= page.copyWidth + 40,
                   "season link width must stay bounded at " + vp[0] + "x" + vp[1] + " (got " + seasonLink.width + ")")
            compare(seasonLink.dropdown, true)

            const heroTexts = visibleTexts(findChild(page, "detailHeroCopy"))
            const heading = heroTexts.find(t => t.text === season.title)
            verify(heading !== undefined && heading.width > 40, "season heading text must render at " + vp[0] + "x"
                   + vp[1])
            verify(heading.font.pixelSize >= page.detailTitlePx - 1, "season heading uses title font size")
            compare(heading.maximumLineCount, 2, "season heading wraps up to two lines")
            if (vp[0] === 400)
                compare(heading.lineCount, 2, "long season title wraps to two lines on narrow screen")

            const seriesBottom = seriesLink.mapToItem(page, 0, seriesLink.height).y
            const seasonTop = seasonLink.mapToItem(page, 0, 0).y
            const seasonBottom = seasonLink.mapToItem(page, 0, seasonLink.height).y
            const metaText = heroTexts.find(t => t.text.indexOf("2023") >= 0)
            verify(metaText !== undefined, "metadata line visible")
            const metaTop = metaText.mapToItem(page, 0, 0).y
            verify(seasonTop >= seriesBottom - 4, "season heading sits below series breadcrumb at " + vp[0] + "x"
                   + vp[1] + " (seriesBottom=" + seriesBottom + ", seasonTop=" + seasonTop + ")")
            verify(metaTop >= seasonBottom - 2 && metaTop - seasonBottom <= 32, "no empty gap above metadata line (gap="
                   + (metaTop - seasonBottom) + ")")
        }

        // Activating the multi-season heading opens the season picker.
        const seasonLink = findChild(page, "detailSeasonLink")
        page.focusDefaultAction()
        press(page, Qt.Key_Up)
        verify(seasonLink.activeFocus, "Up from actions reaches season heading link")
        page.activate()
        tryCompare(page, "seasonPickerOpen", true)
        page.closeSeasonPicker()
        tryCompare(page, "seasonPickerOpen", false)

        // Single-season series shows the heading text without a picker link.
        seasonOptionsModel.clear()
        seasonOptionsModel.append({
                                      "movieId": "01234567:detail-s1",
                                      "itemType": "Season",
                                      "title": "Season 1: The Northern Coastal Spur Beyond the Strait"
                                  })
        tryCompare(seasonLink, "visible", false)
        const titleItem = findChild(page, "detailTitle")
        verify(titleItem !== null && titleItem.visible, "single-season page shows plain heading")
        compare(titleItem.maximumLineCount, 2)
    }

    function test_albumTrackRowsInReaderOrder_data() {
        return [
                    {
                        tag: "already active",
                        active: true
                    },
                    {
                        tag: "start on the page",
                        active: false
                    }
                ]
    }

    function test_albumTrackRowsInReaderOrder(data) {
        accessibilityProbe.setReaderActive(data.active)
        for (let i = 1; i <= 40; ++i)
            seasonsModel.append({
                                    "movieId": "01234567:detail-track-" + i,
                                    "itemType": "Audio",
                                    "title": "Track " + (i < 10 ? "0" + i : String(i)),
                                    "albumArtist": "Klara Lin",
                                    "episodeNumber": i,
                                    "runtimeTicks": 1200000000,
                                    "albumId": "01234567:detail-album",
                                    "playable": true
                                })
        const album = {
            "movieId": "01234567:detail-album",
            "itemType": "MusicAlbum",
            "title": "Nocturnes in Glass",
            "albumArtist": "Klara Lin",
            "year": 2025,
            "posterTag": "cover",
            "playable": false
        }
        openDetails(album, 412, 915, 100)
        tryVerify(() => page.contextRow && page.contextRow.rowStride !== undefined)
        const flick = detailsFlickable(page)
        const row = findChild(page, "albumTrackRow")
        verify(row)
        const siblings = row.parent.children.slice()
        if (!data.active) {
            compare(row.Accessible.name, "")
            flick.contentY = Math.round((flick.contentHeight - flick.height) / 3)
            wait(100)
            compare(row.Accessible.name, "")
            accessibilityProbe.setReaderActive(true)
        }
        for (const fraction of [0.33, 0, 0.5, 1, 0.25]) {
            flick.contentY = Math.round(fraction * Math.max(0, flick.contentHeight - flick.height))
            wait(100)
            const expected = allItems(page, item => item.objectName === "albumTrackRow").filter(row => {
                const y = row.mapToItem(flick, 0, 0).y
                return row.visible && y < flick.height && y + row.height > 0
            }).sort((a, b) => a.y - b.y).map(row => row.item.title)
            verify(expected.length > 0)
            const names = accessibilityProbe.names(page.Window.window).filter(name => /Track [0-9]+/.test(name))
            compare(names.map(name => name.match(/Track [0-9]+/)[0]), expected)
            verify(names.every(name => name.includes("Klara Lin") && name.includes("2:00")))
            compare(row.parent.children.slice(), siblings, "reader order never changes the visual stack")
        }
        accessibilityProbe.setReaderActive(false)
        tryCompare(row.Accessible, "name", "")
        accessibilityProbe.setReaderActive(true)
    }
}
