import QtQuick
import "../theme"
import "ItemTypes.js" as ItemTypes

Item {
    id: root

    property var shell
    required property var item
    property string kind: "poster"
    property string titleOverride: ""
    property string subtitleOverride: ""
    property string imageOverride: ""
    property string fallbackOverride: ""
    property string fallbackIcon: ""
    property color fallbackTint: "transparent"
    property bool focused: false
    property bool moving: false
    // A finger resting on the card. The remote and the mouse have the outline.
    property bool pressed: false
    property bool showSubtitle: true
    property bool emphasizedTitle: false
    // See Metrics.captionsSmall.
    property bool smallCaption: false
    property bool useSeriesPoster: false
    property bool preferEpisodeTitle: false
    property real progress: -1
    property bool showWatchState: true
    property bool rowCoversState: false
    property bool artworkVisible: true
    property bool artworkEnabled: true
    // Keep what is shown but start nothing new; see ImageCard.
    property bool artworkDeferred: false
    // Where the item comes from, shown over its artwork when set.
    property url badgeIcon
    property string badgeText: ""
    // "done" when the title is on this device, "busy" while it is on its way.
    property string downloadMark: ""

    readonly property bool posterKind: kind === "poster"
    readonly property bool squareKind: kind === "square"
    readonly property real metadataHeight: showSubtitle && metadataLabel.text.length > 0 ? metadataLabel.implicitHeight :
                                                                                           0
    readonly property real artHeight: Math.round(width * (squareKind ? 1 : posterKind ? 1.5 : 9 / 16))
    readonly property real titleAvailableHeight: Math.max(0, height - art.height - Metrics.scaled(10) - metadataHeight)
    readonly property real effectiveProgress: !showWatchState ? 0 : progress >= 0 ? Math.min(1, progress) :
                                                                                    ItemTypes.progress(item)
    // The bar says it while something is under way; the count or tick says the rest.
    readonly property bool showsState: showWatchState && effectiveProgress <= 0
    readonly property string unplayedLabel: showsState ? ItemTypes.unplayedLabel(item) : ""
    readonly property bool watchedMarkShown: showsState && ItemTypes.isWatched(item)
    readonly property bool artworkReady: art.artworkReady
    readonly property real focusOutlineHeight: Math.min(height - Metrics.scaled(6), (metadataLabel.visible
                                                                                     ? metadataLabel.y
                                                                                       + metadataLabel.implicitHeight :
                                                                                       titleLabel.y
                                                                                       + titleLabel.implicitHeight)
                                                        + Metrics.scaled(7))

    readonly property int badgeIconSize: Metrics.scaled(18)
    readonly property bool showsProgressBar: effectiveProgress > 0
    readonly property bool showsSourceBadge: badgeText.length > 0
    readonly property bool showsStateBadge: downloadMark.length > 0 || (showsState && (ItemTypes.unplayedLabel(
                                                                                           item).length > 0
                                                                                       || ItemTypes.isWatched(item)))
    property Item progressBarItem: null
    property Item stateBadgeItem: null
    property Item sourceBadgeItem: null
    property Item movingOverlayItem: null

    // Create rare overlays lazily on first use, then keep them alive and
    // declaratively hidden when a recycled card no longer needs them so fast
    // scrolling never churns allocations or destroys items mid-scroll.
    function syncOverlay(current, needed, component, parentItem) {
        return current || (needed && parentItem ? component.createObject(parentItem) : null)
    }

    onShowsProgressBarChanged: progressBarItem = syncOverlay(progressBarItem, showsProgressBar, progressBarComponent,
                                                             art)
    onShowsStateBadgeChanged: stateBadgeItem = syncOverlay(stateBadgeItem, showsStateBadge, stateBadgeComponent, art)
    onShowsSourceBadgeChanged: sourceBadgeItem = syncOverlay(sourceBadgeItem, showsSourceBadge, sourceBadgeComponent,
                                                             art)
    onMovingChanged: movingOverlayItem = syncOverlay(movingOverlayItem, moving, movingComponent, root)

    Component.onCompleted: {
        progressBarItem = syncOverlay(progressBarItem, showsProgressBar, progressBarComponent, art)
        stateBadgeItem = syncOverlay(stateBadgeItem, showsStateBadge, stateBadgeComponent, art)
        sourceBadgeItem = syncOverlay(sourceBadgeItem, showsSourceBadge, sourceBadgeComponent, art)
        movingOverlayItem = syncOverlay(movingOverlayItem, moving, movingComponent, root)
        if (typeof InputLatency !== "undefined")
            InputLatency.noteDelegate("media_card", 1)
    }
    Component.onDestruction: {
        if (typeof InputLatency !== "undefined")
            InputLatency.noteDelegate("media_card", -1)
    }

    function text(field) {
        return item && item[field] !== undefined && item[field] !== null ? String(item[field]) : ""
    }

    function spokenName() {
        const parts = [titleText(), showSubtitle ? subtitleText() : ""]
        if (unplayedLabel)
            parts.push(qsTr("%1 left").arg(unplayedLabel))
        if (watchedMarkShown)
            parts.push(qsTr("Watched"))
        if (downloadMark)
            parts.push(downloadMark === "done" ? qsTr("Downloaded") : qsTr("Not downloaded yet"))
        return parts.filter(Boolean).join(" · ")
    }

    function titleText() {
        if (titleOverride.length > 0)
            return titleOverride
        const title = text("title")
        const seriesName = text("seriesName")
        if (preferEpisodeTitle && text("itemType") === "Episode")
            return title
        if (text("itemType") === "Episode" && seriesName.length > 0)
            return seriesName
        return title || seriesName
    }

    function subtitleText() {
        if (subtitleOverride.length > 0)
            return subtitleOverride
        const subtitle = text("subtitle")
        const title = text("title")
        if (text("itemType") === "Episode") {
            if (preferEpisodeTitle)
                return subtitle
            if (subtitle.length > 0 && title.length > 0)
                return subtitle + " · " + title
            if (title.length > 0)
                return title
        }
        const year = Number(item && item.year || 0)
        return subtitle || (year > 0 ? String(year) : "")
    }

    function imageSource() {
        if (imageOverride.length > 0)
            return imageOverride
        const artKind = posterKind && useSeriesPoster && text("itemType") === "Episode" ? "seriesPoster" : kind
        return Art.url(item, artKind)
    }

    function fallbackText() {
        if (fallbackOverride.length > 0)
            return fallbackOverride
        const type = text("itemType")
        if (!posterKind)
            return subtitleText() || type
        const year = Number(item && item.year || 0)
        return year > 0 ? String(year) : (type || qsTr("Poster"))
    }

    ImageCard {
        id: art
        decorative: root.rowCoversState
        objectName: "mediaCardArtwork"
        anchors.top: parent.top
        anchors.left: parent.left
        anchors.right: parent.right
        height: root.artHeight
        opacity: root.pressed && Metrics.coarsePointer ? 0.65 : 1
        scale: root.pressed && Metrics.coarsePointer ? 0.97 : 1
        Behavior on scale {
            enabled: !Theme.reducedMotion
            NumberAnimation {
                duration: 80
            }
        }
        bordered: false
        imageUrl: root.imageSource()
        artworkEnabled: root.artworkEnabled
        artworkDeferred: root.artworkDeferred
        fallbackText: root.fallbackText()
        fallbackIcon: root.fallbackIcon.length > 0 ? root.fallbackIcon : root.posterKind || root.squareKind
                                                     ? ItemTypes.icon(root.text("itemType")) : ""
        fallbackTint: root.fallbackTint
        artworkVisible: root.artworkVisible
    }

    Component {
        id: progressBarComponent

        Rectangle {
            objectName: "mediaCardProgressBar"
            anchors.left: parent.left
            anchors.bottom: parent.bottom
            width: art.width * root.effectiveProgress
            height: Metrics.scaled(4)
            visible: root.showsProgressBar
            Accessible.ignored: !visible
            color: Theme.accent
        }
    }

    Component {
        id: sourceBadgeComponent

        SourceBadge {
            objectName: "mediaCardSourceBadge"
            anchors.left: parent.left
            anchors.top: parent.top
            anchors.margins: Metrics.scaled(8)
            overlay: true
            Accessible.ignored: !visible
            iconSize: root.badgeIconSize
            maximumWidth: Math.max(0, art.width - Metrics.scaled(16) - (root.stateBadgeItem
                                                                        && root.stateBadgeItem.visible
                                                                        ? root.stateBadgeItem.width + Metrics.scaled(6) :
                                                                          0))
            iconUrl: root.badgeIcon
            text: root.badgeText
        }
    }

    Component {
        id: stateBadgeComponent

        OverlayPill {
            id: stateBadge
            objectName: "mediaCardStateBadge"
            anchors.right: parent.right
            anchors.top: parent.top
            anchors.margins: Metrics.scaled(8)
            overlay: true
            visible: root.showsStateBadge
            Accessible.ignored: !visible
            height: Math.max(root.badgeIconSize, stateMark.implicitHeight) + Metrics.scaled(10)
            // One icon sits in a circle; a count, or two icons, stretch it.
            width: stateMark.counts || root.watchedMarkShown && root.downloadMark.length > 0 ? Math.max(height, Math.ceil(
                                                                                                            stateMark.implicitWidth)
                                                                                                        + Metrics.scaled(
                                                                                                            14)) : height

            // One text item for marks and count keeps card delegate cost unchanged.
            AppText {
                id: stateMark
                objectName: "mediaCardStateLabel"
                anchors.centerIn: parent
                Accessible.ignored: root.rowCoversState || !stateBadge.visible
                // Only titles with a file of their own are downloaded, and only titles that hold others have a count.
                readonly property bool counts: root.unplayedLabel.length > 0
                readonly property bool downloaded: root.downloadMark === "done"
                // No space between two icons: it would come from another font and stretch the pill.
                text: counts ? root.unplayedLabel : [downloaded ? "download_done" : root.downloadMark ? "downloading" : "",
                                                     root.watchedMarkShown ? "check" : ""].join("")
                // Waiting and paused ones are on their way too.
                Accessible.name: counts ? qsTr("%1 left").arg(text) : [downloaded ? qsTr("Downloaded") :
                                                                                    root.downloadMark ? qsTr(
                                                                                                            "Not downloaded yet") :
                                                                                                        "", root.watchedMarkShown
                                                                       ? qsTr("Watched") : ""].filter(Boolean).join(
                                              ", ")
                color: downloaded && !counts ? Theme.accent : Theme.textPrimary
                renderType: counts ? Theme.normalTextRenderType : Text.QtRendering
                font.family: counts ? Typography.sans : Typography.material
                font.pixelSize: Math.max(1, counts ? Metrics.metaSizePx : root.badgeIconSize)
                font.weight: counts ? Font.DemiBold : Font.Normal
                font.hintingPreference: counts ? Typography.sansHinting : Font.PreferNoHinting
                font.preferTypoLineMetrics: counts
            }
        }
    }

    Component {
        id: movingComponent

        Item {
            id: moveOverlay
            objectName: "mediaCardMoveOverlay"
            anchors.fill: parent
            visible: root.moving
            Accessible.ignored: !visible

            Rectangle {
                anchors.fill: parent
                anchors.bottomMargin: root.height - root.focusOutlineHeight
                color: "transparent"
                radius: Theme.radiusMedium
                border.width: Theme.focusBorderWidth
                border.color: Theme.accent
            }

            Rectangle {
                anchors.right: parent.right
                anchors.rightMargin: Metrics.scaled(8)
                y: art.height - height - Metrics.scaled(8)
                width: moveLabel.implicitWidth + Metrics.scaled(16)
                height: moveLabel.implicitHeight + Metrics.scaled(8)
                radius: Theme.radiusSmall
                color: Theme.bgPanel

                AppText {
                    id: moveLabel
                    anchors.centerIn: parent
                    Accessible.ignored: !moveOverlay.visible
                    text: qsTr("↔ Move")
                    color: Theme.accent
                    font.pixelSize: Metrics.metaSizePx
                    font.weight: Font.DemiBold
                }
            }
        }
    }

    AppText {
        id: titleLabel
        anchors.top: art.bottom
        anchors.topMargin: Metrics.scaled(8)
        anchors.left: parent.left
        anchors.leftMargin: Metrics.scaled(4)
        anchors.rightMargin: Metrics.scaled(4)
        anchors.right: parent.right
        visible: text.length > 0 && root.titleAvailableHeight > 0
        text: root.titleText()
        font.pixelSize: root.smallCaption ? Metrics.scaled(13) : Metrics.bodySizePx + (root.emphasizedTitle
                                                                                       ? Metrics.scaled(2) : 0)
        font.weight: root.emphasizedTitle ? Font.DemiBold : Font.Medium
        color: root.posterKind && !root.focused ? Theme.textSecondary : Theme.textPrimary
        wrapMode: root.smallCaption ? Text.Wrap : Text.NoWrap
        maximumLineCount: root.titleAvailableHeight >= font.pixelSize * 2.25 ? 2 : 1
        elide: Text.ElideRight
    }

    SecondaryText {
        id: metadataLabel
        anchors.top: titleLabel.bottom
        anchors.topMargin: Metrics.scaled(2)
        anchors.left: parent.left
        anchors.right: parent.right
        anchors.leftMargin: Metrics.scaled(4)
        anchors.rightMargin: Metrics.scaled(4)
        visible: root.showSubtitle && text.length > 0 && root.height > y
        text: root.subtitleText()
        color: Theme.textMuted
        font.pixelSize: root.smallCaption ? Metrics.scaled(12) : Metrics.metaSizePx
        elide: Text.ElideRight
    }
}
