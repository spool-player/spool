pragma ComponentBehavior: Bound

import QtQuick
import Spool
import QtQuick.Layouts
import "../theme"
import "../primitives"
import "ChapterNavigation.js" as ChapterNavigation

Item {
    id: root
    objectName: "playerSeekBar"

    // The remote page owns its clock and gesture lifetime. Local playback also
    // supplies the overlay for live programmes, chapter marks and hover.
    property var overlay: null
    property Item hoverPreview
    readonly property real trackTop: track.y
    readonly property bool hasPlayer: Boolean(overlay && overlay.hasPlayer)
    property double duration: hasPlayer ? overlay.player.durationSeconds : 0
    property double position: hasPlayer ? overlay.positionSeconds() : 0
    property var formatClock: overlay ? overlay.formatClock : null
    readonly property bool liveMode: Boolean(overlay && overlay.liveStream)
    // mpv exposes no seekable range here. Programme progress is a clock,
    // never a stream offset. The elapsed label follows keys and remote seeks.
    readonly property bool hasLiveProgramme: liveMode && overlay.liveUntil.length > 0
    readonly property bool showElapsed: !hasLiveProgramme || overlay.canSeek
    readonly property double labelSeconds: !overlay ? position : overlay.scrubbing || overlay.remoteScrubbing
                                                      ? overlay.scrubSeconds : overlay.positionSeconds()
    readonly property string chapterTitle: liveMode ? "" : ChapterNavigation.titleAt(hasPlayer ? overlay.player.chapters :
                                                                                                 [], labelSeconds)
    readonly property double ratio: {
        if (liveMode)
            return overlay.programmeProgress
        return duration > 0 ? Math.max(0, Math.min(1, position / duration)) : 0
    }
    property bool focused: Boolean(overlay && (!liveMode || overlay.canSeek) && overlay.isControlsActive() && overlay.focusZone
                                   === "timeline")
    readonly property bool hasActiveSegment: !liveMode && hasPlayer && overlay.player.activeSegmentType.length > 0
                                             && overlay.player.durationSeconds > 0

    function dp(value) {
        return overlay ? overlay.dp(value) : Metrics.scaled(value)
    }

    function speedBadgeText() {
        if (!hasPlayer)
            return ""
        const speed = overlay.chosenSpeed
        if (!Number.isFinite(speed) || Math.abs(speed - 1) < 0.005)
            return ""
        const rounded = Math.round(speed * 100) / 100
        return String(rounded) + "×"
    }

    // TODO(ui): formats a clock time on every position tick though the text changes once a minute; count the calls
    // per second while the controls show, and recompute when the minute turns.
    function endsAtText() {
        // A track is over in minutes: the clock time it ends at is noise.
        if (!hasPlayer || liveMode || overlay.audioOnly || overlay.player.durationSeconds <= 0)
            return ""
        const remainingSeconds = Math.max(0, overlay.player.durationSeconds - overlay.positionSeconds())
        const playbackSpeed = Math.max(0.01, overlay.chosenSpeed)
        const endTime = new Date(Date.now() + remainingSeconds / playbackSpeed * 1000)
        return qsTr("Ends at %1").arg(endTime.toLocaleTimeString(Qt.locale(), I18n.shortTimeFormat))
    }

    Layout.fillWidth: true
    property bool compact: false
    Layout.preferredHeight: compact ? dp(32) : Math.max(Metrics.touchTargetPx, dp(76))

    RowLayout {
        anchors.left: parent.left
        anchors.right: durationLabel.left
        anchors.rightMargin: root.dp(20)
        anchors.top: parent.top
        spacing: root.dp(12)

        AppText {
            visible: root.hasLiveProgramme
            text: root.hasLiveProgramme ? root.overlay.liveProgrammeStart : ""
            color: Theme.textSecondary
            font.pixelSize: root.dp(22)
            font.weight: Font.Medium
        }
        AppText {
            id: positionLabel
            opacity: root.hoverPreview && root.hoverPreview.covers(positionLabel) ? 0.3 : 1
            objectName: "seekPositionLabel"
            visible: root.showElapsed
            Layout.leftMargin: root.hasLiveProgramme ? root.dp(12) : 0
            text: {
                const time = root.formatClock(root.labelSeconds)
                return root.hasLiveProgramme ? qsTr("Elapsed %1").arg(time) : time
            }
            Rectangle {
                anchors.fill: parent
                anchors.margins: -root.dp(5)
                radius: Theme.radiusSmall
                color: "transparent"
                border.width: Theme.focusBorderWidth
                border.color: Theme.accent
                visible: root.liveMode && root.focused && !root.overlay.touchscreenControls
                Accessible.ignored: true
            }
            color: root.focused ? Theme.textPrimary : Theme.textSecondary
            font.pixelSize: root.dp(22)
            font.weight: Font.Medium
        }
        AppText {
            objectName: "seekChapterTitle"
            Layout.fillWidth: true
            visible: {
                const space = durationLabel.available - durationLabel.width - root.dp(12)
                const minimum = Math.max(root.dp(72), Math.min(implicitWidth, root.dp(112)))
                return text.length > 0 && space >= minimum
            }
            text: root.chapterTitle
            color: Theme.textSecondary
            font.pixelSize: root.dp(22)
            maximumLineCount: 1
            elide: Text.ElideRight
        }
    }
    FontMetrics {
        id: durationMetrics
        font: durationLabel.font
    }
    AppText {
        id: durationLabel
        opacity: root.hoverPreview && root.hoverPreview.covers(durationLabel) ? 0.3 : 1
        objectName: "seekDurationLabel"
        anchors.right: parent.right
        anchors.top: parent.top
        // Reserve elapsed time first. Duration and speed take precedence
        // over the finish time and chapter title on a narrow screen.
        readonly property real available: root.liveMode ? root.width / 2 : Math.max(0, root.width
                                                                                    - positionLabel.implicitWidth
                                                                                    - root.dp(20))
        width: Math.min(Math.ceil(implicitWidth) + 1, available)
        maximumLineCount: 1
        elide: Text.ElideRight
        text: {
            const speedText = root.speedBadgeText()
            if (root.liveMode) {
                const liveParts = []
                if (speedText.length > 0)
                    liveParts.push(speedText)
                if (root.overlay.liveUntil.length > 0)
                    liveParts.push(root.overlay.liveUntil)
                return liveParts.join(" · ")
            }
            const duration = root.duration
            const endsAt = root.endsAtText()
            const clock = root.formatClock(duration)
            const summary = speedText ? clock + " · " + speedText : clock
            const full = summary + " · " + endsAt
            if (endsAt && durationMetrics.advanceWidth(full) + root.dp(8) <= available)
                return full
            return durationMetrics.advanceWidth(summary) + 1 <= available ? summary : clock
        }
        color: Theme.textSecondary
        font.pixelSize: root.dp(22)
        font.weight: Font.Medium
    }

    Rectangle {
        id: track
        objectName: "seekTrack"
        visible: !root.compact && (!root.liveMode || root.hasLiveProgramme)
        anchors.left: parent.left
        anchors.right: parent.right
        anchors.bottom: parent.bottom
        anchors.bottomMargin: root.dp(18)
        height: root.focused && !root.liveMode ? root.dp(16) : root.dp(10)
        // Barely softened rather than a pill: a rounded cap on a progress bar
        // reads as part of the fill and blurs where playback actually sits.
        radius: Math.max(1, root.dp(2))
        color: Theme.borderStrong

        Rectangle {
            anchors.left: parent.left
            anchors.top: parent.top
            anchors.bottom: parent.bottom
            width: Math.max(parent.height, parent.width * root.ratio)
            radius: parent.radius
            color: root.hasPlayer && root.overlay.player.bufferingShown ? Qt.lighter(Theme.accent, 1.2) : Theme.accent
        }

        // The cache stays put during a seek. Only the split between
        // played and unplayed packets follows the thumb.
        Item {
            id: buffered
            objectName: "bufferedRange"
            readonly property point range: sample.running && root.overlay.player.bufferedRange || Qt.point(0, 0)
            x: root.duration > 0 ? track.width * Math.max(0, range.x / root.duration) : 0
            width: root.duration > 0 ? Math.max(0, track.width * Math.min(1, range.y / root.duration) - x) : 0
            height: track.height
            visible: width > 0

            Rectangle {
                id: behind
                objectName: "cachedBehind"
                width: Math.max(0, Math.min(buffered.width, track.width * root.ratio - buffered.x))
                height: parent.height
                radius: track.radius
                color: Qt.tint(Theme.accent, "#BDFFFFFF")
            }

            Rectangle {
                objectName: "cachedAhead"
                x: behind.width
                width: buffered.width - x
                height: parent.height
                radius: track.radius
                color: Theme.textSecondary
                opacity: 0.62
            }
        }

        // TODO(ui): asks for the loaded range twice a second while the controls show; see whether the player can
        // announce a changed range instead, and what the polling costs on webOS.
        Timer {
            id: sample
            objectName: "bufferSample"
            running: track.visible && !root.liveMode && root.hasPlayer && root.overlay.controlsVisible
            interval: 500
            triggeredOnStart: true
            repeat: true
            onTriggered: root.overlay.player.requestBufferedRange?.()
        }

        Repeater {
            model: !root.liveMode && root.hasPlayer ? root.overlay.player.chapters : []
            delegate: Rectangle {
                required property var modelData
                readonly property double startRatio: root.hasPlayer && root.overlay.player.durationSeconds > 0 ? Math.max(
                                                                                                                     0, Math.min(
                                                                                                                         1, (modelData.start
                                                                                                                             || 0) / root.overlay.player.durationSeconds)) :
                                                                                                                 0
                x: Math.max(0, Math.min(track.width - width, track.width * startRatio - width / 2))
                anchors.verticalCenter: track.verticalCenter
                width: Math.max(1, root.dp(2))
                height: track.height
                color: Theme.textPrimary
                opacity: 0.5
                visible: startRatio > 0.002 && startRatio < 0.998
            }
        }

        Rectangle {
            readonly property double endRatio: root.hasActiveSegment ? Math.max(0, Math.min(1,
                                                                                            root.overlay.player.activeSegmentEndSeconds
                                                                                            / root.overlay.player.durationSeconds)) :
                                                                       0
            x: Math.max(0, Math.min(track.width - width, track.width * endRatio - width / 2))
            anchors.verticalCenter: track.verticalCenter
            width: Math.max(2, root.dp(3))
            height: track.height + root.dp(10)
            radius: width / 2
            color: Theme.accent
            visible: root.hasActiveSegment
        }

        Rectangle {
            visible: !root.liveMode
            x: Math.max(0, Math.min(track.width - width, track.width * root.ratio - width / 2))
            anchors.verticalCenter: track.verticalCenter
            width: root.focused || (root.overlay && root.overlay.scrubbing) ? root.dp(30) : root.dp(18)
            height: width
            radius: width / 2
            color: Theme.textPrimary
            border.width: 3
            border.color: Theme.accent
        }
    }

    MouseArea {
        id: hoverArea

        anchors.fill: parent
        enabled: root.overlay !== null && !root.liveMode
        acceptedButtons: Qt.LeftButton
        hoverEnabled: true

        function secondsForX(x) {
            return root.overlay.clampSeconds(x / Math.max(1, width) * (root.hasPlayer
                                                                       ? root.overlay.player.durationSeconds : 0))
        }

        function updateHover(x) {
            root.overlay.timelineHoverSeconds = secondsForX(x)
            root.overlay.timelineHovering = true
        }

        function updatePosition(mouse) {
            root.overlay.timelineHovering = false
            root.overlay.showControls("timeline")
            root.overlay.scrubbing = true
            root.overlay.scrubSeconds = secondsForX(mouse.x)
        }

        onEntered: updateHover(mouseX)
        onExited: if (root.overlay)
                      root.overlay.timelineHovering = false
        onPressed: mouse => updatePosition(mouse)
        onPositionChanged: mouse => {
            if (pressed)
                updatePosition(mouse)
            else
                updateHover(mouse.x)
        }
        onReleased: mouse => {
            updatePosition(mouse)
            root.overlay.commitScrub()
            if (containsMouse)
                updateHover(mouse.x)
        }
        onCanceled: {
            root.overlay.scrubbing = false
            if (containsMouse)
                updateHover(mouseX)
        }
    }
}
