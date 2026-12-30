import QtQuick
import QtTest
import Spool
import "../../qml/pages" as Pages
import "../../qml/shell" as Shell
import "ViewIncubation.js" as Incubation

TestCase {
    id: testCase
    name: "ArtworkIntegration"
    width: 1000
    height: 600
    visible: true
    when: windowShown
    property var currentModel: null

    MediaRow {
        id: row
        width: testCase.width
        model: testCase.currentModel
        cardKind: "landscape"
        cardWidth: Math.round(testCase.width / 4)
    }
    function imageCard(item) {
        if (item.appliedSource !== undefined)
            return item
        for (const child of item.children || []) {
            const found = imageCard(child)
            if (found)
                return found
        }
        return null
    }
    function verifyPicture() {
        let picture = null
        tryVerify(() => {
            picture = imageCard(row)
            return picture && picture.artworkReady && !picture.showingFallback
        })
        waitForRendering(picture)
        const center = picture.mapToItem(testCase, picture.width / 2, picture.height / 2)
        const pixels = grabImage(testCase)
        const x = Math.floor(center.x)
        const y = Math.floor(center.y)
        verify(pixels.green(x, y) > 140, "The requested image must render, not a transparent success or placeholder")
        verify(pixels.red(x, y) < 60)
    }
    function init() {
        currentModel = null
        testCase.width = 1000
        row.cardKind = "landscape"
        tryCompare(row, "count", 0)
        tryVerify(() => imageCard(row) === null)
    }
    Component {
        id: playbackPoster
        Image {
            cache: false
            width: 32
            height: 18
        }
    }
    Component {
        id: liveCard
        ImageCard {
            width: 100
            height: 60
        }
    }
    function test_recovery() {
        ArtworkFixture.setOffline(true)
        const card = name => createTemporaryObject(liveCard, testCase, {
                                                       imageUrl: Art.url({
                                                                             id: "01234567:protected-" + name,
                                                                             imageTag: "poster"
                                                                         }, "poster")
                                                   })
        const visibleCard = card("visible")
        const scrolled = card("scrolled")
        scrolled.x = testCase.width + 10
        tryVerify(() => visibleCard.showingFallback && scrolled.showingFallback)
        ArtworkFixture.setOffline(false)
        tryVerify(() => visibleCard.artworkReady && !visibleCard.showingFallback)
        verify(scrolled.showingFallback)
        verify(!ArtworkFixture.requestedItems.includes("protected-scrolled"))
    }
    function test_postersOnBack() {
        const poster = createTemporaryObject(playbackPoster, testCase)
        const show = index => {
            poster.source = ArtworkFixture.playbackPoster(index)
            tryCompare(poster, "status", Image.Ready)
        }
        for (let i = 0; i < 9; ++i)
            show(i)
        poster.source = ""
        const requests = ArtworkFixture.requestedItems.length
        Art.setVideoExpanded(true)
        Art.setVideoExpanded(false)
        show(0)
        waitForRendering(poster)
        verify(grabImage(poster).green(16, 9) > 140)
        compare(ArtworkFixture.requestedItems.length, requests)
    }
    function test_firstDataAndResize() {
        currentModel = ArtworkModel
        verifyPicture()
        testCase.width = 700
        verifyPicture()
        testCase.width = 1100
        verifyPicture()
    }
    function test_scriptItemsAndRecreatedRows() {
        const item = JSON.parse(JSON.stringify(ArtworkModel.get(0)))
        currentModel = [item]
        verifyPicture()
        testCase.width = 650
        currentModel = null
        tryCompare(row, "count", 0)
        tryVerify(() => imageCard(row) === null)
        currentModel = [Object.assign({}, item)]
        verifyPicture()
        row.cardKind = "poster"
        verifyPicture()
        testCase.width = 1050
        verifyPicture()
    }
    function test_scriptItemsPreserveArtworkOwner() {
        const data = JSON.parse(JSON.stringify(ArtworkModel.get(0)))
        for (const kind of ["landscape", "backdrop", "seriesPoster"]) {
            const url = Art.url(data, kind)
            verify(url.indexOf("green.png") >= 0, kind + " must retain its image tag and owner")
            compare(url, Art.url(ArtworkModel.get(0), kind))
        }
        const person = ArtworkModel.get(0).people[0]
        const personMap = {
            "id": String(person.id),
            "name": String(person.name),
            "type": String(person.type),
            "role": String(person.role),
            "imageTag": String(person.imageTag)
        }
        const personUrl = Art.url(person, "poster")
        verify(personUrl.indexOf("green.png") >= 0, "person item must resolve portrait URL")
        compare(Art.url(personMap, "poster"), personUrl)
        const mapWithExtraKey = Object.assign({}, personMap, {
                                                  "collectionType": "movies"
                                              })
        compare(Art.url(mapWithExtraKey, "poster"), personUrl)
    }
    QtObject {
        id: remotePlayback
        property var targets: []
        property string selectedTargetId: "01234567:target"
        property var selectedTarget: ({})
        property var state: ({
                                 "state": "playing",
                                 "title": "Film",
                                 "artwork": Art.url({
                                                        "id": "01234567:protected-remote",
                                                        "imageTag": "poster"
                                                    }, "poster")
                             })
        property string positionTicks: ""
        property string runtimeTicks: ""
        property var queue: []
        property bool queueHasMore: false
        property bool queueBusy: false
        property bool busy: false
        property bool commandBusy: false
        property string problem: ""
        signal selectionChanged
        function setChooserVisible() {
        }
        function setQueueVisible() {
        }
    }
    Component {
        id: remoteBarComponent
        Shell.MiniPlayerBar {
            width: testCase.width
            player: ({
                         visible: false
                     })
            remote: remotePlayback
        }
    }
    Component {
        id: remotePageComponent
        Pages.RemoteControlPage {
            width: testCase.width
            height: testCase.height
            remote: remotePlayback
            app: remotePlayback
            localPlayer: remotePlayback
        }
    }
    // What a protected source's remote plays has no address Qt can load.
    function test_remoteArtworkLoads() {
        verify(remotePlayback.state.artwork.indexOf("spool-artwork:") === 0)
        for (const component of [remoteBarComponent, remotePageComponent]) {
            const item = createTemporaryObject(component, testCase)
            verify(item)
            if (component === remoteBarComponent) {
                const card = findChild(item, "miniPlayerArtwork")
                verify(card && card.visible)
                tryVerify(() => card.appliedSource.length > 0 && card.artworkReady && !card.showingFallback)
            } else {
                const picture = findChild(item, "remoteArtwork")
                verify(picture)
                tryCompare(picture, "status", Image.Ready)
            }
        }
    }
    QtObject {
        id: nativeWindow
        property real systemMemoryBytes: 0
    }
    QtObject {
        id: settings
        property var values: ({})
        property int uiScalePercent: 100
    }
    // Removing cards while one is still incubating must not leave the row a
    // stale pending card, which it cancels on a model that no longer has it
    // when the row is next rebound.
    function test_rowRemovalWhileCardsIncubate() {
        failOnWarning(/DelegateModel/)
        currentModel = ArtworkFixture.fillRowModel(40, 2)
        const list = row.children.find(child => child.orientation === ListView.Horizontal)
        tryCompare(list, "count", 40)
        Incubation.startBufferIncubation(testCase, list)
        ArtworkFixture.removeUnresumableRows()
        list.forceLayout()
        compare(list.count, 2)
        currentModel = null
        compare(list.count, 0)
    }
    function libraryPage() {
        ArtworkFixture.prepareLibrary(nativeWindow, settings)
        const component = Qt.createComponent("qrc:/qt/qml/Spool/qml/pages/LibraryGridPage.qml")
        compare(component.status, Component.Ready, component.errorString())
        const page = createTemporaryObject(component, testCase, {
                                               width: 1000,
                                               height: 600
                                           })
        verify(page)
        const grid = findChild(page, "libraryResultsGrid")
        verify(grid)
        tryVerify(() => grid.cacheBuffer > 0)
        return page
    }
    function test_zLibraryScrollLoadsViewportOnly() {
        const page = libraryPage()
        const grid = findChild(page, "libraryResultsGrid")
        tryVerify(() => ArtworkFixture.requestedItems.length > 0)
        wait(150)
        const topTail = Math.ceil(grid.height / grid.cellHeight) * page.columns
        for (const id of ArtworkFixture.requestedItems)
            verify(Number(id.split("library-")[1]) < topTail, "Buffered posters must not delay visible images: " + id)

        grid.positionViewAtIndex(240, GridView.Beginning)
        grid.forceLayout()
        tryVerify(() => ArtworkFixture.requestedItems.indexOf("01234567:library-240") >= 0)
        const tail = 240 + Math.ceil(grid.height / grid.cellHeight) * page.columns
        for (const id of ArtworkFixture.requestedItems) {
            const index = Number(id.split("library-")[1])
            verify(index < topTail || (index >= 240 && index < tail),
                   "Scrolling must load the new viewport, not intervening rows: " + id)
        }
        const picture = imageCard(grid.itemAtIndex(240))
        tryVerify(() => picture && picture.artworkReady && !picture.showingFallback)
        waitForRendering(picture)
        const pixels = grabImage(picture)
        verify(pixels.green(Math.floor(picture.width / 2), Math.floor(picture.height / 2)) > 140)
    }
    function test_zLibraryShrinkWhileRowsIncubate() {
        failOnWarning(/DelegateModel/)
        const grid = findChild(libraryPage(), "libraryResultsGrid")
        Incubation.startBufferIncubation(testCase, grid)
        ArtworkFixture.replaceLibrary(3)
        grid.forceLayout()
        compare(grid.count, 3)
    }
}
