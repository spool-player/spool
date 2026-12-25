import QtQuick
import Spool
import "../primitives"
import "../theme"

FocusScope {
    id: root

    property bool active: false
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

    visible: active
    enabled: active
    focus: active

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
        visible: Player.embeddedVideoOutput || Player.mediaKind === "audio"
        z: -1
    }

    // Beside an open panel or above a sheet, video and subtitles have what is
    // left. Kept as shares, so a window that changes size takes them along.
    // A picture on a plane of its own is not placed here.
    readonly property bool fitsVideo: overlay !== null && Player.embeddedVideoOutput && width > 0 && height > 0
    property real shareRight: fitsVideo ? overlay.coveredSize.width / width : 0
    property real shareBottom: fitsVideo ? overlay.coveredSize.height / height : 0
    component Glide: Behavior {
        enabled: root.active && !Theme.reducedMotion
        NumberAnimation {
            duration: 200
            easing.type: Easing.OutCubic
        }
    }
    Glide on shareRight {}
    Glide on shareBottom {}

    // Registered dynamically by main.cpp, so no static .qmltypes entry exists.
    MpvVideoItem {
        readonly property real freeWidth: Math.round(root.width * (1 - root.shareRight))
        readonly property real freeHeight: Math.round(root.height * (1 - root.shareBottom))
        // Where bars leave room, the far side comes in as well: the picture
        // stays where it was for as long as the panel does not reach it.
        readonly property real aspect: Player.videoAspect
        readonly property real neededWidth: aspect > 0 ? freeHeight * Math.max(aspect, 16 / 9) : freeWidth
        readonly property real neededHeight: aspect > 0 ? freeWidth / Math.min(aspect, 16 / 9) : freeHeight
        x: Math.round(Math.max(0, Math.min(root.width - freeWidth, freeWidth - neededWidth)))
        y: Math.round(Math.max(0, Math.min(root.height - freeHeight, freeHeight - neededHeight)))
        width: freeWidth - x
        height: freeHeight - y
        onHeightChanged: tellInsets()
        onFreeWidthChanged: tellInsets()
        function tellInsets() {
            Player.setVideoInsets(y, root.width - freeWidth, root.height - freeHeight)
        }
        hdrOutput: NativeWindow.hdrOutput
        visible: root.active && Player.embeddedVideoOutput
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
            x: NativeWindow.overlayX
            y: NativeWindow.overlayY
            width: NativeWindow.overlayWidth
            height: NativeWindow.overlayHeight
            visible: root.active && width > 0 && height > 0
            source: visible ? "image://mpv-overlay/live?rev=" + NativeWindow.overlayRevision : ""
            cache: false
            fillMode: Image.Stretch
            z: Player.debugOsdVisible ? 6 : 1
        }

        Loader {
            anchors.fill: parent
            active: root.active && Player.mediaKind === "audio"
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
                dialogOpen: root.dialogOpen
                onPlaybackBackRequested: item => root.playbackBackRequested(item)
                onMinimizeRequested: root.minimizeRequested()
                onGuideRequested: root.guideRequested()
            }
        }

        FocusScope {
            id: inputShield
            anchors.fill: parent
            visible: root.active
            enabled: visible && root.overlay !== null && !root.modalInputActive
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
