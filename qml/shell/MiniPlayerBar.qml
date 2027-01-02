pragma ComponentBehavior: Bound

import QtQuick
import QtQuick.Layouts
import QtQuick.Templates as T
import Spool
import "../theme"
import "../primitives"
import "../primitives/ItemTypes.js" as ItemTypes

FocusScope {
    id: root

    required property var player
    required property var remote
    property var queue: null
    property var group: null
    property var localItem: ({})
    property bool isTV: false
    property bool browsing: true
    property bool keyboardVisible: false
    property bool playbackTransition: false
    // Whether what plays here can be opened again, and whether it is being.
    property bool canRetry: true
    property bool retrying: false
    property bool remoteControlsOpen: false
    property real bottomInset: 0
    property bool localMinimized: false
    // A menu of the shell lies over the bar, and the picture lies over both.
    property bool pictureCovered: false

    signal expandLocalRequested
    signal expandRemoteRequested
    signal toggleLocalRequested
    signal retryLocalRequested
    signal stepLocalRequested(int direction)
    signal skipLocalRequested(int seconds)
    signal stopLocalRequested
    signal moveFocusRequested(int key)
    signal contentRequested

    // Between two tracks there is no player to ask, only the next in the queue.
    readonly property bool localAudio: player.visible ? player.mediaKind === "audio" && !(isTV && player.live) : playbackTransition
                                                        && ["Audio", "AudioBook"].includes(localItem.itemType)
    readonly property bool liveVideo: player.visible && player.live && player.mediaKind === "video"
    readonly property bool localVideo: player.visible ? player.mediaKind === "video" && !player.live :
                                                        playbackTransition && Boolean(localItem.itemType) && !["Audio",
                                                                                                               "AudioBook",
                                                                                                               "TvChannel",
                                                                                                               "TvProgram"].includes(
                                                            localItem.itemType)
    readonly property bool canMinimize: browsing && (localAudio || localVideo)
    // Back still ends a film and live video.
    readonly property bool backMinimizes: browsing && localAudio
    readonly property bool canShowInGuide: browsing && liveVideo
    // The player gave up on the title, or on its picture alone.
    readonly property bool failed: localMinimized && player.visible && Boolean(player.errorText)
    readonly property bool offerRetry: failed && canRetry && !group
    // Native video stays underneath the opaque page. Embedded video uses the
    // same renderer as the full player, in the space before the title. A
    // picture that stands still is not shown as one that plays.
    readonly property bool showVideo: visible && localMinimized && !failed && !pictureCovered && (liveVideo || (
                                                                                                      player.visible
                                                                                                      && localVideo))
                                      && player.embeddedVideoOutput
    // Credits can be read where the window has room for a larger picture.
    readonly property int videoRoom: localMinimized && localVideo && width >= Metrics.scaled(700) && parent.height
                                     >= Metrics.scaled(600) ? Metrics.scaled(isTV ? 40 : 30) : 0
    readonly property int pictureHeight: Math.max(0, implicitHeight - seekHeight - Metrics.scaled(12))
    readonly property int pictureWidth: Math.round(pictureHeight * 16 / 9)
    readonly property rect picture: Qt.rect(Metrics.scaled(16), seekHeight + Metrics.scaled(6), pictureWidth,
                                            pictureHeight)
    readonly property bool playerExpanded: player.visible && !(localMinimized && (localAudio || localVideo
                                                                                  || liveVideo))
    readonly property var snapshot: remote.state
    readonly property bool targetSelected: remote.selectedTargetId.length > 0
    readonly property bool remotePlaying: targetSelected && ["playing", "paused", "buffering"].includes(snapshot.state)
    readonly property string problem: remote.problem || (targetSelected && snapshot.state === "error" ? qsTr(
                                                                                                            "That device couldn’t play this. Pick another device, or play here.") :
                                                                                                        "")
    readonly property bool remoteShown: !localMinimized && !remoteControlsOpen && (remotePlaying || problem.length > 0
                                                                                   || (isTV && targetSelected))
    readonly property string targetName: remoteShown && targetSelected ? remote.selectedTarget.name || qsTr(
                                                                             "Remote device") : ""
    readonly property bool paused: localMinimized ? player.paused : snapshot.state === "paused"
    readonly property string toggleAction: paused ? "unpause" : "pause"
    readonly property var commands: snapshot.commands || []
    // Pause can take focus while the new file loads.
    readonly property bool canToggle: localMinimized ? offerRetry || player.fileLoaded || (localAudio
                                                                                           && player.visible) :
                                                       remotePlaying && commands.includes(toggleAction)
    readonly property bool canSeek: localMinimized ? !player.live && player.fileLoaded && Boolean(player.seekable) :
                                                     remotePlaying && commands.includes("seek") && Boolean(
                                                         remote.positionTicks)
    // Keep the same actions under a finger while the next file loads.
    readonly property bool trackButtons: localMinimized ? !player.live && ItemTypes.isSong(localItem.itemType,
                                                                                           localItem.runtimeTicks) :
                                                          remotePlaying && ItemTypes.isSong(snapshot.item?.type,
                                                                                            remote.runtimeTicks)
    readonly property bool showSkips: !trackButtons && (localMinimized ? !player.live : remotePlaying && (Boolean(
                                                                                                              snapshot.item
                                                                                                              ?.type)
                                                                                                          || commands.includes(
                                                                                                              "seek")))
    readonly property real duration: localMinimized ? player.durationSeconds || 0 : Number(remote.runtimeTicks)
                                                      / 10000000
    readonly property bool interactiveSeek: canSeek && duration > 0 && (localMinimized || !remote.seekBlocked)
    readonly property bool reserveSeek: localMinimized ? !player.live : remotePlaying && (trackButtons || showSkips)
    readonly property int seekHeight: reserveSeek ? Math.max(Metrics.touchTargetPx, Metrics.scaled(30)) : 0
    property point gestureInsets: Qt.point(0, 0)
    readonly property string itemId: localMinimized ? localItem.movieId || "" : snapshot.itemId || ""
    readonly property string entryId: localMinimized ? localItem.playlistItemId || "" : snapshot.currentEntryId || ""
    onItemIdChanged: seek.dragging = false
    onEntryIdChanged: seek.dragging = false
    onLocalMinimizedChanged: seek.dragging = false
    onVisibleChanged: seek.dragging = false
    readonly property string targetId: localMinimized ? "" : remote.selectedTargetId
    onTargetIdChanged: seek.dragging = false
    readonly property real progress: {
        if (seek.dragging)
            return seek.fraction
        const position = localMinimized ? (group?.pendingSeekSeconds >= 0 ? group.pendingSeekSeconds : player.positionSeconds) : Number(
                                              remote.positionTicks) / 10000000
        return duration > 0 && position > 0 ? Math.min(1, position / duration) : 0
    }
    readonly property int buttonSize: Math.max(Metrics.touchTargetPx, Metrics.scaled(isTV ? 55 : 44))
    // Leave room for the title even at large text scales. The expanded
    // player always offers Stop, and errors always keep their dismiss button.
    readonly property bool roomForStop: width >= 4 * buttonSize + (localVideo ? pictureWidth : 0) + Math.max(196,
                                                                                                             Metrics.scaled(
                                                                                                                 196))
    readonly property bool canStop: localMinimized || (remotePlaying && commands.includes("stop"))
    readonly property bool dismissProblem: remoteShown && problem.length > 0 && !remotePlaying
    readonly property string title: localMinimized ? (player.title || localItem.title || (localVideo ? qsTr(
                                                                                                           "Video playback") :
                                                                                                       qsTr("Audio playback"))) :
                                                     (problem || snapshot.title || qsTr("Remote playback"))
    readonly property string subtitle: {
        if (targetSelected && !localMinimized && remote.busy && !snapshot.state)
            return qsTr("Connecting…")
        if (!localMinimized)
            return snapshot.state === "buffering" ? [targetName, qsTr("Buffering…")].filter(Boolean).join(" · ") :
                                                    targetName
        if (failed && retrying)
            return qsTr("Trying again…")
        if (failed)
            return localAudio ? qsTr("Playback stopped.") : qsTr("The picture stopped.")
        if (playbackTransition || !player.fileLoaded)
            return qsTr("Starting…")
        if (player.bufferingShown)
            return qsTr("Buffering…")
        if (group?.waitingForPlayback)
            return qsTr("Waiting for the group")
        if (localVideo)
            return [localItem.seriesName, localItem.episodeCode].filter(Boolean).join(" · ")
        return [localItem.albumArtist, localItem.album].filter(Boolean).join(" · ")
    }

    anchors.bottom: parent.bottom
    anchors.bottomMargin: bottomInset
    visible: browsing && !keyboardVisible && !playerExpanded && (localMinimized || remoteShown)
    height: visible ? implicitHeight : 0
    implicitHeight: seekHeight + videoRoom + Math.max(Metrics.scaled(isTV ? 82 : 62), Metrics.touchTargetPx
                                                      + Metrics.scaled(8))

    function minimizeLocal(forGuide = false) {
        if (forGuide ? !canShowInGuide : !canMinimize)
            return false
        localMinimized = true
        return true
    }

    function resetMinimizedIfEnded() {
        if ((player.visible && !localAudio && !localVideo && !liveVideo) || (!player.visible && !playbackTransition))
            localMinimized = false
    }

    // The controller publishes the next-track transition after clearing the
    // old session. Let that update settle before deciding the queue is done.
    onLiveVideoChanged: Qt.callLater(resetMinimizedIfEnded)
    onLocalAudioChanged: Qt.callLater(resetMinimizedIfEnded)
    onLocalVideoChanged: Qt.callLater(resetMinimizedIfEnded)
    onPlaybackTransitionChanged: Qt.callLater(resetMinimizedIfEnded)

    function focusTitle() {
        InputKeys.focus(expandButton)
    }

    function expand() {
        if (localMinimized) {
            localMinimized = false
            expandLocalRequested()
        } else {
            expandRemoteRequested()
        }
    }

    function step(direction) {
        if (!localMinimized)
            remote.send({
                            action: direction < 0 ? "previous" : "next"
                        })
        else if (!group)
            stepLocalRequested(direction)
        else if (direction < 0)
            group.requestPreviousItem()
        else
            group.requestNextItem()
    }

    function skip(direction) {
        if (localMinimized)
            skipLocalRequested(direction * Format.seekStepSeconds)
        else
            remote.seekRelativeMs(direction * Format.seekStepSeconds * 1000)
    }

    // Hardware transport keys keep their meaning while typing or browsing.
    function mediaKey(key) {
        if (!localMinimized)
            return false
        switch (key) {
        case Qt.Key_MediaPrevious:
        case Qt.Key_MediaNext:
            step(key === Qt.Key_MediaPrevious ? -1 : 1)
            break
        case Qt.Key_AudioRewind:
        case Qt.Key_AudioForward:
            if (!canSeek)
                return false
            if (Shortcuts.acceptMediaKey(key))
                skip(key === Qt.Key_AudioRewind ? -1 : 1)
            break
        case Qt.Key_MediaStop:
            if (Shortcuts.acceptMediaKey(key))
                stopOrClose()
            break
        case Qt.Key_MediaPause:
        case Qt.Key_Pause:
        case Qt.Key_MediaPlay:
        case Qt.Key_Play:
        case Qt.Key_MediaTogglePlayPause:
            if (!Shortcuts.acceptMediaKey(key))
                return true
            const action = Shortcuts.action(Shortcuts.Playback, key)
            if (action === Shortcuts.TogglePlayback) {
                toggle()
                break
            }
            const pause = action === Shortcuts.Pause
            if (group)
                group.requestPause(pause)
            else if (offerRetry ? !pause : paused !== pause)
                toggle()
            break
        default:
            return false
        }
        return true
    }

    function toggle() {
        if (offerRetry)
            retryLocalRequested()
        else if (localMinimized)
            toggleLocalRequested()
        else
            remote.send({
                            action: toggleAction
                        })
    }

    function stopOrClose() {
        if (localMinimized)
            stopLocalRequested()
        else if (dismissProblem)
            remote.disconnectTarget()
        else
            remote.send({
                            action: "stop"
                        })
    }

    function activate() {
        if (previousButton.activeFocus && previousButton.visible && previousButton.enabled)
            step(-1)
        else if (nextButton.activeFocus && nextButton.visible && nextButton.enabled)
            step(1)
        else if (backButton.activeFocus && backButton.visible && backButton.enabled)
            skip(-1)
        else if (forwardButton.activeFocus && forwardButton.visible && forwardButton.enabled)
            skip(1)
        else if (toggleButton.activeFocus && toggleButton.enabled)
            toggle()
        else if (stopButton.activeFocus && stopButton.visible && stopButton.enabled)
            stopOrClose()
        else if (expandButton.activeFocus)
            expand()
    }

    function back() {
        contentRequested()
        return true
    }

    function routeKey(key, phase, repeat) {
        if (!InputKeys.isDirection(key))
            return false
        if (phase === "press") {
            if (InputKeys.isHorizontal(key)) {
                const buttons = [expandButton, previousButton, backButton, toggleButton, forwardButton, nextButton,
                                 stopButton].filter(button => button.visible && button.enabled)
                const index = buttons.findIndex(button => button.activeFocus)
                const step = key === Qt.Key_Right ? 1 : -1
                InputKeys.focus(buttons[Math.max(0, Math.min(buttons.length - 1, index + step))])
            } else if (!repeat) {
                moveFocusRequested(key)
            }
        }
        return true
    }

    Rectangle {
        anchors.fill: parent
        color: Theme.bgRaised
    }

    MouseArea {
        id: seek
        objectName: "miniPlayerSeek"
        anchors.left: parent.left
        anchors.right: parent.right
        anchors.leftMargin: Metrics.mobileLayout && !root.anchors.leftMargin ? Math.max(24, root.gestureInsets.x) : 0
        anchors.rightMargin: Metrics.mobileLayout ? Math.max(24, root.gestureInsets.y) : 0
        height: root.seekHeight
        visible: height > 0
        enabled: root.interactiveSeek
        preventStealing: true
        property bool dragging: false
        property real fraction: 0
        onEnabledChanged: if (!enabled)
                              dragging = false

        function updatePosition(mouse) {
            fraction = Math.min(1, Math.max(0, mouse.x / width))
        }
        onPressed: mouse => {
            dragging = true
            updatePosition(mouse)
        }
        onPositionChanged: mouse => {
            if (dragging)
                updatePosition(mouse)
        }
        onCanceled: dragging = false
        onReleased: mouse => {
            updatePosition(mouse)
            const commit = dragging && mouse.y >= -height / 2 && mouse.y <= 1.5 * height
            dragging = false
            if (!commit)
                return
            const seconds = fraction * root.duration
            if (!root.localMinimized)
                root.remote.send({
                                     action: "seek",
                                     positionTicks: String(Math.round(seconds * 10000000))
                                 })
            else if (root.group)
                root.group.requestSeek(seconds)
            else
                root.player.seekTimeline(seconds)
        }
        Accessible.role: Accessible.Slider
        Accessible.name: qsTr("Position")
        Accessible.ignored: !enabled
        Accessible.description: ItemTypes.durationText(root.progress * root.duration * 10000000) || "0:00"
        Accessible.onIncreaseAction: root.skip(1)
        Accessible.onDecreaseAction: root.skip(-1)

        Rectangle {
            anchors.verticalCenter: parent.verticalCenter
            width: parent.width
            height: Math.min(parent.height, Math.max(8, Metrics.scaled(9)))
            color: Theme.inputBorder
            Rectangle {
                objectName: "miniPlayerProgress"
                height: parent.height
                width: parent.width * root.progress
                color: Theme.accent
            }
            Rectangle {
                objectName: "miniPlayerThumb"
                visible: seek.enabled
                width: parent.height * (seek.dragging ? 2.5 : 2)
                height: width
                radius: width / 2
                anchors.verticalCenter: parent.verticalCenter
                x: Math.max(0, Math.min(parent.width - width, parent.width * root.progress - width / 2))
                color: Theme.accent
            }
        }

        SeekPreview {
            objectName: "miniPlayerPreview"
            controller: root.localMinimized ? root.player : root.remote
            active: seek.dragging
            seconds: seek.fraction * root.duration
            fraction: seek.fraction
            availableHeight: root.y
        }
    }

    RowLayout {
        anchors.fill: parent
        anchors.topMargin: root.seekHeight
        anchors.leftMargin: Metrics.scaled(8)
        anchors.rightMargin: Metrics.scaled(8)
        spacing: Metrics.scaled(4)

        T.Button {
            id: expandButton
            objectName: "miniPlayerExpand"
            Layout.fillWidth: true
            Layout.fillHeight: true
            padding: Metrics.scaled(root.isTV ? 10 : 4)
            leftPadding: root.showVideo ? root.picture.x + root.pictureWidth + Metrics.scaled(4) : padding
            focusPolicy: Metrics.keyboardFocusActive ? Qt.TabFocus : Qt.NoFocus
            hoverEnabled: Metrics.pointerActive
            Accessible.name: qsTr("Open player: %1").arg(root.title)
            Accessible.description: root.subtitle
            onClicked: root.expand()

            background: Rectangle {
                anchors.fill: parent
                anchors.margins: Metrics.scaled(3)
                radius: Theme.radiusSmall
                color: expandButton.down || expandButton.hovered ? Theme.bgHover : "transparent"
                border.width: Metrics.keyboardFocusActive && expandButton.activeFocus ? Theme.focusBorderWidth : 0
                border.color: Theme.accent
            }

            contentItem: RowLayout {
                clip: true
                spacing: Metrics.scaled(8)

                ImageCard {
                    objectName: "miniPlayerArtwork"
                    readonly property bool wide: root.localMinimized && root.localVideo
                    Layout.preferredWidth: wide ? root.pictureWidth : Metrics.scaled(42)
                    Layout.preferredHeight: wide ? root.pictureHeight : Layout.preferredWidth
                    Layout.alignment: Qt.AlignVCenter
                    visible: !root.showVideo && expandButton.availableWidth >= Metrics.scaled(180)
                    artworkEnabled: root.visible
                    imageUrl: root.localMinimized ? Art.url(root.localItem, wide ? "landscape" : "poster") :
                                                    root.snapshot.artwork || ""
                    fallbackIcon: root.liveVideo ? "tv" : wide ? "movie" : root.localMinimized ? "music_note" :
                                                                                                 "play_arrow"

                    fallbackTint: Theme.accentPanel
                    bordered: false
                    Accessible.ignored: true
                }

                ColumnLayout {
                    Layout.fillWidth: true
                    Layout.minimumWidth: 0
                    Layout.alignment: Qt.AlignVCenter
                    spacing: Metrics.scaled(2)

                    AppText {
                        objectName: "miniPlayerTitle"
                        Layout.fillWidth: true
                        text: root.title
                        elide: Text.ElideRight
                        font.pixelSize: root.isTV ? Metrics.scaled(22) : Metrics.bodySizePx
                        font.weight: Font.DemiBold
                        Accessible.ignored: true
                    }

                    RowLayout {
                        Layout.fillWidth: true
                        visible: root.subtitle.length > 0
                        spacing: Metrics.scaled(4)

                        MaterialIcon {
                            objectName: "miniPlayerTarget"
                            visible: root.targetName.length > 0
                            name: "cast"
                            iconSize: Metrics.scaled(16)
                            iconColor: Theme.accent
                            Accessible.ignored: true
                        }

                        AppText {
                            objectName: "miniPlayerSubtitle"
                            Layout.fillWidth: true
                            Layout.minimumWidth: 0
                            text: root.subtitle
                            elide: Text.ElideRight
                            font.pixelSize: Metrics.metaSizePx
                            color: root.failed && !root.retrying ? Theme.errorText : Theme.textSecondary
                            Accessible.ignored: true
                        }
                    }
                }

                MaterialIcon {
                    objectName: "miniPlayerCue"
                    visible: root.isTV && expandButton.activeFocus
                    name: "expand_less"
                    iconSize: Metrics.iconSizePx
                    Accessible.ignored: true
                }
            }
        }

        TrackButton {
            id: previousButton
            objectName: "miniPlayerPrevious"
            enabled: root.localMinimized ? Boolean(root.group) || Boolean(root.queue?.canGoPrevious) : root.commands.includes(
                                               "previous")
            iconName: "skip_previous"
            accessibleName: qsTr("Previous track")
            onClicked: root.step(-1)
        }

        TransportButton {
            id: backButton
            objectName: "miniPlayerBack"
            visible: root.showSkips
            enabled: root.canSeek && (root.localMinimized || !root.remote.seekBlocked)
            iconName: "replay_10"
            accessibleName: qsTr("Back 10 seconds")
            iconRatio: root.isTV ? 1 : 0.85
            onClicked: root.skip(-1)
        }

        TransportButton {
            id: toggleButton
            objectName: "miniPlayerToggle"
            enabled: root.canToggle
            iconName: root.offerRetry ? "refresh" : root.paused ? "play_arrow" : "pause"
            iconRatio: root.isTV ? 1 : 0.8
            iconColor: enabled ? Theme.accent : Theme.textDisabled
            accessibleName: root.offerRetry ? qsTr("Try again") : root.paused ? qsTr("Resume playback") : qsTr(
                                                                                    "Pause playback")

            onClicked: root.toggle()
        }

        TransportButton {
            id: forwardButton
            objectName: "miniPlayerForward"
            visible: root.showSkips
            enabled: root.canSeek && (root.localMinimized || !root.remote.seekBlocked)
            iconName: "forward_10"
            accessibleName: qsTr("Forward 10 seconds")
            iconRatio: root.isTV ? 1 : 0.85
            onClicked: root.skip(1)
        }

        TrackButton {
            id: nextButton
            objectName: "miniPlayerNext"
            enabled: root.localMinimized ? Boolean(root.group) || Boolean(root.queue?.canGoNext) : root.commands.includes(
                                               "next")
            iconName: "skip_next"
            accessibleName: qsTr("Next track")
            onClicked: root.step(1)
        }

        TransportButton {
            id: stopButton
            visible: !(root.showSkips || root.trackButtons) || root.roomForStop
            objectName: "miniPlayerStop"
            enabled: root.canStop || root.dismissProblem
            iconName: root.dismissProblem ? "close" : "stop"
            accessibleName: root.dismissProblem ? qsTr("Dismiss playback error") : qsTr("Stop playback")
            onClicked: root.stopOrClose()
        }
    }

    component TrackButton: TransportButton {
        visible: root.trackButtons
    }

    component TransportButton: IconButton {
        function recoverFocus() {
            if (this !== toggleButton && focus && root.activeFocus && (!visible || !enabled))
                InputKeys.focus(toggleButton)
        }
        onEnabledChanged: recoverFocus()
        onVisibleChanged: recoverFocus()
        Layout.preferredWidth: root.buttonSize
        Layout.preferredHeight: root.buttonSize
        // The transport glyphs fill just over half their font square.
        iconRatio: root.isTV ? 1 : 0.5
    }
}
