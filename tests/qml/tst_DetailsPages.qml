import QtQuick
import QtTest
import Spool
import "../../qml/pages" as Pages
import "../../qml/primitives" as Primitives
import "../../qml/primitives/ItemTypes.js" as ItemTypes
import "../../qml/shell/RoutePolicy.js" as RoutePolicy
import "../../qml/theme" as ThemeModule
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

    QtObject {
        id: sources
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
        function playModel(model, shuffled) {
            testCase.plays.push(["playModel", model ? model.count : 0, Boolean(shuffled)])
        }
        function playFromModel(model, index, fromStart) {
            testCase.plays.push(["playFromModel", index, Boolean(fromStart)])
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
        function cancelEpisodicPlaybackSelection() {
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
        property int detailContextInitialIndex: 0
        property var personItemRows: []
        property bool personItemsBusy: false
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
        function loadDetailRows() {
        }
        function cancelDetailRequests() {
        }
        function loadPersonItems() {
        }
        function cancelPersonRequests() {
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
        signal favoriteChanged(string itemId, bool favorite)
        signal playedChanged(string itemId, bool played)
        function setFavorite() {
        }
        function setPlayed() {
        }
    }

    QtObject {
        id: router
        signal routeChanged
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
        function openItemMenu() {
            return true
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

    function initTestCase() {
        SurfaceFixture.install("Sources", sources)
        SurfaceFixture.install("App", app)
        SurfaceFixture.install("Content", content)
        SurfaceFixture.install("Browse", browse)
        SurfaceFixture.install("Settings", settings)
        SurfaceFixture.install("ItemState", itemState)
        SurfaceFixture.install("Router", router)
        SurfaceFixture.install("NativeWindow", nativeWindow)
    }

    function init() {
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
        seriesOpens = []
        personOpens = []
        detailOpens = []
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

    function test_artworkVisibleOnEveryLaneAndUnchangedAt1080p() {
        const film = {
            "movieId": "01234567:detail-movie",
            "itemType": "Movie",
            "title": "Horizon Drift",
            "year": 2025,
            "posterTag": "poster",
            "backdropTag": "backdrop",
            "playable": true
        }

        // Compact lane (412x915): header visible with non-zero 16:9 size, and loading art does not shift title.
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
        verify(compactArt !== null && compactArt.visible)
        verify(compactArt.width === 412 && compactArt.height === Math.round(412 * 9 / 16))
        verify(titleItem !== null)
        const titleYBefore = titleItem.mapToItem(page, 0, 0).y
        content.detailItem = Object.assign({}, bareFilm, {
                                               "backdropTag": "backdrop",
                                               "posterTag": "poster"
                                           })
        tryVerify(() => page.compactHeaderArt.length > 0)
        compare(titleItem.mapToItem(page, 0, 0).y, titleYBefore)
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

        // Wide 1920x1080 @ 100%: geometry unchanged from baseline.
        openDetails(film, 1920, 1080, 100)
        const widePanel = findChild(page, "detailStillPanel")
        const wideCard = findChild(page, "detailStillCard")
        const wideCopy = findChild(page, "detailHeroCopy")
        verify(widePanel !== null && widePanel.visible)
        verify(wideCard !== null && wideCard.visible)
        verify(wideCopy !== null)
        compare(wideCopy.width, 940)
        compare(widePanel.x, 1026)
        compare(widePanel.width, 730)
        compare(wideCard.height, 411)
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
        const progressLabelsWide = visibleTexts(page).filter(t => t.text.indexOf("1m of 2m") >= 0)
        compare(progressLabelsWide.length, 1, "progress must appear only once when artwork is shown")

        // Technical strip shows page's film on actions, hides/updates when focus moves to More Like This.
        const techBar = findChild(page, "detailTechnicalBar")
        verify(techBar !== null && techBar.visible)
        compare(techBar.info.resolution, "4K UHD")

        page.focusNamedZone("similar")
        tryVerify(() => page.focusZone === "similar")
        verify(!techBar.visible || techBar.info.resolution !== "4K UHD",
               "technical strip must not show page film metadata while More Like This has focus")

        // Compact lane (no side art progress bar): progress appears once, under Resume.
        setViewport(412, 915, 100)
        page.focusDefaultAction()
        const progressLabelsCompact = visibleTexts(page).filter(t => t.text.indexOf("1m of 2m") >= 0)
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
}
