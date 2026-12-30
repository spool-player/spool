import QtQuick
import QtQuick.Layouts
import Qt.labs.qmlmodels
import QtTest
import Spool
import "../../qml/primitives" as Primitives
import "../../qml/theme"

TestCase {
    id: testCase
    name: "MediaItemCard"
    width: 640
    height: 480
    visible: true
    when: windowShown

    readonly property real ticksPerSecond: 10000000
    readonly property real hourTicks: 3600 * ticksPerSecond

    TestScreenshot {
        id: screenshot
    }

    Component {
        id: cardComponent

        Primitives.MediaItemCard {
            width: 180
            height: 330
            item: ({})
        }
    }

    Component {
        id: imageComponent

        Primitives.ImageCard {
            width: 200
            height: 300
        }
    }

    Component {
        id: rowComponent

        Primitives.MediaListRow {
            ReaderView {
                id: testReader
            }
            readerActive: testReader.active
            width: 480
            item: ({})
        }
    }

    Component {
        id: dynamicListComponent

        ListView {
            width: 400
            height: 340
            orientation: ListView.Horizontal
            model: TableModel {
                TableModelColumn {
                    display: "item"
                }
                rows: [
                    {
                        "item": {
                            "movieId": "aaaaaaaa:film-1",
                            "title": "Harbor Lights",
                            "itemType": "Movie",
                            "year": 2024,
                            "played": false,
                            "resumeTicks": 0,
                            "runtimeTicks": 36000000000
                        }
                    }
                ]
            }
            delegate: Primitives.MediaItemCard {
                required property var display
                width: 160
                height: 300
                kind: "poster"
                item: display
            }
        }
    }

    Component {
        id: libraryMediaRowComponent

        Primitives.MediaRow {
            width: 600
            cardKind: "library"
            cardWidth: 180
            cardGap: 16
            model: [
                {
                    "name": "Films",
                    "libraryId": "aaaaaaaa:movies",
                    "collectionType": "movies",
                    "played": true,
                    "item": {
                        "itemType": "CollectionFolder",
                        "played": true,
                        "resumeTicks": 18000000000,
                        "runtimeTicks": 36000000000
                    }
                }
            ]
        }
    }

    Component {
        id: personMediaRowComponent

        Primitives.MediaRow {
            width: 600
            cardKind: "person"
            cardWidth: 140
            cardGap: 16
            model: [
                {
                    "name": "Morgan Reed",
                    "role": "Director",
                    "played": true,
                    "item": {
                        "itemType": "Person",
                        "played": true,
                        "resumeTicks": 18000000000,
                        "runtimeTicks": 36000000000
                    }
                }
            ]
        }
    }

    Component {
        id: showcaseComponent

        Rectangle {
            id: stage
            property bool compact: width < 600
            property real posterW: compact ? 86 : Math.min(132, Math.floor((width - Metrics.scaled(96)) / 6.5))
            color: Theme.bg

            ColumnLayout {
                anchors.fill: parent
                anchors.margins: Metrics.scaled(12)
                spacing: Metrics.scaled(10)

                Primitives.AppText {
                    text: "Cards — " + stage.width + "x" + stage.height + " @ " + Metrics.zoomPercent + "%"
                    font.pixelSize: Metrics.bodySizePx
                    font.weight: Font.DemiBold
                }

                Flow {
                    Layout.fillWidth: true
                    spacing: Metrics.scaled(10)

                    // Played poster on bright artwork
                    Primitives.MediaItemCard {
                        width: stage.posterW
                        height: Math.round(width * 1.5) + Metrics.scaled(46)
                        kind: "poster"
                        fallbackTint: "#EFECE4"
                        item: ({
                                   "itemType": "Movie",
                                   "title": "Sunlit Coast",
                                   "year": 2024,
                                   "played": true
                               })
                    }

                    // In-progress poster
                    Primitives.MediaItemCard {
                        width: stage.posterW
                        height: Math.round(width * 1.5) + Metrics.scaled(46)
                        kind: "poster"
                        fallbackTint: "#DCE6F2"
                        item: ({
                                   "itemType": "Movie",
                                   "title": "Midnight Express",
                                   "year": 2023,
                                   "played": false,
                                   "resumeTicks": 16200000000,
                                   "runtimeTicks": 36000000000
                               })
                    }

                    // Narrow 120px poster with BOTH source pill and watched tick
                    Primitives.MediaItemCard {
                        width: 120
                        height: Math.round(width * 1.5) + Metrics.scaled(46)
                        kind: "poster"
                        badgeText: "Living Room Server"
                        fallbackTint: "#F5F2EB"
                        item: ({
                                   "itemType": "Movie",
                                   "title": "Narrow Poster",
                                   "year": 2025,
                                   "played": true
                               })
                    }

                    // The same with a downloaded and watched film
                    Primitives.MediaItemCard {
                        width: 120
                        height: Math.round(width * 1.5) + Metrics.scaled(46)
                        kind: "poster"
                        badgeText: "Living Room Server"
                        downloadMark: "done"
                        fallbackTint: "#F5F2EB"
                        item: ({
                                   "itemType": "Movie",
                                   "title": "Kept Poster",
                                   "year": 2025,
                                   "played": true
                               })
                    }

                    // Unplayed poster (clean)
                    Primitives.MediaItemCard {
                        width: stage.posterW
                        height: Math.round(width * 1.5) + Metrics.scaled(46)
                        kind: "poster"
                        fallbackTint: "#28303D"
                        item: ({
                                   "itemType": "Movie",
                                   "title": "Untouched Film",
                                   "year": 2022,
                                   "played": false
                               })
                    }

                    // Played landscape episode on bright artwork
                    Primitives.MediaItemCard {
                        width: stage.compact ? 156 : Math.round(stage.posterW * 1.55)
                        height: Math.round(width * 9 / 16) + Metrics.scaled(46)
                        kind: "landscape"
                        badgeText: "Home Media"
                        fallbackTint: "#FAF6E8"
                        item: ({
                                   "itemType": "Episode",
                                   "seriesName": "Northern Line",
                                   "title": "Pilot",
                                   "subtitle": "S1 E1",
                                   "played": true
                               })
                    }

                    // Series with 3 episodes left (focused on TV, with MediaRow's focus outline)
                    Primitives.MediaItemCard {
                        id: focusedSeriesCard
                        width: stage.posterW
                        height: Math.round(width * 1.5) + Metrics.scaled(46)
                        kind: "poster"
                        focused: !stage.compact
                        fallbackTint: "#2A3644"
                        item: ({
                                   "itemType": "Series",
                                   "title": "Northern Line",
                                   "year": 2024,
                                   "recursiveItemCount": 12,
                                   "unplayedCount": 3,
                                   "played": false
                               })

                        Rectangle {
                            visible: focusedSeriesCard.focused
                            anchors.top: parent.top
                            anchors.left: parent.left
                            anchors.right: parent.right
                            height: focusedSeriesCard.focusOutlineHeight
                            color: "transparent"
                            radius: Math.max(0, Theme.radiusMedium - Theme.focusBorderWidth)
                            border.width: Theme.focusBorderWidth
                            border.color: Theme.accent
                        }
                    }

                    // Narrow 120px poster with BOTH source pill and 99+ count
                    Primitives.MediaItemCard {
                        width: 120
                        height: Math.round(width * 1.5) + Metrics.scaled(46)
                        kind: "poster"
                        badgeText: "Living Room Server"
                        fallbackTint: "#F5F2EB"
                        item: ({
                                   "itemType": "Series",
                                   "title": "Long Archive",
                                   "year": 2025,
                                   "recursiveItemCount": 140,
                                   "unplayedCount": 120,
                                   "played": false
                               })
                    }

                    // Watched series (0 left -> tick)
                    Primitives.MediaItemCard {
                        width: stage.posterW
                        height: width + Metrics.scaled(46)
                        kind: "square"
                        fallbackTint: "#E7F0E4"
                        item: ({
                                   "itemType": "Series",
                                   "title": "Winter Harbor",
                                   "year": 2021,
                                   "recursiveItemCount": 3,
                                   "unplayedCount": 0,
                                   "played": true
                               })
                    }

                    // Non-media album (must show nothing)
                    Primitives.MediaItemCard {
                        width: stage.posterW
                        height: width + Metrics.scaled(46)
                        kind: "square"
                        fallbackTint: "#30283D"
                        item: ({
                                   "itemType": "MusicAlbum",
                                   "title": "Quiet Nights",
                                   "year": 2020,
                                   "played": true,
                                   "resumeTicks": 18000000000,
                                   "runtimeTicks": 36000000000
                               })
                    }
                }

                Primitives.AppText {
                    text: "List rows"
                    font.pixelSize: Metrics.bodySizePx
                    font.weight: Font.DemiBold
                }

                ColumnLayout {
                    Layout.fillWidth: true
                    spacing: Metrics.scaled(4)

                    Primitives.MediaListRow {
                        Layout.fillWidth: true
                        kind: "poster"
                        showChevron: true
                        item: ({
                                   "itemType": "Movie",
                                   "title": "Sunlit Coast",
                                   "year": 2024,
                                   "played": true
                               })
                    }

                    Primitives.MediaListRow {
                        Layout.fillWidth: true
                        kind: "landscape"
                        showChevron: true
                        item: ({
                                   "itemType": "Episode",
                                   "seriesName": "Northern Line",
                                   "title": "Crossing",
                                   "episodeCode": "S1 E2",
                                   "played": false,
                                   "resumeTicks": 18000000000,
                                   "runtimeTicks": 36000000000
                               })
                    }

                    Primitives.MediaListRow {
                        Layout.fillWidth: true
                        kind: "poster"
                        showChevron: true
                        item: ({
                                   "itemType": "Series",
                                   "title": "Northern Line",
                                   "recursiveItemCount": 12,
                                   "unplayedCount": 3,
                                   "played": false
                               })
                    }

                    Primitives.MediaListRow {
                        Layout.fillWidth: true
                        kind: "poster"
                        showChevron: true
                        item: ({
                                   "itemType": "Series",
                                   "title": "Winter Harbor",
                                   "recursiveItemCount": 12,
                                   "unplayedCount": 0,
                                   "played": true
                               })
                    }

                    Primitives.MediaListRow {
                        Layout.fillWidth: true
                        kind: "poster"
                        showChevron: true
                        item: ({
                                   "itemType": "Movie",
                                   "title": "Untouched Film",
                                   "year": 2022,
                                   "played": false
                               })
                    }

                    Primitives.MediaListRow {
                        Layout.fillWidth: true
                        kind: "square"
                        trailingText: "3:42"
                        item: ({
                                   "itemType": "Audio",
                                   "title": "Track One",
                                   "played": true
                               })
                    }
                }

                Item {
                    Layout.fillHeight: true
                }
            }
        }
    }

    function countItems(rootItem) {
        if (!rootItem)
            return 0
        let total = 1
        const kids = rootItem.children || []
        for (let i = 0; i < kids.length; ++i)
            total += countItems(kids[i])
        return total
    }

    function countQObjects(rootObj) {
        const seen = []
        function walk(obj) {
            if (!obj || seen.indexOf(obj) >= 0)
                return
            seen.push(obj)
            const lists = [obj.data, obj.children, obj.resources]
            for (let l = 0; l < lists.length; ++l) {
                const arr = lists[l]
                if (!arr || arr.length === undefined)
                    continue
                for (let i = 0; i < arr.length; ++i)
                    walk(arr[i])
            }
        }
        walk(rootObj)
        return seen.length
    }

    function isShown(item) {
        return Boolean(item && item.visible)
    }

    function findByObjectName(rootItem, targetName) {
        if (!rootItem)
            return null
        if (rootItem.objectName === targetName)
            return rootItem
        const kids = rootItem.children || []
        for (let i = 0; i < kids.length; ++i) {
            const match = findByObjectName(kids[i], targetName)
            if (match)
                return match
        }
        return null
    }

    // Dimming alone is hard to see on a dark poster.
    function test_pressedArtDipsWithWhatIsOnIt() {
        const card = createTemporaryObject(cardComponent, testCase, {
                                               "item": {
                                                   "title": "Harbor Lights",
                                                   "itemType": "Movie",
                                                   "runtimeTicks": 2 * hourTicks,
                                                   "resumeTicks": hourTicks
                                               }
                                           })
        verify(card)
        const bar = findChild(card, "mediaCardProgressBar")
        const left = bar.mapToItem(card, 0, 0).x
        compare(left, 0)
        // A mouse has its hover to go by.
        const art = bar.parent
        card.pressed = true
        wait(120)
        compare(art.opacity, 1)
        compare(art.scale, 1)
        card.pressed = false
        Metrics.coarsePointer = true
        card.pressed = true
        tryVerify(() => Math.abs(bar.mapToItem(card, 0, 0).x - 180 * 0.015) < 0.01)
        compare(card.width, 180)
        card.pressed = false
        tryVerify(() => bar.mapToItem(card, 0, 0).x === 0)
        Metrics.coarsePointer = false
    }

    function textItem(parent, text) {
        if (parent.text === text && parent.verticalAlignment !== undefined)
            return parent
        for (const child of parent.children) {
            const found = textItem(child, text)
            if (found)
                return found
        }
        return null
    }

    function test_missingArtworkTextIsCentred_data() {
        return [
                    {
                        "tag": "short",
                        "text": "1999"
                    },
                    {
                        "tag": "wrapped",
                        "text": "A title long enough to need more than one line"
                    }
                ]
    }

    function test_missingArtworkTextIsCentred(data) {
        const card = createTemporaryObject(imageComponent, testCase, {
                                               "fallbackText": data.text
                                           })
        const label = textItem(card, data.text)
        verify(label)
        // Where the words are, not the item holding them.
        const inset = label.verticalAlignment === Text.AlignVCenter ? (label.height - label.contentHeight) / 2 : 0
        const middle = label.mapToItem(card, 0, inset + label.contentHeight / 2).y
        fuzzyCompare(middle, card.height / 2, 1)
        verify(label.contentHeight > 0)
    }

    function test_missingArtworkIcon_data() {
        return [
                    {
                        "tag": "album",
                        "kind": "square",
                        "type": "MusicAlbum",
                        "icon": "music_note"
                    },
                    {
                        "tag": "artist",
                        "kind": "square",
                        "type": "MusicArtist",
                        "icon": "person"
                    },
                    {
                        "tag": "series",
                        "kind": "poster",
                        "type": "Series",
                        "icon": "tv"
                    },
                    {
                        "tag": "film",
                        "kind": "poster",
                        "type": "Movie",
                        "icon": "movie"
                    }
                ]
    }

    function test_missingArtworkIcon(data) {
        const card = createTemporaryObject(cardComponent, testCase, {
                                               "kind": data.kind,
                                               "item": {
                                                   "title": "Harbor",
                                                   "itemType": data.type,
                                                   "year": 1999
                                               }
                                           })
        compare(findChild(card, "mediaCardArtwork").fallbackIcon, data.icon)
    }

    function test_playedFilmShowsTickOnEveryShape() {
        const shapes = ["poster", "landscape", "square"]
        for (let i = 0; i < shapes.length; ++i) {
            const card = createTemporaryObject(cardComponent, testCase, {
                                                   "kind": shapes[i],
                                                   "item": {
                                                       "itemType": "Movie",
                                                       "title": "Harbor Lights",
                                                       "year": 2024,
                                                       "played": true
                                                   }
                                               })
            verify(card !== null)
            const badge = findByObjectName(card, "mediaCardStateBadge")
            const label = findByObjectName(card, "mediaCardStateLabel")
            const bar = findByObjectName(card, "mediaCardProgressBar")
            verify(badge !== null, "state badge exists on " + shapes[i])
            verify(label !== null, "state label exists on " + shapes[i])
            compare(badge.visible, true, "played movie shows tick on " + shapes[i])
            compare(label.text, "check", "tick uses Material check glyph on " + shapes[i])
            compare(isShown(bar), false, "played movie hides progress bar on " + shapes[i])
        }

        const supportedTypes = ["Movie", "Episode", "Video", "MusicVideo", "Series", "Season", "BoxSet"]
        for (let j = 0; j < supportedTypes.length; ++j) {
            const card = createTemporaryObject(cardComponent, testCase, {
                                                   "kind": "poster",
                                                   "item": {
                                                       "itemType": supportedTypes[j],
                                                       "title": "Sample " + supportedTypes[j],
                                                       "recursiveItemCount": 12,
                                                       "played": true
                                                   }
                                               })
            const badge = findByObjectName(card, "mediaCardStateBadge")
            verify(badge !== null)
            compare(badge.visible, true, supportedTypes[j] + " carries watched state")
        }
    }

    function test_inProgressShowsProgressBarOnlyIncludingPosters() {
        const shapes = ["poster", "landscape", "square"]
        for (let i = 0; i < shapes.length; ++i) {
            const card = createTemporaryObject(cardComponent, testCase, {
                                                   "kind": shapes[i],
                                                   "item": {
                                                       "itemType": "Movie",
                                                       "title": "Halfway Home",
                                                       "played": true,
                                                       "resumeTicks": 1800 * ticksPerSecond,
                                                       "runtimeTicks": hourTicks
                                                   }
                                               })
            const badge = findByObjectName(card, "mediaCardStateBadge")
            const bar = findByObjectName(card, "mediaCardProgressBar")
            verify(bar !== null)
            compare(bar.visible, true, "in-progress movie shows progress bar on " + shapes[i])
            compare(isShown(badge), false, "in-progress movie suppresses tick on " + shapes[i])
        }

        // Below 5 seconds is not a meaningful resume position.
        const tinyResume = createTemporaryObject(cardComponent, testCase, {
                                                     "kind": "poster",
                                                     "item": {
                                                         "itemType": "Movie",
                                                         "title": "Just Started",
                                                         "played": false,
                                                         "resumeTicks": 3 * ticksPerSecond,
                                                         "runtimeTicks": hourTicks
                                                     }
                                                 })
        compare(isShown(findByObjectName(tinyResume, "mediaCardProgressBar")), false)
        compare(isShown(findByObjectName(tinyResume, "mediaCardStateBadge")), false)

        // At or past runtime is not in progress; played shows tick.
        const finishedResume = createTemporaryObject(cardComponent, testCase, {
                                                         "kind": "poster",
                                                         "item": {
                                                             "itemType": "Movie",
                                                             "title": "Finished",
                                                             "played": true,
                                                             "resumeTicks": hourTicks,
                                                             "runtimeTicks": hourTicks
                                                         }
                                                     })
        compare(isShown(findByObjectName(finishedResume, "mediaCardProgressBar")), false)
        compare(isShown(findByObjectName(finishedResume, "mediaCardStateBadge")), true)
    }

    function test_unplayedAndUnknownShowNothing() {
        const cases = [
                  {
                      "itemType": "Movie",
                      "title": "Unplayed Film",
                      "played": false
                  },
                  {
                      "itemType": "Series",
                      "title": "Unplayed Series",
                      "played": false
                  },
                  ({})]
        for (let i = 0; i < cases.length; ++i) {
            const card = createTemporaryObject(cardComponent, testCase, {
                                                   "kind": "poster",
                                                   "item": cases[i]
                                               })
            compare(isShown(findByObjectName(card, "mediaCardProgressBar")), false)
            compare(isShown(findByObjectName(card, "mediaCardStateBadge")), false)
        }
    }

    function test_nonMediaCardsNeverShowState() {
        const excludedTypes = ["MusicAlbum", "MusicArtist", "Playlist", "Folder", "Photo", "Book", "TvChannel", "TvProgram",
                               "Person", "CollectionFolder"]
        for (let i = 0; i < excludedTypes.length; ++i) {
            const card = createTemporaryObject(cardComponent, testCase, {
                                                   "kind": "poster",
                                                   "item": {
                                                       "itemType": excludedTypes[i],
                                                       "title": "Excluded " + excludedTypes[i],
                                                       "played": true,
                                                       "resumeTicks": 1800 * ticksPerSecond,
                                                       "runtimeTicks": hourTicks
                                                   }
                                               })
            compare(isShown(findByObjectName(card, "mediaCardStateBadge")), false, excludedTypes[i]
                    + " never shows tick")
            compare(isShown(findByObjectName(card, "mediaCardProgressBar")), false, excludedTypes[i]
                    + " never shows bar")
        }

        // A long recording keeps its place, a song does not, whatever its row says.
        const recordings = [
                  {
                      "runtimeTicks": hourTicks,
                      "resumeTicks": hourTicks / 2,
                      "bar": true
                  },
                  {
                      "runtimeTicks": 240 * ticksPerSecond,
                      "resumeTicks": 120 * ticksPerSecond,
                      "bar": false
                  }
              ]
        for (let i = 0; i < recordings.length; ++i) {
            const recording = createTemporaryObject(cardComponent, testCase, {
                                                        "kind": "square",
                                                        "item": {
                                                            "itemType": "Audio",
                                                            "title": "Recording",
                                                            "played": true,
                                                            "resumeTicks": recordings[i].resumeTicks,
                                                            "runtimeTicks": recordings[i].runtimeTicks
                                                        }
                                                    })
            compare(isShown(findByObjectName(recording, "mediaCardStateBadge")), false, "Audio never shows tick")
            compare(isShown(findByObjectName(recording, "mediaCardProgressBar")), recordings[i].bar,
                    "the length decides about the bar")
        }

        const audiobook = createTemporaryObject(cardComponent, testCase, {
                                                    "kind": "square",
                                                    "item": {
                                                        "itemType": "AudioBook",
                                                        "title": "Long Listen",
                                                        "played": true,
                                                        "resumeTicks": 1800 * ticksPerSecond,
                                                        "runtimeTicks": hourTicks
                                                    }
                                                })
        compare(isShown(findByObjectName(audiobook, "mediaCardStateBadge")), false)
        verify(isShown(findByObjectName(audiobook, "mediaCardProgressBar")), "an audiobook keeps its progress bar")

        const trailer = createTemporaryObject(cardComponent, testCase, {
                                                  "kind": "landscape",
                                                  "item": {
                                                      "itemType": "Trailer",
                                                      "title": "Coming Soon",
                                                      "resumeTicks": 60 * ticksPerSecond,
                                                      "runtimeTicks": 120 * ticksPerSecond
                                                  }
                                              })
        verify(isShown(findByObjectName(trailer, "mediaCardProgressBar")), "a trailer keeps its progress bar")

        const liveCard = createTemporaryObject(cardComponent, testCase, {
                                                   "kind": "landscape",
                                                   "item": {
                                                       "itemType": "Movie",
                                                       "title": "Live Broadcast",
                                                       "tunable": true,
                                                       "played": true,
                                                       "resumeTicks": 1800 * ticksPerSecond,
                                                       "runtimeTicks": hourTicks
                                                   }
                                               })
        compare(isShown(findByObjectName(liveCard, "mediaCardStateBadge")), false)
        compare(isShown(findByObjectName(liveCard, "mediaCardProgressBar")), false)

        const libraryRow = createTemporaryObject(libraryMediaRowComponent, testCase)
        verify(waitForPolish(libraryRow.Window.window))
        compare(isShown(findByObjectName(libraryRow, "mediaCardStateBadge")), false, "library card never shows tick")
        compare(isShown(findByObjectName(libraryRow, "mediaCardProgressBar")), false, "library card never shows bar")

        const personRow = createTemporaryObject(personMediaRowComponent, testCase)
        verify(waitForPolish(personRow.Window.window))
        compare(isShown(findByObjectName(personRow, "mediaCardStateBadge")), false, "person card never shows tick")
        compare(isShown(findByObjectName(personRow, "mediaCardProgressBar")), false, "person card never shows bar")
    }

    function test_narrowPosterPillsDoNotOverlap() {
        const savedZoom = Metrics.zoomPercent
        try {
            const scales = [100, 150]
            for (let i = 0; i < scales.length; ++i) {
                Metrics.zoomPercent = scales[i]
                const card = createTemporaryObject(cardComponent, testCase, {
                                                       "width": 120,
                                                       "height": 240,
                                                       "kind": "poster",
                                                       "badgeText": "Home Media Server With A Very Long Name",
                                                       "item": {
                                                           "itemType": "Movie",
                                                           "title": "Narrow Film",
                                                           "played": true
                                                       }
                                                   })
                verify(waitForPolish(card.Window.window))
                const sourceBadge = findByObjectName(card, "mediaCardSourceBadge")
                const stateBadge = findByObjectName(card, "mediaCardStateBadge")
                verify(sourceBadge !== null && stateBadge !== null)
                // Large text leaves no room for a name beside the tick here.
                compare(sourceBadge.visible, scales[i] === 100, "source pill at " + scales[i] + "%")
                compare(stateBadge.visible, true, "state pill visible at " + scales[i] + "%")
                verify(!sourceBadge.visible || sourceBadge.x + sourceBadge.width < stateBadge.x, "source pill right ("
                       + (sourceBadge.x + sourceBadge.width) + ") must clear state pill left (" + stateBadge.x
                       + ") at " + scales[i] + "%")
            }
        } finally {
            Metrics.zoomPercent = savedZoom
        }
    }

    function test_downloadMarkOnNarrowPoster_data() {
        const film = {
            "itemType": "Movie",
            "title": "Narrow Film",
            "played": true
        }
        const show = {
            "itemType": "Series",
            "title": "Narrow Show",
            "unplayedCount": 120
        }
        return [
                    {
                        tag: "both marks",
                        zoom: 100,
                        item: film,
                        text: "download_donecheck"
                    },
                    {
                        tag: "both marks, large text",
                        zoom: 150,
                        item: film,
                        text: "download_donecheck"
                    },
                    {
                        tag: "a count stands alone",
                        zoom: 150,
                        item: show,
                        text: "99+"
                    }
                ]
    }
    function test_downloadMarkOnNarrowPoster(data) {
        const savedZoom = Metrics.zoomPercent
        try {
            Metrics.zoomPercent = data.zoom
            const card = createTemporaryObject(cardComponent, testCase, {
                                                   "width": 120,
                                                   "height": 240,
                                                   "focused": true,
                                                   "badgeText": "Home Media Server With A Very Long Name",
                                                   "downloadMark": "done",
                                                   "item": data.item
                                               })
            verify(waitForPolish(card.Window.window))
            const source = findByObjectName(card, "mediaCardSourceBadge")
            const badge = findByObjectName(card, "mediaCardStateBadge")
            const label = findByObjectName(card, "mediaCardStateLabel")
            const height = badge.height
            compare(label.text, data.text)
            compare(label.color, data.text === "99+" ? Theme.textPrimary : Theme.accent)
            verify(label.implicitWidth < badge.width && label.implicitHeight < badge.height,
                   "the marks fit in the pill")

            verify(badge.x >= 0, "the pill stays on the card")
            verify(!source.visible || source.x + source.width < badge.x, "the source keeps clear of the marks")
            card.downloadMark = ""
            compare(badge.height, height, "as tall with one mark as with two")
        } finally {
            Metrics.zoomPercent = savedZoom
        }
    }

    function test_watchedWithUnknownLengthStillShowsTick() {
        const item = {
            "itemType": "Movie",
            "title": "No Length",
            "played": true,
            "resumeTicks": 1800 * ticksPerSecond,
            "runtimeTicks": 0
        }
        const card = createTemporaryObject(cardComponent, testCase, {
                                               "item": item
                                           })
        compare(isShown(findByObjectName(card, "mediaCardProgressBar")), false)
        compare(isShown(findByObjectName(card, "mediaCardStateBadge")), true)
        const row = createTemporaryObject(rowComponent, testCase, {
                                              "item": item
                                          })
        compare(findByObjectName(row, "mediaRowStateMark").visible, true)
    }

    function test_sourcePillIsNeverEmpty() {
        for (const width of [60, 86, 120, 180]) {
            const card = createTemporaryObject(cardComponent, testCase, {
                                                   "width": width,
                                                   "height": width * 2,
                                                   "kind": "poster",
                                                   "badgeText": "Living Room",
                                                   "item": {
                                                       "itemType": "Movie",
                                                       "title": "Narrow Film",
                                                       "played": true
                                                   }
                                               })
            const badge = findByObjectName(card, "mediaCardSourceBadge")
            compare(badge.visible, badge.labelFits, "no icon here, so a pill without a name is empty at " + width)
        }
    }

    function test_downloadMark_data() {
        return [
                    {
                        tag: "none",
                        mark: "",
                        played: false,
                        glyphs: "",
                        spoken: ""
                    },
                    {
                        tag: "on its way",
                        mark: "busy",
                        played: false,
                        glyphs: "downloading",
                        spoken: "Not downloaded yet"
                    },
                    {
                        tag: "on this device",
                        mark: "done",
                        played: false,
                        glyphs: "download_done",
                        spoken: "Downloaded"
                    },
                    {
                        tag: "and watched",
                        mark: "done",
                        played: true,
                        glyphs: "download_donecheck",
                        spoken: "Downloaded, Watched"
                    }
                ]
    }
    function test_downloadMark(data) {
        const item = {
            "itemType": "Movie",
            "title": "Harbor Lights",
            "played": data.played
        }
        const card = createTemporaryObject(cardComponent, testCase, {
                                               "item": item,
                                               "downloadMark": data.mark
                                           })
        const badge = findByObjectName(card, "mediaCardStateBadge")
        const label = findByObjectName(card, "mediaCardStateLabel")
        compare(isShown(badge), data.glyphs !== "")
        if (data.glyphs !== "") {
            compare(label.text, data.glyphs)
            compare(label.Accessible.name, data.spoken)
            compare(label.color, data.mark === "done" ? Theme.accent : Theme.textPrimary,
                    "colour tells downloaded from watched")
            verify(label.implicitWidth <= badge.width, "both marks fit in the pill")
        } else {
            compare(badge, null)
        }

        const row = createTemporaryObject(rowComponent, testCase, {
                                              "item": item,
                                              "downloadMark": data.mark
                                          })
        const mark = findByObjectName(row, "mediaRowDownloadMark")
        compare(mark.visible, data.mark !== "")
        verify(mark.Accessible.ignored)
        const expected = ["Harbor Lights"]
        if (data.played)
            expected.push("Watched")
        if (data.mark)
            expected.push(data.mark === "done" ? "Downloaded" : "Not downloaded yet")
        compare(row.Accessible.name, expected.join(" · "))
    }

    function test_livePlayedUpdateWithoutRecreatingDelegate() {
        const list = createTemporaryObject(dynamicListComponent, testCase)
        verify(list !== null)
        verify(waitForPolish(list.Window.window))
        const delegate = list.itemAtIndex(0)
        verify(delegate !== null)
        compare(findByObjectName(delegate, "mediaCardStateBadge"), null)

        list.model.setRow(0, {
                              "item": {
                                  "movieId": "aaaaaaaa:film-1",
                                  "title": "Harbor Lights",
                                  "itemType": "Movie",
                                  "year": 2024,
                                  "played": true,
                                  "resumeTicks": 0,
                                  "runtimeTicks": 36000000000
                              }
                          })
        compare(list.itemAtIndex(0), delegate, "delegate instance is preserved")
        const badge = findByObjectName(delegate, "mediaCardStateBadge")
        const label = findByObjectName(delegate, "mediaCardStateLabel")
        verify(badge !== null && label !== null)
        compare(badge.visible, true, "tick appears on live model update")
        compare(label.text, "check")

        list.model.setRow(0, {
                              "item": {
                                  "movieId": "aaaaaaaa:film-1",
                                  "title": "Harbor Lights",
                                  "itemType": "Movie",
                                  "year": 2024,
                                  "played": false,
                                  "resumeTicks": 0,
                                  "runtimeTicks": 36000000000
                              }
                          })
        compare(list.itemAtIndex(0), delegate)
        const hiddenBadge = findByObjectName(delegate, "mediaCardStateBadge")
        const hiddenLabel = findByObjectName(delegate, "mediaCardStateLabel")
        compare(isShown(hiddenBadge), false, "tick disappears when marked unplayed")
        compare(hiddenBadge.Accessible.ignored, true, "hidden kept state badge is ignored by accessibility")
        compare(hiddenLabel.Accessible.ignored, true, "hidden kept state label is ignored by accessibility")
    }

    function test_mediaListRowWatchedMarkAndProgress() {
        const playedRow = createTemporaryObject(rowComponent, testCase, {
                                                    "kind": "poster",
                                                    "item": {
                                                        "itemType": "Movie",
                                                        "title": "Harbor Lights",
                                                        "year": 2024,
                                                        "played": true
                                                    }
                                                })
        const playedMark = findByObjectName(playedRow, "mediaRowStateMark")
        const playedBar = findByObjectName(playedRow, "mediaRowProgressBar")
        verify(playedMark !== null && playedBar !== null)
        compare(playedMark.visible, true)
        compare(playedMark.text, "check")
        compare(playedBar.visible, false)

        const inProgressRow = createTemporaryObject(rowComponent, testCase, {
                                                        "kind": "landscape",
                                                        "item": {
                                                            "itemType": "Episode",
                                                            "seriesName": "Northern Line",
                                                            "title": "Pilot",
                                                            "played": true,
                                                            "resumeTicks": 1800 * ticksPerSecond,
                                                            "runtimeTicks": hourTicks
                                                        }
                                                    })
        compare(findByObjectName(inProgressRow, "mediaRowProgressBar").visible, true)
        compare(findByObjectName(inProgressRow, "mediaRowStateMark").visible, false)

        const unplayedRow = createTemporaryObject(rowComponent, testCase, {
                                                      "kind": "poster",
                                                      "item": {
                                                          "itemType": "Movie",
                                                          "title": "Untouched",
                                                          "played": false
                                                      }
                                                  })
        compare(findByObjectName(unplayedRow, "mediaRowProgressBar").visible, false)
        compare(findByObjectName(unplayedRow, "mediaRowStateMark").visible, false)

        const audioRow = createTemporaryObject(rowComponent, testCase, {
                                                   "kind": "square",
                                                   "item": {
                                                       "itemType": "Audio",
                                                       "title": "Track One",
                                                       "played": true
                                                   }
                                               })
        compare(findByObjectName(audioRow, "mediaRowStateMark").visible, false)
    }

    function test_containerUnplayedCount() {
        // A 3-season series with 40 episodes left shows "40" on the card and "40 left" on a row.
        const fortyLeft = createTemporaryObject(cardComponent, testCase, {
                                                    "item": {
                                                        "itemType": "Series",
                                                        "title": "Long Drama",
                                                        "recursiveItemCount": 3,
                                                        "unplayedCount": 40,
                                                        "played": false
                                                    }
                                                })
        compare(findByObjectName(fortyLeft, "mediaCardStateBadge").visible, true)
        compare(findByObjectName(fortyLeft, "mediaCardStateLabel").text, "40")

        const zeroLeft = createTemporaryObject(cardComponent, testCase, {
                                                   "item": {
                                                       "itemType": "Series",
                                                       "title": "Finished Show",
                                                       "recursiveItemCount": 3,
                                                       "unplayedCount": 0,
                                                       "played": false
                                                   }
                                               })
        compare(findByObjectName(zeroLeft, "mediaCardStateBadge").visible, true)
        compare(findByObjectName(zeroLeft, "mediaCardStateLabel").text, "check")

        const manyLeft = createTemporaryObject(cardComponent, testCase, {
                                                   "item": {
                                                       "itemType": "Season",
                                                       "title": "Season 1",
                                                       "recursiveItemCount": 140,
                                                       "unplayedCount": 120,
                                                       "played": false
                                                   }
                                               })
        compare(findByObjectName(manyLeft, "mediaCardStateLabel").text, "99+")

        const unknown = createTemporaryObject(cardComponent, testCase, {
                                                  "item": {
                                                      "itemType": "Series",
                                                      "title": "Unknown Show",
                                                      "recursiveItemCount": 3,
                                                      "unplayedCount": -1,
                                                      "played": false
                                                  }
                                              })
        compare(isShown(findByObjectName(unknown, "mediaCardStateBadge")), false)

        // A container without childCount still shows a tick when played is true.
        const withoutChildCount = createTemporaryObject(cardComponent, testCase, {
                                                            "item": {
                                                                "itemType": "Series",
                                                                "title": "Watched No Count",
                                                                "played": true
                                                            }
                                                        })
        compare(findByObjectName(withoutChildCount, "mediaCardStateBadge").visible, true)
        compare(findByObjectName(withoutChildCount, "mediaCardStateLabel").text, "check")

        // Narrow 120px poster with both source pill and "99+" must not overlap.
        const narrow = createTemporaryObject(cardComponent, testCase, {
                                                 "width": 120,
                                                 "height": 240,
                                                 "kind": "poster",
                                                 "badgeText": "Home Media Server",
                                                 "item": {
                                                     "itemType": "Series",
                                                     "title": "Long Archive",
                                                     "recursiveItemCount": 5,
                                                     "unplayedCount": 120,
                                                     "played": false
                                                 }
                                             })
        verify(waitForPolish(narrow.Window.window))
        const sourceBadge = findByObjectName(narrow, "mediaCardSourceBadge")
        const stateBadge = findByObjectName(narrow, "mediaCardStateBadge")
        verify(stateBadge.visible)
        verify(!sourceBadge.visible || sourceBadge.x + sourceBadge.width < stateBadge.x,
               "source pill must clear 99+ state pill on 120px poster")

        // List row shows "40 left" under the title (no duplicate trailing count), and tick when 0 left.
        const seriesRow = createTemporaryObject(rowComponent, testCase, {
                                                    "kind": "poster",
                                                    "item": {
                                                        "itemType": "Series",
                                                        "title": "Long Drama",
                                                        "recursiveItemCount": 3,
                                                        "unplayedCount": 40,
                                                        "played": false
                                                    }
                                                })
        compare(seriesRow.subtitleText(), "40 left")
        compare(findByObjectName(seriesRow, "mediaRowStateMark").visible, false)

        const watchedSeriesRow = createTemporaryObject(rowComponent, testCase, {
                                                           "kind": "poster",
                                                           "item": {
                                                               "itemType": "Series",
                                                               "title": "Winter Harbor",
                                                               "recursiveItemCount": 12,
                                                               "unplayedCount": 0,
                                                               "played": true
                                                           }
                                                       })
        compare(watchedSeriesRow.subtitleText(), "12 items")
        compare(findByObjectName(watchedSeriesRow, "mediaRowStateMark").visible, true)

        // Live model update switches a series delegate between count and tick without recreation.
        const list = createTemporaryObject(dynamicListComponent, testCase)
        verify(waitForPolish(list.Window.window))
        const delegate = list.itemAtIndex(0)
        list.model.setRow(0, {
                              "item": {
                                  "movieId": "aaaaaaaa:s1",
                                  "title": "Northern Line",
                                  "itemType": "Series",
                                  "recursiveItemCount": 3,
                                  "unplayedCount": 1,
                                  "played": false
                              }
                          })
        compare(list.itemAtIndex(0), delegate)
        const badge = findByObjectName(delegate, "mediaCardStateBadge")
        const label = findByObjectName(delegate, "mediaCardStateLabel")
        verify(badge !== null && label !== null)
        compare(badge.visible, true)
        compare(label.text, "1")
        list.model.setRow(0, {
                              "item": {
                                  "movieId": "aaaaaaaa:s1",
                                  "title": "Northern Line",
                                  "itemType": "Series",
                                  "recursiveItemCount": 3,
                                  "unplayedCount": 0,
                                  "played": true
                              }
                          })
        compare(list.itemAtIndex(0), delegate)
        compare(badge.visible, true)
        compare(label.text, "check")
    }

    Component {
        id: reuseGridComponent

        GridView {
            id: reuseGrid
            property int reusedCount: 0
            width: 380
            height: 330
            cellWidth: 190
            cellHeight: 330
            cacheBuffer: 0
            reuseItems: true
            delegate: Primitives.MediaItemCard {
                required property int index
                required property var modelData
                width: 180
                height: 330
                kind: "poster"
                item: modelData.item
                badgeText: modelData.badgeText || ""
                downloadMark: modelData.downloadMark || ""
                moving: Boolean(modelData.moving)
                imageOverride: modelData.imageOverride || ""
                GridView.onReused: reuseGrid.reusedCount += 1
            }
        }
    }

    function test_plainCardSkipsHiddenOverlays() {
        const artUrl = "qrc:/qt/qml/Spool/app/icons/png/spool/64.png"
        const plain = createTemporaryObject(cardComponent, testCase, {
                                                "imageOverride": artUrl,
                                                "item": {
                                                    "itemType": "Movie",
                                                    "title": "Plain Film",
                                                    "year": 2024,
                                                    "played": false
                                                }
                                            })
        const watched = createTemporaryObject(cardComponent, testCase, {
                                                  "imageOverride": artUrl,
                                                  "item": {
                                                      "itemType": "Movie",
                                                      "title": "Watched Film",
                                                      "year": 2024,
                                                      "played": true
                                                  }
                                              })
        const progress = createTemporaryObject(cardComponent, testCase, {
                                                   "imageOverride": artUrl,
                                                   "item": {
                                                       "itemType": "Movie",
                                                       "title": "Midway Film",
                                                       "year": 2024,
                                                       "resumeTicks": 1800 * ticksPerSecond,
                                                       "runtimeTicks": hourTicks
                                                   }
                                               })
        const badged = createTemporaryObject(cardComponent, testCase, {
                                                 "imageOverride": artUrl,
                                                 "badgeText": "Den",
                                                 "item": {
                                                     "itemType": "Movie",
                                                     "title": "Badged Film",
                                                     "year": 2024,
                                                     "played": false
                                                 }
                                             })
        const movingCard = createTemporaryObject(cardComponent, testCase, {
                                                     "imageOverride": artUrl,
                                                     "moving": true,
                                                     "item": {
                                                         "itemType": "Movie",
                                                         "title": "Moving Film",
                                                         "year": 2024,
                                                         "played": false
                                                     }
                                                 })
        for (const c of [plain, watched, progress, badged, movingCard])
            tryCompare(c, "artworkReady", true)
        console.info("CARD_COUNTS plain items=" + countItems(plain) + " objs=" + countQObjects(plain)
                     + " watched items=" + countItems(watched) + " objs=" + countQObjects(watched) + " progress items="
                     + countItems(progress) + " objs=" + countQObjects(progress) + " badged items=" + countItems(badged)
                     + " objs=" + countQObjects(badged) + " moving items=" + countItems(movingCard) + " objs=" + countQObjects(
                         movingCard))
        compare(findByObjectName(plain, "mediaCardSourceBadge"), null)
        compare(findByObjectName(plain, "mediaCardStateBadge"), null)
        compare(findByObjectName(plain, "mediaCardProgressBar"), null)
        verify(countItems(plain) <= 6, "plain card should create at most 6 visual items, got " + countItems(plain))
    }

    function test_reusedCardClearsOverlaysAndKeepsGeometry() {
        const artUrl = "qrc:/qt/qml/Spool/app/icons/png/spool/64.png"
        const entries = []
        for (let i = 0; i < 24; ++i) {
            if (i < 4) {
                entries.push({
                                 "item": {
                                     "itemType": "Movie",
                                     "title": "Rich " + i,
                                     "year": 2024,
                                     "played": true
                                 },
                                 "badgeText": "Living Room",
                                 "downloadMark": "done",
                                 "moving": i === 0,
                                 "imageOverride": artUrl
                             })
            } else if (i < 8) {
                entries.push({
                                 "item": {
                                     "itemType": "Movie",
                                     "title": "Progress " + i,
                                     "year": 2024,
                                     "resumeTicks": 1800 * ticksPerSecond,
                                     "runtimeTicks": hourTicks
                                 },
                                 "imageOverride": artUrl
                             })
            } else if (i < 16) {
                entries.push({
                                 "item": {
                                     "itemType": "Movie",
                                     "title": "Plain " + i,
                                     "year": 2024,
                                     "played": false
                                 },
                                 "imageOverride": artUrl
                             })
            } else {
                entries.push({
                                 "item": {
                                     "itemType": "Series",
                                     "title": "Count " + i,
                                     "year": 2024,
                                     "recursiveItemCount": 12,
                                     "unplayedCount": 7,
                                     "played": false
                                 },
                                 "badgeText": "Attic",
                                 "imageOverride": artUrl
                             })
            }
        }
        const grid = createTemporaryObject(reuseGridComponent, testCase, {
                                               "model": entries
                                           })
        verify(grid !== null)
        verify(waitForPolish(grid.Window.window))
        const richCard = grid.itemAtIndex(0)
        verify(richCard !== null)
        const expectedArtHeight = richCard.artHeight
        const expectedFocusHeight = richCard.focusOutlineHeight
        verify(isShown(findByObjectName(richCard, "mediaCardSourceBadge")))
        verify(isShown(findByObjectName(richCard, "mediaCardStateBadge")))
        verify(textItem(richCard, "↔ Move") !== null)

        // Scroll past the rich rows onto plain rows so GridView pools & reuses delegates.
        grid.contentY = 5 * grid.cellHeight
        verify(waitForPolish(grid.Window.window))
        tryVerify(() => grid.reusedCount > 0)
        const plainCard = grid.itemAtIndex(10)
        verify(plainCard !== null)
        compare(plainCard.width, 180)
        compare(plainCard.height, 330)
        compare(plainCard.artHeight, expectedArtHeight)
        compare(plainCard.focusOutlineHeight, expectedFocusHeight)
        const recycledState = findByObjectName(plainCard, "mediaCardStateBadge")
        const recycledStateLabel = findByObjectName(plainCard, "mediaCardStateLabel")
        const recycledSource = findByObjectName(plainCard, "mediaCardSourceBadge")
        const recycledMove = findByObjectName(plainCard, "mediaCardMoveOverlay")
        compare(isShown(recycledSource), false)
        compare(isShown(recycledState), false)
        compare(isShown(findByObjectName(plainCard, "mediaCardProgressBar")), false)
        compare(isShown(recycledMove), false)
        if (recycledState) {
            compare(recycledState.Accessible.ignored, true)
            compare(recycledStateLabel.Accessible.ignored, true)
        }
        if (recycledSource)
            compare(recycledSource.Accessible.ignored, true)
        if (recycledMove)
            compare(recycledMove.Accessible.ignored, true)

        // Scroll further onto count+badged series cards.
        grid.contentY = 9 * grid.cellHeight
        verify(waitForPolish(grid.Window.window))
        const countCard = grid.itemAtIndex(18)
        verify(countCard !== null)
        const countSource = findByObjectName(countCard, "mediaCardSourceBadge")
        const countState = findByObjectName(countCard, "mediaCardStateBadge")
        const countLabel = findByObjectName(countCard, "mediaCardStateLabel")
        verify(isShown(countSource))
        compare(countSource.text, "Attic")
        verify(isShown(countState))
        compare(countLabel.text, "7")
        compare(isShown(findByObjectName(countCard, "mediaCardProgressBar")), false)
        compare(isShown(findByObjectName(countCard, "mediaCardMoveOverlay")), false)
    }

    function test_disabledOrPooledCardCreatesNoFallback() {
        const artUrl = "qrc:/qt/qml/Spool/app/icons/png/spool/64.png"
        const card = createTemporaryObject(cardComponent, testCase, {
                                               "imageOverride": artUrl,
                                               "artworkEnabled": true,
                                               "item": {
                                                   "itemType": "Movie",
                                                   "title": "Viewport Film",
                                                   "year": 2024,
                                                   "played": false
                                               }
                                           })
        verify(card !== null)
        tryCompare(card, "artworkReady", true)
        const art = findByObjectName(card, "mediaCardArtwork")
        verify(art !== null)
        compare(art.showingFallback, false)
        compare(countItems(card), 6)

        // Leaving the viewport or entering GridView's pool disables artwork;
        // must not create a fallback icon/text item for a card nobody sees.
        card.artworkEnabled = false
        compare(art.showingFallback, false)
        compare(countItems(card), 6)

        // Returning to the viewport re-enables artwork without fallback churn.
        card.artworkEnabled = true
        tryCompare(card, "artworkReady", true)
        compare(art.showingFallback, false)
        compare(countItems(card), 6)

        // Even a card with genuinely missing artwork skips the fallback while
        // offscreen/pooled and only creates it once enabled in view.
        const missing = createTemporaryObject(cardComponent, testCase, {
                                                  "imageOverride": "",
                                                  "artworkEnabled": false,
                                                  "item": {
                                                      "itemType": "Movie",
                                                      "title": "No Poster",
                                                      "year": 2024,
                                                      "played": false
                                                  }
                                              })
        verify(missing !== null)
        const missingArt = findByObjectName(missing, "mediaCardArtwork")
        compare(missingArt.showingFallback, false)
        compare(countItems(missing), 6)
        missing.artworkEnabled = true
        compare(missingArt.showingFallback, true)
        compare(countItems(missing), 7)
    }

    function test_captureVisualReviewScreenshots() {
        if (!TestScreenshots.directory)
            return
        const savedW = Metrics.viewportWidth
        const savedH = Metrics.viewportHeight
        const savedZoom = Metrics.zoomPercent
        const savedMobile = Metrics.mobileLayout
        try {
            const configs = [
                      {
                          "tag": "phone-100",
                          "w": 390,
                          "h": 844,
                          "zoom": 100,
                          "mobile": true
                      },
                      {
                          "tag": "phone-150",
                          "w": 390,
                          "h": 844,
                          "zoom": 150,
                          "mobile": true
                      },
                      {
                          "tag": "desktop-100",
                          "w": 1280,
                          "h": 800,
                          "zoom": 100,
                          "mobile": false
                      },
                      {
                          "tag": "desktop-150",
                          "w": 1280,
                          "h": 800,
                          "zoom": 150,
                          "mobile": false
                      },
                      {
                          "tag": "tv-100",
                          "w": 1920,
                          "h": 1080,
                          "zoom": 100,
                          "mobile": false
                      },
                      {
                          "tag": "tv-150",
                          "w": 1920,
                          "h": 1080,
                          "zoom": 150,
                          "mobile": false
                      }
                  ]
            for (let i = 0; i < configs.length; ++i) {
                const cfg = configs[i]
                Metrics.viewportWidth = cfg.w
                Metrics.viewportHeight = cfg.h
                Metrics.zoomPercent = cfg.zoom
                Metrics.mobileLayout = cfg.mobile
                const scene = createTemporaryObject(showcaseComponent, testCase, {
                                                        "width": cfg.w,
                                                        "height": cfg.h
                                                    })
                verify(scene !== null)
                waitForRendering(scene)
                screenshot.save(testCase, scene, "card-badges-" + cfg.tag)
                scene.destroy()
            }
        } finally {
            Metrics.viewportWidth = savedW
            Metrics.viewportHeight = savedH
            Metrics.zoomPercent = savedZoom
            Metrics.mobileLayout = savedMobile
        }
    }
}
