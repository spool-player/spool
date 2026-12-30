import QtQuick
import "../theme"
import "Artwork.js" as Artwork

Item {
    id: root
    property bool decorative: false
    property string imageUrl: ""
    property string fallbackText: ""
    // A library or an album with no artwork reads better as its own glyph on a
    // tinted field than as the word "music" in a grey box.
    property string fallbackIcon: ""
    property color fallbackTint: "transparent"
    property bool artworkVisible: true
    property bool artworkEnabled: true
    // Hold off starting a load -- the view is racing past -- while keeping
    // whatever this card already shows. A recycled card for another item
    // shows its blank frame rather than the previous item's picture.
    property bool artworkDeferred: false
    property bool bordered: true
    // Logos fit; posters and stills fill.
    property int fillMode: Image.PreserveAspectCrop
    readonly property string wantedSource: artworkEnabled && imageUrl.length > 0 ? Artwork.source(imageUrl) : ""
    property string appliedSource: ""

    function syncSource() {
        if (wantedSource.length === 0 || !artworkDeferred || appliedSource === wantedSource)
            appliedSource = wantedSource
        else
            appliedSource = ""
    }
    onWantedSourceChanged: syncSource()
    onArtworkDeferredChanged: syncSource()
    readonly property bool artworkReady: !artworkEnabled || imageUrl.length === 0 || artwork.status === Image.Ready || artwork.status
                                         === Image.Error
    // Offscreen, buffered and pooled cards disable artwork; never create a
    // placeholder for a card nobody sees.
    readonly property bool showingFallback: artworkEnabled && (imageUrl.length === 0 || artwork.status === Image.Error)
    readonly property int fallbackKind: !showingFallback ? 0 : fallbackIcon.length > 0 ? 1 : 2
    property Item fallbackItem: null

    function syncFallback() {
        if (!frame || fallbackKind === 0)
            return
        if (fallbackItem && fallbackItem.fallbackKind === fallbackKind)
            return
        if (fallbackItem) {
            fallbackItem.visible = false
            fallbackItem.destroy()
            fallbackItem = null
        }
        if (fallbackKind === 1)
            fallbackItem = fallbackIconComponent.createObject(frame)
        else if (fallbackKind === 2)
            fallbackItem = fallbackTextComponent.createObject(frame)
    }
    onFallbackKindChanged: syncFallback()
    Component.onCompleted: {
        syncSource()
        syncFallback()
    }

    Component {
        id: fallbackIconComponent

        MaterialIcon {
            readonly property int fallbackKind: 1
            anchors.centerIn: parent
            visible: root.fallbackKind === 1
            Accessible.ignored: root.decorative || !visible
            name: root.fallbackIcon
            iconColor: Qt.rgba(1, 1, 1, 0.82)
            iconSize: Math.round(Math.min(frame.width, frame.height) * 0.42)
        }
    }

    Component {
        id: fallbackTextComponent

        SecondaryText {
            readonly property int fallbackKind: 2
            anchors.fill: parent
            anchors.margins: Metrics.scaled(10)
            visible: root.fallbackKind === 2
            Accessible.ignored: root.decorative || !visible
            text: root.fallbackText.length > 0 ? root.fallbackText : "…"
            color: Theme.textMuted
            horizontalAlignment: Text.AlignHCenter
            verticalAlignment: Text.AlignVCenter
            wrapMode: Text.Wrap
            elide: Text.ElideRight
            font.pixelSize: Metrics.scaled(13)
        }
    }

    Rectangle {
        id: frame
        anchors.fill: parent
        radius: Theme.radiusMedium
        color: root.showingFallback && root.fallbackTint.a > 0 ? root.fallbackTint : Theme.bgRaised
        border.width: root.bordered ? Theme.hoverBorderWidth : 0
        border.color: root.showingFallback && root.fallbackTint.a > 0 ? "transparent" : Theme.border
        clip: true

        ArtworkImage {
            id: artwork
            z: 1
            anchors.fill: parent
            anchors.margins: frame.border.width
            picture: root.appliedSource
            fillMode: root.fillMode
            asynchronous: true
            // Never display the previous delegate's artwork after its source
            // changes. The fallback remains visible while the new image loads.
            retainWhileLoading: false
            cache: !Platform.isTV
            smooth: true
            mipmap: false
            // Artwork corners are square. Rounding them meant giving every
            // tile its own layer and a MultiEffect mask -- a framebuffer and a
            // second render pass each, twenty-nine of them during a switch to
            // home. That was affordable while the incubator spread a cold
            // build over eighteen frames and the render thread only used 6 of
            // its 16.7 ms; once the build happened in one go it became the
            // thing holding the switch up, at 21.9 ms a frame.
            //
            // Dropping it takes a cold switch to home from 245 ms to 165 and
            // the library scroll's median settle from 77 ms to 41. Against a
            // captured frame the difference is 0.68% of pixels, because the
            // frame behind still carries its own radius and border, which is
            // what actually reads as the card's shape.
            //
            // Baking the radius into the decode is the way to have both, but
            // it needs the provider to return the tile's exact aspect, or
            // PreserveAspectCrop crops the baked corners off.
            opacity: root.artworkVisible ? 1 : 0
            Behavior on opacity {
                NumberAnimation {
                    duration: Theme.reducedMotion ? 0 : 90
                }
            }
        }
    }
}
