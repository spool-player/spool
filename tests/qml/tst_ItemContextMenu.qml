import QtQuick
import QtTest
import "../../qml/shell" as Shell
import "../../qml/primitives/ItemTypes.js" as ItemTypes
import "../../qml/shell/RoutePolicy.js" as RoutePolicy
import "../../qml/theme" as ThemeModule
import "ScreenshotUtils.js" as ScreenshotUtils
import "SurfaceTestUtils.js" as Utils

TestCase {
    id: testCase
    name: "ItemContextMenu"
    width: 1280
    height: 900
    visible: true
    when: windowShown
    property var menu
    property var calls: []
    Rectangle {
        id: host
        // Where a sheet goes, as in the shell.
        readonly property bool routesKeys: true
        width: 1280
        height: 900
        color: ThemeModule.Theme.bg
    }
    Item {
        id: returnFocus
    }
    QtObject {
        id: app
        function channelForProgramme(item) {
            return {
                movieId: item.channelId,
                itemType: "TvChannel",
                playable: true
            }
        }
        function playFromModel(model, index, fromStart) {
            testCase.calls.push(["playFromModel", model.name, index, fromStart])
        }
        function playItemId(itemId, fromStart) {
            testCase.calls.push(["playItemId", itemId, fromStart])
        }
        function playEpisodicContainer(seriesId, seasonId) {
            testCase.calls.push(["playEpisodicContainer", seriesId, seasonId])
        }
        function playNextFromItem(item) {
            testCase.calls.push(["playNextFromItem", item.movieId])
        }
        function queueEpisodicContainer(seriesId, seasonId, next) {
            testCase.calls.push(["queueEpisodicContainer", seriesId, seasonId, next])
        }
    }
    QtObject {
        id: collectionEditing
        function removeItem(containerId, itemId, entryId) {
            testCase.calls.push(["removeItem", containerId, itemId, entryId])
        }
    }
    // The list a menu was opened from.
    QtObject {
        id: list
        readonly property string name: "list"
        property var rows: []
        readonly property int count: rows.length
        function get(index) {
            return rows[index]
        }
    }
    QtObject {
        id: sources
        function userItemStateAvailable(id) {
            return id === "channel"
        }
        property bool canDownload: false
        property bool browserDownload: false
        property bool canEdit: false
        property int requestId: 0
        property int cancellations: 0
        signal itemActionsReady(int requestId, var actions, string problem)
        signal capabilitySupportChanged(string accountId)
        signal ran(string action, string item, string type, string container, string entry)
        function requestItemActions(item, type, container, entry) {
            return ++requestId
        }
        function cancelItemActions() {
            ++cancellations
        }
        signal downloadSupportReady(string id)
        function downloadOptions(item, kind) {
            return canDownload && kind !== "Audio" ? [
                                                         {
                                                             id: "original"
                                                         }
                                                     ] : []
        }
        function canDownloadInBrowser(item) {
            return browserDownload
        }
        function collectionEditingAvailable(container) {
            return canEdit
        }
        function runItemAction(action, item, type, container, entry) {
            ran(action, item, type, container, entry)
        }
    }
    QtObject {
        id: downloads
        property bool supported: false
        property bool enabled: false
        property bool existing: false
        function statusFor(item) {
            return existing ? {
                                  id: item
                              } : ({})
        }
    }
    QtObject {
        id: state
        // Kept current by the app for as long as the menu holds it.
        property var menuItem: ({})
        function setMenuItem(item) {
            menuItem = item
        }
        function clearProgress(id, covered) {
            testCase.calls.push(["clear", id, covered || []])
        }
        signal favoriteSet(string item, bool value)
        signal playedSet(string item, bool value)
        function setFavorite(item, value) {
            favoriteSet(item, value)
        }
        function setPlayed(item, value) {
            playedSet(item, value)
        }
    }
    QtObject {
        id: browse
        property string viewKind: ""
        property string title: "Fixture collection"
    }
    QtObject {
        id: libraries
        signal hiddenLibrariesChanged
        signal modelReset
    }
    Component {
        id: menuComponent
        Shell.ItemContextMenu {
            anchors.fill: parent
            onClosed: returnFocus.forceActiveFocus()
        }
    }
    SignalSpy {
        id: closedSpy
        signalName: "closed"
    }
    SignalSpy {
        id: providerSpy
        target: sources
        signalName: "ran"
    }
    SignalSpy {
        id: favoriteSpy
        target: state
        signalName: "favoriteSet"
    }
    SignalSpy {
        id: playedSpy
        target: state
        signalName: "playedSet"
    }

    function initTestCase() {
        SurfaceFixture.install("Sources", sources)
        SurfaceFixture.install("Downloads", downloads)
        SurfaceFixture.install("ItemState", state)
        SurfaceFixture.install("Browse", browse)
        SurfaceFixture.install("Libraries", libraries)
        SurfaceFixture.install("App", app)
        SurfaceFixture.install("LiveTv", app)
        SurfaceFixture.install("CollectionEditing", collectionEditing)
    }
    function init() {
        ThemeModule.Metrics.keyboardFocusActive = true
        ThemeModule.Theme.reducedMotion = true
        sources.canDownload = false
        sources.browserDownload = false
        sources.canEdit = false
        sources.cancellations = 0
        downloads.supported = false
        downloads.enabled = false
        downloads.existing = false
        browse.viewKind = ""
        calls = []
        list.rows = []
        closedSpy.clear()
        providerSpy.clear()
        favoriteSpy.clear()
        playedSpy.clear()
        menu = createTemporaryObject(menuComponent, host)
        verify(menu)
        closedSpy.target = menu
    }
    function cleanup() {
        host.width = 1280
        host.height = 900
        ScreenshotUtils.resetMetrics(ThemeModule.Metrics, returnFocus)
    }
    function open(item, context) {
        verify(menu.openForItem(item || {
                                    movieId: "fixture-film",
                                    itemType: "Movie",
                                    title: "Fixture film"
                                }, returnFocus, context || {}))
        const list = findChild(menu, "contextMenuList") || findChild(testCase, "contextMenuList")
        // A finger moves no focus.
        tryVerify(() => list.activeFocus === ThemeModule.Metrics.keyboardFocusActive && list.count > 0)
        return list
    }
    function option(action) {
        return menu.menuOptions.find(entry => entry.action === action)
    }
    function settle(actions) {
        sources.itemActionsReady(menu.actionsRequest, actions || [], "")
    }
    function choose(action) {
        verify(option(action), action + " is offered")
        menu.activateMenuIndex(menu.menuOptions.indexOf(option(action)))
        verify(!menu.opened, action + " closes the menu")
    }
    function film(values) {
        return SurfaceFixture.mediaItem(Object.assign({
                                                          movieId: "fixture-film",
                                                          itemType: "Movie",
                                                          title: "Fixture film",
                                                          runtimeTicks: 72000000000
                                                      }, values || {}))
    }

    function test_progressOnOtherTitles() {
        for (const type of ["Video", "MusicVideo", "Recording", "AudioBook", "Trailer"]) {
            open(film({
                          itemType: type,
                          resumeTicks: 36000000000
                      }))
            verify(option("clear"), type)
            menu.closeMenu()
        }
        for (const type of ["Series", "Season", "BoxSet", "Playlist", "Folder", "MusicAlbum", "MusicArtist",
                            "PhotoAlbum"]) {
            open(film({
                          itemType: type,
                          resumeTicks: 36000000000
                      }))
            verify(!option("clear"), type)
            menu.closeMenu()
        }
    }

    function test_progressActions() {
        for (const source of ["resumeItems", "movies", "details"]) {
            for (const itemType of ["Movie", "Episode"]) {
                for (const played of [false, true]) {
                    calls = []
                    open(film({
                                  itemType,
                                  played,
                                  resumeTicks: 36000000000,
                                  seasonId: "season",
                                  seriesId: itemType === "Episode" ? "show" : ""
                              }), {
                             source
                         })
                    settle()
                    const actions = menu.menuOptions.filter(o => ["played", "unwatched", "clear"].includes(o.action))
                    compare(actions.map(o => o.label), [played ? "Mark unwatched" : "Mark watched", "Clear progress"])
                    compare(!!option("series"), itemType === "Episode")
                    if (itemType === "Episode")
                        compare(Math.abs(menu.menuOptions.indexOf(option("season")) - menu.menuOptions.indexOf(option(
                                                                                                                   "series"))),
                                1)
                    choose("clear")
                    compare(calls, [["clear", "fixture-film", []]])
                }
            }
        }
        open(film(), {
                 source: "resumeItems"
             })
        verify(!option("clear"))
        choose("played")
        compare(playedSpy.signalArguments[0][1], true)
    }

    function test_playComesFirst() {
        open(film(), {
                 source: "resumeItems"
             })
        settle()
        compare(menu.menuOptions[0].action, "play")
        compare(menu.menuOptions[0].label, "Play")
        verify(!option("playFromStart"), "a title with no progress has one way to play")
        choose("play")
        compare(calls, [["playItemId", "fixture-film", false]])

        calls = []
        open(film({
                      resumeTicks: 36000000000
                  }))
        settle()
        compare(menu.menuOptions.slice(0, 2).map(entry => entry.label), ["Resume", "Play from beginning"])
        choose("play")
        compare(calls, [["playItemId", "fixture-film", false]])
        open(film({
                      resumeTicks: 36000000000
                  }))
        choose("playFromStart")
        compare(calls[1], ["playItemId", "fixture-film", true])
    }

    function test_optionsFollowTheItem() {
        const highlighted = list => menu.menuOptions[list.currentIndex].action
        let rows = open(film())
        settle()
        tryVerify(() => rows.itemAtIndex(1))
        const row = rows.itemAtIndex(1)
        rows.currentIndex = menu.menuOptions.indexOf(option("favorite"))
        state.menuItem = film({
                                  played: true
                              })
        tryVerify(() => option("played").label === "Mark unwatched")
        compare(rows.itemAtIndex(1), row, "a new row under a resting pointer would take the highlight")
        compare(highlighted(rows), "favorite")
        menu.closeMenu()

        // Watched and made a favourite on another device meanwhile.
        rows = open(film({
                             resumeTicks: 36000000000
                         }))
        settle()
        rows.currentIndex = menu.menuOptions.indexOf(option("favorite"))
        state.menuItem = film({
                                  played: true,
                                  favorite: true
                              })
        tryVerify(() => !option("playFromStart"), 5000, "there is no position left to start over from")
        compare(option("played").label, "Mark unwatched")
        compare(option("favorite").label, "Remove favourite")
        compare(highlighted(rows), "favorite", "the highlight stays on its action")
        rows.activate()
        compare(favoriteSpy.signalArguments[0][1], false, "which does what it says")
        open(film({
                      played: true
                  }))
        choose("played")
        compare(playedSpy.signalArguments[0][1], false)

        open(film())
        state.menuItem = {}
        verify(!menu.opened, "nothing stays on offer for an account that was put away")
        compare(closedSpy.count, 4)
    }

    function test_detailsFollowsTheResumeItem() {
        const a = film({
                           movieId: "a"
                       })
        const b = film({
                           movieId: "b"
                       })
        list.rows = [a, b]
        let opened = ""
        menu.shell = {
            openDetailsAt: (model, index) => {
                opened = model.get(index).movieId
            },
            openDetailsRoute: request => {
                opened = request.itemId
            }
        }
        open(a, {
                 source: "resumeItems",
                 model: list,
                 index: 0
             })
        list.rows = [b, a]
        choose("details")
        compare(opened, "a")
        opened = ""
        open(a, {
                 source: "resumeItems",
                 model: list,
                 index: 1
             })
        list.rows = [b]
        choose("details")
        compare(opened, "a")
    }

    function test_playKeepsTheListItWasOpenedFrom() {
        const twice = film({
                               playlistItemId: "second"
                           })
        list.rows = [film({
                              movieId: "other"
                          }), film({
                                       playlistItemId: "first"
                                   }), twice]
        const place = {
            model: list,
            index: 2
        }
        open(twice, place)
        choose("play")
        compare(calls, [["playFromModel", "list", 2, false]], "the chosen copy plays, not the first of the same title")

        // The list can refresh under an open menu.
        calls = []
        open(twice, place)
        list.rows = [twice]
        choose("play")
        compare(calls, [["playFromModel", "list", 0, false]])

        calls = []
        open(twice, place)
        list.rows = [film({
                              movieId: "other"
                          }), film({
                                       movieId: "another"
                                   }), film({
                                                playlistItemId: "first"
                                            })]
        choose("play")
        compare(calls, [["playItemId", "fixture-film", false]], "its twin in the same row is not played instead")

        calls = []
        open(twice, place)
        list.rows = []
        choose("play")
        compare(calls, [["playItemId", "fixture-film", false]])
    }

    function test_seriesAndSeasonsPlayTheirNextEpisode() {
        open(film({
                      movieId: "show",
                      itemType: "Series"
                  }))
        compare(menu.menuOptions[0].label, "Play")
        choose("play")
        open(film({
                      movieId: "season",
                      seriesId: "show",
                      itemType: "Season"
                  }))
        compare(menu.menuOptions[0].label, "Play")
        choose("play")
        compare(calls, [["playEpisodicContainer", "show", ""], ["playEpisodicContainer", "show", "season"]])

        // They play whichever episode is next, so there is no beginning to
        // play from; their details page offers none either.
        for (const type of ["Series", "Season"]) {
            open(film({
                          itemType: type,
                          seriesId: "show",
                          resumeTicks: 36000000000
                      }))
            verify(option("play"), type)
            verify(!option("playFromStart"), type)
            menu.closeMenu()
        }
    }

    function test_playAndQueueFollowWhatTheQueueTakes_data() {
        return Object.keys(ItemTypes.TYPE_LABELS).map(type => {
            return {
                tag: type
            }
        })
    }
    function test_playAndQueueFollowWhatTheQueueTakes(data) {
        const item = film({
                              itemType: data.tag,
                              tunable: data.tag === "TvChannel"
                          })
        open(item)
        const queueable = item.playable || data.tag === "MusicAlbum" || data.tag === "Playlist" || data.tag === "Series"
        compare(Boolean(option("playNext")), queueable)
        compare(Boolean(option("addQueue")), queueable)
        compare(Boolean(option("play")), item.playable || data.tag === "Series")
        menu.closeMenu()

        // The stand-in a details page uses while its item is still loading.
        open(RoutePolicy.detailsContext({
                                            itemId: "fixture-item",
                                            itemType: data.tag
                                        }, null).item)
        compare(Boolean(option("playNext")), queueable && data.tag !== "TvChannel",
                "a stand-in is offered to the queue only when its type can be queued")
    }

    function test_aSeasonIsQueuedWhole() {
        open(film({
                      itemType: "Season",
                      seriesId: "show"
                  }))
        calls = []
        choose("addQueue")
        compare(calls, [["queueEpisodicContainer", "show", film().movieId, false]])
    }

    function test_removeFromPlaylistOrCollection_data() {
        return [
                    {
                        tag: "playlist",
                        view: "playlist",
                        label: "Remove from playlist",
                        entry: "occurrence-2"
                    },
                    {
                        tag: "collection",
                        view: "boxset",
                        label: "Remove from collection",
                        entry: ""
                    }
                ]
    }
    function test_removeFromPlaylistOrCollection(data) {
        const item = film({
                              playlistItemId: data.entry
                          })
        const place = {
            containerId: "fixture-container"
        }
        browse.viewKind = data.view
        open(item, place)
        verify(!option("removeEntry"), "an account that cannot edit its lists is not offered removal")
        menu.closeMenu()

        sources.canEdit = true
        open(item)
        verify(!option("removeEntry"), "a title outside the list, such as one on Home, is not in it")
        menu.closeMenu()

        open(item, place)
        settle([
                   {
                       id: "playlist",
                       label: "Add to playlist"
                   }
               ])
        compare(option("removeEntry").label, data.label)
        compare(menu.menuOptions.slice(-3).map(entry => entry.label), ["Add to playlist", data.label, "Media info"],
                "the one entry that cannot be undone sits apart from the common ones")
        choose("removeEntry")
        compare(calls, [["removeItem", "fixture-container", "fixture-film", data.entry]])
    }

    function test_whatCannotBeUndoneIsLastOnAPhone() {
        ThemeModule.Metrics.mobileLayout = true
        try {
            sources.canEdit = true
            browse.viewKind = "playlist"
            open(film(), {
                     containerId: "fixture-container"
                 })
            settle(serverActions)
            const last = menu.menuOptions.filter(entry => entry.destructive).map(entry => entry.action)
            compare(last.length, 2)
            compare(menu.menuOptions.slice(-2).map(entry => entry.action), last)
            verify(last.includes("removeEntry") && last.includes("provider:delete"))
        } finally {
            ThemeModule.Metrics.mobileLayout = false
        }
    }

    function test_menuAtReviewSizes_data() {
        return [
                    {
                        tag: "412x915",
                        width: 412,
                        height: 915,
                        touch: true
                    },
                    {
                        tag: "1047x790",
                        width: 1047,
                        height: 790,
                        touch: false
                    },
                    {
                        tag: "1440x900",
                        width: 1440,
                        height: 900,
                        touch: false
                    }
                ]
    }
    function test_menuAtReviewSizes(data) {
        host.width = data.width
        host.height = data.height
        tryCompare(menu, "width", data.width)
        tryCompare(menu, "height", data.height)
        ScreenshotUtils.applySize(ThemeModule.Metrics, data, returnFocus)
        sources.canEdit = true
        sources.canDownload = true
        downloads.supported = true
        downloads.enabled = true
        browse.viewKind = "playlist"
        const rows = open(film({
                                   resumeTicks: 36000000000,
                                   playlistItemId: "occurrence"
                               }), {
                              containerId: "fixture-container"
                          })
        settle([
                   {
                       id: "playlist",
                       label: "Add to playlist",
                       icon: "playlist_add"
                   }
               ])
        let panel = rows
        while (panel.objectName !== "itemContextMenuPanel")
            panel = panel.parent
        compare(panel.sheet, data.touch, "a phone gets it as a sheet, under its title")
        tryVerify(() => data.touch ? panel.height > menu.menuPanelHeight : panel.height === menu.menuPanelHeight)
        const space = data.touch ? panel.parent : host
        verify(panel.x >= 0 && panel.width <= host.width && panel.x + panel.width <= space.width)
        tryVerify(() => panel.y >= 0 && panel.y + panel.height <= space.height)
        verify(panel.height <= host.height)
        compare(rows.contentHeight <= rows.height + 1, true, "every action fits without scrolling")
        ScreenshotUtils.save(testCase, host, "item-menu-" + data.tag)
    }

    readonly property var serverActions: [
        {
            id: "collection",
            label: "Add to collection",
            icon: "library_add"
        },
        {
            id: "delete",
            label: "Delete from server",
            icon: "delete"
        }
    ]

    // One slip of a thumb from "Media info" is no place for it.
    function test_deleteStandsApartUnderAFinger() {
        ThemeModule.Metrics.mobileLayout = true
        try {
            const list = open()
            settle(serverActions)
            compare(menu.menuOptions[menu.menuOptions.length - 1].action, "provider:delete")
            tryVerify(() => list.itemAtIndex(list.count - 1) !== null)
            const row = list.itemAtIndex(list.count - 1)
            compare(row.label, "Delete from server")
            compare(row.destructive, true)
            compare(findChild(row, "menuRowSeparator").visible, true)
            compare(findChild(list.itemAtIndex(0), "menuRowSeparator").visible, false)
            menu.activateMenuIndex(list.count - 1)
            compare(providerSpy.count, 1)
            compare(providerSpy.signalArguments[0][0], "delete")
        } finally {
            ThemeModule.Metrics.mobileLayout = false
        }
    }

    function test_remoteAndMouseKeepTheOrder() {
        open()
        settle(serverActions)
        const actions = menu.menuOptions.map(entry => entry.action)
        verify(actions.indexOf("provider:delete") < actions.indexOf("info"))
        verify(menu.menuOptions.every(entry => !entry.destructive))
    }

    // TalkBack reads and presses rows, not the picture of them.
    function test_rowsSpeakAndAnswerAScreenReader() {
        const list = open()
        settle()
        const index = menu.menuOptions.findIndex(entry => entry.action === "favorite")
        tryVerify(() => list.itemAtIndex(index) !== null)
        const row = list.itemAtIndex(index)
        compare(row.Accessible.role, Accessible.MenuItem)
        compare(row.Accessible.name, "Add favourite")
        compare(row.Accessible.focusable, true)
        // Something that can be turned on says that it is off.
        compare(row.Accessible.checkable, true)
        compare(row.Accessible.checked, false)
        const watched = list.itemAtIndex(menu.menuOptions.findIndex(entry => entry.action === "played"))
        compare(watched.Accessible.checkable, true)
        const info = list.itemAtIndex(menu.menuOptions.findIndex(entry => entry.action === "info"))
        compare(info.Accessible.checkable, false, "opening something turns nothing on")
        row.Accessible.pressAction()
        compare(favoriteSpy.count, 1)
        compare(menu.opened, false)
    }

    function test_downloadCapabilityMatrix_data() {
        return [
                    {
                        tag: "unsupported",
                        supported: false,
                        enabled: true,
                        offered: true,
                        existing: false,
                        shown: false
                    },
                    {
                        tag: "disabled",
                        supported: true,
                        enabled: false,
                        offered: true,
                        existing: false,
                        shown: false
                    },
                    {
                        tag: "no-source",
                        supported: true,
                        enabled: true,
                        offered: false,
                        existing: false,
                        shown: false
                    },
                    {
                        tag: "available",
                        supported: true,
                        enabled: true,
                        offered: true,
                        existing: false,
                        shown: true
                    },
                    {
                        tag: "manage-existing",
                        supported: true,
                        enabled: false,
                        offered: false,
                        existing: true,
                        shown: true
                    }
                ]
    }
    function test_downloadCapabilityMatrix(data) {
        downloads.supported = data.supported
        downloads.enabled = data.enabled
        downloads.existing = data.existing
        sources.canDownload = data.offered
        open()
        settle()
        compare(Boolean(option("download")), data.shown)
    }

    function test_browserDownloadNeedsSupportAndAFile_data() {
        return [
                    {
                        tag: "supported film",
                        type: "Movie",
                        offered: true,
                        shown: true
                    },
                    {
                        tag: "audiobook",
                        type: "AudioBook",
                        offered: true,
                        shown: true
                    },
                    {
                        tag: "unsupported film",
                        type: "Movie",
                        offered: false,
                        shown: false
                    },
                    {
                        tag: "series",
                        type: "Series",
                        offered: true,
                        shown: false
                    }
                ]
    }
    function test_browserDownloadNeedsSupportAndAFile(data) {
        sources.browserDownload = data.offered
        open({
                 movieId: "fixture",
                 itemType: data.type,
                 title: "Fixture"
             })
        settle()
        compare(Boolean(option("browserDownload")), data.shown)
    }

    function test_videoOnlySource() {
        downloads.supported = true
        downloads.enabled = true
        sources.canDownload = true
        open({
                 movieId: "song",
                 itemType: "Audio",
                 title: "Song"
             })
        settle()
        verify(!option("download"))
    }

    function test_musicLists() {
        downloads.supported = true
        downloads.enabled = true
        sources.canDownload = true
        for (const type of ["MusicAlbum", "Playlist"]) {
            open({
                     movieId: "list",
                     itemType: type,
                     title: "List"
                 })
            tryVerify(() => Boolean(option("playNext")) && Boolean(option("addQueue")) && Boolean(option("download")))
            compare(option("download").label, "Download…")
        }
    }

    function test_seasonAndSeriesDownload_data() {
        return [
                    {
                        tag: "Season",
                        label: "Download season…"
                    },
                    {
                        tag: "Series",
                        label: "Download all episodes…"
                    }
                ]
    }
    function test_seasonAndSeriesDownload(data) {
        downloads.supported = true
        downloads.enabled = true
        sources.canDownload = true
        open({
                 title: "Orbital Watch",
                 movieId: "fixture-show",
                 itemType: data.tag
             })
        settle()
        compare(option("download").label, data.label)
    }

    function test_collectionEditingNeedsContainerSupport() {
        open(undefined, {
                 containerId: "fixture-collection"
             })
        settle()
        verify(!option("collectionEditor"))
        sources.canEdit = true
        menu.rebuildMenu()
        verify(option("collectionEditor"))
        menu.context = {}
        menu.rebuildMenu()
        verify(!option("collectionEditor"))
    }

    function test_channelMenu() {
        const programme = {
            movieId: "show",
            itemType: "TvProgram",
            playable: true,
            channelId: "channel"
        }
        list.rows = [programme]
        open(programme, {
                 model: list,
                 source: "onNow"
             })
        compare(menu.menuOptions.map(o => o.action), ["play", "favorite"])
        choose("favorite")
        compare(Array.from(favoriteSpy.signalArguments[0]), ["channel", true])
        open(programme, {
                 model: list,
                 source: "onNow"
             })
        choose("play")
        compare(calls[0].slice(0, 3), ["playFromModel", "list", 0])
        open({
                 movieId: "readonly",
                 itemType: "TvChannel",
                 playable: true
             }, {
                 source: "liveChannels"
             })
        compare(menu.menuOptions.map(o => o.action), ["play"])
    }

    // A channel row is as wide as the page. Its menu starts at the name.
    function test_channelMenuStartsAtTheName() {
        const anchor = createTemporaryQmlObject('import QtQuick; Item { x: 150; y: 200; width: 900; height: 50 }', host)
        verify(menu.openForItem({
                                    movieId: "channel",
                                    itemType: "TvChannel",
                                    playable: true
                                }, anchor, {
                                    source: "liveChannels"
                                }))
        const panel = findChild(menu, "itemContextMenuPanel")
        tryCompare(panel, "x", 150)
        verify(panel.y >= 250)
    }

    function test_nonActionableAndUnplayableItems() {
        open({
                 title: "Metadata only",
                 itemType: "Movie"
             })
        settle()
        verify(!option("favorite"))
        verify(!option("played"))
        verify(!option("addQueue"))
        verify(option("info"))
        menu.closeMenu()
        open({
                 movieId: "fixture-folder",
                 title: "Folder",
                 itemType: "Folder",
                 playable: false
             })
        settle()
        verify(!option("playNext"))
        verify(!option("addQueue"))
        verify(option("favorite"))
        verify(option("played"))
    }

    function test_aTitleItsSourceOnlyListsOffersNothingToQueue() {
        // A playable kind whose source has nothing to play: no queue or
        // download entries, while opening it and marking it still work.
        downloads.supported = true
        downloads.enabled = true
        sources.canDownload = true
        open({
                 movieId: "fixture-lookup",
                 title: "Listed only",
                 itemType: "Movie",
                 playable: true,
                 lookupOnly: true
             }, {
                 source: "resumeItems"
             })
        settle()
        verify(!option("play"))
        verify(!option("playNext"))
        verify(!option("addQueue"))
        verify(!option("download"))
        verify(option("details"))
        verify(option("favorite"))
    }

    function test_rowActionsAreOfferedAndRun() {
        let ran = 0
        open(undefined, {
                 "rowActions": [
                     {
                         "icon": "chevron_right",
                         "label": "See all",
                         "run": () => ++ran
                     },
                     {
                         "icon": "visibility_off",
                         "label": "Hide row",
                         "run": () => {}
                     }
                 ]
             })
        settle()
        compare(option("row:0").label, "See all")
        compare(option("row:1").label, "Hide row")
        menu.activateMenuIndex(menu.menuOptions.indexOf(option("row:0")))
        compare(ran, 1)
        verify(!menu.opened, "a row action closes the menu")
    }

    function test_favoriteAndWatchedLabelsAndDispatch_data() {
        return [
                    {
                        tag: "favorite-on",
                        action: "favorite",
                        initial: false,
                        label: "Add favourite"
                    },
                    {
                        tag: "favorite-off",
                        action: "favorite",
                        initial: true,
                        label: "Remove favourite"
                    },
                    {
                        tag: "watched-on",
                        action: "played",
                        initial: false,
                        label: "Mark watched"
                    },
                    {
                        tag: "watched-off",
                        action: "played",
                        initial: true,
                        label: "Mark unwatched"
                    }
                ]
    }
    function test_favoriteAndWatchedLabelsAndDispatch(data) {
        const list = open({
                              movieId: "fixture-film",
                              itemType: "Movie",
                              title: "Film",
                              favorite: data.initial,
                              played: data.initial
                          })
        settle()
        compare(option(data.action).label, data.label)
        compare(option(data.action).checked, data.initial)
        verify(Utils.text(menu, data.label))
        list.currentIndex = menu.menuOptions.findIndex(entry => entry.action === data.action)
        compare(menu.menuIndex, list.currentIndex)
        menu.activate()
        const spy = data.action === "favorite" ? favoriteSpy : playedSpy
        compare(Array.from(spy.signalArguments[0]), ["fixture-film", !data.initial])
        compare(closedSpy.count, 1)
        verify(returnFocus.activeFocus)
    }

    function test_providerActionsIgnoreStaleRepliesAndPreserveSelection() {
        const list = open()
        verify(option("providerStatus"))
        list.currentIndex = menu.menuOptions.findIndex(entry => entry.action === "favorite")
        const before = menu.menuOptions
        sources.itemActionsReady(menu.actionsRequest + 1, [
                                     {
                                         id: "stale",
                                         label: "Stale"
                                     }
                                 ], "")
        compare(menu.menuOptions, before)
        settle([
                   {
                       id: "custom",
                       label: "Custom action"
                   },
                   {
                       id: "blocked",
                       label: "Unavailable action",
                       enabled: false,
                       reason: "No permission"
                   }
               ])
        compare(menu.menuOptions[menu.menuIndex].action, "favorite")
        verify(list.activeFocus)
        verify(!option("providerStatus"))
        verify(Utils.text(menu, "Custom action"))
        verify(Utils.text(menu, "No permission"))
        const blocked = menu.menuOptions.findIndex(entry => entry.action === "provider:blocked")
        menu.activateMenuIndex(blocked)
        compare(providerSpy.count, 0)
        verify(menu.opened)
        menu.activateMenuIndex(menu.menuOptions.findIndex(entry => entry.action === "provider:custom"))
        compare(Array.from(providerSpy.signalArguments[0]), ["custom", "fixture-film", "Movie", "", ""])
        compare(sources.cancellations, 1)
        verify(!menu.opened)
    }

    Component {
        id: keysComponent
        Shell.KeyRouter {
            webOsScanCodes: true
        }
    }

    function test_releaseOnlyBackClosesItemMenu() {
        open()
        settle()
        const keys = createTemporaryObject(keysComponent, testCase, {
                                               activeTarget: menu
                                           })
        verify(keys.routeBack("release", false))
        compare(closedSpy.count, 1)
        verify(returnFocus.activeFocus)
    }

    function test_remoteNavigationAndBackFocus_data() {
        return [
                    {
                        tag: "escape",
                        key: Qt.Key_Escape
                    },
                    {
                        tag: "remote",
                        key: Qt.Key_Back
                    }
                ]
    }
    function test_remoteNavigationAndBackFocus(data) {
        const list = open()
        settle()
        compare(menu.menuIndex, 0)
        verify(menu.routeKey(Qt.Key_Down, "press", false))
        compare(menu.menuIndex, 1)
        verify(menu.routeKey(Qt.Key_Up, "press", false))
        compare(menu.menuIndex, 0)
        verify(list.activeFocus)
        verify(menu.routeKey(data.key, "press", false))
        compare(closedSpy.count, 1)
        verify(returnFocus.activeFocus)
        verify(!menu.back())
        sources.itemActionsReady(sources.requestId, [
                                     {
                                         id: "late",
                                         label: "Late"
                                     }
                                 ], "")
        compare(menu.menuOptions.length, 0)
    }

    function test_opaqueGroundAndExclusiveFocusFill() {
        const list = open({
                              movieId: "fixture-film",
                              itemType: "Movie",
                              title: "Film",
                              favorite: true,
                              played: true
                          })
        settle()
        const panel = findChild(menu, "itemContextMenuPanel")
        verify(panel)
        compare(panel.color.a, 1)
        compare(panel.baseColor.a, 1)
        const favIndex = menu.menuOptions.findIndex(entry => entry.action === "favorite")
        verify(favIndex > 0)
        list.currentIndex = 0
        tryVerify(() => list.itemAtIndex(0) && list.itemAtIndex(favIndex))
        const focusedRow = list.itemAtIndex(0)
        const favRow = list.itemAtIndex(favIndex)
        const focusedBg = findChild(focusedRow, "menuRowBackground")
        const favBg = findChild(favRow, "menuRowBackground")
        const favTick = findChild(favRow, "menuRowCheckIcon")
        verify(focusedBg && favBg && favTick)
        compare(focusedBg.color, ThemeModule.Theme.focusedFill)
        compare(favBg.color.a, 0)
        verify(favTick.visible)
        compare(favTick.iconColor, ThemeModule.Theme.accent)
    }
}
