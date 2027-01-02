import QtQuick
import Spool
import "../primitives"
import "../theme"

FocusScope {
    id: root

    property bool active: false
    property rect miniPicture
    property rect notice
    property bool canMinimize: false
    property bool dialogOpen: false
    property bool shellFocused: true
    property bool mediaInfoVisible: false
    property bool diagnosticsVisible: false
    readonly property bool directionRelease: true
    // The player's chrome is the largest single piece of QML in the app and
    // none of it is on screen at launch, so the first page does not wait for
    // it. The shell asks for it once that page is up (preload), and a play
    // that gets there first builds it on the spot (requireOverlay).
    readonly property PlayerOverlayPage overlay: overlayLoader.item as PlayerOverlayPage
    readonly property bool overlayNeeded: active || Player.sessionActive
    readonly property bool modalInputActive: overlay !== null && overlay.modalOpen
    readonly property bool handlesBackspaceShortcut: overlay !== null && overlay.playbackSpeedShortcutsEnabled &&
                                                     !Platform.isTV
    readonly property bool titlebarVisible: !active || (overlay !== null && overlay.controlsVisible)
    onOverlayNeededChanged: if (overlayNeeded)
                                requireOverlay()
    Component.onCompleted: if (overlayNeeded)
                               requireOverlay()
    onTitlebarVisibleChanged: {
        if (Qt.platform.os === "osx")
            NativeWindow.setTitlebarVisible(titlebarVisible)
    }

    // KeyRouter defers activation to key release for any target that merely
    // owns a longPress member, so this is advertised only while the queue panel
    // wants it. Everywhere else OK-to-pause stays a press-time action.
    property var longPress: overlay !== null && overlay.queuePanelVisible ? root.queuePanelLongPress : undefined

    signal playbackBackRequested(var item)
    signal minimizeRequested
    signal guideRequested

    visible: active || miniPicture.width > 0
    enabled: active
    focus: active

    function placeSubtitle(bounds) {
        if (!bounds.height || !overlay?.placeSubtitleImage || Player.debugOsdVisible)
            return bounds
        const menu = overlay.subtitleMenu
        if (!menu.height || bounds.right <= menu.left || bounds.left >= menu.right || bounds.bottom <= menu.top || bounds.top
                >= menu.bottom)
            return bounds

        // A sign above and dialogue below share a single crop, including
        // the empty space between them.
        if (bounds.top < menu.top && bounds.bottom > menu.bottom)
            return bounds

        // Move to the nearer free edge. Only shrink a block if neither gap
        // holds it, keeping the centre of an authored sign in the same column.
        const above = menu.top
        const below = height - menu.bottom
        const h = Math.min(bounds.height, Math.max(above, below))
        const w = bounds.width * h / bounds.height
        const down = below >= h && (above < h || menu.bottom - bounds.top <= bounds.bottom - menu.top)
        return Qt.rect(bounds.x + (bounds.width - w) / 2, down ? menu.bottom : menu.top - h, w, h)
    }

    function preload() {
        overlayLoader.active = true
    }

    function requireOverlay() {
        // Turning this off finishes a background build that is under way.
        overlayLoader.asynchronous = false
        overlayLoader.active = true
        return root.overlay
    }

    function focusInput() {
        if (inputShield.enabled)
            InputKeys.focus(inputShield)
    }

    function back() {
        return requireOverlay().back()
    }

    function routeKey(key, phase, repeat, modifiers) {
        return requireOverlay().routeKey(key, phase, repeat, modifiers)
    }

    function unhandledKey(key, phase, repeat, modifiers, text) {
        return requireOverlay().unhandledKey(key, phase, repeat, modifiers, text)
    }

    function activate() {
        requireOverlay().activate()
    }

    function togglePlayback() {
        requireOverlay().togglePlayback()
    }

    function queuePanelLongPress() {
        return requireOverlay().queuePanelLongPress()
    }

    function finishOpeningGesture() {
        requireOverlay().queuePanelFinishGesture()
    }

    function openPlaybackSettings() {
        requireOverlay().openMenu("debug")
        focusInput()
    }

    function openPlaybackSetting(key) {
        if (!active || !requireOverlay().openPlaybackSetting(key))
            return false
        focusInput()
        return true
    }

    function toggleOsd() {
        const overlay = requireOverlay()
        if (overlay.controlsVisible)
            overlay.hideControls()
        else
            overlay.showControls("timeline")
        focusInput()
    }

    function showRemoteSeekPreview(seconds, active) {
        requireOverlay().showRemoteSeekPreview(seconds, active)
    }

    // Clear letterbox bars for embedded video and the audio stage. Native
    // video (Starfish or direct MediaCodec) sits beneath the Qt window, so
    // even a negative QML z would cover it: that path must stay transparent.
    Rectangle {
        anchors.fill: parent
        color: "black"
        visible: root.active && (Player.embeddedVideoOutput || Player.mediaKind === "audio")
        z: -1
    }

    // Beside an open panel or above a sheet, video and subtitles have what is
    // left. In shares, so a window that changes size takes them along.
    property rect videoShare: overlay ? overlay.videoPlace.area : Qt.rect(0, 0, 1, 1)
    readonly property rect videoArea: {
        const x = Math.round(width * videoShare.x)
        const y = Math.round(height * videoShare.y)
        return Qt.rect(x, y, Math.round(width * videoShare.right) - x, Math.round(height * videoShare.bottom) - y)
    }
    onVideoAreaChanged: Player.setVideoInsets(videoArea.y, width - videoArea.width, height - videoArea.bottom)
    Behavior on videoShare {
        enabled: root.active && !Theme.reducedMotion
        PropertyAnimation {
            duration: 200
            easing.type: Easing.OutCubic
        }
    }

    // Registered dynamically by main.cpp, so no static .qmltypes entry exists.
    MpvVideoItem {
        readonly property rect picture: root.miniPicture.width > 0 ? root.miniPicture : root.videoArea
        x: picture.x
        y: picture.y + (root.active && root.overlay ? root.overlay.pullOffset : 0)
        width: picture.width
        height: picture.height
        hdrOutput: NativeWindow.hdrOutput
        visible: Player.embeddedVideoOutput
        opacity: 1.0
        z: 0
    }
    // qmllint enable import unresolved-type

    // The renderer remains a sibling: only SDR chrome, artwork, subtitles
    // handed over as an image, and diagnostics enter this conversion layer.
    // Their existing relative z values still move mpv stats above the OSD.
    HdrUiLayer {
        anchors.fill: parent
        hdrOutput: NativeWindow.hdrOutput
        hdrSdrWhiteNits: NativeWindow.hdrSdrWhiteNits
        z: 1

        // What mpv drew, on the outputs that hand it over rather than compositing
        // it into the picture themselves. Subtitles belong under the player's
        // chrome, the same as they do everywhere else -- but this image carries
        // mpv's stats page too, and a diagnostic that the controls can cover is
        // not a diagnostic. So while the stats page is up, the whole of it comes
        // to the front, above every part of the player.
        Image {
            readonly property rect placement: root.placeSubtitle(Qt.rect(NativeWindow.overlayX, NativeWindow.overlayY,
                                                                         NativeWindow.overlayWidth,
                                                                         NativeWindow.overlayHeight))
            x: placement.x
            y: placement.y
            width: placement.width
            height: placement.height
            visible: root.active && width > 0 && height > 0
            source: visible ? "image://mpv-overlay/live?rev=" + NativeWindow.overlayRevision : ""
            cache: false
            fillMode: Image.Stretch
            z: Player.debugOsdVisible ? 6 : 1
        }

        Loader {
            anchors.fill: parent
            active: root.active && Player.mediaKind === "audio" && root.overlay !== null
            z: 0
            sourceComponent: PlayerMusicStage {
                overlay: root.overlay
            }
        }

        Loader {
            id: overlayLoader
            anchors.fill: parent
            active: false
            asynchronous: true
            z: 2
            sourceComponent: PlayerOverlayPage {
                visible: root.active
                canMinimize: root.canMinimize
                notice: root.notice
                dialogOpen: root.dialogOpen
                onControlsVisibleChanged: if (!controlsVisible)
                                              App.releasePreviewMemory()
                onPlaybackBackRequested: item => root.playbackBackRequested(item)
                onMinimizeRequested: root.minimizeRequested()
                onGuideRequested: root.guideRequested()
            }
        }

        FocusScope {
            id: inputShield
            anchors.fill: parent
            visible: root.active
            enabled: visible && root.overlay !== null && !root.modalInputActive && !root.dialogOpen
            focus: enabled
            z: 3

            onVisibleChanged: if (enabled)
                                  InputKeys.focus(inputShield)
            onEnabledChanged: if (enabled)
                                  InputKeys.focus(inputShield)
            onActiveFocusChanged: if (enabled && !activeFocus)
                                      Qt.callLater(regain)

            // A file dialog over the player keeps the keys.
            function regain() {
                if (enabled && root.shellFocused)
                    InputKeys.focus(inputShield)
            }
        }

        // Audio playback has no video output for mpv to draw its stats page into,
        // so the UI draws it — over the now playing stage, which is what it is
        // there to cover.
        Loader {
            anchors.fill: parent
            active: root.active && Player.mediaKind === "audio" && Player.debugOsdVisible
            z: 5
            sourceComponent: PlayerStatsPanel {}
        }

        // Performance stats bring the app's own numbers up with mpv's, for this
        // file only: the flag lives with the playback session, so it never outlasts
        // the file the way the settings switch does.
        Loader {
            anchors.fill: parent
            active: root.active && (root.diagnosticsVisible || Player.debugOsdVisible)
            z: 4
            sourceComponent: DiagnosticsOverlay {
                route: "player"
                anchorBottom: Player.debugOsdVisible
                bottomInset: root.overlay && root.overlay.controlsVisible ? root.overlay.hudReservedHeight : 0
            }
        }
    }
}
