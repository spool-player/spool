pragma ComponentBehavior: Bound

import QtQuick
import Spool
import QtQuick.Layouts
import "../theme"
import "../primitives"
import "../primitives/Artwork.js" as Artwork
import "../primitives/ItemTypes.js" as ItemTypes
import "../primitives/ModelAccess.js" as ModelAccess
import "../shell/DownloadStatus.js" as DownloadStatus
import "../shell/ItemActivation.js" as ItemActivation
import "../shell/RoutePolicy.js" as RoutePolicy
import "SourceChoices.js" as SourceChoices
import "PlayProblem.js" as PlayProblem

FocusScope {
    id: root

    property var shell
    readonly property var contextRow: detailRowsLoader.item ? detailRowsLoader.item.contextRow : null
    readonly property var peopleRow: detailRowsLoader.item ? detailRowsLoader.item.peopleRow : null
    readonly property var trailersRow: detailRowsLoader.item ? detailRowsLoader.item.trailersRow : null
    readonly property var extrasRow: detailRowsLoader.item ? detailRowsLoader.item.extrasRow : null
    readonly property var similarRow: detailRowsLoader.item ? detailRowsLoader.item.similarRow : null
    readonly property var seasonPickerList: seasonPickerPanel.menuList
    readonly property var sourcePickerList: sourcePickerPanel.menuList
    readonly property var routeContext: {
        void routeItemRevision
        return RoutePolicy.detailsContext(shell ? shell.routeArgs : ({}), Browse)
    }
    property int routeItemRevision: 0
    readonly property var itemModel: routeContext.model
    readonly property int selectedIndex: routeContext.index
    readonly property var routeItem: routeContext.item
    readonly property var fullDetailItem: Content.detailItem && String(Content.detailItem.movieId || "") === String(
                                              routeItem.movieId || "") ? Content.detailItem : ({})
    readonly property var item: fullDetailItem.movieId ? fullDetailItem : routeItem
    readonly property string detailsReturnRoute: routeContext.returnRoute
    readonly property bool routeActive: Boolean(shell && shell.route === "itemDetails")
    readonly property string typeText: item.itemType || "Media"
    readonly property string typeLabel: ItemTypes.label(item.itemType || "") || qsTr("Media")
    readonly property bool canMarkWatched: ItemTypes.supportsWatchedState(typeText)
    readonly property string titleText: typeText === "Episode" && item.title ? item.title : (item.displayTitle
                                                                                             || item.title
                                                                                             || item.seriesName || qsTr(
                                                                                                 "Selected item"))
    // The route's copy can know the series before the full details do; a
    // line that is on screen must not vanish while they load.
    readonly property string seriesTitle: item.seriesName || routeItem.seriesName || (typeText === "Series" ? titleText :
                                                                                                              "")
    readonly property string seasonTitleText: seasonTitle()
    readonly property string seriesIdText: item.seriesId || routeItem.seriesId || ""
    readonly property string overviewText: item.overview || routeItem.overview || ""
    // First load of an item with nothing cached: hold the space its overview
    // and credits will take, so they fill in rather than push the page.
    readonly property bool detailsPending: Content.detailItemBusy && !fullDetailItem.movieId
    readonly property bool detailsSettled: !Content.detailItemBusy && Boolean(fullDetailItem.movieId)
    // How much space to hold comes from the last page of the same account
    // and type to finish loading: servers differ (Plex seasons carry no
    // summary, Jellyfin films list four kinds of credit), and a guess that
    // is wrong either way moves the page twice instead of not at all.
    readonly property string layoutKey: String(routeItem.movieId || "").split(":")[0] + ":" + typeText
    readonly property var expectedLayout: (shell && shell.detailLayoutMemory[layoutKey]) || defaultLayout(typeText)
    // From the data, never from the slots' children: an Item that starts out
    // invisible makes its children report invisible too, so a slot sized by
    // them could never grow past zero.
    readonly property bool overviewPlaceholderShown: detailsPending && expectedLayout.overview && overviewText.length
                                                     === 0
    readonly property bool creditsPlaceholderShown: detailsPending && expectedLayout.credits > 0
    readonly property string seasonIdText: typeText === "Season" ? String(item.movieId || "") : String(item.seasonId
                                                                                                       || "")

    readonly property var externalLinks: {
        const links = []
        const source = !Platform.isTV && item.externalUrls ? item.externalUrls : []
        for (let index = 0; index < source.length; ++index) {
            const name = String(source[index].name || "").trim()
            const url = String(source[index].url || "").trim()
            if (name.length > 0 && url.toLowerCase().indexOf("https://") === 0)
                links.push({
                               "name": name,
                               "url": url
                           })
        }
        return links
    }
    readonly property string letterboxdUrl: {
        const tmdbId = String(item.tmdbId || "").trim()
        if (tmdbId.length > 0)
            return "https://letterboxd.com/tmdb/" + encodeURIComponent(tmdbId) + "/"
        const imdbId = String(item.imdbId || "").trim()
        return imdbId.length > 0 ? "https://letterboxd.com/imdb/" + encodeURIComponent(imdbId) + "/" : ""
    }
    readonly property bool showExternalActions: externalLinks.length > 0
    readonly property bool showLetterboxdAction: !Platform.isTV && typeText === "Movie" && letterboxdUrl.length > 0

    readonly property bool canPlay: Boolean(item && item.playable)
    // A playable kind of title whose source says it has nothing to play: the
    // reason takes the place of Play and Restart.
    readonly property bool lookupOnly: Boolean(item && item.lookupOnly)
    readonly property string pageItemId: String(item.movieId || "")
    // The last Play of this title that could not start, while it still holds.
    readonly property var playProblem: pageItemId.length > 0 ? (App.playProblems || ({}))[pageItemId] || null : null
    readonly property string pageAccountId: playProblem ? String(playProblem.accountId || "") : lookupOnly ? String(
                                                                                                                 Sources.accountOf(
                                                                                                                     pageItemId)
                                                                                                                 || "") : ""
    readonly property var playProblemLine: playProblem ? PlayProblem.lineIssue(playProblem) : ({})
    // A title its source only lists: the source and why, always; then the
    // account's own warning, when it has one, with its fix.
    readonly property var lookupLine: lookupOnly ? PlayProblem.lookupLine(Sources.sourceNameOf(pageItemId)) : ({})
    readonly property var lookupAccountIssue: {
        if (!lookupOnly)
            return null
        const account = (Providers.accounts || []).find(entry => entry.id === pageAccountId)
        return PlayProblem.lookupAccountIssue(account ? account.issues : [])
    }
    // The first other copy ranked playable; ranks change as copies answer.
    readonly property var otherSource: {
        root.sourceChoices
        root.alternatesRevision
        return lookupOnly && pageItemId.length > 0 ? Sources.otherPlayableSource(pageItemId) || ({}) : ({})
    }
    // One press, one attempt: the button pressed spins while its Play starts.
    property var pressedAction: null
    readonly property bool playStarting: String(App.startingPlayItemId || "").length > 0 && (App.startingPlayItemId === pageItemId
                                                                                             || sourceIds.indexOf(
                                                                                                 App.startingPlayItemId)
                                                                                             >= 0 || App.startingPlayItemId
                                                                                             === String(
                                                                                                 otherSource.itemId
                                                                                                 || ""))
    readonly property bool albumDetail: typeText === "MusicAlbum"
    readonly property bool canPlayEpisodicContainer: typeText === "Series" ? String(item.movieId || "").length > 0 : typeText === "Season"
                                                                             && seriesIdText.length > 0
                                                                             && seasonIdText.length > 0
    readonly property bool canPlayAlbum: albumDetail && contextCount > 0
    readonly property bool showPrimaryAction: canPlayEpisodicContainer || canPlayAlbum || (Boolean(item.movieId)
                                                                                           && canPlay)
    readonly property bool canQueue: Boolean(shell && shell.somethingPlays) && showPrimaryAction && !lookupOnly
                                     && pageItemId.length > 0 && pageItemId !== App.playingItemId
    // Search merges one title from several sources; each copy stays playable.
    property int alternatesRevision: 0
    readonly property var sourceIds: {
        root.alternatesRevision
        return (canPlay || lookupOnly) && !canPlayEpisodicContainer && !canPlayAlbum ? Sources.alternatesOf(pageItemId) :
                                                                                       []

    }
    readonly property bool chooseSource: canPlay && sourceIds.length > 1
    readonly property var versions: {
        if (!(fullDetailItem.mediaSources?.length > 1))
            return []
        void App.playingItemId
        void Settings.values
        return App.versionRows(pageItemId, false)
    }
    readonly property bool mixedSources: chooseSource && versions.length > 0
    readonly property var sourceEntries: sourceRows().concat(mixedSources ? [
                                                                                {
                                                                                    "section": true,
                                                                                    "name": qsTr("Versions")
                                                                                }
                                                                            ] : [], versions).map(function (row) {
                                                                                return {
                                                                                    "itemId": row.itemId,
                                                                                    "section": row.section === true,
                                                                                    "labelElide": Text.ElideMiddle,
                                                                                    "file": row.file,
                                                                                    "selected": row.selected,
                                                                                    "label": row.name,
                                                                                    "detail": row.playing ? qsTr(
                                                                                                                "Playing")
                                                                                                            + " · " + row.quality :
                                                                                                            SourceChoices.detail(
                                                                                                                row)
                                                                                }
                                                                            })

    // The title's file on this device, or on its way here.
    readonly property var downloadJob: {
        void Downloads.jobs
        return Downloads.supported && item.movieId ? Downloads.statusFor(String(item.movieId), item.coveredItemIds
                                                                         || []) : ({})
    }
    property int downloadSupportRevision: 0
    readonly property bool playsFromDevice: {
        void downloadSupportRevision
        return showPrimaryAction && DownloadStatus.phase(downloadJob) === "done" && App.playsFromDevice(pageItemId)
    }
    readonly property bool downloadsList: ["Season", "Series", "MusicAlbum", "Playlist"].includes(item.itemType)
    readonly property var downloadOptions: {
        void downloadSupportRevision
        return Downloads.supported && Downloads.enabled && item.movieId && (ItemTypes.isPlayable(item) || downloadsList)
                ? Sources.downloadOptions(String(item.movieId), String(item.itemType)) : []
    }
    readonly property bool showDownload: item.itemType !== "Series" && (DownloadStatus.phase(downloadJob) !== ""
                                                                        || downloadOptions.length > 0)

    readonly property var versionDetails: versions.length ? App.versionInfo("") : null
    readonly property real selectedRuntime: Number(versionDetails?.runtimeTicks || item.runtimeTicks || 0)
    readonly property bool hasProgress: versionDetails?.sameCut !== false && Number(item.resumeTicks || 0) > 0 && selectedRuntime
                                        > 0

    readonly property string lane: Metrics.lane(width)
    readonly property bool compactLane: lane === "compact"
    readonly property bool regularLane: lane === "regular"
    readonly property bool wideLane: lane === "wide"
    readonly property int detailTitlePx: compactLane ? Metrics.titleSizePx : regularLane ? Math.min(Metrics.scaled(52),
                                                                                                    Metrics.titleSizePx
                                                                                                    + Metrics.scaled(
                                                                                                        12)) : Math.min(
                                                                                               Metrics.scaled(68),
                                                                                               Metrics.titleSizePx
                                                                                               + Metrics.scaled(24))
    readonly property int contentMargin: Metrics.pageMarginPx
    readonly property int rowPosterWidth: Metrics.detailRowPosterWidth()
    readonly property int rowLandscapeWidth: Math.min(Math.max(1, Math.floor(width - contentMargin * 2)), Math.round(
                                                          rowPosterWidth * 1.75))
    readonly property int rowGap: Math.max(14, Metrics.gapPx)
    readonly property bool compactEpisodicDetail: typeText === "Season" || typeText === "Episode"
    readonly property bool smallZoom: Metrics.uiScalePercent <= 100
    readonly property string backgroundArt: Art.url(item, "backdrop", Math.ceil(width))
    readonly property string compactHeaderArt: {
        const backdropUrl = Art.url(item, "backdrop", Math.max(1, Math.ceil(width)))
        return backdropUrl.length > 0 ? backdropUrl : Art.url(item, "poster", Math.max(1, Math.ceil(width)))
    }
    readonly property bool showCompactArt: compactLane && (compactHeaderArt.length > 0 || detailsPending)
    readonly property int compactHeaderHeight: showCompactArt ? Math.round(width * 9 / 16) : 0
    // A tablet's poster keeps the size it had when its unit was smaller; any
    // taller and it ends below the boxes beside it.
    readonly property int regularPosterWidth: Math.min(Math.round(width * 0.24), Metrics.scaled(Metrics.mobileLayout
                                                                                                ? 214 : 240))
    readonly property bool regularPosterCandidate: regularLane && !albumDetail && typeText !== "Episode"
    readonly property string regularPosterUrl: regularPosterCandidate ? Art.url(item, "poster", Math.max(360, regularPosterWidth
                                                                                                         * 2)) : ""
    readonly property bool stillArtIsPoster: regularPosterCandidate && regularPosterUrl.length > 0
    readonly property string stillArt: stillArtIsPoster ? regularPosterUrl : Art.url(item, albumDetail ? "poster" :
                                                                                                         "landscape")
    // Beside a title with little to say the picture still ends above its boxes'
    // lower edge, so that it is the boxes the rows follow.
    readonly property int sideArtWidth: albumDetail ? Math.min(Math.round(width * 0.24), Metrics.scaled(240)) :
                                                      wideLane ? Math.min(Math.round(width * 0.34), Metrics.scaled(
                                                                              540)) : stillArtIsPoster
                                                                 ? regularPosterWidth : Math.min(Math.round(width
                                                                                                            * 0.30), Metrics.scaled(
                                                                                                     320))
    readonly property int sideArtGap: wideLane ? Metrics.sectionGapPx * 2 : Metrics.sectionGapPx
    // Wide and regular lanes place artwork beside the copy; compact uses the
    // full-width 16:9 header above it.
    readonly property bool showSideArt: (wideLane || regularLane) && stillArt.length > 0
    readonly property bool focusInOtherRow: focusZone === "context" || focusZone === "people" || focusZone
                                            === "trailers" || focusZone === "extras" || focusZone === "similar"
    readonly property var focusedRowMediaItem: {
        void contextModelRevision
        void rowsModelRevision
        if (focusZone === "context" && contextRowIndex >= 0 && contextCount > 0)
            return ModelAccess.at(Content.detailSeasons, contextRowIndex)
        if (focusZone === "trailers" && trailersRowIndex >= 0 && trailerCount > 0)
            return ModelAccess.at(Content.detailTrailers, trailersRowIndex)
        if (focusZone === "extras" && extrasRowIndex >= 0 && extraCount > 0)
            return ModelAccess.at(Content.detailExtras, extrasRowIndex)
        if (focusZone === "similar" && similarRowIndex >= 0 && similarCount > 0)
            return ModelAccess.at(Content.detailSimilarItems, similarRowIndex)
        return null
    }
    readonly property var technicalInfo: {
        const smart = String(Settings.values["audio/trackMode"] || "Default") === "Smart"
        const language = Settings.values["audio/trackMode"] === "Smart" ? Settings.values["audio/language"] || "" : ""
        const pref = smart ? String(language) : ""
        if (focusInOtherRow) {
            if (focusZone === "people")
                return null
            const focused = focusedRowMediaItem
            const focusedType = String(focused && focused.itemType || "")
            if (!focused || !focused.movieId || focusedType === "Series" || focusedType === "Season")
                return null
            return typeof Content.mediaInfoForItem === "function" ? Content.mediaInfoForItem(focused, pref) : null
        }
        // Anything with a playable file has a readout worth showing, which is
        // the same rule the media-info overlay uses. Series and Season are the
        // only kinds that are containers rather than something with streams.
        if (!fullDetailItem.movieId || !mediaInfoAvailable)
            return null
        return versions.length > 0 ? App.versionInfo(pref) : Content.detailMediaInfo(pref)
    }
    // Beside a picture the copy takes what the picture leaves, up to the width
    // a form has; without one it has the page.
    readonly property real copyWidth: {
        if (!showSideArt)
            return width - contentMargin * 2
        const beside = width - contentMargin * 2 - sideArtWidth - sideArtGap
        return wideLane ? Math.min(beside, Metrics.scaled(1280)) : Math.max(Metrics.scaled(260), beside)
    }
    readonly property bool loadingDetailRows: Content.detailRowsBusy
    readonly property int contextCount: Content.detailSeasons ? Content.detailSeasons.count : 0
    readonly property int seasonOptionCount: Content.detailSeasonOptions ? Content.detailSeasonOptions.count : 0
    readonly property int similarCount: Content.detailSimilarItems ? Content.detailSimilarItems.count : 0
    readonly property int trailerCount: Content.detailTrailers ? Content.detailTrailers.count : 0
    readonly property int extraCount: Content.detailExtras ? Content.detailExtras.count : 0
    readonly property bool contextPosterCards: typeText === "Series" || typeText === "BoxSet"
    readonly property bool contextItemsPossible: albumDetail || contextPosterCards || ((typeText === "Episode"
                                                                                        || typeText === "Season")
                                                                                       && seriesIdText.length > 0)
    readonly property bool reserveContextRow: contextItemsPossible && contextCount === 0 && loadingDetailRows
    readonly property bool showContextPlaybackActions: contextCount > 0 && typeText !== "Series"
    readonly property bool mediaInfoAvailable: typeText !== "Series" && typeText !== "Season"
    readonly property bool showContextRow: contextCount > 0 || reserveContextRow
    readonly property bool reserveSimilarRow: loadingDetailRows && (typeText === "Movie" || typeText === "Series" || typeText
                                                                    === "Episode")
    readonly property bool showSimilarRow: similarCount > 0 || reserveSimilarRow
    readonly property var metadataPeople: fullDetailItem.people && fullDetailItem.people.length > 0
                                          ? fullDetailItem.people : (item.people || [])
    readonly property var people: metadataPeople
    // Seasons rarely carry their own cast, so reserving a row for one only
    // drew a heading that then vanished.
    readonly property bool reservePeopleRow: detailsPending && expectedLayout.people
    readonly property bool showPeopleRow: people.length > 0 || reservePeopleRow
    readonly property var genreList: fullDetailItem.genres && fullDetailItem.genres.length > 0 ? fullDetailItem.genres :
                                                                                                 (item.genres || [])
    readonly property var studioList: fullDetailItem.studios && fullDetailItem.studios.length > 0
                                      ? fullDetailItem.studios : (item.studios || [])
    // Partial genres and studios from the route copy would be reshuffled when
    // the credits arrive above them; the placeholder holds the space instead.
    readonly property var metadataRows: detailsPending ? [] : buildMetadataRows()
    readonly property bool showMetadataPanel: metadataRows.length > 0
    readonly property bool showSeriesLink: (typeText === "Episode" || typeText === "Season") && seriesIdText.length > 0
                                           && seriesTitle.length > 0
    readonly property bool showSeasonLink: compactEpisodicDetail && seriesIdText.length > 0 && (currentSeasonId.length
                                                                                                > 0 || Number(
                                                                                                    item.seasonNumber
                                                                                                    || 0) > 0)
    readonly property bool showSeasonHeadingLink: typeText === "Season" && showSeasonLink && seasonEntries.length > 1
    readonly property var seasonLink: typeText === "Season" ? seasonHeadingLink : episodeSeasonLink
    readonly property string currentSeasonId: typeText === "Season" ? String(item.movieId || "") : seasonIdText

    readonly property bool favoriteState: Boolean(item.favorite)
    readonly property var watchActions: ItemActivation.watchActions(item)
    property bool overflowOpen: false
    property int providerActionsRequest: -1
    property var providerActions: []
    // Under a thumb, what cannot be taken back goes to the end by itself.
    readonly property var lastProviderActions: Metrics.mobileLayout ? providerActions.filter(action => action.id
                                                                                                       === "delete") :
                                                                      []
    property string providerActionsStatus: ""
    property bool canEditCollection: false
    readonly property string actionEntryId: routeContext.entryId
    // The list this title can be taken out of: the one it was opened from,
    // while that still holds it. Looked up when it is needed, because rows can
    // change without the list announcing it.
    function actionContainer() {
        return RoutePolicy.modelIndexForItemId(itemModel, routeItem.movieId, selectedIndex, actionEntryId) >= 0
                ? routeContext.containerId : ""
    }
    onOverflowOpenChanged: {
        if (overflowOpen)
            loadProviderActions()
        else {
            if (providerActionsRequest >= 0)
                Sources.cancelItemActions()
            providerActionsRequest = -1
            providerActions = []
        }
    }
    function loadProviderActions() {
        canEditCollection = (typeText === "Playlist" || typeText === "BoxSet") && Sources.collectionEditingAvailable(String(
                                                                                                                         item.movieId
                                                                                                                         || ""))
        providerActions = []
        providerActionsStatus = qsTr("Loading provider actions…")
        providerActionsRequest = Sources.requestItemActions(String(item.movieId || ""), typeText, actionContainer(),
                                                            actionEntryId)
    }
    Connections {
        target: App
        function onPlaybackSourcesChanged() {
            root.downloadSupportRevision += 1
        }
    }

    Connections {
        target: Sources
        function onItemActionsReady(requestId, actions, problem) {
            if (!root.overflowOpen || requestId !== root.providerActionsRequest)
                return
            root.providerActions = actions
            root.providerActionsStatus = problem
            Qt.callLater(function () {
                if (root.overflowOpen && root.focusZone === "overflow")
                    root.focusOverflow(root.overflowIndex)
            })
        }
        function onDownloadSupportReady(id) {
            if (id === root.item.movieId)
                root.downloadSupportRevision += 1
        }
        function onCapabilitySupportChanged(accountId) {
            root.downloadSupportRevision += 1
            if (root.overflowOpen)
                root.loadProviderActions()
        }
    }
    property point overflowAnchorPoint: Qt.point(0, 0)
    property string focusZone: "actions"
    property int actionIndex: 0
    property int overflowIndex: 0
    property string loadedDetailKey: ""
    property bool contextPositionPending: true
    property bool seasonPickerOpen: false
    property bool sourcePickerOpen: false
    property int sourcePickerIndex: 0
    property string sourcePickerDefault: ""
    property var sourcePickerOpener: null
    property bool sourceFromStart: false
    property real sourcePickerTop: 0
    property var sourceChoices: []
    property int sourceChoicesRequest: 0
    readonly property string sourceChoicesKey: sourceIds.length > 1 ? JSON.stringify([pageItemId, sourceIds]) : ""
    property int seasonPickerIndex: 0
    property real seasonPickerTop: 0
    property var seasonEntries: []
    property string breadcrumbFocus: "series"
    property bool routeRefreshScheduled: false
    property int contextModelRevision: 0
    property int rowsModelRevision: 0
    property int contextRowIndex: 0
    property int trailersRowIndex: 0
    property int extrasRowIndex: 0
    property int similarRowIndex: 0
    property bool albumHasMultipleDiscs: false

    onAlbumDetailChanged: updateAlbumDiscState()
    onContextRowChanged: Qt.callLater(positionContextRow)

    focus: true

    component DetailAction: ActionButton {
        id: detailAction
        property string label: ""
        property bool primary: false
        property bool enabledButton: true
        property bool starting: false
        signal activated

        BusySpinner {
            objectName: "detailActionSpinner"
            visible: detailAction.starting && !root.shell?.startPanelVisible
            anchors.left: parent.left
            anchors.leftMargin: Metrics.scaled(14)
            anchors.verticalCenter: parent.verticalCenter
            width: Metrics.bodySizePx + 6
            height: width
            color: detailAction.foreground
        }

        width: Math.min(actionRow.width, primary ? Math.min(Math.max(implicitWidth, Metrics.scaled(190)), Metrics.scaled(
                                                                320)) : Math.min(Math.max(implicitWidth, Metrics.scaled(
                                                                                              132)), Metrics.scaled(
                                                                                     230)))
        text: label
        kind: primary ? "primary" : "secondary"
        enabled: enabledButton
        onClicked: activated()
    }

    component IconAction: IconButton {
        property string label: ""
        property bool enabledButton: true
        signal activated

        width: Metrics.sheetMenus ? Math.max(48, Metrics.scaled(48)) : Metrics.controlHeightPx
        height: Metrics.controlHeightPx
        chromeless: true
        selected: checked
        enabled: enabledButton
        accessibleName: label
        onClicked: activated()
    }

    component MenuOption: ActionButton {
        property string label: ""
        property string externalUrl: ""
        signal activated

        width: parent ? parent.width : 280
        text: label
        kind: "flat"
        onClicked: activated()
    }

    component ProviderOption: MenuOption {
        required property var modelData
        readonly property string providerAction: String(modelData.id || "")
        iconName: String(modelData.icon || "more_horiz")
        label: String(modelData.label || "")
        enabled: modelData.enabled !== false
        Accessible.description: String(modelData.reason || "")
        onActivated: root.runProviderAction(providerAction)
    }

    component DetailLink: FocusScope {
        id: link
        property string label: ""
        property bool dropdown: false
        property bool headingStyle: false
        readonly property bool focusRingVisible: link.activeFocus && Metrics.keyboardFocusActive
        readonly property int padX: headingStyle ? Metrics.scaled(6) : Metrics.scaled(8)
        readonly property int padY: headingStyle ? Metrics.scaled(2) : Metrics.scaled(4)
        readonly property real maxTextWidth: Math.max(0, root.copyWidth - linkIcon.implicitWidth - linkRow.spacing - (headingStyle
                                                                                                                      ? 0 : padX
                                                                                                                        * 2))
        signal activated

        visible: label.length > 0
        implicitWidth: Math.ceil(linkText.width) + linkIcon.implicitWidth + linkRow.spacing + padX * 2
        implicitHeight: Math.ceil(linkRow.implicitHeight) + padY * 2
        width: implicitWidth
        height: implicitHeight
        focus: true

        Rectangle {
            anchors.fill: parent
            radius: Theme.radiusSmall
            color: link.focusRingVisible ? Theme.bgHover : hover.hovered ? Qt.alpha(Theme.bgHover, 0.65) : "transparent"
            border.width: link.focusRingVisible ? Theme.focusBorderWidth : 0
            border.color: Theme.accent
            antialiasing: true
        }

        Row {
            id: linkRow
            anchors.left: parent.left
            anchors.verticalCenter: parent.verticalCenter
            anchors.leftMargin: link.padX
            spacing: link.headingStyle ? 8 : Metrics.scaled(4)

            AppText {
                id: linkText
                anchors.verticalCenter: parent.verticalCenter
                width: Math.min(Math.ceil(implicitWidth), link.maxTextWidth)
                text: link.label
                color: link.focusRingVisible || hover.hovered ? Theme.textPrimary : link.headingStyle ? Theme.textPrimary :
                                                                                                        Theme.textSecondary
                font.pixelSize: link.headingStyle ? root.detailTitlePx : Metrics.bodySizePx
                font.weight: link.headingStyle ? Font.DemiBold : Font.Medium
                wrapMode: link.headingStyle ? Text.Wrap : Text.NoWrap
                maximumLineCount: link.headingStyle ? 2 : 1
                lineHeight: link.headingStyle ? 0.96 : 1
                elide: Text.ElideRight
            }

            MaterialIcon {
                id: linkIcon
                anchors.verticalCenter: linkText.verticalCenter
                name: link.dropdown ? "expand_more" : "chevron_right"
                iconSize: link.headingStyle ? Math.max(20, Math.round(root.detailTitlePx * 0.45)) : Math.max(16, Math.round(
                                                                                                                 Metrics.bodySizePx
                                                                                                                 * 1.15))
                iconColor: link.focusRingVisible || hover.hovered ? Theme.accent : Theme.textMuted
            }
        }

        HoverHandler {
            id: hover
        }
        MouseArea {
            // A finger may miss the text a little, but never into the link above.
            readonly property real slack: Math.max(0, (Metrics.touchTargetPx - link.height) / 2)
            anchors.fill: parent
            anchors.topMargin: link.y > 0 ? 0 : -slack
            anchors.bottomMargin: -slack
            hoverEnabled: true
            onClicked: link.activated()
        }
    }

    component MetadataPanel: FocusScope {
        id: panel
        property var rows: []
        property int currentRow: 0
        property int currentChip: 0
        property bool browsing: false
        // On a chip because Back returned to it: the next Back keeps going.
        property bool returned: false
        readonly property bool hasRows: rows && rows.length > 0
        // Under a finger a row of chips touches the next: the room between
        // them belongs to their tap areas. 0 elsewhere.
        readonly property int touchRowPx: Math.min(48, Metrics.touchTargetPx)
        readonly property int marginPx: touchRowPx > 0 ? 12 : 17
        // What a tap area adds above and below its chip.
        readonly property int touchSlackPx: touchRowPx > 0 ? (touchRowPx - 32) / 2 : 0
        signal activated(var row, var value)
        signal leaveUp
        signal leaveDown(bool repeat)

        function focusPanel() {
            browsing = false
            returned = false
            InputKeys.focus(panel)
        }

        function chipText(value) {
            if (value === undefined || value === null)
                return ""
            if (typeof value === "string")
                return value
            return String(value.name || value.title || value.value || "")
        }

        function rowValues(row) {
            if (!hasRows || row < 0 || row >= rows.length)
                return []
            return rows[row].values || []
        }

        function normalizeSelection() {
            if (!hasRows) {
                currentRow = 0
                currentChip = 0
                browsing = false
                return
            }
            currentRow = Math.max(0, Math.min(currentRow, rows.length - 1))
            currentChip = Math.max(0, Math.min(currentChip, Math.max(0, rowValues(currentRow).length - 1)))
        }

        function chipKey(row, value) {
            return String(row.kind || "") + ":" + chipText(value)
        }

        // Selects the chip `key` names, if it is here.
        function selectChip(key) {
            for (let row = 0; hasRows && row < rows.length; ++row) {
                const chip = Array.from(rowValues(row)).findIndex(value => chipKey(rows[row], value) === key)
                if (chip >= 0) {
                    currentRow = row
                    currentChip = chip
                    return true
                }
            }
            return false
        }

        function moveRow(delta, repeat) {
            const next = currentRow + delta
            if (next < 0) {
                browsing = false
                leaveUp()
                return true
            }
            if (next >= rows.length) {
                browsing = false
                leaveDown(repeat)
                return true
            }
            currentRow = next
            currentChip = Math.min(currentChip, Math.max(0, rowValues(currentRow).length - 1))
            return true
        }

        function moveChip(delta) {
            const values = rowValues(currentRow)
            if (values.length <= 0)
                return true
            currentChip = Math.max(0, Math.min(currentChip + delta, values.length - 1))
            return true
        }

        function activateCurrent() {
            normalizeSelection()
            const values = rowValues(currentRow)
            if (values.length <= 0)
                return false
            activated(rows[currentRow], values[currentChip])
            return true
        }

        function leaveBrowse() {
            browsing = false
            InputKeys.focus(panel)
        }

        function routeKey(key, phase, repeat) {
            if (!hasRows)
                return false
            // Back is offered here before back() is asked.
            if (!InputKeys.isBack(key))
                returned = false
            normalizeSelection()
            if (!browsing) {
                if (key === Qt.Key_Up) {
                    leaveUp()
                    return true
                }
                if (key === Qt.Key_Down) {
                    leaveDown(repeat)
                    return true
                }
                return InputKeys.isHorizontal(key)
            }
            if (key === Qt.Key_Left)
                return moveChip(-1)
            if (key === Qt.Key_Right)
                return moveChip(1)
            if (key === Qt.Key_Up)
                return moveRow(-1)
            if (key === Qt.Key_Down)
                return moveRow(1, repeat)
            return false
        }

        function activate() {
            if (!browsing)
                browsing = true
            else
                activateCurrent()
        }

        function back() {
            if (!browsing || returned)
                return false
            leaveBrowse()
            return true
        }

        width: parent ? parent.width : implicitWidth
        height: implicitHeight
        implicitHeight: hasRows ? block.implicitHeight : 0
        visible: hasRows
        focus: true
        onRowsChanged: normalizeSelection()

        Surface {
            id: block
            width: parent.width
            implicitHeight: metadataColumn.implicitHeight + (panel.marginPx - panel.touchSlackPx) * 2
            height: implicitHeight
            focused: panel.activeFocus
            hovered: panelHover.hovered
            baseColor: Theme.floatingPanel
            radius: Theme.radiusPanel

            ColumnLayout {
                id: metadataColumn
                anchors.left: parent.left
                anchors.right: parent.right
                anchors.top: parent.top
                anchors.margins: panel.marginPx
                anchors.topMargin: panel.marginPx - panel.touchSlackPx
                spacing: panel.touchRowPx > 0 ? 0 : 12

                Repeater {
                    model: panel.rows
                    delegate: RowLayout {
                        id: rowDelegate
                        required property int index
                        required property var modelData
                        Layout.fillWidth: true
                        spacing: panel.touchRowPx > 0 ? 8 : 16

                        SecondaryText {
                            Layout.preferredWidth: Math.min(104, Math.max(panel.touchRowPx > 0 ? 56 : 72, block.width
                                                                          * 0.1))
                            Layout.preferredHeight: Math.max(panel.touchRowPx, implicitHeight)
                            Layout.alignment: panel.touchRowPx > 0 ? Qt.AlignTop : Qt.AlignVCenter
                            verticalAlignment: Text.AlignVCenter
                            text: String(rowDelegate.modelData.label || "")
                            color: panel.browsing && panel.currentRow === rowDelegate.index ? Theme.textPrimary :
                                                                                              Theme.textMuted

                            font.pixelSize: Metrics.metaSizePx
                            font.weight: Font.DemiBold
                            maximumLineCount: 1
                            elide: Text.ElideRight
                        }

                        Flow {
                            Layout.fillWidth: true
                            spacing: panel.touchRowPx > 0 ? 0 : 8

                            Repeater {
                                model: rowDelegate.modelData.values || []
                                delegate: Item {
                                    id: chip
                                    required property int index
                                    required property var modelData
                                    implicitWidth: chipLabel.implicitWidth + panel.touchSlackPx
                                    implicitHeight: Math.max(panel.touchRowPx, chipLabel.implicitHeight)

                                    MetadataChip {
                                        id: chipLabel
                                        anchors.verticalCenter: parent.verticalCenter
                                        height: Math.max(implicitHeight, panel.touchRowPx - panel.touchSlackPx * 2)
                                        text: panel.chipText(chip.modelData)
                                        textSizePx: panel.touchRowPx > 0 ? Metrics.bodySizePx : Metrics.metaSizePx
                                        selected: panel.browsing && panel.currentRow === rowDelegate.index
                                                  && panel.currentChip === chip.index
                                        hovered: chipMouse.containsMouse
                                    }

                                    MouseArea {
                                        id: chipMouse
                                        anchors.fill: parent
                                        hoverEnabled: true
                                        onClicked: panel.activated(rowDelegate.modelData, chip.modelData)
                                    }
                                }
                            }
                        }
                    }
                }
            }
        }

        HoverHandler {
            id: panelHover
        }
    }

    Component.onCompleted: {
        updateDetailCounts()
        rebuildSeasonEntries()
        scheduleActiveRouteRefresh()
    }

    onVisibleChanged: {
        // The player's browse sheet reuses Content's detail rows while this
        // resident page is hidden. Reclaim them when the page returns.
        loadedDetailKey = ""
        if (visible)
            scheduleActiveRouteRefresh()
    }

    function defaultLayout(type) {
        // Seasons on every server tried carried no summary or credits of their own.
        switch (type) {
        case "Movie":
            return {
                "overview": true,
                "credits": 4,
                "people": true
            }
        case "Series":
            return {
                "overview": true,
                "credits": 3,
                "people": true
            }
        case "Episode":
            return {
                "overview": true,
                "credits": 2,
                "people": true
            }
        default:
            return {
                "overview": false,
                "credits": 0,
                "people": false
            }
        }
    }

    onDetailsSettledChanged: {
        if (detailsSettled) {
            Qt.callLater(rememberLayout)
            Qt.callLater(focusReturnRow)
        }
    }
    function rememberLayout() {
        if (!shell || !detailsSettled)
            return
        shell.rememberDetailLayout(layoutKey, {
                                       "overview": overviewText.length > 0,
                                       "credits": compactEpisodicDetail ? Math.min(2, metadataRows.length) :
                                                                          metadataRows.length,
                                       "people": people.length > 0
                                   })
    }

    onFullDetailItemChanged: {
        if (fullDetailItem.movieId)
            Qt.callLater(root.refreshDetailRows)
    }

    onRouteActiveChanged: {
        if (routeActive)
            enterRoute(false)
        else {
            overflowOpen = false
            returnChip = ""
            returnRow = null
            Content.cancelDetailRequests()
        }
    }

    onActiveFocusChanged: {
        if (activeFocus) {
            Qt.callLater(function () {
                if (root.routeActive && root.activeFocus && root.focusZone === "actions" && !root.focusReturnChip())
                    root.focusDefaultAction()
                root.focusReturnRow()
            })
        }
    }
    function activationKey() {
        const action = focusZone === "actions" ? orderedActions()[actionIndex] : null
        return InputKeys.actionKey(currentMediaItem(), [focusZone, action?.objectName, actionIndex, overflowIndex],
                                   !action || action.enabled, actionEntryId)
    }

    function currentMediaItem() {
        return focusedRowMediaItem || item
    }

    // Every navigation that lands here is a fresh entry, even to the item
    // already shown: playback hands back the page it started from, and focus
    // belongs on its primary action again. Deferred so the route's bindings
    // have settled first.
    Connections {
        target: Router
        function onRouteChanged() {
            Qt.callLater(function () {
                if (!root.routeActive)
                    return
                root.seasonPickerOpen = false
                root.sourcePickerOpen = false
                root.overflowOpen = false
                root.enterRoute(true)
            })
        }
    }

    // The route's copy of the item is rebuilt whenever its source row
    // changes, often with the same item in it. Only a different item resets
    // focus and refetches; anything else would blank the page mid-load.
    property string enteredItemId: ""
    // Space a first load reserved for this item's overview; the slot keeps it,
    // so a shorter one does not pull the actions up under the focus.
    property real heldOverviewHeight: 0
    // The same for its credits, given back as the details fill the page, or
    // once a viewer who was already further down is back at the top.
    property real heldCreditsHeight: 0
    readonly property bool creditsHeld: detailsPending || focusInOtherRow || detailsFlick.contentY > 0
    onCreditsHeldChanged: if (!creditsHeld)
                              heldCreditsHeight = 0
    onRouteItemChanged: {
        const id = String(routeItem.movieId || "")
        if (id === enteredItemId)
            return
        enteredItemId = id
        heldOverviewHeight = 0
        heldCreditsHeight = 0
        returnChip = ""
        returnRow = null
        seasonPickerOpen = false
        overflowOpen = false
        if (routeActive)
            enterRoute(true)
    }
    // The chip that led away from this page, until Back has put the focus on
    // it again. A rebuilt page has no chips before its details load.
    property string returnChip: ""
    // The card that led away, the same way: { zone, index, id }. Its row is
    // read again, so it is looked for until the page has all its rows.
    property var returnRow: null
    // The trailers or extras playing from this page.
    property var relatedPlays: null

    function enterRoute(resetFocus) {
        if (resetFocus) {
            const marked = String(shell && shell.routeArgs.rowKey || "")
            if (marked.length > 0) {
                returnRow = RoutePolicy.parsePlace(marked)
                returnChip = returnRow ? "" : marked
                Router.checkpoint({
                                      "rowKey": ""
                                  })
            }
            if (!focusReturnChip())
                focusDefaultAction()
        }
        scheduleActiveRouteRefresh()
        focusReturnRow()
    }

    function rowModel(zone) {
        switch (zone) {
        case "context":
            return Content.detailSeasons
        case "people":
            return people
        case "trailers":
            return Content.detailTrailers
        case "extras":
            return Content.detailExtras
        case "similar":
            return Content.detailSimilarItems
        default:
            return null
        }
    }

    // The route is left: keep the card that led away for its return.
    function rememberPlace() {
        const model = routeActive ? rowModel(focusZone) : null
        const row = model ? zoneTarget(focusZone) : null
        if (row)
            Router.checkpoint({
                                  "rowKey": RoutePolicy.placeKey(focusZone, row.currentIndex, ModelAccess.at(model,
                                                                                                             row.currentIndex))
                              })
    }

    function focusReturnRow() {
        // Another title's rows can still be on their way out, and a dialog can
        // have taken the keyboard.
        if (!returnRow || !routeActive || !visible || !loadedDetailKey.startsWith(String(routeItem.movieId || "")
                                                                                  + ":") || (
                    Metrics.keyboardFocusActive && !activeFocus))
            return
        const zone = returnRow.zone
        const model = rowModel(zone)
        const count = ModelAccess.count(model)
        const settled = detailsSettled && !loadingDetailRows
        let index = RoutePolicy.placeIndex(returnRow, count, row => ModelAccess.at(model, row))
        // It can be on a later page of a long collection.
        if (index < 0 && settled && zone === "context" && Content.loadDetailRowsPast(returnRow.index))
            return
        if (index < 0 && settled && count > 0)
            index = Math.min(returnRow.index, count - 1)
        const row = index >= 0 ? zoneTarget(zone) : null
        if (row) {
            if (zone === "context")
                contextPositionPending = false
            row.currentIndex = index
            focusNamedZone(zone)
        }
        if (settled)
            returnRow = null
    }

    // The player closes over the title it played, unless that was a trailer.
    function returnFromPlayback(itemId) {
        const plays = relatedPlays
        const index = plays ? plays.ids.indexOf(itemId) : -1
        relatedPlays = null
        if (index < 0)
            return false
        returnRow = {
            "zone": plays.zone,
            "index": index,
            "id": itemId
        }
        Qt.callLater(focusReturnRow)
        return true
    }

    function focusReturnChip() {
        if (returnChip.length <= 0 || !metadataPanel.selectChip(returnChip))
            return false
        returnChip = ""
        focusNamedZone("metadata")
        metadataPanel.browsing = true
        metadataPanel.returned = true
        return true
    }

    function scheduleActiveRouteRefresh() {
        if (!routeActive || !visible || routeRefreshScheduled)
            return
        routeRefreshScheduled = true
        Qt.callLater(function () {
            root.routeRefreshScheduled = false
            if (!root.routeActive || !root.visible)
                return
            root.refreshDetailRows()
            root.refreshItemDetail()
        })
    }

    Connections {
        target: Content
        function onDetailRowsChanged() {
            root.updateDetailCounts()
            root.rebuildSeasonEntries()
            Qt.callLater(root.focusReturnRow)
        }
    }

    Connections {
        target: root.itemModel
        ignoreUnknownSignals: true
        function onDataChanged(first, last) {
            if (first.row <= root.selectedIndex && root.selectedIndex <= last.row)
                root.routeItemRevision += 1
        }
    }

    // TODO(ui): five Connections blocks below differ only in their model and all end in updateDetailCounts(); one
    // helper connected to each model would say it once.
    Connections {
        target: Content.detailSeasons
        function onModelReset() {
            root.contextModelRevision += 1
            root.updateDetailCounts()
        }
        function onRowsInserted() {
            root.contextModelRevision += 1
            root.updateDetailCounts()
        }
        function onRowsRemoved() {
            root.contextModelRevision += 1
            root.updateDetailCounts()
        }
        function onDataChanged() {
            root.contextModelRevision += 1
        }
    }

    Connections {
        target: Content.detailSimilarItems
        function onModelReset() {
            root.rowsModelRevision += 1
            root.updateDetailCounts()
        }
        function onRowsInserted() {
            root.rowsModelRevision += 1
            root.updateDetailCounts()
        }
        function onRowsRemoved() {
            root.rowsModelRevision += 1
            root.updateDetailCounts()
        }
    }

    Connections {
        target: Content.detailTrailers
        function onModelReset() {
            root.rowsModelRevision += 1
            root.updateDetailCounts()
        }
        function onRowsInserted() {
            root.rowsModelRevision += 1
            root.updateDetailCounts()
        }
        function onRowsRemoved() {
            root.rowsModelRevision += 1
            root.updateDetailCounts()
        }
    }

    Connections {
        target: Content.detailExtras
        function onModelReset() {
            root.rowsModelRevision += 1
            root.updateDetailCounts()
        }
        function onRowsInserted() {
            root.rowsModelRevision += 1
            root.updateDetailCounts()
        }
        function onRowsRemoved() {
            root.rowsModelRevision += 1
            root.updateDetailCounts()
        }
    }

    Connections {
        target: Content.detailSeasonOptions
        function onModelReset() {
            root.rebuildSeasonEntries()
        }
        function onRowsInserted() {
            root.rebuildSeasonEntries()
        }
        function onRowsRemoved() {
            root.rebuildSeasonEntries()
        }
    }

    function back() {
        if (seasonPickerOpen) {
            closeSeasonPicker()
            return true
        }
        if (focusZone === "metadata" && metadataPanel.back())
            return true
        if (overflowOpen) {
            overflowOpen = false
            focusActionIndex(orderedActions().indexOf(menuAction))
            return true
        }
        return false
    }

    // TODO(ui): every signal of the five row models walks all album tracks here; count the walks on one album open,
    // or let the model say whether it holds several discs.
    function updateAlbumDiscState() {
        const trackCount = Content.detailSeasons ? Content.detailSeasons.count : 0
        if (!albumDetail || trackCount <= 1) {
            albumHasMultipleDiscs = false
            return
        }
        let firstDisc = 0
        for (let i = 0; i < trackCount; ++i) {
            const track = ModelAccess.at(Content.detailSeasons, i)
            const disc = Number(track && track.seasonNumber || 0)
            if (disc > 0) {
                if (firstDisc === 0)
                    firstDisc = disc
                else if (disc !== firstDisc) {
                    albumHasMultipleDiscs = true
                    return
                }
            }
        }
        albumHasMultipleDiscs = firstDisc > 1
    }

    function updateDetailCounts() {
        updateAlbumDiscState()
        // Runs inside the models' own signals, where the count properties
        // bound to them can still hold the old value. Ask the models.
        const clamped = (model, index, empty) => model && model.count > 0 ? Math.max(0, Math.min(index, model.count
                                                                                                 - 1)) : empty
        contextRowIndex = clamped(Content.detailSeasons, contextRowIndex, 0)
        similarRowIndex = clamped(Content.detailSimilarItems, similarRowIndex, 0)
        trailersRowIndex = clamped(Content.detailTrailers, trailersRowIndex, -1)
        extrasRowIndex = clamped(Content.detailExtras, extrasRowIndex, -1)
        // The other rows follow their own titles.
        if (albumDetail && contextRow)
            contextRow.currentIndex = contextRowIndex
        if (routeActive && ((focusZone === "trailers" && trailerCount === 0) || (focusZone === "extras" && extraCount
                                                                                 === 0)))
            focusDefaultAction()
        // Position before the episodes are first drawn: a deferred call let
        // one frame show the row from episode 1 and then jump to the one to
        // play. The deferred call stays for a row not laid out yet.
        positionContextRow()
        Qt.callLater(positionContextRow)
    }

    function positionContextRow() {
        if (!routeActive || !contextPositionPending || !contextRow || contextCount <= 0 || !loadedDetailKey.length)
            return
        if (compactEpisodicDetail) {
            if (!contextRow.positionIndexAtStart(Content.detailContextInitialIndex))
                return
        }
        contextPositionPending = false
    }

    function refreshDetailRows() {
        if (!routeActive || !visible)
            return
        const itemId = item.movieId || ""
        const key = itemId + ":" + typeText + ":" + seriesIdText + ":" + seasonIdText
        if (key === loadedDetailKey)
            return
        loadedDetailKey = key
        contextPositionPending = true
        contextRowIndex = 0
        similarRowIndex = 0
        trailersRowIndex = 0
        extrasRowIndex = 0
        if (albumDetail && contextRow)
            contextRow.currentIndex = 0
        else if (contextRow)
            contextRow.startOver()
        for (const row of [peopleRow, similarRow, trailersRow, extrasRow]) {
            if (row)
                row.startOver()
        }
        Content.loadDetailRows(itemId, typeText, seriesIdText, seasonIdText)
    }

    function refreshItemDetail() {
        const itemId = routeItem.movieId || ""
        if (itemId.length > 0)
            Content.loadItemDetail(itemId)
    }

    function rebuildSeasonEntries() {
        const entries = []
        let selected = 0
        for (let index = 0; index < seasonOptionCount; ++index) {
            const season = Content.detailSeasonOptions.get(index) || ({})
            const id = String(season.movieId || "")
            entries.push({
                             "label": String(season.title || qsTr("Season")),
                             "seasonId": id,
                             "modelIndex": index
                         })
            if (id === currentSeasonId)
                selected = index
        }
        seasonEntries = entries
        seasonPickerIndex = selected
    }

    function openSeasonPicker() {
        if (!showSeasonLink)
            return
        if (seasonEntries.length <= 1) {
            if (showContextRow && contextCount > 0)
                focusNamedZone("context")
            else
                focusFirstMediaRow()
            return
        }
        seasonPickerTop = seasonLink.mapToItem(root, 0, seasonLink.height).y + Metrics.scaled(8)
        seasonPickerOpen = true
        Qt.callLater(function () {
            if (seasonPickerList)
                InputKeys.focus(seasonPickerList)
        })
    }

    function sourceRows() {
        if (sourceChoices.length > 0)
            return sourceChoices
        // Names first; quality follows as each copy's details arrive.
        return chooseSource ? Sources.sourceNames(String(item.movieId || "")) : []
    }

    // The route's copy and the full details are the same item: ask once.
    onSourceChoicesKeyChanged: {
        const itemId = sourceChoicesKey.length > 0 ? pageItemId : ""
        sourceChoices = []
        sourcePickerOpen = false
        sourceChoicesRequest = itemId.length > 0 ? Sources.requestSourceChoices(itemId) : 0
    }

    Connections {
        target: Sources
        function onAlternatesChanged(itemIds) {
            if (itemIds.includes(root.pageItemId))
                ++root.alternatesRevision
        }
        function onSourceChoicesReady(requestId, itemId, rows) {
            if (requestId !== root.sourceChoicesRequest || rows.length <= 0)
                return
            // Rows reorder as quality arrives; the highlight stays on its copy.
            const highlighted = root.sourceEntries[root.sourcePickerIndex]
            const index = root.sourcePickerOpen && highlighted?.file === undefined ? SourceChoices.followHighlight(root.sourceEntries,
                                                                                                                   root.sourcePickerIndex,
                                                                                                                   rows) : -1
            root.sourceChoices = rows
            if (index >= 0)
                root.sourcePickerIndex = index
        }
    }

    function openSourcePicker(fromStart, opener) {
        if (!chooseSource && !versions.length)
            return
        sourceFromStart = fromStart === true
        sourcePickerOpener = opener || sourceAction
        sourcePickerIndex = chooseSource ? 0 : Math.max(0, versions.findIndex(row => row.selected))
        sourcePickerDefault = String((sourceEntries[0] || {}).itemId || "")
        // Under the buttons, wherever the page has scrolled to.
        sourcePickerTop = actionRow.mapToItem(root, 0, actionRow.height).y + Metrics.scaled(8)
        sourcePickerOpen = true
        Qt.callLater(function () {
            if (sourcePickerList)
                InputKeys.focus(sourcePickerList)
        })
    }

    function runIssueAction(issue, play) {
        const action = String(issue && issue.action || "")
        if (action === "retry" && play)
            App.retryPlay(pageItemId)
        else if (action === "retry")
            Providers.retryAccount(pageAccountId)
        else if (action.length > 0 && shell)
            shell.runPlayIssue(action, pageAccountId)
    }

    function playOtherCopy() {
        const other = String(otherSource.itemId || "")
        if (App.busy || other.length <= 0)
            return
        pressedAction = lookupOtherAction
        // As in selectSource: the progress the page shows is where the other
        // copy resumes.
        if (hasProgress)
            App.playItemIdFrom(other, Number(item.resumeTicks), Number(item.runtimeTicks))
        else
            App.playItemId(other, false, true)
    }

    function closeSourcePicker() {
        sourcePickerOpen = false
        focusActionIndex(Math.max(0, orderedActions().indexOf(sourcePickerOpener || sourceAction)))
    }

    function selectSource(entry) {
        if (App.busy)
            return
        pressedAction = sourcePickerOpener || sourceAction
        sourcePickerOpen = false
        const itemId = String(entry && entry.itemId || "")
        if (itemId.length <= 0)
            return
        if (entry.file !== undefined) {
            App.selectVersion(itemId, entry.file, false, sourceFromStart)
            return
        }
        // The progress the page shows is where any copy resumes.
        if (!sourceFromStart && hasProgress && itemId !== String(item.movieId || ""))
            App.playItemIdFrom(itemId, Number(item.resumeTicks), Number(item.runtimeTicks))
        else
            playItem(itemId, sourceFromStart, true)
    }

    function closeSeasonPicker() {
        seasonPickerOpen = false
        if (typeText === "Episode" && seriesLink.visible) {
            focusZone = "breadcrumb"
            breadcrumbFocus = "season"
        } else {
            focusZone = "season"
        }
        InputKeys.focus(seasonLink)
    }

    function selectSeason(entry) {
        if (!entry)
            return
        seasonPickerOpen = false
        const index = Number(entry.modelIndex)
        if (index < 0 || index >= seasonOptionCount)
            return
        if (String(entry.seasonId || "") === currentSeasonId) {
            InputKeys.focus(seasonLink)
            return
        }
        if (shell)
            shell.openDetailsAt(Content.detailSeasonOptions, index, "season-selector", detailsReturnRoute)
    }

    function focusDefaultAction() {
        if (detailsFlick)
            detailsFlick.contentY = 0
        actionIndex = 0
        metadataPanel.browsing = false
        focusNamedZone("actions")
    }

    function focusZones() {
        const zones = []
        if (typeText === "Episode" && showSeriesLink && showSeasonLink) {
            zones.push("breadcrumb")
        } else {
            if (showSeriesLink)
                zones.push("series")
            if (typeText === "Season" ? showSeasonHeadingLink : showSeasonLink)
                zones.push("season")
        }
        zones.push("actions")
        if (showMetadataPanel)
            zones.push("metadata")
        if (showContextRow && contextCount > 0)
            zones.push("context")
        if (showPeopleRow)
            zones.push("people")
        if (trailerCount > 0)
            zones.push("trailers")
        if (extraCount > 0)
            zones.push("extras")
        if (showSimilarRow)
            zones.push("similar")
        return zones
    }

    function zoneTarget(zone) {
        if (zone === "breadcrumb")
            return breadcrumbFocus === "season" && seasonLink.visible ? seasonLink : seriesLink
        if (zone === "series")
            return seriesLink
        if (zone === "season")
            return seasonLink
        if (zone === "actions")
            return actionRow
        if (zone === "metadata")
            return metadataPanel
        if (zone === "context" || zone === "people" || zone === "trailers" || zone === "extras" || zone === "similar")
            detailRowsLoader.forced = true
        if (zone === "context")
            return contextRow
        if (zone === "people")
            return peopleRow
        if (zone === "trailers")
            return trailersRow
        if (zone === "extras")
            return extrasRow
        return similarRow
    }

    function focusNamedZone(zone) {
        const target = zoneTarget(zone)
        if (!target)
            return false
        focusZone = zone
        let selfPositioned = false
        if (zone === "actions") {
            focusActionIndex(actionIndex)
            selfPositioned = true
        } else if (zone === "metadata") {
            metadataPanel.focusPanel()
        } else if (zone === "context") {
            contextRow.focusList()
            selfPositioned = albumDetail
        } else if (zone === "people") {
            peopleRow.focusList()
        } else if (zone === "trailers") {
            trailersRow.focusList()
        } else if (zone === "extras") {
            extrasRow.focusList()
        } else if (zone === "similar") {
            similarRow.focusList()
        } else {
            InputKeys.focus(target)
        }
        if (!selfPositioned)
            InputKeys.positionChild(detailsFlick, target)
        return true
    }

    function moveFocusZone(delta, repeat = false) {
        const zones = focusZones()
        const current = Math.max(0, zones.indexOf(focusZone))
        const next = current + delta
        if (next < 0) {
            if (detailsFlick)
                detailsFlick.contentY = 0
            if (shell)
                shell.focusNavBar()
            return true
        }
        if (next < zones.length)
            return focusNamedZone(zones[next])
        if (!loadingDetailRows)
            shell?.focusMiniPlayer?.(repeat)
        return true
    }

    function focusActionRow() {
        actionIndex = 0
        return focusNamedZone("actions")
    }

    function focusFirstMediaRow() {
        return moveFocusZone(1)
    }

    function orderedActions() {
        const icons = [playedAction, favoriteAction, downloadAction, menuAction]
        const longer = [restartAction, sourceAction, playNextAction, addToQueueAction]
        return [lookupOtherAction, lookupFixAction, primaryAction].concat(Metrics.sheetMenus ? icons.concat(longer) :
                                                                                               longer.concat(icons),
                                                                          problemFixAction).filter(function (action) {
                                                                              return action.visible
                                                                          })
    }

    function focusActionIndex(index) {
        const actions = orderedActions()
        if (actions.length === 0)
            return false
        focusZone = "actions"
        actionIndex = Math.max(0, Math.min(index, actions.length - 1))
        InputKeys.focus(actions[actionIndex])
        InputKeys.positionChild(detailsFlick, actions[actionIndex])
        return true
    }

    function focusNextAction(delta) {
        return focusActionIndex(actionIndex + delta)
    }

    function focusActionVertically(delta) {
        const actions = orderedActions()
        const current = actions[actionIndex]
        if (!current)
            return false
        let next = -1
        let nearestRow = Infinity
        let nearestColumn = Infinity
        // Actions sit in more than one row container: compare page positions.
        const from = current.mapToItem(root, 0, 0)
        const center = from.x + current.width / 2
        for (let index = 0; index < actions.length; ++index) {
            const candidate = actions[index]
            const at = candidate.mapToItem(root, 0, 0)
            const rowDistance = (at.y - from.y) * delta
            if (rowDistance <= 1)
                continue
            const columnDistance = Math.abs(at.x + candidate.width / 2 - center)
            if (rowDistance < nearestRow - 1 || (Math.abs(rowDistance - nearestRow) <= 1 && columnDistance
                                                 < nearestColumn)) {
                next = index
                nearestRow = rowDistance
                nearestColumn = columnDistance
            }
        }
        return next >= 0 && focusActionIndex(next)
    }

    function activatePrimary(fromStart) {
        if (App.busy || lookupOnly)
            return
        pressedAction = fromStart ? restartAction : primaryAction
        if (canPlayAlbum) {
            App.playModel(Content.detailSeasons, false)
            return
        }
        if (canPlayEpisodicContainer) {
            const seriesId = typeText === "Series" ? String(item.movieId || "") : seriesIdText
            App.playEpisodicContainer(seriesId, typeText === "Season" ? seasonIdText : "")
            return
        }
        const itemId = String(item.movieId || "")
        if (itemId.length <= 0 || !canPlay)
            return
        if (chooseSource) {
            openSourcePicker(fromStart, fromStart ? restartAction : primaryAction)
            return
        }
        playItem(itemId, fromStart)
    }

    function playItem(itemId, fromStart, explicitSource) {
        const own = itemId === RoutePolicy.itemIdFor(routeItem)
        ItemActivation.playItem(App, itemId, own ? actionEntryId : "", itemModel, selectedIndex, fromStart,
                                explicitSource)
    }

    function playDetailContext(shuffled) {
        if (!showContextPlaybackActions)
            return
        App.playModel(Content.detailSeasons, shuffled === true)
        if (overflowOpen)
            closeOverflow()
    }

    function toggleFavorite() {
        if (!item.movieId)
            return
        ItemState.setFavorite(item.movieId, !favoriteState)
    }

    // One version of one title needs no question, unless a phone still has to ask where it
    // goes; anything already under way opens where it can be paused, played or deleted.
    function activateDownload() {
        if (DownloadStatus.phase(downloadJob) === "" && downloadOptions.length === 1 && !downloadsList &&
                !Downloads.askDestination && !(DownloadStatus.about(item).size > 0))
            Downloads.start(String(item.movieId), downloadOptions[0], DownloadStatus.about(item))
        else if (shell)
            shell.openDownloads(String(item.movieId), downloadAction, false, item)
    }

    function overflowOptions() {
        const options = []
        for (let index = 0; index < watchOptions.count; ++index)
            options.push(watchOptions.itemAt(index))
        if (showContextPlaybackActions)
            options.push(playAllOption, shuffleOption)
        if (canEditCollection)
            options.push(collectionEditorOption)
        if (downloadAllOption.visible)
            options.push(downloadAllOption)
        for (let index = 0; index < providerActionOptions.count; ++index) {
            const option = providerActionOptions.itemAt(index)
            if (option)
                options.push(option)
        }
        if (mediaInfoAvailable)
            options.push(mediaInfoOption)
        if (showLetterboxdAction)
            options.push(letterboxdOption)
        for (let index = 0; index < externalLinkOptions.count; ++index) {
            const option = externalLinkOptions.itemAt(index)
            if (option)
                options.push(option)
        }
        for (let index = 0; index < lastProviderOptions.count; ++index) {
            const option = lastProviderOptions.itemAt(index)
            if (option)
                options.push(option)
        }
        return options.filter(option => option.enabled)
    }

    function focusOverflow(index) {
        const options = overflowOptions()
        overflowIndex = Math.max(0, Math.min(index, options.length - 1))
        focusZone = "overflow"
        const option = options[overflowIndex]
        InputKeys.focus(option)
        if (option) {
            const top = option.mapToItem(menuColumn, 0, 0).y
            overflowFlick.contentY = Math.max(0, Math.min(top, Math.max(overflowFlick.contentY, top + option.height
                                                                        - overflowFlick.height)))
        }
    }

    function updateOverflowAnchor() {
        overflowAnchorPoint = menuAction.mapToItem(root, menuAction.width / 2, menuAction.height)
    }

    function toggleOverflow() {
        overflowOpen = !overflowOpen
        if (overflowOpen) {
            updateOverflowAnchor()
            Qt.callLater(function () {
                if (overflowOpen)
                    focusOverflow(0)
            })
        } else {
            closeOverflow()
        }
    }

    // The keyboard goes back to the button that opened it, or its next press
    // would choose from a menu nobody can see.
    function closeOverflow() {
        overflowOpen = false
        focusActionIndex(orderedActions().indexOf(menuAction))
    }

    function runProviderAction(actionId) {
        closeOverflow()
        Sources.runItemAction(actionId, String(item.movieId || ""), typeText, actionContainer(), actionEntryId)
    }

    function openCollectionEditor() {
        closeOverflow()
        if (shell)
            shell.openCollectionEditor(String(item.movieId || ""), titleText)
    }

    function openMediaInfo() {
        closeOverflow()
        if (shell)
            shell.openMediaInfo(item)
    }

    function openExternalUrl(url) {
        closeOverflow()
        const target = String(url || "").trim()
        if (!Platform.isTV && target.toLowerCase().indexOf("https://") === 0)
            Qt.openUrlExternally(target)
    }

    function openLetterboxd() {
        if (showLetterboxdAction)
            openExternalUrl(letterboxdUrl)
    }

    function openSeriesLink() {
        if (seriesIdText.length <= 0)
            return
        if (shell)
            shell.openSeriesDetails(seriesIdText, seriesTitle, detailsReturnRoute)
    }

    function openSeasonLink() {
        openSeasonPicker()
    }

    function openContextItem(index) {
        if (index < 0)
            return
        if (typeText === "Series") {
            if (shell)
                shell.openDetailsAt(Content.detailSeasons, index, "season", detailsReturnRoute, {
                                        "seriesId": String(item.movieId || ""),
                                        "seriesName": titleText
                                    })
            return
        }
        if (albumDetail) {
            App.playFromModel(Content.detailSeasons, index)
            return
        }
        if (shell)
            shell.openDetailsAt(Content.detailSeasons, index, "context", detailsReturnRoute)
    }

    function playRelatedMedia(model, index) {
        if (App.busy || !model || index < 0 || index >= model.count)
            return
        relatedPlays = {
            "zone": model === Content.detailExtras ? "extras" : "trailers",
            "ids": Array.from({
                                  "length": model.count
                              }, (_, row) => RoutePolicy.itemIdFor(model.get(row)))
        }
        App.playFromModel(model, index)
    }

    function openSimilarItem(index) {
        if (index >= 0 && String(Content.detailSimilarItems.get(index).itemType || "") === "Audio") {
            App.playFromModel(Content.detailSimilarItems, index)
            return
        }
        if (index >= 0 && shell)
            shell.openDetailsAt(Content.detailSimilarItems, index, "similar", detailsReturnRoute)
    }

    function openPerson(person) {
        if (person && person.id && shell)
            shell.openPerson(person)
    }

    function openNamedCollection(kind, value) {
        const name = chipText(value)
        if (!name)
            return
        App.openNamedCollection(kind, name, typeText === "MusicAlbum" || typeText === "MusicArtist" || typeText
                                === "Audio" ? "music" : "", String(item.movieId || ""))
        if (shell)
            shell.pushRoute("libraryGrid")
    }

    function routeKey(key, phase, repeat) {
        if (phase !== "release") {
            returnChip = ""
            returnRow = null
        }
        if (seasonPickerOpen)
            return seasonPickerList ? seasonPickerList.routeKey(key, phase, repeat) : true
        if (sourcePickerOpen)
            return sourcePickerList ? sourcePickerList.routeKey(key, phase, repeat) : true
        if (phase === "release")
            return true
        if (focusZone === "overflow") {
            if (InputKeys.isHorizontal(key)) {
                closeOverflow()
                return true
            }
            if (!InputKeys.isVertical(key))
                return false
            const next = overflowIndex + (key === Qt.Key_Up ? -1 : 1)
            const index = InputKeys.menuIndex(overflowIndex, next < overflowOptions().length ? next : -1, repeat)
            if (index >= 0) {
                focusOverflow(index)
            } else {
                closeOverflow()
                if (key === Qt.Key_Down)
                    moveFocusZone(1, repeat)
            }
            return true
        }
        if (focusZone === "metadata") {
            return metadataPanel.routeKey(key, phase, repeat)
        }
        if (focusZone === "context" && albumDetail && contextRow && contextRow.routeKey) {
            return contextRow.routeKey(key, phase, repeat)
        }
        if (InputKeys.isVertical(key)) {
            if (focusZone === "actions" && key === Qt.Key_Down && overflowOpen && orderedActions()[actionIndex]
                    === menuAction) {
                focusOverflow(0)
                return true
            }
            if (focusZone === "actions" && focusActionVertically(key === Qt.Key_Down ? 1 : -1))
                return true
            return moveFocusZone(key === Qt.Key_Down ? 1 : -1, repeat)
        }
        if (focusZone === "actions") {
            if (key === Qt.Key_Left)
                return focusNextAction(-1)
            if (key === Qt.Key_Right)
                return focusNextAction(1)
            return false
        }
        if (focusZone === "breadcrumb") {
            if (key === Qt.Key_Left && seriesLink.visible) {
                breadcrumbFocus = "series"
                InputKeys.focus(seriesLink)
                return true
            }
            if (key === Qt.Key_Right && seasonLink.visible) {
                breadcrumbFocus = "season"
                InputKeys.focus(seasonLink)
                return true
            }
            return InputKeys.isHorizontal(key)
        }
        if (focusZone === "series" || focusZone === "season") {
            return InputKeys.isHorizontal(key)
        }
        // All media rows use the same normalized key repeats as the home page.
        // A second hold timer here used to throttle only detail rows.
        const target = zoneTarget(focusZone)
        return Boolean(target && target.routeKey && target.routeKey(key, phase, repeat))
    }

    function activate() {
        if (seasonPickerOpen) {
            if (seasonPickerList)
                seasonPickerList.activate()
        } else if (sourcePickerOpen) {
            if (sourcePickerList)
                sourcePickerList.activate()
        } else if (focusZone === "breadcrumb") {
            if (seasonLink.activeFocus || breadcrumbFocus === "season")
                openSeasonLink()
            else
                openSeriesLink()
        } else if (focusZone === "series") {
            openSeriesLink()
        } else if (focusZone === "season") {
            openSeasonLink()
        } else if (focusZone === "metadata") {
            metadataPanel.activate()
        } else if (focusZone === "context") {
            contextRow.activate()
        } else if (focusZone === "people") {
            peopleRow.activate()
        } else if (focusZone === "trailers") {
            trailersRow.activate()
        } else if (focusZone === "extras") {
            extrasRow.activate()
        } else if (focusZone === "similar") {
            similarRow.activate()
        } else if (focusZone === "overflow") {
            const option = overflowOpen ? overflowOptions()[overflowIndex] : null
            if (option)
                option.activated()
        } else {
            const action = orderedActions()[actionIndex]
            if (action === playedAction)
                playedAction.activated()
            else if (action === favoriteAction)
                toggleFavorite()
            else if (action === downloadAction)
                activateDownload()
            else if (action === menuAction)
                toggleOverflow()
            else if (action === restartAction)
                activatePrimary(true)
            else if (action === playNextAction || action === addToQueueAction)
                action.activated()
            else if (action === lookupFixAction)
                runIssueAction(lookupAccountIssue, false)
            else if (action === lookupOtherAction)
                playOtherCopy()
            else if (action === problemFixAction)
                runIssueAction(playProblem && playProblem.issue, true)
            else
                activatePrimary(false)
        }
    }

    function longPress() {
        if (focusZone === "context")
            return contextRow.longPress()
        if (focusZone === "similar")
            return similarRow.longPress()
        if (focusZone === "trailers")
            return trailersRow.longPress()
        if (focusZone === "extras")
            return extrasRow.longPress()
        return focusZone === "actions" && shell ? shell.openItemMenu(item, orderedActions()[actionIndex], {
                                                                         "model": itemModel,
                                                                         "index": selectedIndex,
                                                                         "deferBackdropDismissal": true,
                                                                         "containerId": actionContainer(),
                                                                         "containerTitle": String(Browse.title || ""),
                                                                         "entryId": actionEntryId
                                                                     }) : false
    }

    function primaryLabel() {
        if (canPlayEpisodicContainer)
            return Content.episodePlayLabel || qsTr("Play")
        if (versionDetails?.sameCut === false)
            return qsTr("Start from beginning")
        return canPlayAlbum ? qsTr("Play album") : (versionDetails?.playActionLabel || item.playActionLabel || qsTr(
                                                        "Play"))
    }

    function runtimeText(ticks) {
        ticks = Number(ticks || 0)
        if (ticks <= 0)
            return ""
        const minutes = Math.round(ticks / 600000000)
        const hours = Math.floor(minutes / 60)
        const mins = minutes % 60
        return hours > 0 ? qsTr("%1 h %2 min").arg(hours).arg(mins) : qsTr("%1 min").arg(mins)
    }

    function remainingText() {
        const remaining = selectedRuntime - Number(item.resumeTicks || 0)
        return remaining > 0 ? qsTr("%1 left").arg(runtimeText(remaining)) : ""
    }

    function progressText() {
        const watched = runtimeText(item.resumeTicks)
        const total = runtimeText(selectedRuntime)
        if (watched.length <= 0)
            return ""
        return total.length > 0 ? qsTr("%1 of %2").arg(watched).arg(total) : watched
    }

    function twoDigit(value) {
        const n = Number(value || 0)
        return n > 0 && n < 10 ? "0" + n : (n > 0 ? String(n) : "")
    }

    function episodeRangeLabel() {
        const start = Number(item && item.episodeNumber || 0)
        const startText = twoDigit(start)
        if (startText.length === 0)
            return ""
        const end = Number(item && item.episodeNumberEnd || 0)
        if (end > start)
            return "E" + startText + "–E" + twoDigit(end)
        return "E" + startText
    }

    function seasonTitle() {
        if (typeText === "Season" && item.title)
            return item.title
        const season = Number(item.seasonNumber || 0)
        return season > 0 ? qsTr("Season %1").arg(season) : qsTr("Season")
    }

    function countedTitle(title) {
        const total = Content.detailContextTotal || 0
        return total > 0 ? title + " · " + total : title
    }

    function contextRowTitle() {
        if (typeText === "Series")
            return qsTr("Seasons")
        if (typeText === "BoxSet")
            return countedTitle(qsTr("Collection"))
        if (typeText === "MusicAlbum")
            return countedTitle(qsTr("Tracks"))
        if (typeText === "Season")
            return qsTr("Episodes")
        return seasonTitleText !== qsTr("Season") ? qsTr("More from %1").arg(seasonTitleText) : qsTr(
                                                        "More from this season")

    }

    function yearFromDate(value) {
        if (!value || value.length < 4)
            return 0
        const parsed = parseInt(String(value).slice(0, 4), 10)
        return isNaN(parsed) ? 0 : parsed
    }

    function yearRange() {
        const start = Number(item.year || 0) > 0 ? Number(item.year) : yearFromDate(item.premiereDate)
        const end = yearFromDate(item.endDate)
        if (typeText === "Series" && start > 0 && end > 0 && end !== start)
            return start + " - " + end
        return start > 0 ? String(start) : ""
    }

    function ratingText() {
        const parts = []
        if (item.officialRating)
            parts.push(item.officialRating)
        const community = Number(item.communityRating || 0)
        if (community > 0)
            parts.push(community.toFixed(1))
        return parts.join(" / ")
    }

    function trackNumberText(track, index) {
        const n = Number(track && track.episodeNumber || 0)
        const trackText = String(n > 0 ? n : index + 1)
        if (!albumHasMultipleDiscs)
            return trackText
        const disc = Number(track && track.seasonNumber || 0)
        return disc > 0 ? disc + "-" + trackText : trackText
    }

    function trackArtistText(track) {
        const artist = String(track && track.albumArtist || "").trim()
        if (artist.length === 0)
            return ""
        const albumArtist = String(item && item.albumArtist || "").trim()
        if (albumArtist.length > 0 && artist.toLowerCase() === albumArtist.toLowerCase())
            return ""
        return artist
    }

    function contextTrackAt(index) {
        void contextModelRevision
        return ModelAccess.at(Content.detailSeasons, index)
    }

    function metadataLine() {
        const parts = []
        const years = yearRange()
        const rating = ratingText()
        const runtime = runtimeText(selectedRuntime)
        if (years.length > 0)
            parts.push(years)
        if (runtime.length > 0)
            parts.push(runtime)
        if (rating.length > 0)
            parts.push(rating)
        if (typeLabel.length > 0)
            parts.push(typeLabel)
        return parts.join(" / ")
    }

    function peopleByType(type) {
        const result = []
        for (let i = 0; i < metadataPeople.length; ++i) {
            const person = metadataPeople[i] || ({})
            if (String(person.type || "") === type)
                result.push(person)
        }
        return result
    }

    function valuesFromStrings(values) {
        const result = []
        if (!values)
            return result
        for (let i = 0; i < values.length; ++i) {
            const text = String(values[i] || "")
            if (text.length > 0)
                result.push(text)
        }
        return result
    }

    function buildMetadataRows() {
        const rows = []
        const directors = peopleByType("Director")
        const writers = peopleByType("Writer")
        const genres = valuesFromStrings(genreList)
        const studios = valuesFromStrings(studioList)
        if (directors.length > 0)
            rows.push({
                          label: directors.length === 1 ? qsTr("Director") : qsTr("Directors"),
                          kind: "person",
                          values: directors
                      })
        if (writers.length > 0)
            rows.push({
                          label: writers.length === 1 ? qsTr("Writer") : qsTr("Writers"),
                          kind: "person",
                          values: writers
                      })
        if (genres.length > 0)
            rows.push({
                          label: genres.length === 1 ? qsTr("Genre") : qsTr("Genres"),
                          kind: "genre",
                          values: genres
                      })
        if (studios.length > 0)
            rows.push({
                          label: studios.length === 1 ? qsTr("Studio") : qsTr("Studios"),
                          kind: "studio",
                          values: studios
                      })
        return rows
    }

    function chipText(value) {
        if (value === undefined || value === null)
            return ""
        if (typeof value === "string")
            return value
        return String(value.name || value.title || value.value || "")
    }

    function activateMetadata(row, value) {
        const kind = String(row.kind || "")
        if (kind === "person" ? !(value && value.id) : !chipText(value))
            return
        focusZone = "metadata"
        Router.checkpoint({
                              "rowKey": metadataPanel.chipKey(row, value)
                          })
        if (kind === "genre" || kind === "studio")
            openNamedCollection(kind, value)
        else if (kind === "person")
            openPerson(value)
    }

    Rectangle {
        anchors.fill: parent
        color: Theme.bg
    }

    // The backdrop's address changes as the route copy gives way to the
    // full item, and a fresh Image is blank until it decodes, so the art
    // blinked off for a frame. The last ready backdrop stays up underneath
    // until its replacement is ready.
    Image {
        id: heldBackdrop
        anchors.fill: parent
        fillMode: Image.PreserveAspectCrop
        visible: !root.showCompactArt && root.backgroundArt.length > 0 && backdrop.status !== Image.Ready
        opacity: status === Image.Ready ? 0.34 : 0
        asynchronous: true
        cache: true
    }

    ArtworkImage {
        id: backdrop
        objectName: "detailBackdrop"
        anchors.fill: parent
        picture: root.showCompactArt ? "" : Artwork.source(root.backgroundArt)
        visible: !root.showCompactArt
        fillMode: Image.PreserveAspectCrop
        opacity: status === Image.Ready ? 0.34 : 0
        asynchronous: true
        cache: true
        onStatusChanged: if (status === Image.Ready)
                             heldBackdrop.source = source
    }

    Rectangle {
        anchors.fill: parent
        visible: !root.showCompactArt
        gradient: Gradient {
            GradientStop {
                position: 0.0
                color: Theme.backdropScrimTop
            }
            GradientStop {
                position: 0.48
                color: Theme.backdropScrimMiddle
            }
            GradientStop {
                position: 1.0
                color: Theme.bg
            }
        }
    }

    Rectangle {
        anchors.fill: parent
        visible: !root.showCompactArt
        gradient: Gradient {
            orientation: Gradient.Horizontal
            GradientStop {
                position: 0.0
                color: Theme.backdropScrimLeft
            }
            GradientStop {
                position: 0.55
                color: Theme.bg
            }
            GradientStop {
                position: 1.0
                color: Theme.backdropScrimRight
            }
        }
    }

    Flickable {
        id: detailsFlick
        anchors.fill: parent
        anchors.bottomMargin: technicalInfoBar.visible && !technicalInfoBar.inline ? technicalInfoBar.height : 0
        contentWidth: width
        contentHeight: Math.max(height, contentColumn.implicitHeight + root.contentMargin)
        clip: true
        boundsBehavior: Flickable.StopAtBounds
        onMovementStarted: root.returnRow = null
        FastWheelHandler {
            flickable: detailsFlick
            onScrolled: root.returnRow = null
        }

        Behavior on contentY {
            enabled: !Theme.reducedMotion
            NumberAnimation {
                duration: 90
                easing.type: Easing.OutCubic
            }
        }

        Item {
            id: contentColumn
            width: detailsFlick.width
            implicitHeight: hero.height + Metrics.sectionGapPx + detailRowsLoader.height
            height: implicitHeight

            Item {
                id: hero
                width: parent.width
                height: Math.max(heroCopy.y + heroCopy.implicitHeight, stillPanel.visible ? stillPanel.y
                                                                                            + stillPanel.height : 0,
                                 compactHeader.visible ? compactHeader.height : 0)

                Item {
                    id: compactHeader
                    objectName: "detailCompactHeader"
                    visible: root.showCompactArt
                    anchors.left: parent.left
                    anchors.right: parent.right
                    anchors.top: parent.top
                    height: root.compactHeaderHeight
                    clip: true

                    Rectangle {
                        anchors.fill: parent
                        color: Theme.bgRaised
                    }

                    Image {
                        id: heldCompactArt
                        anchors.fill: parent
                        fillMode: Image.PreserveAspectCrop
                        visible: root.compactHeaderArt.length > 0 && compactArtImage.status !== Image.Ready
                        asynchronous: true
                        cache: true
                    }

                    ArtworkImage {
                        id: compactArtImage
                        objectName: "detailCompactArt"
                        anchors.fill: parent
                        picture: Artwork.source(root.compactHeaderArt)
                        fillMode: Image.PreserveAspectCrop
                        asynchronous: true
                        cache: true
                        onStatusChanged: if (status === Image.Ready)
                                             heldCompactArt.source = source
                    }

                    Rectangle {
                        anchors.fill: parent
                        gradient: Gradient {
                            GradientStop {
                                position: 0.0
                                color: "transparent"
                            }
                            GradientStop {
                                position: 0.45
                                color: Theme.backdropScrimLeft
                            }
                            GradientStop {
                                position: 0.80
                                color: Theme.backdropScrimMiddle
                            }
                            GradientStop {
                                position: 1.0
                                color: Theme.bg
                            }
                        }
                    }
                }

                ColumnLayout {
                    id: heroCopy
                    objectName: "detailHeroCopy"
                    anchors.left: parent.left
                    anchors.top: parent.top
                    anchors.leftMargin: root.contentMargin
                    anchors.topMargin: root.showCompactArt ? root.compactHeaderHeight + Metrics.scaled(8) : root.compactEpisodicDetail
                                                             ? Math.max(root.smallZoom ? 16 : 12, root.height * (
                                                                            root.smallZoom ? 0.02 : 0.016)) : Math.max(
                                                                   root.smallZoom ? 28 : 22, root.height * (
                                                                       root.smallZoom ? 0.038 : 0.032))
                    width: root.copyWidth
                    spacing: root.compactEpisodicDetail ? 8 : 14

                    Flow {
                        id: breadcrumbFlow
                        Layout.fillWidth: true
                        Layout.leftMargin: -seriesLink.padX
                        visible: root.showSeriesLink || (root.typeText === "Episode" && root.showSeasonLink)
                        spacing: Metrics.scaled(4)

                        DetailLink {
                            id: seriesLink
                            objectName: "detailSeriesLink"
                            label: root.showSeriesLink ? root.seriesTitle : ""
                            headingStyle: false
                            onActivated: root.openSeriesLink()
                        }

                        DetailLink {
                            id: episodeSeasonLink
                            objectName: root.typeText === "Episode" ? "detailSeasonLink" : ""
                            label: root.typeText === "Episode" && root.showSeasonLink ? root.seasonTitleText : ""
                            dropdown: root.seasonEntries.length > 1
                            headingStyle: false
                            onActivated: root.openSeasonLink()
                        }
                    }

                    DetailLink {
                        id: seasonHeadingLink
                        objectName: root.typeText === "Season" ? "detailSeasonLink" : ""
                        Layout.leftMargin: -padX
                        visible: root.showSeasonHeadingLink
                        label: visible ? root.seasonTitleText : ""
                        dropdown: true
                        headingStyle: true
                        onActivated: root.openSeasonLink()
                    }

                    AppText {
                        id: detailTitle
                        objectName: "detailTitle"
                        Layout.fillWidth: true
                        visible: root.typeText !== "Season" || !seasonHeadingLink.visible
                        text: root.typeText === "Season" ? root.seasonTitleText : root.typeText === "Episode" && root.episodeRangeLabel(
                                                               ).length > 0 ? root.episodeRangeLabel() + " "
                                                                              + root.titleText : root.titleText
                        font.pixelSize: root.detailTitlePx
                        font.weight: Font.DemiBold
                        wrapMode: Text.Wrap
                        maximumLineCount: root.typeText === "Season" ? 2 : root.wideLane ? 4 : 3
                        elide: Text.ElideRight
                        lineHeight: 0.96
                    }

                    TechMetadataLine {
                        Layout.fillWidth: true
                        visible: root.metadataLine().length > 0
                        metadata: root.metadataLine()
                    }

                    // The overview, or the space held for it. The slot keeps the
                    // tallest height it has held for this item, so a shorter or
                    // missing overview leaves room instead of pulling the
                    // actions up under the eye.
                    Item {
                        id: overviewSlot
                        readonly property real contentHeight: root.overviewText.length > 0
                                                              ? overviewLabel.implicitHeight :
                                                                root.overviewPlaceholderShown
                                                                ? overviewProbe.implicitHeight : 0
                        Layout.fillWidth: true
                        Layout.topMargin: root.compactEpisodicDetail ? 2 : 8
                        Layout.preferredHeight: Math.max(contentHeight, root.heldOverviewHeight)
                        visible: Layout.preferredHeight > 0
                        onContentHeightChanged: if (root.overviewPlaceholderShown)
                                                    root.heldOverviewHeight = Math.max(root.heldOverviewHeight,
                                                                                       contentHeight)

                        AppText {
                            id: overviewLabel
                            width: parent.width
                            visible: root.overviewText.length > 0
                            text: root.overviewText
                            color: Theme.textSecondary
                            wrapMode: Text.Wrap
                            font.pixelSize: Metrics.bodySizePx + 1
                            lineHeight: 1.18
                            maximumLineCount: root.compactEpisodicDetail ? (root.typeText === "Season" ? 3 : 4) : 5
                            elide: Text.ElideRight
                        }

                        // Same face and line height as the overview, so the bars
                        // take exactly the lines they stand in for.
                        AppText {
                            id: overviewProbe
                            visible: false
                            text: root.compactEpisodicDetail ? "A\nA" : "A\nA\nA"
                            font.pixelSize: Metrics.bodySizePx + 1
                            lineHeight: 1.18
                        }

                        Item {
                            id: overviewPlaceholder
                            width: parent.width
                            height: overviewProbe.implicitHeight
                            visible: root.overviewPlaceholderShown
                            Accessible.ignored: true

                            Repeater {
                                model: root.compactEpisodicDetail ? 2 : 3
                                delegate: Rectangle {
                                    required property int index
                                    readonly property real line: overviewPlaceholder.height / (
                                                                     root.compactEpisodicDetail ? 2 : 3)
                                    y: index * line + line * 0.18
                                    width: overviewPlaceholder.width * (index === (root.compactEpisodicDetail ? 1 : 2)
                                                                        ? 0.62 : 0.96)
                                    height: line * 0.64
                                    radius: Theme.radiusSmall
                                    color: Theme.bgHover
                                    opacity: 0.8
                                }
                            }
                        }
                    }

                    // A title its source only lists: why there is no Play,
                    // and what can be done instead.
                    ColumnLayout {
                        objectName: "detailLookupReason"
                        Layout.fillWidth: true
                        Layout.topMargin: root.compactEpisodicDetail ? 8 : 18
                        visible: root.lookupOnly
                        spacing: Metrics.scaled(12)

                        IssueLine {
                            objectName: "detailLookupIssue"
                            Layout.fillWidth: true
                            issue: root.lookupLine
                            inline: false
                        }

                        IssueLine {
                            objectName: "detailLookupAccountIssue"
                            Layout.fillWidth: true
                            visible: root.lookupAccountIssue !== null
                            issue: root.lookupAccountIssue || ({})
                            inline: false
                        }

                        Flow {
                            Layout.fillWidth: true
                            spacing: Metrics.scaled(10)
                            // A hidden parent makes both children effectively invisible.
                            visible: lookupFixAction.offered || lookupOtherAction.offered

                            DetailAction {
                                id: lookupOtherAction
                                objectName: "detailLookupOtherSource"
                                iconName: starting ? "" : "play_arrow"
                                label: qsTr("Play from %1").arg(String(root.otherSource.name || ""))
                                primary: true
                                readonly property bool offered: root.lookupOnly && String(root.otherSource.itemId
                                                                                          || "").length > 0
                                visible: offered
                                enabledButton: visible && !App.busy
                                starting: root.playStarting && root.pressedAction === lookupOtherAction
                                focus: root.routeActive && root.focusZone === "actions" && root.actionIndex === 0
                                       && Metrics.keyboardFocusActive && visible
                                onActivated: root.playOtherCopy()
                            }

                            DetailAction {
                                id: lookupFixAction
                                objectName: "detailLookupAction"
                                label: String(root.lookupAccountIssue && root.lookupAccountIssue.actionLabel || "")
                                primary: !lookupOtherAction.visible
                                readonly property bool offered: root.lookupOnly && String(root.lookupAccountIssue
                                                                                          && root.lookupAccountIssue.action
                                                                                          || "").length > 0
                                visible: offered
                                focus: root.routeActive && root.focusZone === "actions" && root.actionIndex === 0
                                       && Metrics.keyboardFocusActive && visible && !lookupOtherAction.visible
                                onActivated: root.runIssueAction(root.lookupAccountIssue, false)
                            }
                        }
                    }

                    Flow {
                        id: actionRow
                        Layout.fillWidth: true
                        Layout.minimumWidth: 0
                        Layout.topMargin: root.lookupOnly ? 4 : root.compactEpisodicDetail ? 8 : 18
                        spacing: Metrics.scaled(10)

                        // On a phone the icons stand beside Play, or under it
                        // where it has no room, and the longer actions last.
                        Flow {
                            id: playLine
                            readonly property real besideIcons: width - iconActions.width - spacing
                            width: Metrics.sheetMenus ? actionRow.width : primaryAction.width
                            spacing: actionRow.spacing

                            DetailAction {
                                id: primaryAction
                                Binding on width {
                                    when: Metrics.sheetMenus
                                    value: playLine.besideIcons >= primaryAction.implicitWidth ? playLine.besideIcons :
                                                                                                 playLine.width
                                }
                                captionObjectName: root.routeActive ? "detailPrimaryCaption" : ""
                                objectName: "detailPrimaryAction"
                                iconName: starting ? "" : "play_arrow"
                                label: root.primaryLabel()
                                primary: true
                                visible: root.showPrimaryAction && !root.lookupOnly
                                enabledButton: visible && !App.busy
                                starting: root.playStarting && root.pressedAction === primaryAction
                                // Cold route activation can select Play before it is
                                // enabled. Keep its local focus aligned with the
                                // action Enter will activate once loading finishes.
                                focus: root.routeActive && root.focusZone === "actions" && root.actionIndex === 0
                                       && Metrics.keyboardFocusActive && enabled
                                onActivated: root.activatePrimary(false)
                            }
                        }

                        DetailAction {
                            id: restartAction
                            objectName: "detailRestartAction"
                            iconName: starting ? "" : "replay"
                            label: qsTr("Start from beginning")
                            visible: !root.canPlayEpisodicContainer && root.showPrimaryAction && root.hasProgress &&
                                     !root.lookupOnly
                            enabledButton: visible && !App.busy
                            starting: root.playStarting && root.pressedAction === restartAction
                            onActivated: root.activatePrimary(true)
                        }

                        DetailAction {
                            id: sourceAction
                            objectName: "detailSourceAction"
                            iconName: starting ? "" : "dns"
                            starting: root.playStarting && root.pressedAction === sourceAction
                            label: !root.chooseSource ? qsTr("Choose version") : root.sourceEntries.length > 0 ? qsTr(
                                                                                                                     "Play from %1").arg(
                                                                                                                     root.sourceEntries[0].label) :
                                                                                                                 ""
                            visible: (root.chooseSource || root.versions.length > 0) && root.showPrimaryAction
                            enabledButton: visible && !App.busy
                            onActivated: root.openSourcePicker(false, sourceAction)
                        }

                        DetailAction {
                            id: playNextAction
                            objectName: "detailPlayNextAction"
                            iconName: "playlist_play"
                            label: qsTr("Play next")
                            visible: root.canQueue
                            onActivated: ItemActivation.queue(App, root.item, true, root.seriesIdText)
                        }

                        DetailAction {
                            id: addToQueueAction
                            objectName: "detailAddToQueueAction"
                            iconName: "playlist_add"
                            label: qsTr("Add to queue")
                            visible: root.canQueue
                            onActivated: ItemActivation.queue(App, root.item, false, root.seriesIdText)
                        }

                        // One piece, so that none of them wraps alone.
                        Row {
                            id: iconActions
                            parent: Metrics.sheetMenus ? playLine : actionRow
                            spacing: Metrics.sheetMenus ? 0 : actionRow.spacing

                            IconAction {
                                id: playedAction
                                objectName: "detailPlayedAction"
                                iconName: root.watchActions[0].icon
                                label: root.watchActions[0].label
                                checked: root.watchActions[0].checked
                                visible: root.canMarkWatched && String(root.item.movieId || "").length > 0
                                enabledButton: visible && Boolean(root.item.movieId)
                                onActivated: ItemActivation.mark(root.item, "played", ItemState)
                            }

                            IconAction {
                                id: favoriteAction
                                iconName: root.favoriteState ? "favorite" : "favorite_border"
                                label: root.favoriteState ? qsTr("Remove favourite") : qsTr("Add favourite")
                                checked: root.favoriteState
                                enabledButton: Boolean(root.item.movieId)
                                onActivated: root.toggleFavorite()
                            }

                            IconAction {
                                id: downloadAction
                                objectName: "detailDownloadAction"
                                iconName: DownloadStatus.icon(root.downloadJob)
                                label: root.item.itemType === "Season" ? qsTr("Download season") : DownloadStatus.label(
                                                                             root.downloadJob)
                                checked: DownloadStatus.phase(root.downloadJob) === "done"
                                Binding on iconColor {
                                    when: DownloadStatus.phase(root.downloadJob) === "failed"
                                    value: Theme.errorText
                                }
                                visible: root.showDownload
                                onActivated: root.activateDownload()
                            }

                            IconAction {
                                id: menuAction
                                iconName: "more_horiz"
                                label: qsTr("More")
                                checked: root.overflowOpen
                                visible: String(root.item.movieId || "").length > 0
                                enabledButton: Boolean(root.item.movieId)
                                onActivated: root.toggleOverflow()
                            }
                        }
                    }

                    // The last Play of this title that could not start, and
                    // its fix under it, until it no longer holds.
                    ColumnLayout {
                        objectName: "detailPlayProblem"
                        Layout.fillWidth: true
                        visible: root.playProblem !== null && !root.lookupOnly
                        spacing: Metrics.scaled(10)

                        IssueLine {
                            objectName: "detailPlayProblemIssue"
                            Layout.fillWidth: true
                            issue: root.playProblemLine
                            inline: true
                        }

                        DetailAction {
                            id: problemFixAction
                            objectName: "detailPlayProblemAction"
                            label: String(root.playProblemLine.actionLabel || "")
                            visible: root.playProblem !== null && !root.lookupOnly && String(
                                         root.playProblemLine.action || "").length > 0
                            enabledButton: visible && !App.busy
                            onActivated: root.runIssueAction(root.playProblem.issue, true)
                        }
                    }

                    SecondaryText {
                        objectName: "detailPlaysFromDevice"
                        Layout.fillWidth: true
                        visible: text.length > 0
                        text: {
                            const parts = []
                            if ((!stillPanel.visible || root.playsFromDevice) && root.hasProgress && root.remainingText(
                                        ))
                                parts.push(root.progressText(), root.remainingText())
                            if (root.playsFromDevice)
                                parts.push(qsTr("Plays from this device"))
                            return parts.join(" / ")
                        }
                        wrapMode: Text.WordWrap
                        color: Theme.textMuted
                        font.pixelSize: Metrics.metaSizePx
                    }

                    Item {
                        id: technicalInfoSlot
                        Layout.fillWidth: true
                        Layout.preferredHeight: technicalInfoBar.implicitHeight
                        visible: technicalInfoBar.inline && root.technicalInfo !== null && Theme.technicalMetadataMode
                                 !== "Hidden" && technicalInfoBar.hasContent
                    }

                    // The credits panel, or the space held for it.
                    Item {
                        id: creditsSlot
                        readonly property real contentHeight: metadataPanel.hasRows ? metadataPanel.implicitHeight :
                                                                                      root.creditsPlaceholderShown
                                                                                      ? metadataPlaceholder.height : 0
                        Layout.fillWidth: true
                        Layout.topMargin: root.compactEpisodicDetail ? 12 : 28
                        Layout.preferredHeight: Math.max(contentHeight, root.heldCreditsHeight)
                        visible: Layout.preferredHeight > 0
                        onContentHeightChanged: if (root.creditsPlaceholderShown)
                                                    root.heldCreditsHeight = Math.max(root.heldCreditsHeight,
                                                                                      contentHeight)

                        Surface {
                            id: metadataPlaceholder
                            width: parent.width
                            readonly property int rowCount: Math.max(1, root.expectedLayout.credits)
                            // Measured, not guessed: a few pixels per row adds up
                            // to a visible nudge when four credit rows arrive.
                            readonly property int rowHeight: chipProbe.implicitHeight
                            readonly property int rowGap: metadataPanel.touchRowPx > 0 ? metadataPanel.touchRowPx
                                                                                         - rowHeight : 12
                            readonly property real padding: metadataPanel.marginPx + (metadataPanel.touchRowPx > 0
                                                                                      ? rowGap / 2
                                                                                        - metadataPanel.touchSlackPx :
                                                                                        0)
                            height: rowCount * rowHeight + (rowCount - 1) * rowGap + padding * 2
                            visible: root.creditsPlaceholderShown
                            baseColor: Theme.floatingPanel
                            radius: Theme.radiusPanel
                            Accessible.ignored: true

                            MetadataChip {
                                id: chipProbe
                                visible: false
                                text: "Ag"
                            }

                            Column {
                                anchors.fill: parent
                                anchors.margins: metadataPlaceholder.padding
                                spacing: metadataPlaceholder.rowGap
                                Repeater {
                                    model: metadataPlaceholder.rowCount
                                    delegate: Row {
                                        spacing: 16
                                        Rectangle {
                                            width: 72
                                            height: metadataPlaceholder.rowHeight
                                            radius: Theme.radiusSmall
                                            color: Theme.bgHover
                                        }
                                        Rectangle {
                                            width: Metrics.scaled(240)
                                            height: metadataPlaceholder.rowHeight
                                            radius: Theme.radiusSmall
                                            color: Theme.bgHover
                                        }
                                    }
                                }
                            }
                        }

                        MetadataPanel {
                            id: metadataPanel
                            rows: root.compactEpisodicDetail ? root.metadataRows.slice(0, 2) : root.metadataRows
                            onActivated: (row, value) => root.activateMetadata(row, value)
                            onRowsChanged: if (root.activeFocus && root.focusZone === "actions")
                                               root.focusReturnChip()
                            onLeaveUp: root.focusActionRow()
                            onLeaveDown: repeat => root.moveFocusZone(1, repeat)
                        }
                    }
                }

                Item {
                    id: stillPanel
                    objectName: "detailStillPanel"
                    visible: root.showSideArt
                    // The picture ends at the page margin, as the rows under it
                    // and the bar above it do, however wide the window is.
                    x: Math.max(heroCopy.x + heroCopy.width + root.sideArtGap, parent.width - root.contentMargin
                                - root.sideArtWidth)
                    anchors.top: heroCopy.top
                    width: Math.max(0, Math.min(root.sideArtWidth, parent.width - x - root.contentMargin))
                    height: stillCard.height + (root.hasProgress ? 46 : 0)

                    ImageCard {
                        id: stillCard
                        objectName: "detailStillCard"
                        anchors.left: parent.left
                        anchors.right: parent.right
                        anchors.top: parent.top
                        height: root.albumDetail ? width : root.stillArtIsPoster ? Math.round(width * 1.5) : Math.round(
                                                                                       width * 9 / 16)
                        imageUrl: root.stillArt
                        fallbackText: root.typeLabel
                    }

                    Rectangle {
                        anchors.left: stillCard.left
                        anchors.right: stillCard.right
                        anchors.bottom: stillCard.bottom
                        height: 5
                        visible: root.hasProgress
                        color: Theme.border
                        Rectangle {
                            anchors.left: parent.left
                            anchors.top: parent.top
                            anchors.bottom: parent.bottom
                            width: parent.width * Math.max(0, Math.min(1, root.item.progress || 0))
                            color: Theme.accent
                        }
                    }

                    RowLayout {
                        anchors.left: parent.left
                        anchors.right: parent.right
                        anchors.top: stillCard.bottom
                        anchors.topMargin: 12
                        visible: root.hasProgress && !root.playsFromDevice

                        SecondaryText {
                            Layout.fillWidth: true
                            text: root.progressText()
                            color: Theme.textMuted
                            font.pixelSize: Metrics.metaSizePx
                            elide: Text.ElideRight
                        }
                        SecondaryText {
                            text: root.remainingText()
                            color: Theme.textMuted
                            font.pixelSize: Metrics.metaSizePx
                        }
                    }
                }
            }

            Loader {
                id: detailRowsLoader
                y: hero.height + Metrics.sectionGapPx
                width: parent.width
                property bool forced: false
                readonly property int estimatedRowHeight: Math.round(root.rowPosterWidth * 1.5) + Metrics.scaled(94)
                readonly property int estimatedRows: Number(root.showContextRow || root.reserveContextRow) + Number(
                                                         root.showPeopleRow) + Number(root.showSimilarRow) + Number(
                                                         root.trailerCount > 0) + Number(root.extraCount > 0)
                active: forced || root.focusInOtherRow || detailsFlick.contentY + root.height * 1.5 >= y
                // zoneTarget() needs the rows to exist synchronously when it
                // forces them for focus; flipping asynchronous off completes
                // a pending incubation in place.
                asynchronous: !forced
                height: status === Loader.Ready && item ? item.implicitHeight : estimatedRows * estimatedRowHeight

                sourceComponent: Item {
                    id: detailRowsArea
                    readonly property var contextRow: root.albumDetail ? albumTracksItem : contextRowItem
                    property alias peopleRow: peopleRowItem
                    property alias trailersRow: trailersRowItem
                    property alias extrasRow: extrasRowItem
                    property alias similarRow: similarRowItem
                    readonly property Item activeContextSection: root.albumDetail ? albumTracksItem : contextRowItem
                    readonly property int rowSpacing: Metrics.sectionGapPx
                    readonly property int visibleRowCount: (activeContextSection.visible ? 1 : 0) + (
                                                               peopleRowItem.visible ? 1 : 0) + (similarRowItem.visible
                                                                                                 ? 1 : 0) + (
                                                               trailersRowItem.visible ? 1 : 0) + (
                                                               extrasRowItem.visible ? 1 : 0)
                    readonly property int rowsHeight: (activeContextSection.visible ? activeContextSection.height : 0)
                                                      + peopleRowItem.height + trailersRowItem.height
                                                      + extrasRowItem.height + similarRowItem.height + Math.max(0,
                                                                                                                visibleRowCount
                                                                                                                - 1) * rowSpacing
                    readonly property int contextY: 0
                    readonly property int peopleY: contextY + (activeContextSection.visible
                                                               ? activeContextSection.height + rowSpacing : 0)
                    readonly property int trailersY: peopleY + (peopleRowItem.visible ? peopleRowItem.height + rowSpacing :
                                                                                        0)
                    readonly property int extrasY: trailersY + (trailersRowItem.visible ? trailersRowItem.height + rowSpacing :
                                                                                          0)
                    readonly property int similarY: extrasY + (extrasRowItem.visible ? extrasRowItem.height + rowSpacing :
                                                                                       0)
                    implicitHeight: rowsHeight + root.contentMargin

                    MediaRow {
                        id: contextRowItem
                        anchors.left: parent.left
                        anchors.right: parent.right
                        anchors.leftMargin: root.contentMargin
                        anchors.rightMargin: root.contentMargin
                        y: detailRowsArea.contextY
                        title: root.contextRowTitle()
                        model: root.albumDetail ? null : Content.detailSeasons
                        shell: root.shell
                        cardWidth: root.contextPosterCards ? root.rowPosterWidth : root.rowLandscapeWidth
                        cardKind: root.contextPosterCards ? "poster" : "landscape"
                        cardGap: root.rowGap
                        allowTrailingSpace: root.compactEpisodicDetail
                        onWidthChanged: Qt.callLater(root.positionContextRow)
                        readonly property int lastVisibleIndex: Math.ceil((contentX + width) / (cardWidth + cardGap))
                        function loadNear() {
                            if (!root.albumDetail && count > 0)
                                Content.loadDetailRowsNear(lastVisibleIndex)
                        }
                        onLastVisibleIndexChanged: loadNear()
                        onCountChanged: loadNear()
                        enabledRow: !root.albumDetail && root.showContextRow
                        reserveWhenEmpty: !root.albumDetail && root.reserveContextRow
                        loading: !root.albumDetail && root.reserveContextRow
                        emptyText: root.typeText === "Series" ? qsTr("Loading seasons…") : (root.typeText === "BoxSet"
                                                                                            ? qsTr("Loading collection…") :
                                                                                              qsTr("Loading episodes…"))
                        useSeriesPoster: root.typeText === "Series"
                        preferEpisodeTitle: !root.contextPosterCards
                        onCurrentIndexChanged: {
                            if (!root.albumDetail)
                                root.contextRowIndex = currentIndex
                        }
                        Component.onCompleted: {
                            if (!root.albumDetail && root.contextRowIndex > 0)
                                currentIndex = root.contextRowIndex
                        }
                        onActiveFocusChanged: {
                            if (activeFocus)
                                root.focusZone = "context"
                        }
                        onHeldChanged: if (held)
                                           root.returnRow = null
                        onPointerSelected: root.focusZone = "context"
                        onActivated: index => root.openContextItem(index)
                    }

                    FocusScope {
                        id: albumTracksItem
                        objectName: "albumTracksSection"
                        anchors.left: parent.left
                        anchors.right: parent.right
                        anchors.leftMargin: root.contentMargin
                        anchors.rightMargin: root.contentMargin
                        y: detailRowsArea.contextY
                        visible: root.albumDetail && root.showContextRow
                        height: visible ? tracksColumn.implicitHeight : 0
                        implicitHeight: height

                        property int currentIndex: 0
                        readonly property int count: root.contextCount
                        readonly property int rowHeight: Math.max(Metrics.controlHeightPx, Metrics.scaled(44)
                                                                  + Metrics.scaled(14))
                        readonly property int rowSpacing: Metrics.scaled(4)
                        readonly property int rowStride: rowHeight + rowSpacing
                        readonly property int totalListHeight: count > 0 ? count * rowHeight + (count - 1) * rowSpacing :
                                                                           0
                        readonly property real listTopInFlick: detailRowsLoader.y + detailRowsArea.contextY
                                                               + trackListArea.y
                        // TODO(ui): contentY drives this hand-made row pool, so every pooled row re-evaluates on each
                        // scrolled pixel; measure frame time on a 40-track album against a reusing ListView.
                        readonly property real viewTop: detailsFlick.contentY - listTopInFlick
                        readonly property real viewBottom: viewTop + Math.max(rowStride, root.height)
                        readonly property int windowBuffer: 3
                        readonly property int rawFirst: Math.floor(viewTop / Math.max(1, rowStride)) - windowBuffer
                        readonly property int rawLast: Math.ceil(viewBottom / Math.max(1, rowStride)) + windowBuffer
                        readonly property bool hasVisibleWindow: root.albumDetail && count > 0 && rawLast >= 0
                                                                 && rawFirst < count
                        readonly property int windowFirst: hasVisibleWindow ? Math.max(0, rawFirst) : 0
                        readonly property int windowLast: hasVisibleWindow ? Math.min(count - 1, rawLast) : -1
                        readonly property int maxPoolSize: Math.ceil(Math.max(rowStride, root.height) / Math.max(1,
                                                                                                                 rowStride))
                                                           + windowBuffer * 2 + 2
                        readonly property int poolSize: hasVisibleWindow ? Math.min(count, maxPoolSize) : 0

                        onWindowLastChanged: if (windowLast >= 0)
                                                 Content.loadDetailRowsNear(windowLast)

                        // A new lane or text size moves every row under a fixed scroll position.
                        onRowStrideChanged: keepFocusedRowInView()
                        onListTopInFlickChanged: keepFocusedRowInView()

                        function keepFocusedRowInView() {
                            if (activeFocus && Metrics.keyboardFocusActive)
                                Qt.callLater(albumTracksItem.positionCurrentTrackRow)
                        }
                        onCurrentIndexChanged: {
                            if (root.albumDetail)
                                root.contextRowIndex = currentIndex
                        }
                        Component.onCompleted: {
                            if (root.albumDetail && root.contextRowIndex > 0)
                                currentIndex = root.contextRowIndex
                        }

                        function rowItemAt(index) {
                            if (index < windowFirst || index > windowLast || poolSize <= 0)
                                return null
                            const item = trackRepeater.itemAt(index % poolSize)
                            return item && item.trackIndex === index ? item : null
                        }

                        function positionCurrentTrackRow() {
                            if (!detailsFlick || !detailsFlick.contentItem || !albumTracksItem.visible
                                    || root.focusZone !== "context")
                                return
                            if (currentIndex < 0 || currentIndex >= count)
                                return
                            const listTop = trackListArea.mapToItem(detailsFlick.contentItem, 0, 0).y
                            const rowTop = listTop + currentIndex * rowStride
                            const rowBottom = rowTop + rowHeight
                            const headerTop = albumTracksItem.mapToItem(detailsFlick.contentItem, 0, 0).y
                            const margin = Math.min(Metrics.scaled(24), detailsFlick.height * 0.1)
                            const includeHeader = currentIndex === 0 && (rowBottom - headerTop) <= Math.max(0,
                                                                                                            detailsFlick.height
                                                                                                            - margin
                                                                                                            * 2)
                            const targetTop = includeHeader ? headerTop : rowTop
                            const maxY = Math.max(0, detailsFlick.contentHeight - detailsFlick.height)
                            if (targetTop < detailsFlick.contentY + margin)
                                detailsFlick.contentY = Math.max(0, targetTop - margin)
                            else if (rowBottom > detailsFlick.contentY + detailsFlick.height - margin)
                                detailsFlick.contentY = Math.min(maxY, rowBottom - detailsFlick.height + margin)
                        }

                        function focusList() {
                            if (count <= 0)
                                return false
                            currentIndex = Math.max(0, Math.min(currentIndex, count - 1))
                            InputKeys.focus(albumTracksItem)
                            positionCurrentTrackRow()
                            Qt.callLater(albumTracksItem.positionCurrentTrackRow)
                            return true
                        }

                        function positionIndexAtStart() {
                            return true
                        }

                        function routeKey(key, phase, repeat) {
                            if (phase === "release")
                                return true
                            if (key === Qt.Key_Up) {
                                if (currentIndex > 0) {
                                    currentIndex -= 1
                                    positionCurrentTrackRow()
                                    Qt.callLater(albumTracksItem.positionCurrentTrackRow)
                                    return true
                                }
                                return root.moveFocusZone(-1)
                            }
                            if (key === Qt.Key_Down) {
                                if (currentIndex + 1 < count) {
                                    currentIndex += 1
                                    positionCurrentTrackRow()
                                    Qt.callLater(albumTracksItem.positionCurrentTrackRow)
                                    return true
                                }
                                return root.moveFocusZone(1, repeat)
                            }
                            return InputKeys.isHorizontal(key)
                        }

                        function activate() {
                            if (currentIndex >= 0 && currentIndex < count)
                                root.openContextItem(currentIndex)
                        }

                        function longPress() {
                            if (currentIndex < 0 || currentIndex >= count || !root.shell)
                                return false
                            const track = root.contextTrackAt(currentIndex)
                            return Boolean(root.shell.openItemMenu(track, rowItemAt(currentIndex) || albumTracksItem, {
                                                                       "model": Content.detailSeasons,
                                                                       "index": currentIndex,
                                                                       "source": "album",
                                                                       "returnRoute": root.detailsReturnRoute,
                                                                       "deferBackdropDismissal": true
                                                                   }))
                        }

                        Item {
                            id: tracksColumn
                            readonly property int gap: Metrics.scaled(10)
                            width: parent.width
                            implicitHeight: tracksHeader.height + (root.contextCount > 0 ? gap
                                                                                           + albumTracksItem.totalListHeight :
                                                                                           root.reserveContextRow ? gap
                                                                                                                    + tracksLoadingLabel.implicitHeight :
                                                                                                                    0)
                            height: implicitHeight

                            SectionHeader {
                                id: tracksHeader
                                width: parent.width
                                height: Metrics.scaled(44)
                                title: root.contextRowTitle()
                            }

                            SecondaryText {
                                id: tracksLoadingLabel
                                width: parent.width
                                y: tracksHeader.height + tracksColumn.gap
                                visible: root.contextCount === 0 && root.reserveContextRow
                                text: qsTr("Loading tracks…")
                                color: Theme.textMuted
                                font.pixelSize: Metrics.bodySizePx
                            }

                            Item {
                                id: trackListArea
                                ReaderView {
                                    id: reader
                                    content: trackListArea
                                }
                                width: parent.width
                                y: tracksHeader.height + tracksColumn.gap
                                height: albumTracksItem.totalListHeight
                                visible: root.contextCount > 0

                                Repeater {
                                    id: trackRepeater
                                    model: albumTracksItem.poolSize

                                    delegate: MediaListRow {
                                        id: trackRow
                                        objectName: "albumTrackRow"
                                        required property int index
                                        readonly property int slotCount: Math.max(1, albumTracksItem.poolSize)
                                        readonly property int trackIndex: {
                                            const first = albumTracksItem.windowFirst
                                            const offset = ((index - (first % slotCount)) + slotCount) % slotCount
                                            return first + offset
                                        }
                                        readonly property bool inWindow: trackIndex >= albumTracksItem.windowFirst
                                                                         && trackIndex <= albumTracksItem.windowLast
                                        readonly property var trackItem: inWindow ? root.contextTrackAt(trackIndex) : (
                                                                                        {})

                                        visible: inWindow
                                        x: 0
                                        y: inWindow ? trackIndex * albumTracksItem.rowStride : 0
                                        width: trackListArea.width
                                        height: albumTracksItem.rowHeight
                                        item: trackItem
                                        readerActive: reader.active
                                        downloadMark: root.shell && root.shell.downloadMark ? root.shell.downloadMark(
                                                                                                  trackItem
                                                                                                  && trackItem.movieId) :
                                                                                              ""
                                        kind: "square"
                                        leadingText: inWindow ? root.trackNumberText(trackItem, trackIndex) : ""
                                        leadingWidth: root.albumHasMultipleDiscs ? Metrics.scaled(40) : Metrics.scaled(
                                                                                       26)
                                        subtitleOverride: inWindow ? root.trackArtistText(trackItem) : ""
                                        trailingText: inWindow ? ItemTypes.durationText(trackItem
                                                                                        && trackItem.runtimeTicks) : ""
                                        suppressDefaultSubtitle: true
                                        fallbackIcon: "music_note"
                                        highlighted: inWindow && Metrics.keyboardFocusActive
                                                     && albumTracksItem.activeFocus && albumTracksItem.currentIndex
                                                     === trackIndex
                                        onActivated: {
                                            if (!inWindow)
                                                return
                                            root.focusZone = "context"
                                            albumTracksItem.currentIndex = trackIndex
                                            root.openContextItem(trackIndex)
                                        }
                                    }
                                }
                            }
                        }
                    }

                    MediaRow {
                        id: peopleRowItem
                        anchors.left: parent.left
                        anchors.right: parent.right
                        anchors.leftMargin: root.contentMargin
                        anchors.rightMargin: root.contentMargin
                        y: detailRowsArea.peopleY
                        title: qsTr("Cast & crew")
                        model: root.people
                        shell: root.shell
                        cardKind: "person"
                        cardWidth: root.rowPosterWidth
                        cardGap: root.rowGap
                        enabledRow: root.showPeopleRow
                        reserveWhenEmpty: root.reservePeopleRow
                        onActiveFocusChanged: {
                            if (activeFocus)
                                root.focusZone = "people"
                        }
                        onPointerSelected: root.focusZone = "people"
                        onActivated: (index, person) => root.openPerson(person)
                    }

                    MediaRow {
                        id: trailersRowItem
                        anchors.left: parent.left
                        anchors.right: parent.right
                        anchors.leftMargin: root.contentMargin
                        anchors.rightMargin: root.contentMargin
                        y: detailRowsArea.trailersY
                        title: qsTr("Trailers")
                        model: Content.detailTrailers
                        shell: root.shell
                        cardKind: "landscape"
                        cardWidth: root.rowLandscapeWidth
                        cardGap: root.rowGap
                        enabledRow: root.trailerCount > 0
                        onCurrentIndexChanged: root.trailersRowIndex = currentIndex
                        Component.onCompleted: if (root.trailersRowIndex >= 0)
                                                   currentIndex = root.trailersRowIndex
                        onActiveFocusChanged: {
                            if (activeFocus)
                                root.focusZone = "trailers"
                        }
                        onActivated: index => root.playRelatedMedia(Content.detailTrailers, index)
                    }

                    MediaRow {
                        id: extrasRowItem
                        anchors.left: parent.left
                        anchors.right: parent.right
                        anchors.leftMargin: root.contentMargin
                        anchors.rightMargin: root.contentMargin
                        y: detailRowsArea.extrasY
                        title: qsTr("Extras")
                        model: Content.detailExtras
                        shell: root.shell
                        cardKind: "landscape"
                        cardWidth: root.rowLandscapeWidth
                        cardGap: root.rowGap
                        enabledRow: root.extraCount > 0
                        onCurrentIndexChanged: root.extrasRowIndex = currentIndex
                        Component.onCompleted: if (root.extrasRowIndex >= 0)
                                                   currentIndex = root.extrasRowIndex
                        onActiveFocusChanged: {
                            if (activeFocus)
                                root.focusZone = "extras"
                        }
                        onActivated: index => root.playRelatedMedia(Content.detailExtras, index)
                    }

                    MediaRow {
                        id: similarRowItem
                        objectName: "detailSimilarRow"
                        anchors.left: parent.left
                        anchors.right: parent.right
                        anchors.leftMargin: root.contentMargin
                        anchors.rightMargin: root.contentMargin
                        y: detailRowsArea.similarY
                        title: qsTr("More like this")
                        model: Content.detailSimilarItems
                        shell: root.shell
                        cardWidth: root.typeText === "Episode" ? root.rowLandscapeWidth : root.rowPosterWidth
                        cardKind: root.typeText === "Episode" ? "landscape" : "poster"
                        cardGap: root.rowGap
                        enabledRow: root.showSimilarRow
                        reserveWhenEmpty: root.reserveSimilarRow
                        useSeriesPoster: root.typeText !== "Episode"
                        preferEpisodeTitle: root.typeText === "Episode"
                        onCurrentIndexChanged: root.similarRowIndex = currentIndex
                        Component.onCompleted: if (root.similarRowIndex > 0)
                                                   currentIndex = root.similarRowIndex
                        onActiveFocusChanged: {
                            if (activeFocus)
                                root.focusZone = "similar"
                        }
                        onPointerSelected: root.focusZone = "similar"
                        onActivated: index => root.openSimilarItem(index)
                    }
                }
            }
        }

        TouchScroll {
            view: detailsFlick
        }
    }

    TechnicalDetailsBar {
        id: technicalInfoBar
        objectName: "detailTechnicalBar"
        // On a handset it scrolls with the page instead of lying over it.
        readonly property bool inline: Metrics.mobileLayout
        parent: inline ? technicalInfoSlot : root
        visible: root.technicalInfo !== null && Theme.technicalMetadataMode !== "Hidden" && hasContent
        anchors.right: inline ? undefined : parent.right
        anchors.bottom: parent.bottom
        width: inline ? Math.min(parent.width, implicitWidth) : Math.max(0, parent.width - root.contentMargin)
        height: implicitHeight
        rightInset: inline ? 0 : Metrics.scaled(12)
        wrap: true
        leading: inline
        info: root.technicalInfo
        z: 18
    }

    MouseArea {
        anchors.fill: parent
        visible: root.overflowOpen
        z: 39
        onClicked: root.closeOverflow()
    }

    PopupMenuPanel {
        id: overflowMenu
        width: Math.min(Metrics.scaled(292), root.width - root.contentMargin * 2)
        x: Math.max(root.contentMargin, Math.min(root.width - width - root.contentMargin, root.overflowAnchorPoint.x
                                                 - width / 2))
        y: root.overflowAnchorPoint.y + Metrics.scaled(8)
        open: root.overflowOpen
        openHeight: menuColumn.implicitHeight + Metrics.scaled(14)
        z: 40
        scroller: overflowFlick
        onSheetDismissed: root.closeOverflow()

        // Large text in a short window makes more menu than a sheet can show.
        Flickable {
            id: overflowFlick
            objectName: "detailOverflowScroller"
            anchors.fill: parent
            anchors.margins: Metrics.scaled(7)
            contentHeight: menuColumn.implicitHeight
            interactive: contentHeight > height
            clip: interactive

            TouchScroll {
                view: overflowFlick
            }

            Column {
                id: menuColumn
                width: overflowFlick.width

                Repeater {
                    id: watchOptions
                    model: root.overflowOpen && root.canMarkWatched && root.item.movieId ? root.watchActions : []
                    delegate: MenuOption {
                        required property var modelData
                        iconName: modelData.icon
                        label: modelData.label
                        onActivated: {
                            const action = modelData.action
                            root.closeOverflow()
                            if (action === "series")
                                root.openSeriesLink()
                            else
                                ItemActivation.mark(root.item, action, ItemState)
                        }
                    }
                }

                MenuOption {
                    id: playAllOption
                    visible: root.showContextPlaybackActions
                    iconName: "play_arrow"
                    label: qsTr("Play all")
                    onActivated: root.playDetailContext(false)
                }

                MenuOption {
                    id: shuffleOption
                    visible: root.showContextPlaybackActions
                    iconName: "shuffle"
                    label: qsTr("Shuffle play")
                    onActivated: root.playDetailContext(true)
                }

                MenuOption {
                    id: collectionEditorOption
                    visible: root.canEditCollection
                    iconName: "edit"
                    label: qsTr("Manage items")
                    onActivated: root.openCollectionEditor()
                }
                MenuOption {
                    id: downloadAllOption
                    objectName: "detailDownloadAllAction"
                    enabled: visible
                    visible: root.item.itemType === "Series" && root.downloadOptions.length > 0
                    iconName: "download"
                    label: qsTr("Download all episodes…")
                    onActivated: {
                        root.closeOverflow()
                        root.activateDownload()
                    }
                }
                AppText {
                    width: parent.width
                    visible: root.providerActionsStatus.length > 0
                    text: root.providerActionsStatus
                    color: Theme.textSecondary
                    font.pixelSize: Metrics.bodySizePx
                    wrapMode: Text.WordWrap
                }
                Repeater {
                    id: providerActionOptions
                    model: root.overflowOpen ? root.providerActions.filter(action => !root.lastProviderActions.includes(
                                                                                         action)) : []
                    delegate: ProviderOption {}
                }

                MenuOption {
                    id: mediaInfoOption
                    visible: root.mediaInfoAvailable
                    iconName: "info"
                    label: qsTr("Media info")
                    onActivated: root.openMediaInfo()
                }

                MenuOption {
                    id: letterboxdOption
                    visible: root.showLetterboxdAction
                    iconName: "open_in_new"
                    label: qsTr("Open in Letterboxd")
                    onActivated: root.openLetterboxd()
                }

                Repeater {
                    id: externalLinkOptions
                    model: root.externalLinks

                    delegate: MenuOption {
                        required property var modelData
                        externalUrl: String(modelData.url || "")
                        iconName: "open_in_new"
                        label: qsTr("Open in %1").arg(String(modelData.name || ""))
                        onActivated: root.openExternalUrl(externalUrl)
                    }
                }

                Rectangle {
                    objectName: "detailOverflowSeparator"
                    width: parent.width
                    height: 1
                    visible: root.lastProviderActions.length > 0
                    color: Theme.border
                }
                Repeater {
                    id: lastProviderOptions
                    model: root.overflowOpen ? root.lastProviderActions : []
                    delegate: ProviderOption {
                        destructive: true
                    }
                }
            }
        }
    }

    LazyMenuPanel {
        id: seasonPickerPanel
        anchors.left: parent.left
        anchors.top: parent.top
        anchors.leftMargin: root.contentMargin
        anchors.topMargin: Math.max(root.contentMargin, Math.min(root.height - maximumHeight - root.contentMargin,
                                                                 root.seasonPickerTop))

        width: Math.min(Metrics.menuPanelWidth(root.width, 380), root.width - root.contentMargin * 2)
        maximumHeight: Math.min(Metrics.scaled(430), root.height - root.contentMargin * 2)
        z: 40
        open: root.seasonPickerOpen
        model: root.seasonEntries
        currentIndex: root.seasonPickerIndex
        edgeEscapeItem: seasonLink
        title: root.seriesTitle
        checkedFor: function (entry) {
            return entry && String(entry.seasonId || "") === root.currentSeasonId
        }
        onMoved: index => root.seasonPickerIndex = index
        onDismissed: root.closeSeasonPicker()
        onAccepted: entry => root.selectSeason(entry)
    }

    LazyMenuPanel {
        id: sourcePickerPanel
        objectName: "detailSourcePicker"
        anchors.left: parent.left
        anchors.top: parent.top
        anchors.leftMargin: root.contentMargin
        anchors.topMargin: Math.max(root.contentMargin, Math.min(root.height - maximumHeight - root.contentMargin,
                                                                 root.sourcePickerTop))

        width: Math.min(Metrics.menuPanelWidth(root.width, 420), root.width - root.contentMargin * 2)
        maximumHeight: Math.min(Metrics.scaled(430), root.height - root.contentMargin * 2)
        z: 40
        open: root.sourcePickerOpen
        model: root.sourceEntries
        currentIndex: root.sourcePickerIndex
        edgeEscapeItem: sourceAction
        title: root.mixedSources ? qsTr("Accounts") : root.chooseSource ? qsTr("Play from") : qsTr("Choose version")
        // The copy preselected when the menu opened, wherever it moves to.
        checkedFor: function (entry) {
            return Boolean(entry) && (entry.file !== undefined ? entry.selected : entry.itemId
                                                                 === root.sourcePickerDefault)
        }
        onMoved: index => root.sourcePickerIndex = index
        onDismissed: root.closeSourcePicker()
        onAccepted: entry => root.selectSource(entry)
    }
}
