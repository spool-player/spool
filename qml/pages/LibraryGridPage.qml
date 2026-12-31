pragma ComponentBehavior: Bound

import QtQuick
import QtQuick.Layouts
import "../theme"
import "../primitives"
import "../primitives/ItemTypes.js" as ItemTypes
import "LibraryNavigation.js" as LibraryNavigation
import "LibraryFilters.js" as LibraryFilters
import "../shell/ItemActivation.js" as ItemActivation
import "../shell/RoutePolicy.js" as RoutePolicy

FocusScope {
    id: root
    property var shell
    property var uiTransitionToken: 0
    property bool listMode: false
    property string touchPreviewItemId: ""
    readonly property string lane: Metrics.lane(width)
    readonly property int baseColumns: listMode ? 1 : Metrics.columns(width)
    property bool inputMethodVisible: Qt.inputMethod.visible
    // Compute the vertical budget for column sizing without depending on
    // focus-driven chrome (mediaInfoBar), filter chips, or transient keyboard
    // height so moving focus or toggling chips never re-flows the grid.
    // No poster is selected under a finger, so the line would describe the first one for ever.
    readonly property bool pinnedMediaInfo: Theme.technicalMetadataMode === "Always" && (listMode ||
                                                                                         !Metrics.mobileLayout)
    readonly property real computedGridHeight: {
        const topChrome = contentTopMargin + toolbarHeight + 12 + Metrics.scaled(6)
        const bottomChrome = root.pinnedMediaInfo ? (mediaInfoBar.implicitHeight + Metrics.scaled(10)) : 0
        return Math.max(0, height - topChrome - bottomChrome)
    }
    property real stableGridHeight: 0

    function syncStableGridHeight() {
        if (!inputMethodVisible && computedGridHeight > 0)
            stableGridHeight = computedGridHeight
    }
    onComputedGridHeightChanged: syncStableGridHeight()
    onInputMethodVisibleChanged: syncStableGridHeight()

    readonly property int columns: {
        if (listMode)
            return 1
        const base = baseColumns
        const availableHeight = stableGridHeight
        if (availableHeight <= 0 || width <= 0)
            return base
        const maxArtHeight = availableHeight - grid.labelBudget - grid.focusPadding * 2
        if (maxArtHeight <= Metrics.scaled(60))
            return base
        const maxCellWidth = maxArtHeight / artworkAspect + Metrics.gapPx
        const minForHeight = Math.ceil(grid.trackWidth / Math.max(1, maxCellWidth))
        return Math.min(12, Math.max(base, minForHeight))
    }
    readonly property bool largeZoom: Metrics.uiScalePercent >= 150
    readonly property bool smallZoom: Metrics.uiScalePercent <= 100
    readonly property int contentTopMargin: Math.max(Metrics.scaled(8), Math.round(Metrics.pageMarginPx * 0.4))
    readonly property int toolbarHeight: Math.max(Metrics.touchTargetPx, Metrics.scaled(44))
    // Menus open just under the toolbar, whatever the interface scale.
    readonly property real menuTop: contentTopMargin + toolbarHeight + 8
    property bool sortOpen: false
    property bool filtersOpen: false
    property Item filterMenuReturnFocus: filterButton
    property bool libraryOpen: false
    property int sortIndex: 0
    property int filterIndex: 0
    property string expandedFilterSection: ""
    property int libraryIndex: 0
    property var sortEntries: buildSortEntries()
    property var filterEntries: []
    property var libraryEntries: []
    property string typeAheadBuffer: ""
    property bool typeAheadMissed: false
    readonly property bool directionRelease: true
    readonly property int alphabetFeedbackIndex: {
        if (grid.heldKey && grid.currentIndex >= 0)
            return grid.currentIndex
        return grid.topLeftVisibleIndex()
    }
    readonly property string currentAlphabetLabel: {
        if (!Browse.items || alphabetFeedbackIndex < 0 || alphabetFeedbackIndex >= Browse.items.count)
            return "#"
        // By name the controller knows the letter even of rows not loaded yet.
        if (Browse.alphabetical)
            return Browse.alphabetRevision >= 0 ? Browse.labelAt(alphabetFeedbackIndex) : "#"
        return LibraryNavigation.sectionLabel(currentSortBy(), Browse.items.get(alphabetFeedbackIndex))
    }
    // More than a couple of screens: worth telling where in it the view is.
    readonly property bool longList: grid.contentHeight > grid.height * 2.5
    // The scroll bar doubles as a letter index for a long name-sorted list
    // whose length is known (every row held, or a sparse listing of them all).
    readonly property var alphabetLetters: Browse.alphabetical && (Browse.sparse || !Browse.hasMore) && longList
                                           && Browse.alphabetRevision >= 0 ? Browse.alphabet : []
    readonly property bool letterIndex: alphabetLetters.length > 1
    // Moving faster than a few screens a second, by fling, wheel or scroll
    // bar: nothing passing is seen long enough to be worth a request the
    // server would only finish after the view has moved on.
    property bool scrollingFast: false
    property double lastScrollAt: 0
    property real lastScrollY: 0
    // Remote focus has moved off the grid onto the letter bar.
    property bool barActive: false
    property string barLabel: ""
    // Its place in the bar moves as letters are learnt from the rows loaded.
    readonly property int barIndex: alphabetLetters.findIndex(letter => letter.label === barLabel)
    readonly property int viewLetterIndex: {
        const label = currentAlphabetLabel
        return alphabetLetters.findIndex(letter => letter.label === label)
    }
    onLetterIndexChanged: if (!letterIndex)
                              barActive = false
    readonly property var libraryList: libraryPanel.menuList
    readonly property var sortList: sortPanel.menuList
    readonly property var filterList: filterPanel.menuList
    readonly property string collectionType: Browse.libraryCollectionType
    // Music browses cover art, which is square: poster cells would crop it.
    // Artist and album browses arrive without a collection type, so read the
    // content itself; an empty page falls back to the library it came from.
    readonly property bool squareArtwork: {
        if (Browse.items && Browse.items.count > 0)
            return ["MusicAlbum", "MusicArtist", "Audio"].indexOf(String(Browse.items.get(0).itemType || "")) >= 0
        return collectionType === "music"
    }
    readonly property real artworkAspect: squareArtwork ? 1 : 1.5
    readonly property var libraryQuery: Browse.query
    readonly property var filterOptions: Browse.filterOptions
    readonly property int activeFilterCount: Browse.filterActiveCount
    readonly property var search: Browse.viewKind === "search" ? Browse.gridSearch : null
    readonly property bool browseLoading: Browse.loadingMore
    readonly property bool browseLoadFailed: Boolean(Browse.loadFailed)
    readonly property bool showingLoadError: grid.count === 0 && !browseLoading && browseLoadFailed
    readonly property string loadErrorText: showingLoadError ? String(Browse.loadError || "") : ""
    readonly property int visit: Number(Browse.visit || 0)
    // Fixed descriptor-backed pages reuse this grid but have no library
    // switcher, sort, or filter controls.
    readonly property bool isFixedBrowseView: ["genre", "studio", "playlist", "boxset", "folder", "artist", "search"].indexOf(
        Browse.viewKind) >= 0
    onIsFixedBrowseViewChanged: if (isFixedBrowseView)
                                    closeMenus()
    onVisibleChanged: if (!visible)
                          resetOpenMenus(false)
    onVisitChanged: {
        // Another listing starts at its top; the way back names its row after
        // this. Its rows may take the place of these without a gap. A page
        // that is being made has its row from the route.
        if (made) {
            savedIndex = 0
            returnId = ""
            awaitingRow = scrolledAway = false
            Qt.callLater(grid.restoreIndex)
        }
        resetOpenMenus(true)
    }
    onShowingLoadErrorChanged: {
        if (showingLoadError) {
            if (visible && (activeFocus || grid.activeFocus) && !libraryOpen && !sortOpen && !filtersOpen)
                InputKeys.focus(loadErrorPlaceholder.actionButton)
        } else if (loadErrorPlaceholder.actionButton.activeFocus) {
            InputKeys.focus(grid)
        }
    }
    focus: true
    // An empty library is an answer, not a wait. The page is showing its empty
    // state and the transition that brought it up is over; requiring a
    // delegate that was never coming used to hold that transition open until
    // the route host gave up on it.
    readonly property bool contentReady: grid.count === 0 || gridReveal.firstDelegateReady
    property bool made: false
    // Grid position to restore across model resets (sort/filter/library
    // changes); the page itself is resident, so this survives navigation.
    property int savedIndex: shell ? Number(shell.routeArgs.focusIndex || 0) : 0
    // savedIndex is further on than the listing has been read. Its pages are
    // asked for until it is there, the listing ends, or the viewer moves.
    property bool awaitingRow: false
    // A finger or the wheel has left the selected row behind: savedIndex is
    // the first row in view instead.
    property bool scrolledAway: false
    // The card a search was left on. A server that answers late can put others
    // before it, so it is found again until the viewer moves.
    property string returnId: ""
    readonly property int placeIndex: awaitingRow || scrolledAway ? savedIndex : Math.max(0, grid.currentIndex)
    property bool navigationFocusVisible: true
    property bool pointerNavigationPending: false
    property var pendingScrollController: null
    property var recoveryGesture: ({
                                       "key": 0
                                   })
    Component.onCompleted: {
        made = true
        if (search && shell)
            returnId = String(shell.routeArgs.rowKey || "")
        syncStableGridHeight()
        if (activeFocus)
            InputKeys.focus(showingLoadError ? loadErrorPlaceholder.actionButton : grid)
    }
    onActiveFocusChanged: {
        clearPendingPointerNavigation()
        if (!activeFocus)
            recoveryGesture.key = 0
        if (activeFocus)
            InputKeys.focus(showingLoadError ? loadErrorPlaceholder.actionButton : grid)
    }

    component ToolbarButton: FocusScope {
        id: buttonRoot
        property string iconName: "filter_list"
        property string label: ""
        property string accessibleLabel: label
        property bool compact: root.lane === "compact"
        property bool checked: false
        property bool badge: false
        signal activated

        implicitWidth: compact ? Math.max(Metrics.sheetMenus ? 48 : Metrics.touchTargetPx, Metrics.scaled(42)) :
                                 Math.max(Metrics.scaled(90), labelText.implicitWidth + Metrics.scaled(42))
        implicitHeight: Math.max(Metrics.touchTargetPx, Metrics.scaled(42))
        activeFocusOnTab: visible
        focus: true
        Accessible.role: Accessible.Button
        Accessible.name: accessibleLabel
        Accessible.onPressAction: activated()
        Keys.onReturnPressed: activated()
        Keys.onEnterPressed: activated()
        Keys.onSpacePressed: activated()

        HoverHandler {
            id: hover
        }

        Rectangle {
            objectName: "toolbarButtonBg"
            anchors.fill: parent
            radius: Theme.radiusSmall
            color: buttonRoot.checked ? Theme.accentPanel : buttonRoot.activeFocus ? Theme.focusedFill : hover.hovered
                                                                                     ? Theme.bgHover : Theme.bgRaised
            border.width: buttonRoot.activeFocus ? Theme.focusBorderWidth : Theme.hoverBorderWidth
            border.color: (buttonRoot.activeFocus || buttonRoot.checked) ? Theme.accent : hover.hovered ? Theme.borderStrong :
                                                                                                          Theme.border
            antialiasing: true
        }

        Row {
            anchors.centerIn: parent
            height: parent.height
            spacing: Metrics.scaled(6)
            MaterialIcon {
                anchors.verticalCenter: parent.verticalCenter
                name: buttonRoot.iconName
                iconSize: 21
                iconColor: buttonRoot.checked ? Theme.accent : Theme.textPrimary
            }
            AppText {
                id: labelText
                height: parent.height
                verticalAlignment: Text.AlignVCenter
                text: buttonRoot.label
                visible: !buttonRoot.compact
                font.pixelSize: Metrics.metaSizePx + 1
                font.weight: Font.Medium
                maximumLineCount: 1
                elide: Text.ElideRight
            }
        }

        Rectangle {
            anchors.top: parent.top
            anchors.right: parent.right
            anchors.margins: 5
            width: 8
            height: 8
            radius: 4
            color: Theme.accent
            visible: buttonRoot.badge
        }

        MouseArea {
            anchors.fill: parent
            onClicked: buttonRoot.activated()
        }
    }

    function libraryCount() {
        return Libraries.rowCount()
    }

    function checkpointRoute() {
        if (!visible || !shell || shell.route !== "libraryGrid")
            return
        const libraryId = String(Browse.libraryId || "")
        const routeLibraryId = String(shell.routeArgs.libraryId || "")
        if (routeLibraryId.length > 0 && routeLibraryId !== libraryId)
            return
        Router.checkpoint({
                              libraryId: libraryId,
                              focusIndex: placeIndex
                          })
    }

    function followPointer() {
        if (awaitingRow || !pointerNavigationPending || !visible)
            return
        const row = grid.topLeftVisibleIndex()
        if (row < 0)
            return
        scrolledAway = !grid.selectionInView()
        savedIndex = scrolledAway ? row : grid.currentIndex
        checkpointRoute()
    }

    function rememberPlace() {
        followPointer()
        returnId = search && placeIndex < grid.count ? RoutePolicy.itemIdFor(Browse.items.get(placeIndex)) : ""
        Router.checkpoint(Object.assign({
                                            focusIndex: placeIndex,
                                            rowKey: returnId
                                        }, App.browsePlace()))
    }

    // The listing this route was left on has replaced a later one: go to the
    // row it was left at, now or once its rows arrive.
    function returnToPlace(index, id) {
        savedIndex = Math.max(0, index)
        returnId = search ? String(id || "") : ""
        scrolledAway = false
        gridReveal.reset()
        grid.restoreIndex()
    }

    Connections {
        target: root.search
        function onResultsChanged() {
            const row = root.returnId.length > 0 ? RoutePolicy.modelIndexForItemId(Browse.items, root.returnId,
                                                                                   root.savedIndex) : -1
            if (row < 0 || row === grid.currentIndex)
                return
            root.savedIndex = row
            root.scrolledAway = false
            grid.restoreIndex()
        }
    }

    function stopAwaitingRow() {
        returnId = ""
        if (!awaitingRow)
            return
        awaitingRow = false
        savedIndex = Math.min(savedIndex, Math.max(0, grid.currentIndex))
    }

    function currentLibraryModelIndex() {
        const currentId = String(Browse.libraryId || "")
        const count = libraryCount()
        for (let i = 0; i < count; ++i) {
            const library = Libraries.get(i)
            if (library && String(library.libraryId || "") === currentId)
                return i
        }
        return count > 0 ? 0 : -1
    }

    // With several servers, the same library name can mean different places.
    function libraryOrigin(libraryId) {
        if (!Sources.multipleSources)
            return null
        const origin = Sources.originOf(String(libraryId || ""))
        return origin && origin.serverName ? origin : null
    }

    function buildLibraryEntries() {
        const entries = []
        for (let index = 0; index < libraryCount(); ++index) {
            const library = Libraries.get(index)
            const origin = libraryOrigin(library && library.libraryId)
            entries.push({
                             "label": String(library && library.name || ""),
                             "detail": origin ? [origin.serverName, origin.address || origin.providerName].filter(
                                                    Boolean).join(" · ") : "",
                             "libraryId": String(library && library.libraryId || ""),
                             "collectionType": String(library && library.collectionType || ""),
                             "index": index
                         })
        }
        return entries
    }

    function refreshLibraryEntries() {
        const selected = libraryEntries[libraryIndex]
        libraryEntries = buildLibraryEntries()
        const index = selected ? libraryEntries.findIndex(entry => entry.libraryId === selected.libraryId) : -1
        libraryIndex = Math.max(0, Math.min(index >= 0 ? index : libraryIndex, libraryEntries.length - 1))
    }

    Connections {
        target: Libraries
        function onModelReset() {
            root.refreshLibraryEntries()
        }
        function onCountChanged() {
            root.refreshLibraryEntries()
        }
        function onRowsMoved() {
            root.refreshLibraryEntries()
        }
    }

    function headerDetail() {
        const total = Browse.totalCount
        const count = Browse.items ? Browse.items.count : 0
        const parts = []
        if (count > 0)
            parts.push(total > count ? qsTr("%1 of %2 items").arg(count).arg(total) : qsTr("%n items", "", count))
        if (activeFilterCount > 0)
            parts.push(qsTr("%n filters", "", activeFilterCount))
        return parts.join(" · ")
    }

    function listForKey(key) {
        const value = libraryQuery ? libraryQuery[key] : undefined
        if (value === undefined || value === null)
            return []
        if (Array.isArray(value))
            return value
        if (typeof value !== "string" && value.length !== undefined) {
            const result = []
            for (let i = 0; i < value.length; ++i)
                result.push(String(value[i]))
            return result
        }
        return String(value).split(",").filter(function (v) {
            return v.length > 0
        })
    }

    function listHas(key, value) {
        return listForKey(key).indexOf(String(value)) >= 0
    }

    function boolHas(key, value) {
        const current = libraryQuery ? libraryQuery[key] : undefined
        if (current === undefined || current === null)
            return false
        return Boolean(current) === Boolean(value)
    }

    function dynamicList(key) {
        const value = filterOptions ? filterOptions[key] : undefined
        if (!value)
            return []
        if (Array.isArray(value))
            return value
        if (value.length !== undefined) {
            const result = []
            for (let i = 0; i < value.length; ++i)
                result.push(value[i])
            return result
        }
        return []
    }

    function isSeriesLibrary() {
        return collectionType === "tvshows"
    }

    function isMovieLikeLibrary() {
        return collectionType === "movies" || collectionType === "homevideos" || collectionType === "musicvideos"
                || collectionType.length === 0
    }

    function currentSortBy() {
        return libraryQuery && libraryQuery.sortBy ? String(libraryQuery.sortBy) : "SortName"
    }

    function currentSortOrder() {
        return libraryQuery && libraryQuery.sortOrder ? String(libraryQuery.sortOrder) : "Ascending"
    }

    function currentSortLabel() {
        const by = currentSortBy()
        for (let i = 0; i < sortEntries.length; ++i)
            if (sortEntries[i].value === by)
                return sortEntries[i].label
        return qsTr("Sort")
    }

    function buildSortEntries() {
        const entries = [
                  {
                      label: qsTr("Name"),
                      value: "SortName"
                  },
                  {
                      label: qsTr("Random"),
                      value: "Random"
                  },
                  {
                      label: qsTr("Community rating"),
                      value: "CommunityRating"
                  },
                  {
                      label: qsTr("Date added"),
                      value: "DateCreated"
                  },
                  {
                      label: qsTr("Date watched"),
                      value: isSeriesLibrary() ? "SeriesDatePlayed" : "DatePlayed"
                  },
                  {
                      label: qsTr("Parental rating"),
                      value: "OfficialRating"
                  },
                  {
                      label: qsTr("Release date"),
                      value: "PremiereDate"
                  }
              ]
        if (isSeriesLibrary())
            entries.splice(4, 0, {
                               label: qsTr("Date episode added"),
                               value: "DateLastContentAdded"
                           })
        else
            entries.splice(3, 0, {
                               label: qsTr("Critic rating"),
                               value: "CriticRating"
                           })
        entries.push({
                         label: qsTr("Play count"),
                         value: "PlayCount"
                     })
        entries.push({
                         label: qsTr("Runtime"),
                         value: "Runtime"
                     })
        return [
                    {
                        label: currentSortOrder() === "Ascending" ? qsTr("Ascending") : qsTr("Descending"),
                        iconName: currentSortOrder() === "Ascending" ? "arrow_upward" : "arrow_downward",
                        value: currentSortOrder() === "Ascending" ? "order:Descending" : "order:Ascending"
                    },
                    {
                        section: true,
                        label: qsTr("Sort by")
                    }
                ].concat(entries)
    }

    function addSection(entries, title) {
        entries.push({
                         section: true,
                         label: title
                     })
    }

    // A provider may say which filters a library honours; one that does not
    // is offered everything but HDR, which no server answered before.
    function filterSupported(key, value) {
        const supported = filterOptions ? filterOptions.supported : undefined
        if (!supported || supported.length === undefined)
            return key !== "isHdr"
        for (let i = 0; i < supported.length; ++i) {
            const entry = String(supported[i])
            if (entry === key || (value !== undefined && entry === key + ":" + value))
                return true
        }
        return false
    }

    function addListFilter(entries, section, label, key, value) {
        if (!listHas(key, value) && !filterSupported(key, String(value)))
            return
        entries.push({
                         section: false,
                         sectionName: section,
                         label: label,
                         key: key,
                         value: String(value),
                         kind: "list",
                         selectionStyle: "check",
                         checked: listHas(key, value)
                     })
    }

    function addBoolFilter(entries, section, label, key) {
        if (!boolHas(key, true) && !filterSupported(key))
            return
        entries.push({
                         section: false,
                         sectionName: section,
                         label: label,
                         key: key,
                         kind: "bool",
                         selectionStyle: "check",
                         checked: boolHas(key, true)
                     })
    }

    function addNullableBoolFilter(entries, section, label, key, value) {
        if (!boolHas(key, value) && !filterSupported(key))
            return
        entries.push({
                         section: false,
                         sectionName: section,
                         label: label,
                         key: key,
                         value: value,
                         kind: "nullableBool",
                         selectionStyle: "check",
                         checked: boolHas(key, value)
                     })
    }

    function buildFilterChoices() {
        const entries = LibraryFilters.richChoices(libraryQuery || {}, dynamicList("genres"), dynamicList("years"))
        const statusSection = qsTr("Status")
        addSection(entries, statusSection)
        addListFilter(entries, statusSection, qsTr("Favourite"), "filters", "IsFavorite")

        const itemTypes = dynamicList("itemTypes")
        if (itemTypes.length > 0) {
            const mediaTypeSection = qsTr("Media type")
            addSection(entries, mediaTypeSection)
            for (let i = 0; i < itemTypes.length; ++i)
                addListFilter(entries, mediaTypeSection, itemTypes[i].label, "includeItemTypes", itemTypes[i].value)
        }

        if (collectionType === "movies")
            addListFilter(entries, statusSection, qsTr("Collections"), "includeItemTypes", "BoxSet")
        if (isMovieLikeLibrary()) {
            const videoSection = qsTr("Video")
            addSection(entries, videoSection)
            addNullableBoolFilter(entries, videoSection, "HD", "isHd", true)
            addNullableBoolFilter(entries, videoSection, "SD", "isHd", false)
            addBoolFilter(entries, videoSection, "4K", "is4K")
            addBoolFilter(entries, videoSection, "HDR", "isHdr")
            addBoolFilter(entries, videoSection, "3D", "is3D")
            addListFilter(entries, videoSection, "DVD", "videoTypes", "Dvd")
            addListFilter(entries, videoSection, "Blu-ray", "videoTypes", "BluRay")
            addListFilter(entries, videoSection, "ISO", "videoTypes", "Iso")
        }

        const featuresSection = qsTr("Features")
        addSection(entries, featuresSection)
        addBoolFilter(entries, featuresSection, qsTr("Subtitles"), "hasSubtitles")
        addBoolFilter(entries, featuresSection, qsTr("Trailers"), "hasTrailer")
        addBoolFilter(entries, featuresSection, qsTr("Extras"), "hasSpecialFeature")
        addBoolFilter(entries, featuresSection, qsTr("Theme songs"), "hasThemeSong")
        addBoolFilter(entries, featuresSection, qsTr("Theme videos"), "hasThemeVideo")

        if (isSeriesLibrary()) {
            const seriesStatusSection = qsTr("Series status")
            addSection(entries, seriesStatusSection)
            addListFilter(entries, seriesStatusSection, qsTr("Continuing"), "seriesStatus", "Continuing")
            addListFilter(entries, seriesStatusSection, qsTr("Ended"), "seriesStatus", "Ended")
            addListFilter(entries, seriesStatusSection, qsTr("Unreleased"), "seriesStatus", "Unreleased")
        }

        const ratings = dynamicList("officialRatings")
        if (ratings.length > 0) {
            const ratingsSection = qsTr("Parental ratings")
            addSection(entries, ratingsSection)
            for (let i = 0; i < ratings.length; ++i)
                addListFilter(entries, ratingsSection, String(ratings[i]), "officialRatings", String(ratings[i]))
        }

        const tags = dynamicList("tags")
        if (tags.length > 0) {
            const tagsSection = qsTr("Tags")
            addSection(entries, tagsSection)
            for (let i = 0; i < tags.length; ++i)
                addListFilter(entries, tagsSection, String(tags[i]), "tags", String(tags[i]))
        }

        const years = dynamicList("years")
        if (years.length > 0) {
            const yearsSection = qsTr("Years")
            addSection(entries, yearsSection)
            for (let i = 0; i < years.length; ++i)
                addListFilter(entries, yearsSection, String(years[i]), "years", String(years[i]))
        }

        const studios = dynamicList("studios")
        if (studios.length > 0) {
            const studiosSection = qsTr("Studios")
            addSection(entries, studiosSection)
            for (let i = 0; i < studios.length; ++i)
                addListFilter(entries, studiosSection, studios[i].name || "", "studioIds", studios[i].id || "")
        }
        return entries
    }

    function buildFilterEntries() {
        const entries = buildFilterChoices()
        const grouped = []
        if (activeFilterCount > 0)
            grouped.push({
                             kind: "reset",
                             label: qsTr("Clear all filters"),
                             iconName: "close"
                         })
        for (let index = 0; index < entries.length; ) {
            const sectionName = entries[index].label
            const options = []
            let selected = 0;
            ++index
            while (index < entries.length && !entries[index].section) {
                options.push(entries[index])
                if (entries[index].checked && LibraryFilters.isNarrowingChoice(entries[index]))
                    ++selected;
                ++index
            }
            if (options.length === 0)
                continue
            const groupStyle = options.every(option => LibraryFilters.selectionStyleFor(option) === "radio") ? "radio" :
                                                                                                               "check"
            grouped.push({
                             label: sectionName,
                             detail: selected > 0 ? qsTr("%n selected", "", selected) : "",
                             sectionName: sectionName,
                             kind: "category",
                             selectionStyle: groupStyle,
                             iconName: expandedFilterSection === sectionName ? "expand_less" : "expand_more"
                         })
            if (expandedFilterSection === sectionName)
                for (let optionIndex = 0; optionIndex < options.length; ++optionIndex)
                    grouped.push(options[optionIndex])
        }
        return grouped
    }

    function refreshFilterEntries() {
        const current = filterEntries[filterIndex]
        filterEntries = buildFilterEntries()
        if (!current)
            return
        const match = filterEntries.findIndex(entry => entry.kind === current.kind && entry.sectionName === current.sectionName
                                                       && entry.key === current.key && entry.value === current.value)
        if (match >= 0)
            filterIndex = match
        else
            filterIndex = Math.max(0, Math.min(filterIndex, filterEntries.length - 1))
    }

    function openSortMenu() {
        libraryOpen = false
        filtersOpen = false
        sortEntries = buildSortEntries()
        sortIndex = Math.max(0, sortEntries.findIndex(function (entry) {
            return entry.value === currentSortBy()
        }))
        sortOpen = true
        Qt.callLater(function () {
            InputKeys.focus(sortList)
        })
    }

    function openFilterMenu() {
        libraryOpen = false
        sortOpen = false
        filterMenuReturnFocus = filterButton
        filterEntries = buildFilterEntries()
        filterIndex = 0
        filtersOpen = true
        Qt.callLater(function () {
            InputKeys.focus(filterList)
        })
    }

    function openLibraryMenu() {
        if (root.isFixedBrowseView || libraryCount() <= 0)
            return
        sortOpen = false
        filtersOpen = false
        libraryIndex = Math.max(0, currentLibraryModelIndex())
        libraryEntries = buildLibraryEntries()
        libraryOpen = true
        Qt.callLater(function () {
            InputKeys.focus(libraryList)
        })
    }

    function resetOpenMenus(restoreFocus) {
        const hadMenuFocus = (libraryList && libraryList.activeFocus) || (sortList && sortList.activeFocus) || (
                  filterList && filterList.activeFocus)
        libraryOpen = false
        sortOpen = false
        filtersOpen = false
        expandedFilterSection = ""
        if (restoreFocus && hadMenuFocus && visible)
            InputKeys.focus(showingLoadError ? loadErrorPlaceholder.actionButton : grid)
    }

    function closeMenus() {
        const fallbackTarget = showingLoadError ? loadErrorPlaceholder.actionButton : grid
        const target = filtersOpen ? filterMenuReturnFocus : sortOpen ? sortButton : libraryOpen ? libraryButton :
                                                                                                   fallbackTarget

        libraryOpen = false
        sortOpen = false
        filtersOpen = false
        InputKeys.focus(target.visible ? target : fallbackTarget)
    }

    function hasShell() {
        return shell !== null && shell !== undefined
    }

    function currentMediaItem() {
        if (grid.currentIndex < 0 || !Browse.items)
            return ({})
        return Browse.items.get(grid.currentIndex) || ({})
    }

    function typeAheadTitle(index) {
        if (!Browse.items || index < 0 || index >= Browse.items.count)
            return ""
        const item = Browse.items.get(index) || ({})
        return String(item.title || item.displayTitle || item.seriesName || "").toLocaleLowerCase()
    }

    function selectTypeAheadMatch(query, includeCurrent) {
        const count = Browse.items ? Browse.items.count : 0
        const index = LibraryNavigation.typeAheadIndex(count, grid.currentIndex, query, includeCurrent,
                                                       root.typeAheadTitle)
        if (index < 0)
            return false
        grid.currentIndex = index
        grid.ensureCurrentVisible()
        grid.requestMoreIfNeeded()
        return true
    }

    function typeAhead(text) {
        if (libraryOpen || sortOpen || filtersOpen || !grid.activeFocus || !text || text.length <= 0)
            return false
        const character = String(text).toLocaleLowerCase()
        const code = character.charCodeAt(0)
        if (code < 32 || code === 127 || character === "/" || (character === " " && typeAheadBuffer.length <= 0))
            return false
        barActive = false
        const previous = typeAheadBuffer
        const repeatedSingle = previous.length === 1 && previous === character
        // Pressing one letter again walks through that letter's titles.
        if (repeatedSingle && Browse.alphabetical && grid.currentIndex + 1 < grid.count && Browse.labelAt(
                    grid.currentIndex + 1).toLocaleLowerCase() === character) {
            jumpToRow(grid.currentIndex + 1)
            typeAheadReset.restart()
            return true
        }
        // By name the list is a dictionary: each key refines the prefix and
        // the controller finds it, loading only the rows it has to.
        if (Browse.seekPrefix(previous + character)) {
            typeAheadBuffer = previous + character
            typeAheadMissed = false
            typeAheadReset.restart()
            return true
        }
        const candidate = repeatedSingle ? character : previous + character
        typeAheadBuffer = candidate
        typeAheadMissed = false
        if (!selectTypeAheadMatch(candidate, previous.length > 0 && !repeatedSingle)) {
            if (candidate.length > 1 && selectTypeAheadMatch(character, false))
                typeAheadBuffer = character
            else
                typeAheadMissed = true
        }
        // A miss in a list not sorted by name can still be found by search.
        typeAheadReset.interval = typeAheadMissed ? 4000 : 1250
        typeAheadReset.restart()
        return true
    }

    function searchTypedText() {
        const text = typeAheadBuffer
        typeAheadBuffer = ""
        typeAheadMissed = false
        typeAheadReset.stop()
        if (!hasShell() || text.length <= 0)
            return
        Search.setQuery(text)
        shell.pushRoute("search")
    }

    function jumpToRow(row) {
        if (grid.count <= 0)
            return
        const target = Math.max(0, Math.min(grid.count - 1, row))
        grid.currentIndex = target
        grid.positionViewAtIndex(target, GridView.Beginning)
        grid.requestMoreIfNeeded()
    }

    function jumpToLetter(index) {
        if (index < 0 || index >= alphabetLetters.length)
            return
        const letter = alphabetLetters[index]
        barLabel = letter.label
        if (!Browse.seekLetter(letter.label))
            jumpToRow(letter.row)
        letterBar.reveal()
    }

    // Channel up/down, page up/down: the letter before or after this one.
    function stepLetter(delta) {
        if (!letterIndex || alphabetLetters.length <= 0)
            return false
        const from = viewLetterIndex >= 0 ? viewLetterIndex : 0
        const next = Math.max(0, Math.min(alphabetLetters.length - 1, from + delta))
        // Already inside a letter, page up returns to its first title.
        if (delta < 0 && grid.currentIndex > alphabetLetters[from].row)
            jumpToLetter(from)
        else
            jumpToLetter(next)
        return true
    }

    // From the remote the bar is a column of letters: Up and Down step
    // through them with the grid following, and Left, OK or Back return to
    // the grid at the first title of the letter reached.
    function enterLetterBar() {
        if (!letterIndex)
            return false
        barLabel = alphabetLetters[Math.max(0, viewLetterIndex)].label
        barActive = true
        return true
    }

    function leaveLetterBar() {
        barActive = false
        InputKeys.focus(grid)
        grid.ensureCurrentVisible()
    }

    function activateLibraryIndex(index) {
        const entry = libraryEntries[index]
        if (!entry)
            return
        if (ItemActivation.openLiveTvLibrary(entry, LiveTv, Sources, shell))
            return
        libraryOpen = false
        sortOpen = false
        filtersOpen = false
        savedIndex = 0
        gridReveal.reset()
        if (!App.openLibraryById(String(entry.libraryId)))
            return
        if (hasShell())
            shell.replaceRoute("libraryGrid", {
                                   libraryId: String(entry.libraryId),
                                   focusIndex: 0
                               })
        InputKeys.focus(grid)
    }

    function activateSortEntry(entry) {
        if (!entry)
            return
        savedIndex = 0
        gridReveal.reset()
        if (String(entry.value).indexOf("order:") === 0)
            Browse.setSort(currentSortBy(), String(entry.value).split(":")[1])
        else
            Browse.setSort(entry.value, currentSortOrder())
        sortEntries = buildSortEntries()
    }

    function activateFilterEntry(entry) {
        if (!entry)
            return
        if (entry.kind === "reset") {
            // Return to the results when the person dismisses the cleared menu.
            filterMenuReturnFocus = grid
            clearFilters()
            return
        }
        if (entry.kind === "category") {
            expandedFilterSection = expandedFilterSection === entry.sectionName ? "" : entry.sectionName
            filterEntries = buildFilterEntries()
            filterIndex = filterEntries.findIndex(function (candidate) {
                return candidate.kind === "category" && candidate.sectionName === entry.sectionName
            })
            // Another section may have folded above this one, so count its own.
            let unfolded = 0
            while (expandedFilterSection.length && filterIndex + unfolded + 1 < filterEntries.length
                   && filterEntries[filterIndex + unfolded + 1].kind !== "category")
                ++unfolded
            if (filterList)
                filterList.revealUnfolded(filterIndex, unfolded)
            return
        }
        if (entry.section)
            return
        savedIndex = 0
        gridReveal.reset()
        if (entry.kind === "list")
            Browse.setQueryListValue(entry.key, entry.value, !entry.checked)
        else if (entry.kind === "bool")
            Browse.setQueryValue(entry.key, entry.checked ? null : true)
        else if (entry.kind === "nullableBool")
            Browse.setQueryValue(entry.key, entry.checked ? null : entry.value)
        else if (entry.kind === "scalar")
            Browse.setQueryValue(entry.key, entry.value)
        else if (entry.kind === "yearRange")
            Browse.setYearRange(entry.value, entry.to)
    }

    function removeFilterChip(entry) {
        if (entry.kind === "scalar") {
            savedIndex = 0
            gridReveal.reset()
            Browse.setQueryValue(entry.key, null)
        } else {
            activateFilterEntry(entry)
        }
    }

    function clearFilters() {
        savedIndex = 0
        gridReveal.reset()
        Browse.clearFilters()
    }

    function focusToolbar() {
        InputKeys.focus(retrySearch.visible ? retrySearch : searchAccounts.visible ? searchAccounts :
                                                                                     filterChips.visible ? filterChips :
                                                                                                           libraryButton)
    }

    function toolbarButtons() {
        return [libraryButton, retrySearch, searchAccounts, viewButton, sortButton, filterButton,
                clearFiltersButton].filter(function (button) {
                    return button.visible
                })
    }

    function toggleViewMode() {
        // The rows move the moment the mode changes. Note what is in view
        // first: a finger or a wheel scrolls without moving the selection,
        // and rows it left behind are not what the viewer is looking at.
        grid.viewSwitched = true
        grid.revealSelection = grid.selectionInView()
        grid.scheduleGeometryRelayout()
        listMode = !listMode
    }

    // Test and benchmark hook: page the view down by one screen and say
    // whether there was anywhere to go. Driving this directly rather than
    // through key handling means an automated run covers the same distance
    // every time whatever happens to hold focus, and the false at the end is
    // how it knows it has reached the bottom.
    function scrollPageDown(): bool {
        const maximum = Math.max(0, grid.contentHeight - grid.height)
        if (maximum <= 0 || grid.contentY >= maximum - 1)
            return false
        grid.contentY = Math.min(maximum, grid.contentY + grid.height)
        grid.requestMoreIfNeeded()
        return true
    }

    // The preview controls stay resident. Only their bound item changes, so
    // title and synopsis update immediately while artwork decodes separately.
    readonly property var paneItem: {
        if (!listMode || !grid.currentItem)
            return null
        return grid.currentItem.item
    }

    onListModeChanged: {
        touchPreviewItemId = ""
        if (!grid.viewSwitched)
            grid.viewSwitched = grid.revealSelection = true
        grid.scheduleGeometryRelayout()
    }

    // Kodi-style media info for the focused item, formatted natively in one
    // call so scrolling never iterates stream lists from JS.
    readonly property var mediaInfo: {
        if (grid.currentIndex < 0 || !grid.currentItem || !grid.currentItem.item || !grid.currentItem.item.movieId)
            return null
        const smart = String(Settings.values["audio/trackMode"] || "Default") === "Smart"
        const language = Settings.values["audio/trackMode"] === "Smart" ? Settings.values["audio/language"] || "" : ""
        return Browse.mediaInfoFor(grid.currentIndex, smart ? String(language) : "")
    }

    Connections {
        target: Browse.items
        function onModelReset() {
            if (!root.scrolledAway)
                return
            root.scrolledAway = false
            root.awaitingRow = true
            Qt.callLater(root.resumeScrolledRow)
        }
    }

    // The view takes a reset in after this page does.
    function resumeScrolledRow() {
        if (awaitingRow && savedIndex < grid.count)
            grid.restoreIndex()
    }

    Connections {
        target: Browse
        function onPagingChanged() {
            // The listing ended before the row it was left on: its last one.
            if (root.awaitingRow && !Browse.loadingMore && !Browse.hasMore) {
                root.awaitingRow = false
                grid.restoreIndex()
            }
        }
        // Changing the sort or filters can give the same row a new random
        // order. Save it now, while this visit is still on screen.
        function onReloadRequested() {
            if (root.visible && root.shell && root.shell.route === "libraryGrid")
                Router.checkpoint(App.browsePlace())
        }
        function onSeekMoved(row, settled) {
            root.jumpToRow(row)
        }
        function onChanged() {
            if (root.filtersOpen)
                root.refreshFilterEntries()
            if (root.sortOpen)
                root.sortEntries = root.buildSortEntries()
        }
    }

    AtomicViewReveal {
        id: gridReveal

        view: grid
        latencyMonitor: InputLatency
        transitionToken: root.uiTransitionToken
        enabled: Browse.items.count > 0
        firstIndex: Math.min(grid.count - 1, Math.max(0, Math.floor((grid.contentY - grid.originY) / grid.cellHeight)
                                                      * root.columns))
        lastIndex: Math.min(grid.count - 1, Math.max(firstIndex, Math.ceil((grid.contentY - grid.originY + grid.height)
                                                                           / grid.cellHeight) * root.columns - 1))
        onDelegatesReadyChanged: if (delegatesReady)
                                     grid.requestMoreIfNeeded()
    }

    function activateCurrent() {
        openDetailsAt(grid.currentIndex)
    }

    function activatePointerIndex(index, button) {
        if (index < 0 || index >= grid.count)
            return
        const item = Browse.items.get(index)
        if (button === Qt.RightButton && root.shell) {
            root.shell.openItemMenu(item, grid.itemAtIndex(index), itemMenuContext(index, false))
            return
        }
        const itemId = String(item.movieId || "")
        const selected = index === grid.currentIndex && (!Metrics.coarsePointer || (itemId.length > 0
                                                                                    && touchPreviewItemId === itemId))
        if (String(item.itemType || "") === "Audio" || !listMode || selected) {
            openDetailsAt(index)
            return
        }
        touchPreviewItemId = Metrics.coarsePointer ? itemId : ""
        // List selection feeds the bio pane, but is not global navigation
        // focus. Preserve the viewport even for a partly visible tapped row.
        const contentY = grid.contentY
        clearPendingPointerNavigation()
        navigationFocusVisible = true
        grid.currentIndex = index
        InputKeys.focus(grid)
        grid.contentY = contentY
    }

    function openDetailsAt(index) {
        if (index < 0 || index >= grid.count)
            return
        awaitingRow = false
        // The way back leads to this row, wherever the selection was before
        // the view was scrolled here.
        const contentY = grid.contentY
        grid.currentIndex = index
        grid.contentY = contentY
        scrolledAway = false
        savedIndex = index
        const item = Browse.items ? (Browse.items.get(index) || ({})) : ({})
        // browseRoute is empty because this page already is the browse route:
        // openFromGrid() says whether a container is another list.
        const open = () => ItemActivation.open(item, {
                                                   "source": "movies",
                                                   "returnRoute": "libraryGrid",
                                                   "browseRoute": ""
                                               }, App, hasShell() ? shell : null, Browse.items, index)
        if (hasShell() && ItemActivation.isContainer(item))
            shell.openFromGrid(open)
        else
            open()
    }

    function currentCard() {
        return grid.currentItem
    }

    function routeKey(key, phase, repeat) {
        if (phase === "press" && InputKeys.isDirection(key))
            stopAwaitingRow()
        if (barActive) {
            if (phase === "release")
                return InputKeys.isDirection(key)
            if (key === Qt.Key_Up || key === Qt.Key_Down) {
                jumpToLetter(Math.max(0, Math.min(alphabetLetters.length - 1, barIndex + (key === Qt.Key_Up ? -1 : 1))))
                return true
            }
            if (key === Qt.Key_Left) {
                leaveLetterBar()
                return true
            }
            return InputKeys.isDirection(key)
        }
        // Whoever moves on from the guess is not taken back to it.
        if (phase === "press" && InputKeys.isDirection(key) && Browse.seeking)
            Browse.cancelSeek()
        if (phase === "press" && grid.activeFocus && (key === Qt.Key_PageUp || key === Qt.Key_PageDown))
            return stepLetter(key === Qt.Key_PageUp ? -1 : 1)
        // Right from the last column steps onto the letter bar.
        if (phase === "press" && !repeat && key === Qt.Key_Right && grid.activeFocus && letterIndex
                && grid.currentIndex >= 0 && (grid.currentIndex % root.columns === root.columns - 1
                                              || grid.currentIndex === grid.count - 1) && !pointerNavigationPending)
            return enterLetterBar()
        if (phase === "release" && InputKeys.isDirection(key)) {
            InputKeys.consumeRecoveryGesture(recoveryGesture, key, phase, repeat, false)
            return grid.routeKey(key, phase, repeat)
        }
        if (InputKeys.isDirection(key) && grid.activeFocus && grid.count > 0) {
            if (InputKeys.consumeRecoveryGesture(recoveryGesture, key, phase, repeat, false))
                return true
            // A hold the grid is driving moves the selection between frames,
            // so its next card may not be laid out when the next repeat
            // arrives. That is not a lost selection, and treating it as one
            // swallowed the rest of the hold.
            const holding = grid.heldKey === key
            if (pointerNavigationPending || (!holding && !InputKeys.selectionVisiblyUsable(grid, root))) {
                InputKeys.consumeRecoveryGesture(recoveryGesture, key, phase, repeat, true)
                return applyPendingPointerNavigation()
            }
        }
        if (libraryList && libraryList.activeFocus)
            return libraryList.routeKey(key, phase, repeat)
        if (sortList && sortList.activeFocus)
            return sortList.routeKey(key, phase, repeat)
        if (filterList && filterList.activeFocus)
            return filterList.routeKey(key, phase, repeat)

        if (filterChips.activeFocus)
            return filterChips.routeKey(key, phase)

        if (loadErrorPlaceholder.visible && loadErrorPlaceholder.actionButton.activeFocus) {
            if (!InputKeys.isDirection(key))
                return false
            if (phase === "press" && key === Qt.Key_Up)
                focusToolbar()
            return true
        }

        const toolbar = toolbarButtons()
        const toolbarIndex = toolbar.findIndex(function (button) {
            return button.activeFocus
        })
        if (toolbarIndex >= 0) {
            if (key === Qt.Key_Up) {
                if (hasShell())
                    shell.focusNavBar()
                return true
            }
            if (key === Qt.Key_Down) {
                InputKeys.focus(filterChips.visible ? filterChips : root.showingLoadError
                                                      ? loadErrorPlaceholder.actionButton : grid)
                return true
            }
            if (key === Qt.Key_Left || key === Qt.Key_Right) {
                const next = toolbarIndex + (key === Qt.Key_Right ? 1 : -1)
                if (next >= 0 && next < toolbar.length)
                    InputKeys.focus(toolbar[next])
                return true
            }
            return false
        }
        if (phase === "press" && key === Qt.Key_Up && grid.activeFocus && grid.count === 0) {
            focusToolbar()
            return true
        }
        if (key === Qt.Key_Down && grid.activeFocus && grid.currentIndex >= 0 && Math.floor(grid.currentIndex / columns)
                === Math.floor((grid.count - 1) / columns) && !Browse.hasMore && shell?.focusMiniPlayer?.(repeat))
            return true
        return grid.count > 0 && grid.routeKey(key, phase, repeat)
    }

    function clearPendingPointerNavigation() {
        pointerNavigationPending = false
        pendingScrollController = null
    }

    function beginPointerNavigation(controller) {
        if (controller)
            pendingScrollController = controller
        stopAwaitingRow()
        if (Browse.seeking)
            Browse.cancelSeek()
        pointerNavigationPending = true
        navigationFocusVisible = false
    }

    function applyPendingPointerNavigation() {
        if (pendingScrollController && pendingScrollController.stopScrolling)
            pendingScrollController.stopScrolling()
        grid.cancelFlick()
        grid.forceLayout()
        const visibleIndex = grid.topLeftVisibleIndex()
        if (visibleIndex < 0) {
            clearPendingPointerNavigation()
            navigationFocusVisible = true
            return true
        }
        const contentX = grid.contentX
        const contentY = grid.contentY
        InputKeys.focusIndexWithoutScrolling(grid, visibleIndex)
        grid.contentX = contentX
        grid.contentY = contentY
        navigationFocusVisible = true
        clearPendingPointerNavigation()
        return true
    }

    function activate() {
        if (barActive) {
            leaveLetterBar()
            return
        }
        if (typeAheadMissed && typeAheadBuffer.length > 0 && grid.activeFocus) {
            searchTypedText()
            return
        }
        if (libraryList && libraryList.activeFocus)
            libraryList.activate()
        else if (sortList && sortList.activeFocus)
            sortList.activate()
        else if (filterList && filterList.activeFocus)
            filterList.activate()
        else if (libraryButton.activeFocus)
            openLibraryMenu()
        else if (retrySearch.activeFocus || searchAccounts.activeFocus)
            (retrySearch.activeFocus ? retrySearch : searchAccounts).activated()
        else if (viewButton.activeFocus)
            toggleViewMode()
        else if (sortButton.activeFocus)
            openSortMenu()
        else if (filterButton.activeFocus)
            openFilterMenu()
        else if (filterChips.activeFocus)
            filterChips.activate()
        else if (clearFiltersButton.activeFocus)
            clearFilters()
        else if (loadErrorPlaceholder.visible && loadErrorPlaceholder.actionButton.activeFocus)
            Browse.retry()
        else
            grid.activate()
    }

    function itemMenuContext(index, deferBackdrop) {
        return {
            model: Browse.items,
            index: index,
            containerId: String(Browse.containerId || ""),
            containerTitle: String(Browse.title || ""),
            deferBackdropDismissal: deferBackdrop
        }
    }

    function longPress() {
        if (!grid.activeFocus || grid.currentIndex < 0 || !hasShell())
            return false
        return shell.openItemMenu(Browse.items.get(grid.currentIndex) || ({}), currentCard(), itemMenuContext(
                                      grid.currentIndex, true))
    }

    function back() {
        if (barActive) {
            leaveLetterBar()
            return true
        }
        if (typeAheadBuffer.length > 0) {
            typeAheadBuffer = ""
            typeAheadMissed = false
            Browse.cancelSeek()
            typeAheadReset.stop()
            return true
        }
        if (libraryOpen || sortOpen || filtersOpen) {
            closeMenus()
            return true
        }
        return false
    }
    ColumnLayout {
        id: libraryLayout
        anchors.fill: parent
        anchors.leftMargin: Metrics.pageMarginPx
        anchors.rightMargin: Metrics.pageMarginPx
        anchors.topMargin: root.contentTopMargin
        anchors.bottomMargin: 0
        spacing: 12
        RowLayout {
            Layout.fillWidth: true
            Layout.rightMargin: -Metrics.pageMarginPx + Metrics.scaled(14)
            spacing: Metrics.scaled(8)

            FocusScope {
                id: libraryButton
                Accessible.role: Accessible.Button
                Accessible.name: qsTr("Library: %1").arg(Browse.title)
                Accessible.onPressAction: root.openLibraryMenu()
                activeFocusOnTab: !root.isFixedBrowseView
                Keys.onReturnPressed: root.openLibraryMenu()
                Keys.onEnterPressed: root.openLibraryMenu()
                Keys.onSpacePressed: root.openLibraryMenu()
                Layout.fillWidth: true
                Layout.preferredHeight: root.toolbarHeight
                focus: true

                Rectangle {
                    anchors.left: titleRow.left
                    anchors.leftMargin: -Metrics.scaled(8)
                    anchors.right: titleRow.right
                    anchors.verticalCenter: titleRow.verticalCenter
                    height: Metrics.scaled(36)
                    radius: Theme.radiusSmall
                    color: libraryButton.activeFocus || root.libraryOpen ? Theme.accentPanel : "transparent"
                    border.width: libraryButton.activeFocus ? Theme.focusBorderWidth : 0
                    border.color: Theme.accent
                }

                // Measure the full strings independently of the two elided widths.
                TextMetrics {
                    id: titleMetrics
                    text: titleText.text
                    font: titleText.font
                    renderType: titleText.renderType
                }
                TextMetrics {
                    id: detailMetrics
                    text: headerDetailText.text
                    font: headerDetailText.font
                    renderType: headerDetailText.renderType
                }

                Row {
                    id: titleRow
                    anchors.left: parent.left
                    anchors.verticalCenter: parent.verticalCenter
                    anchors.leftMargin: 4
                    anchors.rightMargin: 8
                    spacing: 6
                    width: Math.min(Math.ceil(titleMetrics.advanceWidth) + 30, Math.max(0, parent.width
                                                                                        - headerDetailText.width - 12))

                    AppText {
                        id: titleText
                        anchors.verticalCenter: parent.verticalCenter
                        width: Math.max(0, titleRow.width - 30)
                        text: Browse.title.length > 0 ? Browse.title : qsTr("Library")
                        font.pixelSize: Metrics.bodySizePx + 4
                        font.weight: Font.DemiBold
                        maximumLineCount: 1
                        elide: Text.ElideRight
                    }

                    MaterialIcon {
                        id: libraryChevron
                        anchors.verticalCenter: parent.verticalCenter
                        visible: !root.isFixedBrowseView
                        name: root.libraryOpen ? "expand_less" : "expand_more"
                        iconSize: 24
                        iconColor: root.libraryOpen || libraryButton.activeFocus ? Theme.textPrimary :
                                                                                   Theme.textSecondary
                    }
                }

                SourceBadge {
                    readonly property var origin: root.libraryOrigin(Browse.libraryId)
                    anchors.left: titleRow.right
                    anchors.leftMargin: Metrics.scaled(10)
                    anchors.verticalCenter: parent.verticalCenter
                    visible: !!origin && titleRow.x + titleRow.width + width + Metrics.scaled(20) < headerDetailText.x
                    iconUrl: origin ? origin.iconUrl : ""
                    text: origin ? origin.serverName : ""
                }

                SecondaryText {
                    id: headerDetailText
                    anchors.right: parent.right
                    anchors.verticalCenter: parent.verticalCenter
                    text: root.headerDetail()
                    color: Theme.textMuted
                    font.pixelSize: Metrics.metaSizePx
                    maximumLineCount: 1
                    elide: Text.ElideRight
                    // Leave space for the library name before the chevron, even at large text sizes.
                    width: {
                        if (parent.width < Metrics.scaled(120))
                            return 0
                        const free = parent.width - titleMetrics.advanceWidth - 42
                        return Math.min(520, parent.width * 0.52, Math.max(Math.ceil(detailMetrics.advanceWidth) + 1,
                                                                           free))
                    }
                }

                BusySpinner {
                    objectName: "libraryHeaderSpinner"
                    anchors.right: headerDetailText.left
                    anchors.rightMargin: 10
                    anchors.verticalCenter: parent.verticalCenter
                    width: Metrics.scaled(28)
                    height: width
                    running: root.browseLoading
                    visible: running
                }

                MouseArea {
                    anchors.fill: parent
                    onClicked: root.openLibraryMenu()
                }
            }

            ToolbarButton {
                id: retrySearch
                visible: !!root.search && !root.search.busy && root.search.canRetry
                label: qsTr("Try again")
                iconName: "refresh"
                onActivated: {
                    InputKeys.focus(grid)
                    root.search.retry()
                }
            }
            ToolbarButton {
                id: searchAccounts
                visible: !!root.search && !root.search.busy && root.search.needsAccounts
                label: qsTr("Accounts")
                iconName: "person"
                onActivated: root.shell.pushRoute("accounts")
            }
            ToolbarButton {
                id: viewButton
                objectName: "libraryViewButton"
                iconName: root.listMode ? "view_list" : "grid_view"
                label: root.listMode ? qsTr("List") : qsTr("Posters")
                onActivated: root.toggleViewMode()
            }

            ToolbarButton {
                id: sortButton
                objectName: "librarySortButton"
                accessibleLabel: qsTr("Sort by %1, %2").arg(label).arg(root.currentSortOrder() === "Ascending" ? qsTr(
                                                                                                                     "Ascending") :
                                                                                                                 qsTr("Descending"))
                visible: !root.isFixedBrowseView
                iconName: root.currentSortOrder() === "Descending" ? "south" : "north"
                label: root.currentSortLabel()
                checked: root.sortOpen
                onActivated: root.openSortMenu()
            }

            ToolbarButton {
                id: filterButton
                objectName: "libraryFilterButton"
                accessibleLabel: qsTr("Filters (%1 active)").arg(root.activeFilterCount)
                visible: !root.isFixedBrowseView
                iconName: "filter_list"
                label: qsTr("Filter")
                checked: root.filtersOpen
                badge: root.activeFilterCount > 0
                onActivated: root.filtersOpen ? root.closeMenus() : root.openFilterMenu()
            }

            ToolbarButton {
                id: clearFiltersButton
                iconName: "close"
                label: qsTr("Clear")
                accessibleLabel: qsTr("Clear all filters")
                visible: !root.isFixedBrowseView && root.activeFilterCount > 0 && root.lane !== "compact"
                // Clearing removes this button. Focus left on it stayed on an
                // invisible item: no ring, arrows fell through to scrolling,
                // and Enter only cleared again, so a remote could no longer
                // open anything.
                onVisibleChanged: if (!visible && activeFocus)
                                      InputKeys.focus(filterButton)
                onActivated: root.clearFilters()
            }
        }

        SecondaryText {
            Layout.fillWidth: true
            visible: text.length > 0
            text: root.search && !root.search.busy ? [root.search.warning, root.search.limitNotice].filter(Boolean).join(
                                                         " ") : ""
            wrapMode: Text.Wrap
        }

        LibraryFilterChips {
            id: filterChips
            objectName: "libraryFilterChips"
            Layout.fillWidth: true
            entries: !root.isFixedBrowseView && root.activeFilterCount > 0 ? LibraryFilters.chips(root.libraryQuery,
                                                                                                  root.buildFilterChoices(
                                                                                                      )) : []
            onRemoveRequested: entry => root.removeFilterChip(entry)
            onEdgeUp: InputKeys.focus(filterButton)
            onEdgeDown: InputKeys.focus(root.showingLoadError ? loadErrorPlaceholder.actionButton : grid)
            onEmptied: InputKeys.focus(filterButton)
        }

        RowLayout {
            id: resultsRow
            Layout.fillWidth: true
            Layout.rightMargin: -Metrics.pageMarginPx
            Layout.fillHeight: true
            Layout.topMargin: root.listMode ? 0 : Metrics.scaled(6)
            Layout.bottomMargin: mediaInfoBar.visible ? mediaInfoBar.height + Metrics.scaled(10) : 0
            spacing: root.listMode ? Metrics.sectionGapPx : 0

            // List mode's detail controls stay resident and rebind to the
            // current item; no adjacent or off-screen preview panes exist.
            Item {
                id: listPane
                // The pane is a companion column, so it only exists where there is
                // room for one beside the list.
                visible: root.listMode && root.lane !== "compact"
                Layout.preferredWidth: Math.round(root.width * (root.lane === "wide" ? 0.28 : 0.36))
                Layout.fillHeight: true

                ImageCard {
                    id: panePoster
                    objectName: "libraryListPreviewPoster"
                    anchors.top: parent.top
                    anchors.horizontalCenter: parent.horizontalCenter
                    height: Math.round(Math.min(parent.width * root.artworkAspect, parent.height * (root.largeZoom
                                                                                                    ? 0.64 : 0.56)))
                    width: Math.round(height / root.artworkAspect)
                    imageUrl: root.paneItem && root.paneItem.movieId ? Art.url(root.paneItem, root.squareArtwork
                                                                               ? "square" : "poster") : ""
                    fallbackIcon: ItemTypes.icon(root.paneItem ? root.paneItem.itemType : "")
                }

                Item {
                    id: paneHeading
                    readonly property bool metaInline: paneMeta.text.length > 0 && paneTitle.implicitWidth
                                                       + paneMeta.implicitWidth + Metrics.scaled(10) <= width
                    anchors.top: panePoster.bottom
                    anchors.topMargin: Metrics.scaled(root.smallZoom ? 30 : 22)
                    anchors.left: parent.left
                    anchors.right: parent.right
                    height: metaInline ? Math.max(paneTitle.contentHeight, paneMeta.implicitHeight) :
                                         paneTitle.contentHeight + (paneMeta.text.length > 0 ? Metrics.scaled(4)
                                                                                               + paneMeta.implicitHeight :
                                                                                               0)

                    TextMetrics {
                        id: paneTitleMetrics
                        font: paneTitle.font
                        text: paneTitle.text
                    }

                    TextMetrics {
                        id: paneMetaMetrics
                        font: paneMeta.font
                        text: paneMeta.text
                    }

                    AppText {
                        id: paneTitle
                        anchors.top: parent.top
                        anchors.left: parent.left
                        width: paneHeading.metaInline ? implicitWidth : parent.width
                        text: String(root.paneItem && root.paneItem.title || "")
                        font.pixelSize: Metrics.bodySizePx + 4
                        font.weight: Font.DemiBold
                        maximumLineCount: 2
                        wrapMode: Text.Wrap
                        elide: Text.ElideRight
                    }

                    SecondaryText {
                        id: paneMeta
                        anchors.left: paneHeading.metaInline ? paneTitle.right : parent.left
                        anchors.leftMargin: paneHeading.metaInline ? Metrics.scaled(10) : 0
                        y: paneHeading.metaInline ? Math.round(paneTitle.baselineOffset
                                                               + paneTitleMetrics.tightBoundingRect.y
                                                               + paneTitleMetrics.tightBoundingRect.height / 2
                                                               - paneMeta.baselineOffset
                                                               - paneMetaMetrics.tightBoundingRect.y
                                                               - paneMetaMetrics.tightBoundingRect.height / 2) :
                                                    paneTitle.contentHeight + Metrics.scaled(4)
                        text: String(root.paneItem && root.paneItem.subtitle || "")
                        visible: text.length > 0
                        color: Theme.textMuted
                        font.pixelSize: Metrics.metaSizePx
                        maximumLineCount: 1
                        elide: Text.ElideRight
                    }
                }

                AppText {
                    anchors.top: paneHeading.bottom
                    anchors.topMargin: Metrics.scaled(10)
                    anchors.left: parent.left
                    anchors.right: parent.right
                    anchors.bottom: parent.bottom
                    visible: text.length > 0
                    text: String(root.paneItem && root.paneItem.overview || "")
                    color: Theme.textSecondary
                    font.pixelSize: Metrics.bodySizePx
                    lineHeight: 1.2
                    wrapMode: Text.Wrap
                    elide: Text.ElideRight
                }
            }

            NavGrid {
                id: grid
                ReaderView {
                    id: reader
                    content: grid.contentItem
                }
                objectName: "libraryResultsGrid"
                readonly property int memoryMiB: NativeWindow.systemMemoryBytes > 0 ? Math.round(
                                                                                          NativeWindow.systemMemoryBytes
                                                                                          / 1048576) : 2048
                readonly property int artworkMarginRows: Platform.isTV ? (memoryMiB >= 3000 ? 8 : memoryMiB >= 1800 ? 5 : 3) :
                                                                         12
                readonly property int labelBudget: Metrics.scaled(64)
                readonly property int focusPadding: Math.max(2, Metrics.scaled(2))
                property int geometryAnchorIndex: -1
                property bool viewSwitched: false
                property bool revealSelection: false
                holdTraversalSeconds: root.listMode && count > 200 ? 3.5 : 5
                holdSpeedMultiplier: root.listMode ? 1 : 0.5
                Layout.fillWidth: true
                Layout.fillHeight: true
                focus: true
                clip: true
                keyNavigationEnabled: false
                reuseItems: true
                boundsBehavior: Flickable.StopAtBounds
                model: Browse.items
                // The posters end as far from the right edge as they start
                // from the left one, or clear of a letter bar that takes more.
                readonly property int barRoom: letterBar.overlay ? 0 : letterBar.width + Metrics.scaled(10)
                readonly property int endInset: Math.max(Metrics.pageMarginPx, barRoom)
                // Each cell carries its own trailing gap (delegates are
                // cellWidth - gapPx), and the last one's lies in that inset.
                leftMargin: focusPadding
                rightMargin: Math.max(0, focusPadding + endInset - Metrics.gapPx)
                topMargin: focusPadding
                bottomMargin: focusPadding
                // The pixels a whole number of columns cannot use go to both
                // sides. They are counted on the row the grid lies in and move
                // the grid itself: the view counts its columns when a cell
                // changes, and not again when a margin does.
                readonly property int trackWidth: Math.max(1, resultsRow.width - leftMargin - rightMargin)
                Layout.leftMargin: root.listMode ? 0 : Math.floor(trackWidth % root.columns / 2)
                cellWidth: Math.floor((width - leftMargin - rightMargin) / root.columns)
                cellHeight: root.listMode ? Metrics.scaled(root.largeZoom ? 60 : 54) : Math.round((cellWidth - Metrics.gapPx)
                                                                                                  * root.artworkAspect)
                                            + labelBudget

                cacheBuffer: gridReveal.delegatesReady ? cellHeight * artworkMarginRows : 0
                Component.onCompleted: {
                    restoreIndex()
                    requestMoreIfNeeded()
                    gridReveal.reset()
                }
                onHeightChanged: if (activeFocus && !root.pointerNavigationPending)
                                     Qt.callLater(ensureCurrentVisible)
                onCellWidthChanged: scheduleGeometryRelayout()
                onCellHeightChanged: scheduleGeometryRelayout()
                onCountChanged: {
                    if (count <= 0)
                        currentIndex = -1
                    else if (currentIndex < 0 || currentIndex >= count || (root.awaitingRow && root.savedIndex < count))
                        restoreIndex()
                    // The model notifies before the controller publishes the
                    // new cursor. In a sparse match set, a short page may
                    // not even reach the bottom of the visible grid.
                    Qt.callLater(grid.requestMoreIfNeeded)
                }
                // TODO(ui): each scrolled pixel reads the clock and restarts up to three timers (60, 120, 350 ms);
                // count prefetch calls against pages really requested per fling, and see whether one timer serves.
                onContentYChanged: {
                    const now = Date.now()
                    const elapsed = now - root.lastScrollAt
                    if (elapsed > 0 && elapsed < 200 && Math.abs(contentY - root.lastScrollY) * 1000 / elapsed > height
                            * 3)
                        root.scrollingFast = true
                    root.lastScrollAt = now
                    root.lastScrollY = contentY
                    if (root.scrollingFast)
                        scrollSettle.restart()
                    requestPageIfNeeded()
                    artworkWindowDebounce.restart()
                    if (Browse.sparse && !grid.racing && !root.scrollingFast && !artworkWindowThrottle.running)
                        artworkWindowThrottle.start()
                }
                onCurrentIndexChanged: {
                    if (currentIndex >= 0) {
                        root.awaitingRow = root.scrolledAway = false
                        root.savedIndex = currentIndex
                    }
                    letterBar.reveal()
                    requestPageIfNeeded()
                    routeCheckpoint.restart()
                }

                FastWheelHandler {
                    id: gridWheelHandler
                    onScrolled: root.beginPointerNavigation(gridWheelHandler)
                    flickable: grid
                }
                onMovementEnded: root.followPointer()
                onDraggingChanged: if (dragging)
                                       root.beginPointerNavigation(null)
                LetterScrollBar {
                    id: letterBar
                    overlay: Metrics.coarsePointer
                    anchors.top: parent.top
                    anchors.right: parent.right
                    anchors.bottom: parent.bottom
                    // Wide enough to aim at: a finger, a magic remote across
                    // the room, or a mouse.
                    width: Metrics.coarsePointer ? Math.round(Metrics.touchTargetPx * 0.75) : Platform.isTV
                                                   ? Metrics.scaled(28) : Metrics.scaled(20)
                    // Above the delegate MouseArea below, which fills the view
                    // and would otherwise grab every press over the bar.
                    z: 4
                    flickable: grid
                    letters: root.alphabetLetters
                    columns: root.columns
                    rowHeight: grid.cellHeight
                    label: root.currentAlphabetLabel
                    labelEnabled: root.longList
                    active: root.barActive
                    activeIndex: root.barIndex
                    // The magic remote points and drags, so a television is
                    // not on its own a reason to make the bar inert.
                    interactive: Platform.hasPointer
                    onScrolled: root.beginPointerNavigation(null)
                    onLetterChosen: index => {
                        root.beginPointerNavigation(null)
                        root.jumpToLetter(index)
                    }
                }
                // Where a fast hold lets go is where loading starts.
                onRacingChanged: if (!racing)
                                     requestMoreIfNeeded()
                onEdgeUp: root.focusToolbar()
                onAccepted: root.activateCurrent()
                onHoldStarted: Browse.prefetchNextPage()

                function restoreIndex() {
                    const target = root.savedIndex
                    root.awaitingRow = false
                    currentIndex = count > 0 ? Math.max(0, Math.min(target, count - 1)) : -1
                    if (count > 0 && target >= count && (Browse.loadingMore || Browse.hasMore)) {
                        root.savedIndex = target
                        root.awaitingRow = true
                    }
                    ensureCurrentVisible()
                    // Added rows are announced while the view is still laying
                    // them out, when it cannot scroll past the old end.
                    Qt.callLater(ensureCurrentVisible)
                }
                function scheduleGeometryRelayout() {
                    if (!geometryRelayout.running)
                        geometryAnchorIndex = shapeAnchor()
                    geometryRelayout.restart()
                }

                function applyGeometryRelayout() {
                    const anchor = geometryAnchorIndex
                    if (viewSwitched) {
                        // The preview column changes the grid width at polish.
                        // Finish that resize before placing anything.
                        libraryLayout.ensurePolished()
                        geometryRelayout.stop()
                    }
                    if (revealSelection) {
                        forceLayout()
                        ensureCurrentVisible()
                    } else
                        restoreShapeAnchor(anchor)
                    viewSwitched = revealSelection = false
                    geometryAnchorIndex = -1
                    requestMoreIfNeeded()
                }

                Timer {
                    id: geometryRelayout
                    interval: 0
                    onTriggered: grid.applyGeometryRelayout()
                }

                function selectionInView() {
                    const card = currentItem
                    return Boolean(card) && card.y + card.height > contentY && card.y < contentY + height
                }

                function ensureCurrentVisible() {
                    if (currentIndex >= 0)
                        positionViewAtIndex(currentIndex, GridView.Contain)
                }

                function lastLikelyVisibleIndex() {
                    if (count <= 0 || cellHeight <= 0 || columns <= 0)
                        return -1
                    const firstRow = Math.max(0, Math.floor((contentY - originY) / cellHeight))
                    const visibleRows = Math.ceil(height / cellHeight) + 3
                    return Math.min(count - 1, (firstRow + visibleRows) * columns - 1)
                }

                function firstLikelyVisibleIndex() {
                    if (count <= 0 || cellHeight <= 0 || columns <= 0)
                        return -1
                    return Math.min(count - 1, Math.max(0, Math.floor((contentY - originY) / cellHeight) * columns))
                }

                function requestMoreIfNeeded() {
                    if (count <= 0 || !gridReveal.delegatesReady)
                        return
                    const visibleHead = firstLikelyVisibleIndex()
                    const visibleTail = Math.max(currentIndex, lastLikelyVisibleIndex())
                    Browse.prefetchVisibleRange(visibleHead, visibleTail)
                    if (root.awaitingRow)
                        Browse.prefetchNextPage()
                }

                function requestPageIfNeeded() {
                    if (count <= 0)
                        return
                    Browse.prefetchPageForIndex(Math.max(currentIndex, lastLikelyVisibleIndex()))
                }

                Timer {
                    id: artworkWindowDebounce
                    interval: 60
                    repeat: false
                    onTriggered: {
                        root.followPointer()
                        grid.requestMoreIfNeeded()
                    }
                }

                Timer {
                    id: scrollSettle
                    interval: 120
                    repeat: false
                    onTriggered: {
                        root.scrollingFast = false
                        grid.requestMoreIfNeeded()
                    }
                }

                // While the view keeps moving, a sparse listing still loads
                // what is under it a few times a second.
                Timer {
                    id: artworkWindowThrottle
                    interval: 350
                    repeat: false
                    onTriggered: grid.requestMoreIfNeeded()
                }

                Timer {
                    id: routeCheckpoint
                    interval: 250
                    repeat: false
                    onTriggered: root.checkpointRoute()
                }

                delegate: root.listMode ? listRowComponent : posterCardComponent

                Component {
                    id: posterCardComponent

                    MediaItemCard {
                        id: gridDelegate
                        Accessible.ignored: artworkPooled || !loaded
                        Accessible.role: Accessible.Button
                        Accessible.name: reader.active && loaded ? spokenName() : ""
                        Accessible.focusable: true
                        Accessible.focused: focused
                        Accessible.onPressAction: root.openDetailsAt(index)
                        rowCoversState: true

                        required property int index
                        required property bool loaded
                        property bool artworkPooled: false
                        GridView.onPooled: artworkPooled = true
                        GridView.onReused: artworkPooled = false

                        width: grid.cellWidth - Metrics.gapPx
                        height: grid.cellHeight
                        downloadMark: root.shell && root.shell.downloadMark ? root.shell.downloadMark(item
                                                                                                      && item.movieId) :
                                                                              ""
                        shell: root.shell
                        kind: root.squareArtwork ? "square" : "poster"
                        smallCaption: Metrics.captionsSmall(width)
                        preferEpisodeTitle: Browse.viewKind === "search"
                        useSeriesPoster: true
                        focused: Metrics.keyboardFocusActive && root.navigationFocusVisible && grid.activeFocus &&
                                 !root.barActive && gridDelegate.GridView.isCurrentItem
                        pressed: gridPointer.pressedIndex === index
                        artworkVisible: true
                        // Buffered delegates must not enter the render queue:
                        // scrolling cancels old requests and loads the viewport
                        // first. Browse prefetch warms artwork separately.
                        // Delegate y is initially zero while GridView lays out
                        // buffered/reused cells. Use the model row and origin
                        // instead so those transient positions cannot start IO.
                        artworkDeferred: grid.racing || root.scrollingFast
                        artworkEnabled: loaded && !artworkPooled && grid.cellHeight > 0 && root.columns > 0 && (Math.floor(
                                                                                                                    index / root.columns)
                                                                                                                + 1) * grid.cellHeight
                                        > grid.contentY - grid.originY && Math.floor(index / root.columns)
                                        * grid.cellHeight < grid.contentY - grid.originY + grid.height

                        Component.onCompleted: gridReveal.schedule()
                        onArtworkReadyChanged: gridReveal.schedule()

                        // A row not fetched yet: the letter it is under, so a
                        // fling across an unloaded stretch still reads as A..Z.
                        Rectangle {
                            width: parent.width
                            height: parent.artHeight
                            radius: Theme.radiusMedium
                            color: Theme.bgRaised
                            border.width: 1
                            border.color: Theme.border
                            opacity: gridDelegate.loaded ? 0 : 1
                            visible: opacity > 0

                            Behavior on opacity {
                                NumberAnimation {
                                    duration: Theme.reducedMotion ? 0 : 160
                                }
                            }

                            AppText {
                                anchors.centerIn: parent
                                text: !gridDelegate.loaded && Browse.alphabetical && Browse.alphabetRevision >= 0
                                      ? Browse.labelAt(gridDelegate.index) : ""
                                font.pixelSize: Math.round(parent.width * 0.42)
                                font.weight: Font.Bold
                                color: Theme.textMuted
                                opacity: 0.35
                            }
                        }
                    }
                }

                Component {
                    id: listRowComponent

                    Item {
                        id: listRow

                        required property int index
                        required property var item
                        required property bool loaded
                        required property string displayTitle
                        required property string displaySubtitle

                        property bool pooled: false
                        GridView.onPooled: pooled = true
                        GridView.onReused: pooled = false
                        Accessible.ignored: pooled || !loaded
                        Accessible.role: Accessible.Button
                        Accessible.name: reader.active && loaded && !pooled ? spokenName() : ""
                        Accessible.focusable: true
                        Accessible.focused: Metrics.keyboardFocusActive && root.navigationFocusVisible
                                            && grid.activeFocus && !root.barActive && GridView.isCurrentItem
                        Accessible.onPressAction: root.openDetailsAt(index)

                        function spokenName() {
                            const parts = [displayTitle, displaySubtitle]
                            const progress = ItemTypes.progress(item)
                            if (progress > 0)
                                parts.push(qsTr("%1% played").arg(Math.floor(progress * 100)))
                            else if (rowWatchedMark.visible)
                                parts.push(qsTr("Watched"))
                            return parts.filter(Boolean).join(" · ")
                        }

                        // Consumed by the shared highlight delegate.
                        readonly property real focusOutlineHeight: height - Metrics.scaled(6)

                        width: grid.cellWidth - Metrics.gapPx
                        height: grid.cellHeight

                        AppText {
                            anchors.left: parent.left
                            anchors.leftMargin: Metrics.scaled(14)
                            anchors.right: rowSubtitle.left
                            anchors.rightMargin: Metrics.scaled(16)
                            anchors.verticalCenter: parent.verticalCenter
                            text: listRow.loaded ? listRow.displayTitle : Browse.alphabetical
                                                   && Browse.alphabetRevision >= 0 ? Browse.labelAt(listRow.index)
                                                                                     + "…" : "…"
                            opacity: listRow.loaded ? 1 : 0.4
                            font.pixelSize: Metrics.bodySizePx + Metrics.scaled(2)
                            font.weight: listRow.GridView.isCurrentItem ? Font.DemiBold : Font.Medium
                            color: listRow.GridView.isCurrentItem ? Theme.textPrimary : Theme.textSecondary
                            maximumLineCount: 1
                            elide: Text.ElideRight
                        }

                        SecondaryText {
                            id: rowSubtitle
                            anchors.right: rowWatchedMark.left
                            anchors.rightMargin: rowWatchedMark.width > 0 ? Metrics.scaled(8) : 0
                            anchors.verticalCenter: parent.verticalCenter
                            text: listRow.displaySubtitle
                            color: Theme.textMuted
                            font.pixelSize: Metrics.metaSizePx + Metrics.scaled(1)
                            maximumLineCount: 1
                        }

                        // Keeps its place on unwatched rows so the years line up.
                        MaterialIcon {
                            id: rowWatchedMark
                            objectName: "libraryListWatchedMark"
                            anchors.right: parent.right
                            anchors.rightMargin: Metrics.scaled(14)
                            anchors.verticalCenter: parent.verticalCenter
                            width: listRow.loaded && ItemTypes.supportsWatchedState(listRow.item.itemType) ? iconSize :
                                                                                                             0

                            visible: width > 0 && ItemTypes.progress(listRow.item) <= 0 && ItemTypes.isWatched(
                                         listRow.item)
                            name: "check"
                            iconSize: Metrics.scaled(18)
                            iconColor: Theme.textMuted
                        }

                        Component.onCompleted: gridReveal.schedule()
                    }
                }
                highlightFollowsCurrentItem: true
                highlight: Item {
                    z: 2

                    Rectangle {
                        anchors.top: parent.top
                        anchors.left: parent.left
                        anchors.right: parent.right
                        height: grid.currentItem ? grid.currentItem.focusOutlineHeight : parent.height
                        color: "transparent"
                        radius: Math.max(0, Theme.radiusMedium - Theme.focusBorderWidth)
                        border.width: Theme.focusBorderWidth
                        border.color: root.navigationFocusVisible && ((Metrics.keyboardFocusActive && grid.activeFocus
                                                                       && !root.barActive) || (root.listMode
                                                                                               && Metrics.coarsePointer
                                                                                               && root.touchPreviewItemId.length
                                                                                               > 0 && root.touchPreviewItemId
                                                                                               === String(root.paneItem
                                                                                                          ? root.paneItem.movieId :
                                                                                                            ""))) ? Theme.accent :
                                                                                                                    "transparent"
                    }
                }

                pullable: true
                PullToRefresh {
                    view: grid
                    busy: Browse.loadingMore
                    onRequested: App.refreshLibrary()
                }

                GridPointerArea {
                    id: gridPointer
                    scope: Browse.containerId || ""
                    view: grid
                    onActivated: (index, button) => root.activatePointerIndex(index, button)
                    onContextRequested: index => {
                        if (root.shell)
                            root.shell.openItemMenu(Browse.items.get(index), grid.itemAtIndex(index), root.itemMenuContext(index,
                                                                                                                           true))
                    }
                    onContextGestureEnded: if (root.shell)
                                               root.shell.finishItemMenuOpeningGesture()
                }
            }
        }
    }

    Rectangle {
        anchors.right: parent.right
        anchors.top: parent.top
        anchors.rightMargin: Metrics.pageMarginPx
        anchors.topMargin: root.menuTop
        width: typeAheadRow.implicitWidth + 30
        height: 40
        radius: height / 2
        visible: root.typeAheadBuffer.length > 0
        color: Theme.floatingPanel
        border.width: 1
        border.color: root.typeAheadMissed ? Theme.border : Theme.accent
        z: 30

        Row {
            id: typeAheadRow
            anchors.centerIn: parent
            spacing: Metrics.scaled(10)

            AppText {
                anchors.verticalCenter: parent.verticalCenter
                text: root.typeAheadBuffer
                font.pixelSize: Metrics.bodySizePx
                font.weight: Font.DemiBold
            }
            // Finding a title in rows not loaded yet takes a fetch or two.
            BusySpinner {
                anchors.verticalCenter: parent.verticalCenter
                width: Metrics.scaled(18)
                height: width
                running: Boolean(Browse.seeking)
                visible: running
            }
            SecondaryText {
                anchors.verticalCenter: parent.verticalCenter
                visible: root.typeAheadMissed
                text: Platform.isTV ? qsTr("OK to search") : qsTr("Enter to search")
                font.pixelSize: Metrics.metaSizePx
            }
        }
    }

    BusySpinner {
        objectName: "libraryLoadingSpinner"
        anchors.centerIn: parent
        running: grid.count === 0 && root.browseLoading
        visible: running
    }

    EmptyPlaceholder {
        id: loadErrorPlaceholder
        objectName: "libraryErrorPlaceholder"
        anchors.centerIn: parent
        width: Math.min(parent.width - 2 * Metrics.pageMarginPx, Metrics.scaled(480))
        visible: root.showingLoadError
        error: true
        title: qsTr("Couldn’t load this library")
        detail: root.loadErrorText
        actionText: qsTr("Try again")
        actionObjectName: "libraryRetryButton"
        onActionTriggered: Browse.retry()
    }

    SecondaryText {
        objectName: "libraryEmptyText"
        anchors.centerIn: parent
        width: Math.max(0, parent.width - 2 * Metrics.pageMarginPx)
        horizontalAlignment: Text.AlignHCenter
        wrapMode: Text.Wrap
        visible: grid.count === 0 && !root.browseLoading && !root.browseLoadFailed
        text: root.search ? (root.search.failed ? qsTr("Couldn’t search") : qsTr("No matches")) : root.activeFilterCount
                            > 0 ? qsTr("No items match these filters.") : qsTr("This library is empty.")
    }

    Timer {
        id: typeAheadReset
        interval: 1250
        repeat: false
        onTriggered: {
            root.typeAheadBuffer = ""
            root.typeAheadMissed = false
        }
    }

    // Kodi-style single-line media info for the focused item.
    TechnicalDetailsBar {
        id: mediaInfoBar
        objectName: "libraryMediaInfoBar"
        visible: root.mediaInfo !== null && root.pinnedMediaInfo && hasContent
        anchors.bottom: parent.bottom
        anchors.bottomMargin: 0
        anchors.right: parent.right
        anchors.rightMargin: 0
        width: Math.min(parent.width, root.listMode ? grid.cellWidth - Metrics.gapPx : Math.max(0, grid.width
                                                                                                - grid.leftMargin
                                                                                                - grid.rightMargin))

        height: implicitHeight
        info: root.mediaInfo
        z: 18
    }
    MouseArea {
        anchors.fill: parent
        visible: root.libraryOpen || root.sortOpen || root.filtersOpen
        z: 19
        onClicked: root.closeMenus()
    }

    readonly property real menuAvailableHeight: Math.max(Metrics.scaled(180), root.height - root.menuTop - (
                                                             mediaInfoBar.visible ? mediaInfoBar.height + Metrics.scaled(
                                                                                        12) : Metrics.pageMarginPx))

    LazyMenuPanel {
        id: libraryPanel
        objectName: "libraryPickerMenu"
        open: root.libraryOpen && !root.isFixedBrowseView
        anchors.top: parent.top
        anchors.left: parent.left
        anchors.topMargin: root.menuTop
        anchors.leftMargin: Metrics.pageMarginPx
        width: Metrics.menuPanelWidth(root.width, 360)
        maximumHeight: Math.min(Metrics.scaled(420), root.menuAvailableHeight)
        z: 22
        model: root.libraryEntries
        currentIndex: root.libraryIndex
        edgeEscapeItem: libraryButton
        checkedFor: function (entry) {
            return entry && String(entry.libraryId) === String(Browse.libraryId || "")
        }
        onMoved: index => root.libraryIndex = index
        onDismissed: root.closeMenus()
        onAccepted: entry => root.activateLibraryIndex(entry.index)
    }

    LazyMenuPanel {
        id: sortPanel
        objectName: "librarySortMenu"
        anchors.top: parent.top
        anchors.right: parent.right
        anchors.topMargin: root.menuTop
        anchors.rightMargin: Metrics.pageMarginPx
        width: Metrics.menuPanelWidth(root.width, 320)
        open: root.sortOpen
        maximumHeight: root.menuAvailableHeight
        z: 20
        model: root.sortEntries
        currentIndex: root.sortIndex
        edgeEscapeItem: sortButton
        checkedFor: function (entry) {
            return String(entry && entry.value || "").indexOf("order:") === 0 ? String(entry.value).split(":")[1] === root.currentSortOrder() :
                                                                                entry && entry.value
                                                                                === root.currentSortBy()
        }
        onMoved: index => root.sortIndex = index
        onDismissed: root.closeMenus()
        onAccepted: entry => root.activateSortEntry(entry)
    }

    LazyMenuPanel {
        id: filterPanel
        objectName: "libraryFilterMenu"
        anchors.top: parent.top
        anchors.right: parent.right
        anchors.topMargin: root.menuTop
        anchors.rightMargin: Metrics.pageMarginPx
        width: Metrics.menuPanelWidth(root.width, 440)
        open: root.filtersOpen
        maximumHeight: Math.min(Metrics.scaled(760), root.menuAvailableHeight)
        z: 21
        model: root.filterEntries
        currentIndex: root.filterIndex
        edgeEscapeItem: filterButton
        title: root.activeFilterCount > 0 ? qsTr("Filters · %n on", "", root.activeFilterCount) : qsTr("Filters")
        selectionStyle: "check"
        onMoved: index => root.filterIndex = index
        onDismissed: root.closeMenus()
        onAccepted: entry => root.activateFilterEntry(entry)
    }
}
