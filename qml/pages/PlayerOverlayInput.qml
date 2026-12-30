import QtQuick
import Spool
import "../primitives"

Item {
    id: root
    visible: false

    required property var overlay
    property int seekKey: 0
    property var pairedKeys: ({})
    property int downRepeats: 0
    readonly property bool previewing: seekKey !== 0
    readonly property bool segmentFocused: overlay.focusZone === "skip" || overlay.focusZone === "skipDismiss"
    property alias seekHold: seekHold
    property string speedFeedback: ""

    // A tap nudges by tapSeconds. A held key picks up where the tap left off
    // and builds, over five seconds, to a rate set by the running time: about a
    // third of the file every second, so the far end is always within reach.
    readonly property real tapSeconds: 10
    readonly property real holdInitialRate: 50
    readonly property real holdMaximumRate: {
        const duration = overlay.hasPlayer ? Number(overlay.player.durationSeconds) || 0 : 0
        return Math.max(400, Math.min(3600, duration / 3))
    }

    function reset(clearSpeedFeedback = true) {
        pairedKeys = ({})
        const wasSeeking = seekKey !== 0
        seekKey = 0
        downRepeats = 0
        seekHold.stopTracking()
        if (clearSpeedFeedback) {
            speedFeedbackTimer.stop()
            speedFeedback = ""
        }
        // A scrub the pointer owns is not ours to drop.
        if (wasSeeking)
            overlay.cancelSeekPreview()
    }

    function seekDelta(action) {
        return action === Shortcuts.SeekBackward ? -1 : action === Shortcuts.SeekForward ? 1 : 0
    }

    // Every repeat moves the preview, never mpv: the seek lands once, when the
    // key comes back up.
    HoldNavigationController {
        id: seekHold

        stepDelay: 300
        initialRate: root.holdInitialRate
        maximumRate: root.holdMaximumRate
        cruiseDuration: 700
        // Five seconds from a standing start to full speed, held back early so
        // the first seconds stay steerable and the last ones cover ground.
        rampDuration: 4300
        rampShape: 2.2
        stepCallback: function (key, steps, source) {
            const seconds = source === "press" ? root.tapSeconds : steps
            root.overlay.seekPreviewBy(root.seekDelta(Shortcuts.action(Shortcuts.Playback, key)) * seconds)
        }
        onHoldReleased: root.overlay.commitSeekPreview()
    }

    Timer {
        id: speedFeedbackTimer
        interval: 1200
        onTriggered: root.speedFeedback = ""
    }

    function showSpeedFeedback(message) {
        speedFeedback = message
        speedFeedbackTimer.restart()
    }

    function pressed(key, repeat) {
        // These actions run on release, but their press belongs to Spool too.
        // Otherwise an unhandled press could also trigger the user's mpv binding.
        const action = Shortcuts.action(Shortcuts.Playback, key)
        // The desktop reports the physical press. Pair it now even though
        // the player waits for release, which can come much later.
        if (!repeat && overlay.hasPlayer && (key === Qt.Key_AudioRewind || key === Qt.Key_AudioForward || key
                                             === Qt.Key_MediaStop || action === Shortcuts.TogglePlayback || action
                                             === Shortcuts.Play || action === Shortcuts.Pause))
            pairedKeys[key] = !Shortcuts.acceptMediaKey(key)
        if (key === Qt.Key_AudioRewind || key === Qt.Key_AudioForward)
            return true
        const delta = seekDelta(action)
        if (action !== Shortcuts.NoAction && action !== Shortcuts.ShowControls && delta === 0)
            return true
        if (delta !== 0 && overlay.controlsVisible && overlay.focusZone !== "timeline")
            return true
        if (delta !== 0 && overlay.hasPlayer && overlay.canPreviewSeek()) {
            seekKey = key
            return seekHold.routeKey(key, "press", repeat)
        }
        const cycleKey = Shortcuts.action(Shortcuts.PlaybackHold, key) === Shortcuts.CycleSubtitles
        if (cycleKey && repeat && overlay.hasPlayer) {
            ++downRepeats
            if (downRepeats === 1 || downRepeats % 4 === 0) {
                overlay.player.cycleSubtitles()
                overlay.showControls("actions")
            }
            return true
        }
        if (!repeat && !cycleKey)
            downRepeats = 0
        // Controls normally appear on release. An Android TV whose quick
        // presses are paired into a hold sends no release until they stop, so
        // a repeated press has to raise them too.
        if (repeat && !overlay.controlsVisible && action === Shortcuts.ShowControls) {
            overlay.showControls(key === Qt.Key_Up && overlay.segmentPromptVisible ? "skip" : "timeline")
            return true
        }
        return false
    }

    function handleControlsKey(key) {
        const zone = overlay.focusZone
        const visibleActions = overlay.barActions !== undefined ? overlay.barActions : overlay.actions
        const timelineFocusable = overlay.canSeek
        if (key === Qt.Key_Up) {
            if (zone === "errorRetry") {
                overlay.showControls("actions")
                return true
            }
            overlay.showControls(zone === "actions" ? (timelineFocusable ? "timeline" : (overlay.segmentPromptVisible
                                                                                         ? "skip" : "back")) : zone
                                                      === "timeline" && overlay.segmentPromptVisible ? "skip" : "back")
            return true
        }
        if (key === Qt.Key_Down) {
            if (zone === "errorRetry") {
                overlay.showControls("errorRetry")
                return true
            }
            if (zone === "actions" && overlay.retryButtonVisible) {
                overlay.showControls("errorRetry")
                return true
            }
            if (zone === "actions" && visibleActions[overlay.actionIndex] === "pause") {
                overlay.openAudioSync()
                return true
            }
            if (zone === "timeline" || (!timelineFocusable && (zone === "back" || segmentFocused)))
                overlay.actionIndex = overlay.pauseActionIndex
            overlay.showControls(zone === "back" && overlay.segmentPromptVisible ? "skip" : (zone === "back"
                                                                                             || segmentFocused)
                                                                                   && timelineFocusable ? "timeline" :
                                                                                                          "actions")
            return true
        }
        if (key === Qt.Key_Left) {
            if (overlay.focusZone === "errorRetry") {
                overlay.showControls("errorRetry")
                return true
            }
            if (overlay.focusZone === "skipDismiss") {
                overlay.focusZone = "skip"
            } else if (overlay.focusZone === "timeline") {
                overlay.seekBy(-10)
            } else if (overlay.focusZone === "actions") {
                const moved = overlay.actionIndex > 0
                if (moved)
                    --overlay.actionIndex
                else
                    overlay.focusZone = "back"
            }
            overlay.showControls(overlay.focusZone)
            return true
        }
        if (key === Qt.Key_Right) {
            if (overlay.focusZone === "errorRetry") {
                overlay.showControls("errorRetry")
                return true
            }
            if (overlay.focusZone === "skip")
                overlay.focusZone = "skipDismiss"
            else if (overlay.focusZone === "timeline")
                overlay.seekBy(10)
            else if (overlay.focusZone === "actions")
                overlay.actionIndex = Math.min(visibleActions.length - 1, overlay.actionIndex + 1)
            overlay.showControls(overlay.focusZone)
            return true
        }
        return false
    }

    function activateSegment() {
        if (overlay.focusZone === "skip")
            return overlay.acceptPrompt()
        if (overlay.focusZone === "skipDismiss")
            return overlay.dismissActiveSegment()
        return false
    }

    function dispatchRemapAction(action) {
        if (!overlay.hasPlayer || !action || action === "none")
            return false
        switch (action) {
        case "togglePause":
            overlay.togglePlayback()
            overlay.showControls("actions")
            break
        case "toggleSubs":
            overlay.player.toggleSubtitles()
            break
        case "cycleSubs":
            overlay.player.cycleSubtitles()
            break
        case "cycleAudio":
            overlay.player.cycleAudio()
            break
        case "skipBack10":
            overlay.seekBy(-10)
            break
        case "skipForward10":
            overlay.seekBy(10)
            break
        case "skipBack30":
            overlay.seekBy(-30)
            break
        case "skipForward30":
            overlay.seekBy(30)
            break
        case "skipBack90":
            overlay.seekBy(-90)
            break
        case "skipForward90":
            overlay.seekBy(90)
            break
        case "skipBackAndEnableSubs":
            overlay.seekBy(-10)
            overlay.player.enableSubtitles()
            break
        case "skipSegment":
            overlay.skipActiveSegment()
            break
        case "queuePrevious":
            overlay.playPrevious()
            break
        case "queueNext":
            overlay.playNext()
            break
        case "mute":
            if (overlay.player.audioPassthroughEnabled)
                return false
            overlay.player.toggleMuted()
            break
        case "subtitleSettings":
            if (overlay.audioOnly)
                return false
            overlay.openSubtitleSettings()
            break
        case "sleep":
            if (overlay.syncPlayActive)
                return false
            overlay.openMenu("sleep")
            break
        case "guide":
            if (!overlay.guideAvailable)
                return false
            overlay.openGuide()
            break
        case "showInfo":
            overlay.toggleDebugStats()
            break
        case "stop":
            overlay.player.stopWithReason("remap-stop", true)
            break
        default:
            return false
        }
        return true
    }

    function released(key, repeat) {
        if (!repeat && pairedKeys[key]) {
            delete pairedKeys[key]
            return true
        }
        if (key === seekKey) {
            // A synthetic release from key auto-repeat is not the end of the
            // gesture; the controller tells them apart. Either way the key is
            // spoken for until it physically comes up, so a stale release
            // cannot fall through and seek a second time.
            seekHold.routeKey(key, "release", repeat)
            if (!repeat) {
                seekKey = 0
                overlay.maybeRestartAutohide()
            }
            return true
        }
        if (downRepeats > 0 && Shortcuts.action(Shortcuts.PlaybackHold, key) === Shortcuts.CycleSubtitles) {
            downRepeats = 0
            return true
        }
        if (overlay.controlsVisible && handleControlsKey(key))
            return true
        const action = Shortcuts.action(Shortcuts.Playback, key)
        if (action === Shortcuts.SkipSegment)
            return overlay.skipActiveSegment()
        if (action === Shortcuts.Fullscreen && overlay.hasPlayer) {
            overlay.toggleFullScreen()
            return true
        }
        if (!overlay.controlsVisible && action === Shortcuts.ShowControls) {
            overlay.showControls(key === Qt.Key_Up && overlay.segmentPromptVisible ? "skip" : "timeline")
            return true
        }
        if (key === Qt.Key_Meta || key === Qt.Key_Control || key === Qt.Key_Alt || key === Qt.Key_Shift)
            return false
        if (action === Shortcuts.ColorActions && dispatchRemapAction(overlay.colorAction(key)))
            return true
        if (action === Shortcuts.PlaybackStats && overlay.hasPlayer) {
            overlay.toggleDebugStats()
            return true
        }
        if (overlay.hasPlayer && (key === Qt.Key_AudioForward || key === Qt.Key_AudioRewind)) {
            if (!repeat && overlay.canSeek)
                overlay.seekRelative(seekDelta(action) * tapSeconds)
            return true
        }
        if (action === Shortcuts.Stop && overlay.hasPlayer) {
            if (!repeat)
                overlay.player.stopWithReason("player-q", true)
            return true
        }
        if (action === Shortcuts.PreviousItem) {
            overlay.playPrevious()
            return true
        }
        if (action === Shortcuts.NextItem) {
            overlay.playNext()
            return true
        }
        if (overlay.hasPlayer && (action === Shortcuts.TogglePlayback || action === Shortcuts.Play || action
                                  === Shortcuts.Pause)) {
            if (!repeat) {
                if (action === Shortcuts.TogglePlayback)
                    overlay.togglePlayback()
                else if (overlay.syncPlayActive)
                    overlay.syncPlay.requestPause(action === Shortcuts.Pause)
                else
                    overlay.player.setPaused(action === Shortcuts.Pause)
                overlay.showControls("actions")
            }
            return true
        }
        if (action === Shortcuts.SubtitleMenu) {
            overlay.openMenu("subtitles")
            return true
        }
        if (action === Shortcuts.AudioMenu) {
            overlay.openMenu("audio")
            return true
        }
        return repeat && InputKeys.isDirection(key)
    }

    // A live stream's channel keys: CH+/- (PageUp/PageDown on webOS), the
    // number keys, and Guide. They act on press, once.
    function routeLiveKey(key, phase, repeat, modifiers) {
        const step = key === Qt.Key_PageUp || key === Qt.Key_ChannelUp ? 1 : key === Qt.Key_PageDown || key
                                                                         === Qt.Key_ChannelDown ? -1 : 0
        const digit = modifiers === Qt.NoModifier && key >= Qt.Key_0 && key <= Qt.Key_9 ? key - Qt.Key_0 : -1
        const separator = modifiers === Qt.NoModifier && key === Qt.Key_Period && LiveTv.pendingNumber
        if (step === 0 && digit < 0 && !separator && key !== Qt.Key_Guide && key !== Qt.Key_LastNumberRedial)
            return false
        if (phase === "press" && !repeat) {
            if (step > 0)
                LiveTv.channelUp()
            else if (step < 0)
                LiveTv.channelDown()
            else if (separator)
                LiveTv.enterSeparator()
            else if (digit >= 0)
                LiveTv.enterDigit(digit)
            else if (key === Qt.Key_LastNumberRedial)
                LiveTv.lastChannel()
            else
                overlay.openGuide()
            overlay.showLiveBanner()
        }
        return true
    }

    function routeKey(key, phase, repeat, modifiers = Qt.NoModifier) {
        if (overlay.liveStream && routeLiveKey(key, phase, repeat, modifiers))
            return true
        // Release can arrive after a modifier is lifted. Let mpv pair it with
        // any modified press it received for the same key.
        const speedAction = Shortcuts.action(Shortcuts.PlaybackSpeed, key, modifiers)
        if (phase === "press" && speedAction !== Shortcuts.NoAction && overlay.playbackSpeedShortcutsEnabled) {
            if (!repeat) {
                if (overlay.playbackSpeedLocked) {
                    showSpeedFeedback(qsTr("Watch together controls playback speed"))
                } else {
                    const direction = speedAction === Shortcuts.DecreaseSpeed ? -1 : speedAction
                                                                                === Shortcuts.IncreaseSpeed ? 1 : 0
                    const speed = overlay.player.stepPlaybackSpeed(direction)
                    showSpeedFeedback(qsTr("Playback speed %1").arg(overlay.formatPlaybackSpeed(speed)))
                }
            }
            return true
        }
        return phase === "press" ? pressed(key, repeat) : released(key, repeat)
    }
}
