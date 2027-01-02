import QtQuick
import Spool
import "../theme"
import "../primitives"
import "SourceChoices.js" as SourceChoices

FocusScope {
    id: overlay
    focus: false

    readonly property var player: Player
    readonly property var playQueue: PlayQueue
    readonly property bool hasPlayer: player.sessionActive
    readonly property bool hasError: hasPlayer && player.errorText.length > 0
    readonly property bool retryingPlayback: Boolean(App.playbackRetrying)
    readonly property bool retryButtonVisible: hasError && !retryingPlayback && !syncPlayActive && !App.hasOneShotFiles
    readonly property bool liveStream: hasPlayer && player.live
    readonly property bool guideAvailable: liveStream && ProviderCapabilities.liveTv && LiveTv.offers(App.playingItemId)
    readonly property bool canSeek: !liveStream || player.seekable
    readonly property bool chaptersAvailable: hasPlayer && canSeek && player.hasChapters
    readonly property string defaultZone: canSeek ? "timeline" : "actions"
    onLiveStreamChanged: if (liveStream && menuKind === "goTo")
                             closeMenu()
    onCanSeekChanged: {
        if (!canSeek && focusZone === "timeline") {
            input.reset()
            remoteScrubbing = false
            focusZone = "actions"
            actionIndex = pauseActionIndex
        }
    }
    signal guideRequested
    // Something of the shell's lies over the player.
    property bool dialogOpen: false
    readonly property bool smartTvPlatform: Platform.isTV
    readonly property bool touchscreenControls: Boolean(Platform.touchscreen)
    readonly property bool fullscreenAvailable: !smartTvPlatform && Platform.hasDesktopPointer
    readonly property bool desktopControlsAvailable: !smartTvPlatform && !touchscreenControls
    // mpv's software volume/mute scales PCM buffers on webOS (Starfish/Pulse/ALSA),
    // iOS/tvOS (AudioUnit) and Android (AudioTrack/OpenSL ES), except when SPDIF
    // passthrough sends undecoded bitstreams straight to the receiver.
    readonly property bool appVolumeAvailable: (!desktopControlsAvailable || overflowUtilityActions.indexOf("volume")
                                                >= 0) && hasPlayer && !player.audioPassthroughEnabled
    readonly property int currentSyncDelayMs: syncTarget === "audioOutput" ? Settings.audioDelayMs : syncTarget
                                                                             === "subtitle" ? player.subtitleDelayMs :
                                                                                              player.fileAudioDelayMs
    readonly property bool nightModeEnabled: Settings.nightModeEnabled
    readonly property bool nightModeAvailable: hasPlayer && Settings.nightModeAvailable &&
                                               !player.audioPassthroughEnabled
    readonly property bool playbackSpeedShortcutsEnabled: hasPlayer && !liveStream && !isMenuOpen() && !audioSyncVisible
                                                          && !subtitleSettingsVisible && !browsePanelVisible &&
                                                          !queuePanelVisible && !chaptersPanelVisible
    readonly property bool playbackSpeedLocked: syncPlayActive
    // A group plays at normal speed. What it does to catch up nobody chose.
    readonly property real chosenSpeed: hasPlayer && !syncPlayActive ? Number(player.effectivePlaybackSpeed || 1) : 1
    readonly property int controlAutohideMs: Number(Settings.values["playback/controlFadeDelaySeconds"] || 4) * 1000
    signal playbackBackRequested(var item)
    signal minimizeRequested
    property bool canMinimize: false
    readonly property real pullOffset: chrome.pullOffset

    property bool tooltipSessionHadFile: false
    property real lastObservedSpeed: 1
    property bool controlsVisible: false
    property double timelineSeconds: 0
    property string focusZone: "timeline"
    property int actionIndex: 1
    property string menuKind: ""
    onMenuKindChanged: if (menuKind.length === 0)
                           menuOrigin = noMenuOrigin
    property var jumpTime: [0, 0, 0]
    property int firstDigit: -1
    readonly property int timeRows: jumpTime.length
    readonly property var timeAction: ({
                                           action: "seekTime"
                                       })
    readonly property string jumpLabel: qsTr("Go to %1").arg(formatClock(clampSeconds(jumpSeconds)))
    readonly property int jumpSeconds: jumpTime.reduce((sum, part) => 60 * sum + part, 0)

    function editTime(index, value, digit = -1) {
        const next = jumpTime.slice()
        const limit = index === 0 && timeRows === 3 ? 99 : 59
        if (digit >= 0)
            value = Math.max(0, firstDigit) * 10 + digit
        next[index] = Math.max(0, Math.min(limit, value))
        jumpTime = next
        const advance = digit >= 0 && (firstDigit >= 0 || digit * 10 > limit)
        firstDigit = advance ? -1 : digit
        if (advance)
            chrome.selectTimeRow(index + 1)
    }

    property bool audioSyncVisible: false
    property bool subtitleSettingsVisible: false
    property bool subtitleSettingsLoaded: false
    readonly property var subtitleSettings: subtitleSettingsLoader.item
    property bool queuePanelVisible: false
    property bool chaptersPanelVisible: false
    // What Back returns to from the open menu: the settings row it came from,
    // by its action, and the chapter chosen in the list the settings covered.
    // It ends with the menu.
    readonly property var noMenuOrigin: ({
                                             "action": "",
                                             "chapter": -1
                                         })
    property var menuOrigin: noMenuOrigin
    // Reconnecting can end the session before the replacement stream starts.
    // Only restore focus for that item, never for the next queue entry.
    property string retryChapterItem: ""
    property int retryChapterRow: -1
    onChaptersAvailableChanged: {
        if (!chaptersAvailable) {
            if (!player.sessionActive && (chaptersPanelVisible || (focusZone === "actions" && focusedAction
                                                                   === "chapters"))) {
                retryChapterItem = App.playingItemId
                retryChapterRow = chaptersPanelVisible ? chaptersPanel.currentRow : -1
                Qt.callLater(function () {
                    if (!player.sessionActive && !App.busy && !App.playbackTransition)
                        retryChapterItem = ""
                })
            }
            closeChaptersPanel()
        } else if (retryChapterItem) {
            Qt.callLater(restoreChapterFocus)
        }
    }
    function restoreChapterFocus() {
        const row = barActions.indexOf("chapters")
        const sameItem = retryChapterItem.length > 0 && retryChapterItem === App.playingItemId
        retryChapterItem = ""
        if (!sameItem || !visible || !chaptersAvailable || modalOpen)
            return
        if (row >= 0) {
            actionIndex = row
            showControls("actions")
        }
        if (retryChapterRow >= 0)
            openChaptersPanel(retryChapterRow)
    }
    readonly property real chaptersPanelWidth: chaptersPanel.panelWidth
    readonly property real queuePanelWidth: browsePanelVisible && browsePanel ? browsePanel.panelWidth :
                                                                                queuePanel.panelWidth
    property bool browsePanelVisible: false
    property bool browsePanelLoaded: false
    readonly property var browsePanel: browsePanelLoader.item
    readonly property bool sidePanelVisible: browsePanelVisible || queuePanelVisible || chaptersPanelVisible
    readonly property real sidePanelOccupiedWidth: browsePanelVisible ? (browsePanel ? browsePanel.occupiedWidth : 0) :
                                                                        queuePanelVisible ? queuePanel.occupiedWidth :
                                                                                            chaptersPanelVisible
                                                                                            ? chaptersPanel.occupiedWidth :
                                                                                              0
    // Whether the picture makes room for a panel, rather than lying under it.
    readonly property bool fitsVideo: !smartTvPlatform && !audioOnly && hasPlayer && player.embeddedVideoOutput
    readonly property rect panelRoom: browsePanelVisible && browsePanel ? browsePanel.room : queuePanelVisible
                                                                          ? queuePanel.room : chaptersPanelVisible
                                                                            ? chaptersPanel.room : chrome.menuRoom
    readonly property bool queueSheetVisible: queuePanel.visible && queuePanel.sheet
    readonly property bool queueCoversControls: queueSheetVisible && queuePanel.coversControls
    readonly property real queueSheetTop: queuePanel.sheetTop
    // Where the picture stays under a panel, its text alone moves clear.
    readonly property bool fitsText: !fitsVideo && panelRoom.width > 0
    // Where the picture belongs, in shares of this page, and whether nothing of
    // the controls lies on it there.
    readonly property var videoPlace: {
        const room = panelRoom
        // A panel as wide as the window leaves nothing worth moving to. Judged
        // with the gutters, or one of two like panels would lose the picture.
        if (!fitsVideo || room.width + 2 * room.x < width * 0.4)
            return {
                area: Qt.rect(0, 0, 1, 1),
                clear: false
            }
        const aspect = player.videoAspect
        const shown = place => aspect > 0 ? Math.min(place.height, place.width / aspect) : place.height
        const sheet = room.width === width
        const under = chrome.y + chrome.backButtonBottom + dp(8)
        const left = (room.width - shown(room) * aspect) / 2
        const meetsButton = room.y + (room.height - shown(room)) / 2 < under && (aspect <= 0 || left < chrome.x
                                                                                 + chrome.backButtonRight)
        const top = sheet && meetsButton ? under : room.y
        const bottom = sheet ? room.y + room.height : Math.min(room.y + room.height, height - subtitleBottomClearance)
        // Clear of the controls, unless that would make it much smaller.
        const inner = Qt.rect(room.x, top, room.width, bottom - top)
        const clear = shown(inner) >= shown(room) * 2 / 3
        const area = clear ? inner : room
        return {
            area: Qt.rect(area.x / width, area.y / height, area.width / width, area.height / height),
            clear: clear || sheet
        }
    }
    readonly property bool modalOpen: isMenuOpen() || audioSyncVisible || subtitleSettingsVisible || queuePanelVisible
                                      || browsePanelVisible || chaptersPanelVisible
    // Player notices share the top edge with Back, the live banner and speed feedback.
    property rect notice
    readonly property real noticeLeft: chrome.x + (controlsVisible ? chrome.backButtonRight : 0)
    readonly property real noticeRight: overlay.width - chrome.x - chrome.width
    readonly property real noticeTop: Math.max(chrome.y, liveBanner.visible ? liveBanner.y + liveBanner.height : 0, speedFeedback.visible
                                               ? speedFeedback.y + speedFeedback.height : 0)
    readonly property string liveProgrammeTitle: liveBanner.programmeTitle
    readonly property string liveProgrammeStart: liveBanner.hasProgramme ? liveBanner.clockTime(liveBanner.startMs) : ""
    readonly property string liveUntil: liveBanner.untilText
    readonly property real programmeProgress: liveBanner.airingProgress
    property string audioSyncRow: "delay"
    property int audioSyncStepIndex: 2
    property string syncTarget: "audioFile"
    property bool scrubbing: false
    property double scrubSeconds: 0
    property bool timelineHovering: false
    property double timelineHoverSeconds: 0
    property bool remoteScrubbing: false
    // Why the controls are currently on screen: "local" if somebody at this
    // screen asked for them, "remote" if another device's scrubbing raised
    // them, empty when they are down. A remote-raised overlay belongs to a
    // person who is not looking at this pointer, so hovering must not keep it
    // alive; only real use here promotes it to "local".
    property string controlsReason: ""

    readonly property bool previewing: input.previewing
    readonly property bool upNextScrubbing: visible && (scrubbing || previewing || remoteScrubbing)
    readonly property bool upNextVisible: hasPlayer && App.upNextRemainingSeconds > 0 && !upNextScrubbing &&
                                          !player.paused && !player.seeking && !syncPlayActive && !isMenuOpen() &&
                                          !audioSyncVisible && !subtitleSettingsVisible && !queuePanelVisible &&
                                          !browsePanelVisible && !chaptersPanelVisible
    // The same yardstick the pages behind size their cards with, so controls
    // stay in proportion to them however the window is shaped.
    // TODO(ui): the player keeps its own scale and dp() beside Metrics.scaled(), capped at 125 %, so it does not grow
    // with the rest above that; decide whether one yardstick serves and drop the other.
    // A picture 400 units high holds the controls and a line above them, so the
    // controls stop growing there: a phone on its side at a large zoom.
    readonly property real uiScale: Math.max(0.65, Math.min(1.25, Metrics.chromeScale * Metrics.uiScale, height / 400))
    // Floored to a fingertip: the overlay's own scale follows the user's zoom,
    // which says nothing about how big these end up on a dense panel.
    readonly property int actionTargetSize: Math.max(Metrics.touchTargetPx, dp(audioOnly ? 54 : 68))
    readonly property var audioSyncSteps: [1, 5, 10, 100]
    readonly property bool audioSelectable: hasPlayer && player.audioTracks.length > 1
    readonly property bool hasActiveSegment: ProviderCapabilities.segments && hasPlayer
                                             && player.activeSegmentEndSeconds > 0
    readonly property bool promptAllowed: !scrubbing && !remoteScrubbing && !subtitleSettingsVisible &&
                                          !audioSyncVisible && !queuePanelVisible && !browsePanelVisible &&
                                          !chaptersPanelVisible && !isMenuOpen() && !syncPlayWaiting
    readonly property bool skipPromptVisible: hasActiveSegment && (!upNextVisible || player.activeSegmentType
                                                                   !== "Outro") && promptAllowed
    // After heavy buffering, the offer of a better copy shares the skip card,
    // its place and its remote focus, and gives way to a skip prompt.
    readonly property bool sourcePromptVisible: hasPlayer && String(App.bufferingPrompt.itemId || "").length > 0 && !skipPromptVisible
                                                && !upNextVisible && promptAllowed
    readonly property bool segmentPromptVisible: skipPromptVisible || sourcePromptVisible
    readonly property string sourcePromptMessage: String(App.bufferingPrompt.message || "")
    // Nothing hides over a now playing stage, and the controls that only make
    // sense against a picture are left out of it.
    readonly property bool audioOnly: hasPlayer && player.mediaKind === "audio"
    // Asked of the queue rather than indexed out of it: swapping one item for
    // another at the same position never moves currentIndex, and a binding on
    // get(currentIndex) went on titling the overlay with what had been playing
    // before -- which is how an episode lost the series line above it.
    readonly property var currentQueueItem: playQueue ? playQueue.currentEntry : ({})
    // SyncPlay is only read behind its capability, so a source without group
    // watch never has the singleton evaluated; the chrome and the transport
    // bar take it from here rather than reaching for it themselves.
    readonly property var syncPlay: ProviderCapabilities.groupPlayback ? Group : null
    readonly property bool syncPlayActive: syncPlay ? syncPlay.enabled : false
    // A seek passes briefly through Waiting and Paused. Give it time to finish
    // before showing a sign or replacing the play button with a clock.
    readonly property bool followsGroup: syncPlayActive && syncPlay.followsGroup && hasPlayer
    readonly property bool groupWaiting: followsGroup && syncPlay.groupState === "Waiting"
    readonly property bool groupStalled: groupWaiting && (player.buffering || player.seeking)
    readonly property bool groupPaused: followsGroup && player.paused && (syncPlay.groupState === "Paused" || (
                                                                              groupWaiting && syncPlay.groupStateReason
                                                                              === "Pause"))
    readonly property bool waitingForPeers: followsGroup && !groupPaused && (syncPlay.waitingForPlayback || (
                                                                                 groupWaiting && player.paused
                                                                                 && syncPlay.groupStateReason
                                                                                 === "Seek"))
    readonly property bool syncPlayWaiting: waitingForPeers && !groupStalled && !signDelay.running
    readonly property bool showGroupStall: groupStalled && !signDelay.running
    readonly property bool showGroupPause: groupPaused && !signDelay.running && (pauseStart.running || (controlsVisible &&
                                                                                                        !audioOnly))
    readonly property bool groupSign: groupWaiting || groupPaused || waitingForPeers
    // A seek while paused keeps groupSign true in both directions.
    onGroupPausedChanged: if (groupSign)
                              signDelay.restart()
    Timer {
        id: signDelay
        interval: 500
        running: overlay.groupSign
    }
    Timer {
        id: pauseStart
        interval: 4000
        running: overlay.groupPaused
    }
    // In a group, repeat is the group's policy.
    readonly property string repeatMode: syncPlayActive ? syncPlay.repeatMode : playQueue.repeatMode
    readonly property bool shuffleAvailable: Boolean(playQueue && playQueue.count > 1 && !syncPlayActive && !liveStream
                                                     && !player.localPlaylist)
    readonly property bool syncPlayMenuOpen: chrome.syncPlayMenuOpen
    readonly property string episodeContextText: {
        if (!episodeQueue)
            return ""
        const showName = String(currentQueueItem.seriesName || "").trim()
        const code = String(currentQueueItem.episodeCode || "").trim()
        if (showName.length > 0 && code.length > 0)
            return showName + " · " + code
        return showName.length > 0 ? showName : code
    }
    readonly property string overlayMetadataText: {
        if (episodeQueue)
            return episodeContextText
        if (String(currentQueueItem.itemType || "") !== "Movie")
            return ""
        const parts = []
        const year = Number(currentQueueItem.year || 0)
        if (year > 0)
            parts.push(String(year))
        const director = String(currentQueueItem.director || "").trim()
        if (director.length > 0)
            parts.push(qsTr("Directed by %1").arg(director))
        return parts.join(" · ")
    }
    readonly property bool showEpisodeTitle: episodeQueue && !Boolean(currentQueueItem.genericEpisodeTitle) && String(
                                                 currentQueueItem.title || "").trim().length > 0
    readonly property string overlayTitle: liveStream ? liveProgrammeTitle : episodeQueue ? String(
                                                                                                currentQueueItem.title
                                                                                                || "") : hasPlayer
                                                                                            ? player.title : ""
    readonly property bool playlistQueue: playQueue ? playQueue.hasPlaylistItems : false
    readonly property bool episodeQueue: String(currentQueueItem.itemType || "") === "Episode"
    readonly property bool episodeContextMissing: episodeQueue && playQueue.count <= 1 && String(
                                                      currentQueueItem.seriesId || "").length > 0
    readonly property bool queueNavigationAvailable: {
        if (!playQueue || playQueue.count <= 1)
            return false
        return playlistQueue || episodeQueue
    }
    readonly property var transportActions: {
        if (audioOnly)
            return ["prevQueue", "pause", "nextQueue"]
        const values = []
        const previousEpisode = (queueNavigationAvailable && playQueue.canGoPrevious) || episodeContextMissing
        const nextEpisode = (queueNavigationAvailable && playQueue.canGoNext) || episodeContextMissing
        if (previousEpisode)
            values.push("prevQueue")
        if (chaptersAvailable)
            values.push("prevChapter")
        // A channel reports whether it can seek only once it has loaded. Keep
        // the row still until then, so changing channels does not move it.
        if (canSeek || !player.fileLoaded)
            values.push("back", "pause", "forward")
        else
            values.push("pause")
        if (chaptersAvailable)
            values.push("nextChapter")
        if (nextEpisode)
            values.push("nextQueue")
        return values
    }
    readonly property var overflowUtilityActions: chrome ? chrome.overflowUtilityActions : []
    readonly property real hudReservedHeight: chrome ? chrome.hudReservedHeight : 0
    readonly property int subtitleBottomClearance: {
        if (!visible || subtitleSettingsVisible || audioOnly)
            return 0
        const margin = touchscreenControls ? SafeArea.margins.bottom : 0
        const controls = controlsVisible && (!smartTvPlatform || fitsText) ? hudReservedHeight + margin : 0
        const panel = fitsText ? height - panelRoom.y - panelRoom.height : 0
        return Math.ceil(Math.max(controls, panel))
    }
    readonly property rect subtitleMenu: {
        if (!visible || subtitleSettingsVisible || audioOnly)
            return Qt.rect(0, 0, 0, 0)
        if (fitsText && panelRoom.width === width) {
            const top = panelRoom.y + panelRoom.height
            return Qt.rect(0, top, width, height - top)
        }
        return chrome.subtitleMenu
    }
    // The TV hands us a cropped subtitle image. A pair of languages shares
    // one image with a gap between them, so let mpv place those separately.
    readonly property bool placeSubtitleImage: smartTvPlatform && (Platform.isWebOS || Platform.isAndroid) && !player.embeddedVideoOutput
                                               && !player.secondarySubtitleIndex
    readonly property rect mpvMenu: placeSubtitleImage ? Qt.rect(0, 0, 0, 0) : subtitleMenu
    onSubtitleBottomClearanceChanged: player.setSubtitleBottomClearance(subtitleBottomClearance, mpvMenu)
    onMpvMenuChanged: player.setSubtitleBottomClearance(subtitleBottomClearance, mpvMenu)
    // The panel's width, and how far the Back button reaches from its corner.
    readonly property rect subtitleSideClearance: {
        const panel = visible && !audioOnly && fitsText ? width - panelRoom.x - panelRoom.width : 0
        if (!visible || audioOnly || !controlsVisible)
            return Qt.rect(panel, 0, 0, 0)
        return Qt.rect(panel, 0, chrome.x + chrome.backButtonRight + dp(8), chrome.y + chrome.backButtonBottom)
    }
    onSubtitleSideClearanceChanged: player.setSubtitleSideClearance(subtitleSideClearance.x, Qt.size(
                                                                        subtitleSideClearance.width,
                                                                        subtitleSideClearance.height))
    readonly property var barUtilityActions: utilityActions.filter(action => overflowUtilityActions.indexOf(action) < 0)
    readonly property var overflowTransportActions: chrome ? chrome.overflowTransportActions : []
    readonly property var barTransportActions: transportActions.filter(action => overflowTransportActions.indexOf(
                                                                                     action) < 0)
    // Keep the audio buttons in place, but skip disabled ones on the remote.
    readonly property var barActions: barTransportActions.filter(action => {
        if (!audioOnly || syncPlayActive)
            return true
        if (action === "prevQueue")
            return playQueue?.canGoPrevious
        if (action === "nextQueue")
            return playQueue?.canGoNext
        return true
    }).concat(barUtilityActions)
    readonly property int pauseActionIndex: Math.max(0, barActions.indexOf("pause"))
    readonly property var utilityActions: {
        const values = []
        if (guideAvailable)
            values.push("guide")
        // A finger has the arrow and the pull.
        if (canMinimize && !audioOnly && !touchscreenControls)
            values.push("browse")
        if (!audioOnly)
            values.push("subtitles")
        if (audioSelectable)
            values.push("audio")
        if (playQueue && playQueue.count > 0)
            values.push("queue")
        if (chaptersAvailable)
            values.push("chapters")
        if (syncPlay)
            values.push("syncplay")
        if (fullscreenAvailable && !audioOnly)
            values.push("fullscreen")
        values.push("debug")
        return values
    }
    readonly property var actions: transportActions.concat(utilityActions)
    // The bar folds and grows with the window, so focus follows the action, not
    // its position. A folded action hands focus to the button that still leads there.
    property string focusedAction: "pause"
    onActionIndexChanged: focusedAction = barActions[actionIndex] || focusedAction
    onBarActionsChanged: {
        const fallback = transportActions.indexOf(focusedAction) >= 0 ? "pause" : "debug"
        const kept = barActions.indexOf(focusedAction)
        actionIndex = Math.max(0, kept >= 0 ? kept : barActions.indexOf(fallback))
        focusedAction = barActions[actionIndex] || focusedAction
    }
    // Each row carries what it does, so inserting one cannot silently rewire
    // the others the way a list of bare labels dispatched by position did.
    readonly property var pictureOptions: [
        {
            "mode": "fit",
            "label": qsTr("Fit")
        },
        {
            "mode": "fill",
            "label": qsTr("Fill (crop)")
        },
        {
            "mode": "stretch",
            "label": qsTr("Stretch")
        },
        {
            "mode": "4:3",
            "label": "4:3"
        },
        {
            "mode": "16:9",
            "label": "16:9"
        },
        {
            "mode": "2.35:1",
            "label": "2.35:1"
        }
    ]
    readonly property var debugOptions: {
        const values = []
        if (liveStream && LiveTv.hasPrevious)
            values.push({
                            action: "lastChannel",
                            label: qsTr("Previous channel")
                        })
        if (overflowUtilityActions.indexOf("queue") >= 0 && playQueue && playQueue.count > 0)
            values.push({
                            "action": "queue",
                            "label": qsTr("Play queue")
                        })
        if (overflowUtilityActions.indexOf("chapters") >= 0 && chaptersAvailable)
            values.push({
                            "action": "chapters",
                            "label": qsTr("Chapters")
                        })
        if (overflowUtilityActions.indexOf("syncplay") >= 0 && syncPlay)
            values.push({
                            "action": "syncplay",
                            "label": qsTr("Watch together")
                        })
        if (!liveStream)
            values.push({
                            "action": "speed",
                            "label": qsTr("Playback speed")
                        })
        if (canSeek && !liveStream)
            values.push({
                            "action": "goTo",
                            "label": qsTr("Go to…")
                        }, {
                            "action": "beginning",
                            "label": qsTr("Play from the beginning")
                        })
        if (appVolumeAvailable) {
            values.push({
                            "action": "volume",
                            "label": qsTr("Volume")
                        }, {
                            "action": "mute",
                            "label": qsTr("Mute")
                        })
        }
        if (ProviderCapabilities.streamQuality)
            values.push({
                            "action": "quality",
                            "label": qsTr("Quality")
                        })
        if (typeof App.versionRows === "function" && App.versionRows(App.playingItemId, true).length > 0)
            values.push({
                            "action": "version",
                            "label": qsTr("Version")
                        })
        if (App.playbackAlternates.length > 1)
            values.push({
                            "action": "source",
                            "label": qsTr("Account")
                        })
        // mpv owns both the order and the next entry of a loose playlist.
        if (!player.localPlaylist && !liveStream)
            values.push({
                            "action": "repeat",
                            "label": qsTr("Repeat")
                        })
        if (shuffleAvailable) {
            values.push({
                            "action": "shuffle",
                            "label": qsTr("Shuffle")
                        })
        }
        values.push({
                        "action": "sleep",
                        "label": qsTr("Sleep timer"),
                        "enabled": !syncPlayActive
                    })
        if (!audioOnly && hasPlayer && player.pictureModeAvailable)
            values.push({
                            "action": "picture",
                            "label": qsTr("Picture size")
                        })
        if (!audioOnly && hasPlayer && player.selectedSubtitleIndex > 0 && secondSubtitleChoices.length > 1)
            values.push({
                            "action": "secondary",
                            "label": qsTr("Second subtitle")
                        })
        if (!audioOnly)
            values.push({
                            "action": "subtitleSettings",
                            "label": qsTr("Subtitle settings")
                        }, {
                            "action": "subtitleSync",
                            "label": qsTr("Subtitle sync")
                        })
        values.push({
                        "action": "audioSync",
                        "label": qsTr("Audio sync")
                    })
        if (!audioOnly && Settings.nightModeAvailable)
            values.push({
                            "action": "nightMode",
                            "label": nightModeEnabled ? qsTr("Disable night mode") : qsTr("Enable night mode")
                        })
        values.push({
                        "action": "stats",
                        "label": hasPlayer && player.debugOsdVisible ? qsTr("Hide performance stats") : qsTr(
                                                                           "Show performance stats")
                    })
        return values
    }
    readonly property var secondSubtitleChoices: {
        const choices = []
        const tracks = hasPlayer ? player.subtitleTracks : []
        for (let track = 0; track < tracks.length; ++track) {
            if (track !== player.selectedSubtitleIndex && player.canBeSecondSubtitle(track))
                choices.push({
                                 "label": tracks[track],
                                 "track": track
                             })
        }
        return choices
    }
    property var qualityOptions: []
    property var sourceOptions: []

    function sourceOptionIndex(itemId) {
        return sourceOptions.findIndex(function (option) {
            return option.itemId === itemId
        })
    }
    property int sourceOptionsRequest: 0
    readonly property var menuOptions: {
        if (menuKind === "goTo")
            return [qsTr("Hours"), qsTr("Minutes"), qsTr("Seconds"), timeAction].slice(3 - timeRows)
        if (menuKind === "picture")
            return pictureOptions
        if (menuKind === "secondary")
            return secondSubtitleChoices
        if (menuKind === "subtitles")
            return hasPlayer ? player.subtitleTracks : []
        if (menuKind === "audio")
            return hasPlayer ? player.audioTracks : []
        if (menuKind === "quality")
            return qualityOptions
        if (menuKind === "source" || menuKind === "version")
            return sourceOptions
        if (menuKind === "debug")
            return debugOptions
        if (menuKind === "repeat")
            return [
                        {
                            "label": qsTr("Off"),
                            "mode": "RepeatNone"
                        },
                        {
                            "label": qsTr("Repeat queue"),
                            "mode": "RepeatAll"
                        },
                        {
                            "label": qsTr("Repeat current item"),
                            "mode": "RepeatOne"
                        }
                    ]
        if (menuKind === "sleep") {
            if (App.sleepTimerMode !== "off") {
                const actions = []
                if (App.sleepTimerMode === "timed")
                    actions.push({
                                     "label": qsTr("Add 15 minutes"),
                                     "extend": true
                                 })
                actions.push({
                                 "label": qsTr("Turn off"),
                                 "minutes": 0
                             })
                return actions
            }
            const choices = [15, 30, 45, 60, 90, 120, 180, 240].map(minutes => ({
                "label": minutes < 120 ? qsTr("%1 minutes").arg(minutes) : qsTr("%1 hours").arg(minutes / 60),
                "minutes": minutes
            }))
            choices.unshift({
                                "label": qsTr("End of this item"),
                                "minutes": -1
                            })
            return choices
        }
        return []
    }

    function dp(value) {
        return Math.round(value * uiScale)
    }

    function formatClock(seconds) {
        const total = Math.max(0, Math.floor(seconds || 0))
        const hours = Math.floor(total / 3600)
        const minutes = Math.floor((total % 3600) / 60)
        const remainder = total % 60
        const clock = String(minutes).padStart(hours > 0 ? 2 : 1, "0") + ":" + String(remainder).padStart(2, "0")
        return hours > 0 ? hours + ":" + clock : clock
    }

    function actionIcon(action) {
        if (action === "back")
            return "replay_10"
        if (action === "pause" && syncPlayWaiting)
            return "schedule"
        if (action === "pause")
            return hasPlayer && player.paused ? "play_arrow" : "pause"
        if (action === "forward")
            return "forward_10"
        if (action === "prevQueue" || action === "prevChapter")
            return "skip_previous"
        if (action === "nextQueue" || action === "nextChapter")
            return "skip_next"
        if (action === "guide")
            return "live_tv"
        if (action === "browse")
            return "picture_in_picture_alt"
        if (action === "subtitles")
            return "closed_caption"
        if (action === "audio")
            return "audiotrack"
        if (action === "queue")
            return "playlist_play"
        if (action === "chapters")
            return "list"
        if (action === "syncplay")
            return "groups"
        if (action === "fullscreen")
            return NativeWindow.fullScreen ? "fullscreen_exit" : "fullscreen"
        return "settings"
    }

    function actionTooltip(action) {
        if (action === "prevQueue")
            return audioOnly ? qsTr("Previous track") : playlistQueue ? qsTr("Play previous item") : qsTr(
                                                                            "Play previous episode")
        if (action === "nextQueue")
            return audioOnly ? qsTr("Next track") : playlistQueue ? qsTr("Play next item") : qsTr("Play next episode")
        if (action === "back")
            return qsTr("Back 10 seconds")
        if (action === "forward")
            return qsTr("Forward 10 seconds")
        if (action === "pause" && syncPlayWaiting)
            return qsTr("Waiting for the group")
        if (action === "pause")
            return hasPlayer && player.paused ? qsTr("Resume") : qsTr("Pause")
        if (action === "prevChapter")
            return qsTr("Previous chapter")
        if (action === "nextChapter")
            return qsTr("Next chapter")
        if (action === "guide")
            return qsTr("Guide")
        if (action === "browse")
            return qsTr("Browse")
        if (action === "subtitles")
            return qsTr("Subtitles")
        if (action === "audio")
            return qsTr("Audio track")
        if (action === "queue")
            return qsTr("Play queue")
        if (action === "chapters")
            return qsTr("Chapters")
        if (action === "syncplay")
            return qsTr("Watch together")
        if (action === "fullscreen")
            return NativeWindow.fullScreen ? qsTr("Exit fullscreen") : qsTr("Fullscreen")
        return qsTr("Playback settings")
    }

    function clampSeconds(seconds) {
        const value = Math.max(0, seconds || 0)
        const duration = hasPlayer ? player.durationSeconds || 0 : 0
        return duration > 0 ? Math.min(duration, value) : value
    }

    function positionSeconds() {
        return scrubbing || remoteScrubbing ? scrubSeconds : hasPlayer ? timelineSeconds : 0
    }

    function isMenuOpen() {
        return menuKind.length > 0 || syncPlayMenuOpen
    }

    function raiseControls(reason, preferredZone) {
        if (preferredZone)
            focusZone = preferredZone === "timeline" ? defaultZone : preferredZone
        controlsReason = reason
        if (reason === "local")
            remoteScrubbing = false
        controlsVisible = true
        if (isPinned())
            autohide.stop()
        else
            restartAutohide()
    }

    function isPinned() {
        return audioOnly || scrubbing || hasError || isMenuOpen() || audioSyncVisible || queuePanelVisible
                || browsePanelVisible || chaptersPanelVisible || (upNextVisible && focusZone === "upNext")
    }

    function retryPlayback() {
        if (!retryButtonVisible)
            return
        App.retryPlayback()
    }

    function isControlsActive() {
        return controlsVisible && !isMenuOpen()
    }

    function restartAutohide() {
        autohide.interval = controlAutohideMs
        autohide.restart()
    }

    function openGuide() {
        guideRequested()
    }

    function showLiveBanner() {
        liveBanner.show()
    }

    function showControls(preferredZone) {
        raiseControls("local", preferredZone)
    }

    // Called only for real pointer movement, never for mere presence. A
    // stationary pointer sitting over the seek bar used to renew the timer
    // forever, so an overlay raised by someone scrubbing from another device
    // never went away on its own.
    function showControlsFromPointer() {
        if (!controlsVisible) {
            raiseControls("local", upNextVisible ? focusZone : defaultZone)
            return
        }
        showControls(focusZone)
    }

    function maybeRestartAutohide() {
        if (controlsVisible && !isPinned())
            restartAutohide()
    }

    function hideControls() {
        if (isPinned())
            return false
        input.reset(false)
        autohide.stop()
        remoteScrubbing = false
        timelineHovering = false
        controlsVisible = false
        controlsReason = ""
        focusZone = defaultZone
        actionIndex = pauseActionIndex
        return true
    }

    function seekBy(delta) {
        if (!canSeek)
            return
        showControls("timeline")
        scrubbing = false
        if (hasPlayer)
            player.previewSeekBy(delta)
    }

    // A double tap on the picture. The picture is what is being watched, so
    // the controls stay as they are; the tap shows its own feedback. A group
    // moves only once its server has answered, so there a run of taps counts
    // from where the first one found the film.
    property real touchSkipAnchor: 0
    // Returns how far the run has really moved.
    function touchSkip(delta, total) {
        if (!canSeek || !hasPlayer)
            return 0
        scrubbing = false
        if (total === delta)
            touchSkipAnchor = player.seekAnchorSeconds()
        const target = clampSeconds(touchSkipAnchor + total)
        if (syncPlayActive)
            seekTo(target)
        else
            player.previewSeekBy(delta)
        maybeRestartAutohide()
        return Math.round(Math.abs(target - touchSkipAnchor))
    }

    function setPictureFilled(fill) {
        if (audioOnly || !hasPlayer || !player.pictureModeAvailable)
            return false
        player.setPictureMode(fill ? "fill" : "fit")
        return true
    }

    function canPreviewSeek() {
        return canSeek && (!controlsVisible || focusZone === "timeline")
    }

    // Held seeking moves a preview along the timeline rather than asking mpv
    // for a new position on every repeat: one seek lands at the end of the
    // gesture, so the picture never thrashes and the seek bar stays smooth.
    function seekPreviewBy(delta) {
        if (!hasPlayer || !canSeek || delta === 0)
            return
        showControls("timeline")
        if (!scrubbing) {
            // Start from where the last gesture asked to land when its seek is
            // still on the way, so quick taps in a row add up.
            scrubSeconds = clampSeconds(player.seekAnchorSeconds())
            scrubbing = true
        }
        scrubSeconds = clampSeconds(scrubSeconds + delta)
    }

    // A finger scrubbing across the picture says how far it is from where it
    // went down, not how far it has just moved: a drag stopped by either end
    // of the film still comes back to where it began.
    property real dragSeekAnchor: 0
    function dragSeekTo(offset) {
        if (!hasPlayer || !canSeek)
            return
        showControls("timeline")
        if (!scrubbing) {
            dragSeekAnchor = player.seekAnchorSeconds()
            scrubbing = true
        }
        scrubSeconds = clampSeconds(dragSeekAnchor + offset)
    }

    function showRemoteSeekPreview(seconds, active) {
        if (!active) {
            if (!remoteScrubbing)
                return
            remoteScrubbing = false
            // Only the remote preview ends here; a local drag owns its own pin.
            maybeRestartAutohide()
            return
        }
        if (!hasPlayer || !canSeek || isPinned())
            return
        // Remote previews lease the existing inactivity deadline rather than
        // becoming local scrubs. If the sender disappears before teardown,
        // the last sample still expires without a second timer or polling.
        raiseControls("remote", "timeline")
        remoteScrubbing = true
        timelineHovering = false
        scrubSeconds = clampSeconds(seconds)
    }

    function commitSeekPreview() {
        commitScrub()
    }

    function cancelSeekPreview() {
        scrubbing = false
    }

    function commitScrub() {
        if (!scrubbing)
            return false
        if (hasPlayer)
            seekTo(scrubSeconds)
        scrubbing = false
        maybeRestartAutohide()
        return true
    }

    function menuTitle() {
        if (menuKind === "goTo")
            return qsTr("Go to…")
        if (menuKind === "picture")
            return qsTr("Picture size")
        if (menuKind === "secondary")
            return qsTr("Second subtitle")
        if (menuKind === "subtitles")
            return qsTr("Subtitles")
        if (menuKind === "audio")
            return qsTr("Audio")
        if (menuKind === "quality")
            return qsTr("Quality")
        if (menuKind === "version")
            return qsTr("Choose version")
        if (menuKind === "source")
            return qsTr("Account")
        if (menuKind === "repeat")
            return qsTr("Repeat")
        if (menuKind === "sleep")
            return qsTr("Sleep timer")
        return qsTr("Playback settings")
    }

    function menuPlaceholder() {
        return menuKind === "subtitles" ? qsTr("No subtitles available") : menuKind === "audio" ? qsTr(
                                                                                                      "No audio tracks available") :
                                                                                                  qsTr("No items available")
    }

    function menuLabel(item) {
        if (menuKind === "goTo" && item.action === "seekTime")
            return jumpLabel
        if (menuKind === "picture" || menuKind === "secondary")
            return item.label
        if (menuKind === "source" || menuKind === "version")
            return String(item && item.name || "")
        if (menuKind === "quality" || menuKind === "debug" || menuKind === "repeat" || menuKind === "sleep")
            return String(item && item.label || "")
        return String(item)
    }

    function debugAction(index) {
        return menuKind === "debug" && debugOptions[index] ? String(debugOptions[index].action) : ""
    }

    function menuDetail(index) {
        if (menuKind === "quality")
            return String(qualityOptions[index] && qualityOptions[index].detail || "")
        if (menuKind === "version") {
            const row = sourceOptions[index]
            return row && row.playing ? qsTr("Playing") + " · " + row.quality : SourceChoices.detail(row)
        }
        if (menuKind === "source") {
            return SourceChoices.detail(sourceOptions[index])
        }
        const action = debugAction(index)
        if (action === "lastChannel")
            return [LiveTv.previousChannel?.channelNumber, LiveTv.previousChannel?.title].filter(Boolean).join(" · ")
        if (action === "quality") {
            const chosen = qualityOptions.find(option => option.selected)?.label || ""
            const reason = player.conversionExplanation || ""
            return chosen && reason ? qsTr("%1 · %2").arg(chosen).arg(reason) : chosen || reason
        }
        if (action === "stats" && !ProviderCapabilities.streamQuality)
            return player.playbackMethod || ""
        if (action === "secondary")
            return player.subtitleTracks[player.secondarySubtitleIndex] || ""
        if (action === "picture") {
            const option = pictureOptions.find(entry => entry.mode === player.pictureMode)
            return option ? option.label : ""
        }
        if (action === "nightMode" && player.audioPassthroughEnabled)
            return qsTr("Paused during audio passthrough")
        // Playback speed is the one row a SyncPlay group takes away; repeat
        // there sets the group's own repeat mode.
        if (action === "speed" && syncPlayActive)
            return qsTr("Unavailable in Watch together")
        if (action === "volume")
            return qsTr("App volume")
        if (action === "mute")
            return hasPlayer && player.muted ? qsTr("On") : qsTr("Off")
        if (action === "repeat")
            return repeatMode === "RepeatAll" ? qsTr("Queue") : repeatMode === "RepeatOne" ? qsTr("Current item") : qsTr(
                                                                                                 "Off")
        if (action === "shuffle")
            return playQueue && playQueue.shuffled ? qsTr("On") : qsTr("Off")
        if (action === "sleep" || (menuKind === "sleep" && index === 0 && App.sleepTimerMode !== "off")) {
            if (syncPlayActive)
                return qsTr("Unavailable in Watch together")
            if (App.sleepTimerMode === "afterCurrent")
                return qsTr("End of this item")
            if (App.sleepTimerMode === "timed")
                return qsTr("%1 remaining").arg(formatClock(App.sleepTimerRemainingSeconds))
            return qsTr("Off")
        }
        return ""
    }

    function menuItemSelected(index) {
        if (menuKind === "picture")
            return Boolean(menuOptions[index] && menuOptions[index].mode === player.pictureMode)
        if (menuKind === "secondary")
            return Boolean(menuOptions[index] && menuOptions[index].track === player.secondarySubtitleIndex)
        if (menuKind === "quality")
            return Boolean(qualityOptions[index] && qualityOptions[index].selected)
        if (menuKind === "version")
            return Boolean(sourceOptions[index]?.selected)
        if (menuKind === "source")
            return Boolean(sourceOptions[index] && sourceOptions[index].itemId === App.playingItemId)
        if (menuKind === "repeat")
            return Boolean(menuOptions[index] && menuOptions[index].mode === repeatMode)
        if (!hasPlayer)
            return false
        if (menuKind === "subtitles")
            return player.selectedSubtitleIndex === index
        if (menuKind === "audio")
            return player.selectedAudioIndex === index
        if (menuKind === "debug" && debugAction(index) === "mute")
            return player.muted
        if (menuKind === "debug" && debugAction(index) === "shuffle")
            return Boolean(playQueue && playQueue.shuffled)
        return false
    }

    function openMenu(kind, origin) {
        // Settings can be opened beside Chapters.
        const covered = chaptersPanelVisible && (kind === "debug" || kind === "quality") ? chaptersPanel.currentRow : -1
        if (syncPlayMenuOpen)
            chrome.closeSyncPlayMenu()
        if (kind === "quality" || (kind === "debug" && ProviderCapabilities.streamQuality))
            qualityOptions = App.streamingQualityOptions()
        if (kind === "version") {
            sourceOptionsRequest = 0
            sourceOptions = App.versionRows(App.playingItemId, true)
        }
        if (kind === "source") {
            // Names at once; quality and ranking follow from each copy's details.
            sourceOptions = Sources.sourceNames(App.playingItemId)
            sourceOptionsRequest = Sources.requestSourceChoices(App.playingItemId)
        }
        if (kind === "goTo") {
            const at = Math.floor(positionSeconds())
            jumpTime = [Math.floor(at / 3600), Math.floor(at / 60) % 60, at % 60].slice(player.durationSeconds >= 3600
                                                                                        ? 0 : 1)
            firstDigit = -1
        }
        menuKind = kind
        menuOrigin = origin || {
            "action": "",
            "chapter": covered
        }
        queuePanel.cancelReorder(true)
        queuePanelVisible = false
        browsePanelVisible = false
        chaptersPanelVisible = false
        audioSyncVisible = false
        subtitleSettingsVisible = false
        controlsVisible = true
        let initialIndex = 0
        if (hasPlayer && kind === "audio")
            initialIndex = player.selectedAudioIndex
        else if (hasPlayer && kind === "subtitles")
            initialIndex = player.selectedSubtitleIndex
        else if (kind === "picture" || kind === "secondary" || kind === "version")
            initialIndex = menuOptions.findIndex((entry, index) => menuItemSelected(index))
        else if (kind === "source")
            initialIndex = sourceOptionIndex(App.playingItemId)
        chrome.resetMenu(Math.max(0, initialIndex))
        autohide.stop()
    }

    function openSyncPlayMenu() {
        if (!syncPlay)
            return
        if (syncPlayMenuOpen) {
            closeMenu()
            return
        }
        menuKind = ""
        queuePanel.cancelReorder(true)
        queuePanelVisible = false
        browsePanelVisible = false
        chaptersPanelVisible = false
        audioSyncVisible = false
        subtitleSettingsVisible = false
        controlsVisible = true
        chrome.openSyncPlayMenu()
        autohide.stop()
    }

    function closeMenu() {
        if (syncPlayMenuOpen)
            chrome.closeSyncPlayMenu()
        if (menuKind.length <= 0) {
            showControls(focusZone)
            return
        }
        const chapter = menuOrigin.chapter
        menuKind = ""
        if (chapter >= 0 && chaptersAvailable) {
            openChaptersPanel(chapter)
            return
        }
        showControls(focusZone)
    }

    // One level back: from a menu the settings opened to the row that opened it.
    function leaveMenu() {
        const origin = menuOrigin
        if (origin.action.length === 0) {
            closeMenu()
            return
        }
        openMenu("debug", {
                     "action": "",
                     "chapter": origin.chapter
                 })
        chrome.resetMenu(Math.max(0, debugOptions.findIndex(option => option.action === origin.action)))
    }

    // TODO(ui): one 130-line function acts for every kind of player menu; a table from menu kind to handler would
    // make each menu readable and testable alone.
    function activateMenuItem(index) {
        const kind = menuKind
        if (kind === "goTo") {
            if (index < timeRows) {
                firstDigit = -1
                chrome.selectTimeRow(index + 1)
                return
            }
            if (canSeek)
                seekTo(jumpSeconds)
        } else if (kind === "picture" && menuOptions[index])
            player.setPictureMode(menuOptions[index].mode)
        else if (kind === "secondary" && menuOptions[index])
            player.selectSecondarySubtitle(menuOptions[index].track)
        else if (kind === "subtitles" && hasPlayer && player.subtitleTracks.length > 0)
            player.selectSubtitle(index)
        else if (kind === "audio" && hasPlayer && player.audioTracks.length > 0)
            player.selectAudio(index)
        else if (kind === "repeat") {
            const option = menuOptions[index]
            if (option)
                App.setRepeatMode(option.mode)
        } else if (kind === "sleep") {
            const option = menuOptions[index]
            if (!option || syncPlayActive)
                return
            if (option.extend)
                App.extendSleepTimer()
            else
                App.setSleepTimerMinutes(option.minutes)
        } else if (kind === "quality") {
            const option = qualityOptions[index]
            if (!option)
                return
            App.selectStreamingQuality(option.bitrate, option.height || 0)
        } else if (kind === "version") {
            const option = sourceOptions[index]
            if (option)
                App.selectVersion(option.itemId, option.file, true, false)
        } else if (kind === "source") {
            const option = sourceOptions[index]
            if (!option)
                return
            App.switchPlaybackSource(option.itemId)
        } else if (kind === "debug") {
            const action = debugAction(index)
            // Stepper rows adjust horizontally rather than opening a submenu.
            if (action === "" || action === "speed" || action === "volume" || (action === "nightMode" &&
                                                                               !nightModeAvailable))
                return
            if (action === "mute") {
                if (appVolumeAvailable)
                    player.toggleMuted()
                return
            }
            if (action === "shuffle") {
                if (shuffleAvailable)
                    playQueue.shuffled = !playQueue.shuffled
                return
            }
            const origin = {
                "action": action,
                "chapter": menuOrigin.chapter
            }
            menuKind = ""
            if (action === "lastChannel" && liveStream) {
                LiveTv.lastChannel()
                return
            }
            if (action === "goTo" && canSeek && !liveStream) {
                openMenu(action, origin)
                return
            }
            if (action === "beginning" && canSeek && !liveStream) {
                seekTo(0)
                if (syncPlayActive)
                    syncPlay.requestPause(false)
                else if (player.paused)
                    player.togglePause()
                showControls("timeline")
                return
            }
            if (action === "queue") {
                openQueuePanel()
                return
            }
            if (action === "chapters") {
                openChaptersPanel()
                return
            }
            if (action === "syncplay") {
                openSyncPlayMenu()
                return
            }
            if (action === "quality" || action === "version" || action === "source" || action === "picture" || action
                    === "secondary") {
                openMenu(action, origin)
                return
            }
            if (action === "repeat" || (action === "sleep" && !syncPlayActive)) {
                openMenu(action, origin)
                return
            }
            if (action === "sleep")
                return
            if (action === "subtitleSettings") {
                openSubtitleSettings()
                return
            }
            if (action === "subtitleSync") {
                openSubtitleSync()
                return
            }
            if (action === "audioSync") {
                openAudioSync()
                return
            }
            if (action === "nightMode")
                toggleNightMode()
            else if (action === "stats")
                toggleDebugStats()
            if (controlsVisible)
                maybeRestartAutohide()
            return
        } else {
            return
        }
        closeMenu()
    }

    function openAudioSync() {
        menuKind = ""
        queuePanel.cancelReorder(true)
        queuePanelVisible = false
        browsePanelVisible = false
        chaptersPanelVisible = false
        syncTarget = "audioFile"
        audioSyncVisible = true
        controlsVisible = true
        audioSyncRow = "target"
        autohide.stop()
    }

    function openPlaybackSetting(key) {
        if (key !== "settings/audioDelayMs" || !hasPlayer || !player.visible)
            return false
        subtitleSettingsVisible = false
        queuePanelVisible = false
        browsePanelVisible = false
        chrome.closeSyncPlayMenu()
        openAudioSync()
        syncTarget = "audioOutput"
        audioSyncRow = "delay"
        return true
    }

    function openSubtitleSync() {
        menuKind = ""
        queuePanel.cancelReorder(true)
        queuePanelVisible = false
        browsePanelVisible = false
        chaptersPanelVisible = false
        syncTarget = "subtitle"
        audioSyncVisible = true
        controlsVisible = true
        audioSyncRow = "delay"
        autohide.stop()
    }

    function openSubtitleSettings() {
        menuKind = ""
        queuePanel.cancelReorder(true)
        queuePanelVisible = false
        browsePanelVisible = false
        chaptersPanelVisible = false
        audioSyncVisible = false
        subtitleSettingsLoaded = true
        subtitleSettingsVisible = true
        hideControls()
        Qt.callLater(function () {
            if (subtitleSettingsVisible && subtitleSettings) {
                subtitleSettings.forceActiveFocus()
                subtitleSettings.focusRow(0)
            }
        })
    }

    function closeSubtitleSettings() {
        if (!subtitleSettingsVisible)
            return
        subtitleSettingsVisible = false
        showControls("actions")
    }

    function closeAudioSync() {
        if (!audioSyncVisible)
            return
        audioSyncVisible = false
        showControls("actions")
    }

    function focusQueuePanel() {
        if (!queuePanelVisible || browsePanelVisible)
            return
        queuePanel.forceActiveFocus()
        queuePanel.focusRow(playQueue ? playQueue.currentIndex : 0)
    }

    function openQueuePanel() {
        menuKind = ""
        chaptersPanelVisible = false
        audioSyncVisible = false
        subtitleSettingsVisible = false
        chrome.closeSyncPlayMenu()
        queuePanelVisible = true
        // The transport stays up beside the queue rather than hiding under it,
        // so scrubbing and skipping keep working while the list is open. Note
        // hideControls() would refuse anyway once queuePanelVisible pins it.
        showControls("actions")
        Qt.callLater(focusQueuePanel)
    }

    // The sheet sits in the queue's own slot and Back returns to the queue,
    // so adding several things is one gesture in and one gesture out.
    function openBrowsePanel() {
        queuePanel.cancelReorder(true)
        browsePanelLoaded = true
        browsePanelVisible = true
        showControls("actions")
        Qt.callLater(function () {
            if (!browsePanelVisible || !browsePanel)
                return
            browsePanel.forceActiveFocus()
            browsePanel.focusContent()
        })
    }

    function closeBrowsePanel() {
        if (!browsePanelVisible)
            return
        browsePanelVisible = false
        showControls("actions")
        Qt.callLater(focusQueuePanel)
    }

    function queuePanelLongPress() {
        return queuePanelVisible && !browsePanelVisible ? queuePanel.longPress() : false
    }

    function queuePanelFinishGesture() {
        if (queuePanelVisible)
            queuePanel.finishOpeningGesture()
    }

    function closeQueuePanel() {
        if (!queuePanelVisible)
            return
        queuePanel.cancelReorder(true)
        browsePanelVisible = false
        queuePanelVisible = false
        browsePanelLoaded = false
        showControls("actions")
    }

    function openChaptersPanel(row = player.currentChapter) {
        if (!chaptersAvailable)
            return
        closeQueuePanel()
        menuKind = ""
        audioSyncVisible = false
        subtitleSettingsVisible = false
        chrome.closeSyncPlayMenu()
        input.reset()
        scrubbing = false
        timelineHovering = false
        chaptersPanelVisible = true
        showControls("actions")
        Qt.callLater(function () {
            if (chaptersPanelVisible)
                chaptersPanel.focusRow(row)
        })
    }

    function closeChaptersPanel() {
        // The film may have lost its chapters under an open menu.
        menuOrigin = {
            "action": menuOrigin.action,
            "chapter": -1
        }
        if (!chaptersPanelVisible)
            return
        chaptersPanelVisible = false
        chaptersPanel.focus = false
        const chapterIdx = barActions.indexOf("chapters")
        actionIndex = chapterIdx >= 0 ? chapterIdx : Math.max(0, barActions.indexOf("debug"))
        showControls("actions")
        InputKeys.focus(overlay)
    }

    function clampAudioDelayMs(value) {
        return Math.max(-2000, Math.min(2000, Math.round(value || 0)))
    }

    function formatAudioDelay(value) {
        const milliseconds = clampAudioDelayMs(value)
        return milliseconds > 0 ? "+" + milliseconds + " ms" : milliseconds + " ms"
    }

    function formatPlaybackSpeed(value) {
        return Number(value || 1).toFixed(2) + "×"
    }

    function showSpeedFeedback(message) {
        input.showSpeedFeedback(message)
    }

    function applyPlaybackSpeedText(text) {
        const trimmed = String(text).trim()
        if (!/^(?:[0-9]+(?:\.[0-9]*)?|\.[0-9]+)$/.test(trimmed))
            return false
        const value = Number(trimmed)
        if (!Number.isFinite(value) || value < 0.25 || value > 4)
            return false
        lastObservedSpeed = value
        player.setPlaybackSpeed(value)
        showSpeedFeedback(qsTr("Playback speed %1").arg(formatPlaybackSpeed(value)))
        return true
    }

    function adjustPlaybackSpeed(direction) {
        if (!hasPlayer)
            return
        if (playbackSpeedLocked) {
            showSpeedFeedback(qsTr("Watch together controls playback speed"))
            return
        }
        const speed = player.stepPlaybackSpeed(direction)
        const reported = Number.isFinite(Number(speed)) ? Number(speed) : Number(player.effectivePlaybackSpeed || 1)
        lastObservedSpeed = reported
        showSpeedFeedback(qsTr("Playback speed %1").arg(formatPlaybackSpeed(reported)))
    }

    function adjustAppVolume(direction) {
        if (appVolumeAvailable)
            player.adjustVolume(direction * 5)
    }

    function toggleNightMode() {
        if (nightModeAvailable)
            Settings.setNightModeEnabled(!nightModeEnabled)
    }

    function adjustAudioDelay(direction) {
        const index = Math.max(0, Math.min(audioSyncSteps.length - 1, audioSyncStepIndex))
        const next = clampAudioDelayMs(currentSyncDelayMs + direction * audioSyncSteps[index])
        if (syncTarget === "audioOutput")
            Settings.setAudioDelayMs(next)
        else if (syncTarget === "subtitle")
            player.setSubtitleDelayMs(next)
        else
            player.setFileAudioDelayMs(next)
    }

    function handleAudioSyncKey(key) {
        const subtitleSync = syncTarget === "subtitle"
        if (key === Qt.Key_Up) {
            if (audioSyncRow === "nightMode")
                audioSyncRow = "step"
            else if (audioSyncRow === "step")
                audioSyncRow = "delay"
            else if (audioSyncRow === "delay" && !subtitleSync)
                audioSyncRow = "target"
            else
                closeAudioSync()
            return true
        }
        if (key === Qt.Key_Down) {
            if (audioSyncRow === "target" || audioSyncRow === "delay")
                audioSyncRow = audioSyncRow === "target" ? "delay" : "step"
            else if (audioSyncRow === "step" && !subtitleSync && nightModeAvailable)
                audioSyncRow = "nightMode"
            else
                closeAudioSync()
            return true
        }
        if (audioSyncRow === "nightMode")
            return true
        if (audioSyncRow === "target") {
            const targets = ["audioFile", "audioOutput"]
            const direction = key === Qt.Key_Left ? -1 : key === Qt.Key_Right ? 1 : 0
            if (direction !== 0) {
                syncTarget = targets[(targets.indexOf(syncTarget) + direction + targets.length) % targets.length]
                return true
            }
        }
        if (key === Qt.Key_Left) {
            if (audioSyncRow === "delay")
                adjustAudioDelay(-1)
            else
                audioSyncStepIndex = Math.max(0, audioSyncStepIndex - 1)
            return true
        }
        if (key === Qt.Key_Right) {
            if (audioSyncRow === "delay")
                adjustAudioDelay(1)
            else
                audioSyncStepIndex = Math.min(audioSyncSteps.length - 1, audioSyncStepIndex + 1)
            return true
        }
        return false
    }

    function colorAction(key) {
        if (key === Qt.Key_Red)
            return Settings.redButtonAction
        if (key === Qt.Key_Green)
            return Settings.greenButtonAction
        if (key === Qt.Key_Yellow)
            return Settings.yellowButtonAction
        if (key === Qt.Key_Blue)
            return Settings.blueButtonAction
        return ""
    }

    function playPrevious() {
        App.playQueuePrevious()
    }

    function playNext() {
        App.playQueueNext()
    }

    function wheelVolumeDelta(event) {
        const raw = event.angleDelta.y !== 0 ? event.angleDelta.y / 120 : event.pixelDelta.y / 80
        if (raw === 0)
            return 0
        const rounded = Math.round(raw)
        return (rounded !== 0 ? rounded : raw > 0 ? 1 : -1) * 5
    }

    function adjustVolumeFromWheel(event) {
        if (!desktopControlsAvailable || !hasPlayer)
            return
        const delta = wheelVolumeDelta(event)
        if (delta === 0)
            return
        player.adjustVolume(delta)
        showControls("actions")
        event.accepted = true
    }

    function togglePlayback() {
        if (syncPlayActive)
            syncPlay.requestTogglePause()
        else
            player.togglePause()
    }

    function seekTo(seconds) {
        if (syncPlayActive)
            syncPlay.requestSeek(clampSeconds(seconds))
        else
            player.seek(clampSeconds(seconds))
    }

    function skipActiveSegment() {
        if (!skipPromptVisible)
            return false
        if (syncPlayActive)
            seekTo(player.activeSegmentEndSeconds)
        else
            player.skipActiveSegment()
        showControls("timeline")
        return true
    }

    function dismissActiveSegment() {
        if (sourcePromptVisible)
            App.dismissBufferingPrompt()
        else if (skipPromptVisible)
            player.dismissActiveSegment()
        else
            return false
        if (controlsVisible)
            showControls("timeline")
        return true
    }

    function acceptPrompt() {
        if (skipPromptVisible)
            return skipActiveSegment()
        if (!sourcePromptVisible)
            return false
        App.acceptBufferingPrompt()
        showControls("timeline")
        return true
    }

    function seekRelative(seconds) {
        if (syncPlayActive)
            syncPlay.requestRelativeSeek(seconds)
        else if (seconds < 0)
            player.seekBack()
        else
            player.seekForward()
    }

    function toggleFullScreen() {
        if (fullscreenAvailable)
            NativeWindow.toggleFullScreen()
    }

    function activateAction() {
        if (!hasPlayer || actionIndex < 0 || actionIndex >= barActions.length)
            return
        const action = barActions[actionIndex]
        if (action === "back")
            seekRelative(-Format.seekStepSeconds)
        else if (action === "pause")
            togglePlayback()
        else if (action === "forward")
            seekRelative(Format.seekStepSeconds)
        else if (action === "prevQueue")
            App.playQueuePrevious()
        else if (action === "nextQueue")
            App.playQueueNext()
        else if (action === "prevChapter")
            player.previousChapter()
        else if (action === "nextChapter")
            player.nextChapter()
        else if (action === "guide")
            openGuide()
        else if (action === "browse")
            minimizeRequested()
        else if (action === "queue")
            openQueuePanel()
        else if (action === "chapters")
            openChaptersPanel()
        else if (action === "subtitles" || action === "audio" || action === "debug")
            openMenu(action)
        else if (action === "syncplay")
            openSyncPlayMenu()
        else if (action === "fullscreen")
            toggleFullScreen()
    }

    function toggleDebugStats() {
        if (!hasPlayer)
            return
        const showing = !player.debugOsdVisible
        player.toggleDebugOsd()
        if (showing) {
            autohide.stop()
            controlsVisible = false
            focusZone = defaultZone
        } else {
            showControls(focusZone)
        }
    }

    // The shell filters repeats of a television's Back across the first picture.
    readonly property bool backStops: hasPlayer && (player.backAllowed || touchscreenControls || Platform.isTV)

    function stopPlayback(reason) {
        if (backStops) {
            if (reason === "overlay-back")
                playbackBackRequested(currentQueueItem)
            player.stopWithReason(reason, true)
        }
        return true
    }

    function leavePlayback() {
        if (!arrowMinimizes)
            return stopPlayback("overlay-back")
        minimizeRequested()
        return true
    }

    // The arrow stands beside Browse on a television and ends a film like Back.
    readonly property bool backMinimizes: canMinimize && player.mediaKind === "audio"
    readonly property bool arrowMinimizes: backMinimizes || (canMinimize && !Platform.isTV)

    function endOrKeepMusic() {
        return backMinimizes ? leavePlayback() : stopPlayback("overlay-back")
    }

    function back() {
        // Back abandons a scrub — a held seek included — rather than leaving
        // playback, so read it before the input hand-back clears it.
        const wasScrubbing = scrubbing
        chrome.letGoOfPicture()
        input.reset()
        if (wasScrubbing) {
            scrubbing = false
            controlsVisible = false
            autohide.stop()
            return true
        }
        if (subtitleSettingsVisible) {
            if (subtitleSettings)
                return subtitleSettings.back()
            closeSubtitleSettings()
            return true
        }
        if (chaptersPanelVisible)
            return chaptersPanel.back()
        // The panel answers first: while a row is picked up, Back puts it back
        // rather than closing out from under the move.
        if (browsePanelVisible)
            return browsePanel.back()
        if (queuePanelVisible)
            return queuePanel.back()
        if (audioSyncVisible) {
            closeAudioSync()
            return true
        }
        if (isMenuOpen()) {
            leaveMenu()
            return true
        }
        if (input.segmentFocused && dismissActiveSegment())
            return true
        if (upNextVisible && focusZone === "upNext") {
            App.dismissUpNext()
            return true
        }
        if (hasError)
            return endOrKeepMusic()

        if (fullscreenAvailable && NativeWindow.fullScreen) {
            toggleFullScreen()
            return true
        }
        if (backMinimizes || touchscreenControls || desktopControlsAvailable)
            return endOrKeepMusic()

        // The controls a film opens with are not in the way of leaving it.
        // Ones the viewer has used or raised need a Back of their own.
        if (controlsVisible && controlsReason !== "opening" && !App.playbackStarting)
            return hideControls()
        return stopPlayback("overlay-back")
    }

    function unhandledKey(key, phase, repeat, modifiers, text) {
        if (!desktopControlsAvailable || !hasPlayer || subtitleSettingsVisible || browsePanelVisible
                || queuePanelVisible || chaptersPanelVisible || isMenuOpen() || audioSyncVisible)
            return false
        return player.forwardMpvKey(key, modifiers, text, phase === "press", repeat)
    }

    function routeKey(key, phase, repeat, modifiers) {
        if (chaptersPanelVisible)
            return chaptersPanel.routeKey(key, phase, repeat)
        if (subtitleSettingsVisible)
            return subtitleSettings ? subtitleSettings.routeKey(key, phase, repeat) : true
        if (browsePanelVisible)
            return browsePanel.routeKey(key, phase, repeat)
        if (queuePanelVisible)
            return queuePanel.routeKey(key, phase, repeat)
        if (syncPlayMenuOpen && InputKeys.isDirection(key))
            return phase === "press" ? chrome.routeSyncPlayMenuKey(key, repeat) : true
        if (menuKind === "goTo" && key >= Qt.Key_0 && key <= Qt.Key_9) {
            const row = chrome.menuCurrentIndex()
            if (!repeat && phase === "press" && row >= 0 && row < timeRows)
                editTime(row, 0, key - Qt.Key_0)
            return true
        }
        if (menuKind.length > 0 && InputKeys.isDirection(key))
            return phase === "press" ? chrome.routeMenuKey(key, repeat) : true
        if (audioSyncVisible && InputKeys.isDirection(key))
            return phase === "press" ? handleAudioSyncKey(key) : true
        if (upNextVisible) {
            if (focusZone === "upNext") {
                if (chrome.upNext.routeKey(key, phase, repeat))
                    return true
                if (InputKeys.isVertical(key)) {
                    if (phase === "release" && !repeat)
                        showControls(key === Qt.Key_Up ? (segmentPromptVisible ? "skip" : "back") : "timeline")
                    return true
                }
            } else if (key === Qt.Key_Tab || key === Qt.Key_Backtab || (focusZone === "timeline" && key === Qt.Key_Up)
                       || ((input.segmentFocused || (focusZone === "back" && !segmentPromptVisible)) && key
                           === Qt.Key_Down)) {
                if (phase === "release" && !repeat)
                    showControls("upNext")
                return true
            }
        }
        return input.routeKey(key, phase, repeat, modifiers)
    }

    function activate() {
        if (chaptersPanelVisible) {
            chaptersPanel.activate()
            return
        }
        if (subtitleSettingsVisible) {
            if (subtitleSettings)
                subtitleSettings.activate()
            return
        }
        if (browsePanelVisible) {
            browsePanel.activate()
            return
        }
        if (queuePanelVisible) {
            queuePanel.activate()
            return
        }
        if (syncPlayMenuOpen) {
            chrome.activateSyncPlayMenu()
            return
        }
        if (isMenuOpen()) {
            chrome.activateMenu()
            return
        }
        if (audioSyncVisible) {
            if (audioSyncRow === "delay" && hasPlayer)
                togglePlayback()
            else if (audioSyncRow === "nightMode")
                toggleNightMode()
            return
        }
        if (upNextVisible && focusZone === "upNext") {
            chrome.upNext.activate()
            return
        }
        if (!controlsVisible) {
            if (hasPlayer)
                togglePlayback()
            showControls("actions")
            return
        }
        if (focusZone === "back") {
            leavePlayback()
            return
        }
        if (focusZone === "errorRetry") {
            if (retryButtonVisible)
                retryPlayback()
            return
        }
        if (input.activateSegment())
            return
        if (focusZone === "timeline") {
            if (!commitScrub() && hasPlayer)
                togglePlayback()
        } else {
            activateAction()
        }
        if (!isPinned())
            showControls(focusZone)
    }

    function resetForVisibility() {
        if (!visible && desktopControlsAvailable && hasPlayer)
            player.releaseMpvKeys()
        input.reset()
        autohide.stop()
        scrubbing = false
        remoteScrubbing = false
        timelineHovering = false
        controlsReason = visible ? "opening" : ""
        menuKind = ""
        chrome.closeSyncPlayMenu()
        audioSyncVisible = false
        subtitleSettingsVisible = false
        queuePanel.cancelReorder(true)
        browsePanelVisible = false
        queuePanelVisible = false
        browsePanelLoaded = false
        focusZone = visible && retryButtonVisible ? "errorRetry" : defaultZone
        chaptersPanelVisible = false
        actionIndex = pauseActionIndex
        controlsVisible = visible
        if (visible && !isPinned())
            restartAutohide()
        if (visible && hasPlayer && player.fileLoaded)
            tooltipSessionHadFile = true
    }

    onHasErrorChanged: {
        if (hasError) {
            controlsVisible = true
            autohide.stop()
        } else {
            if (focusZone === "errorRetry")
                focusZone = defaultZone
            maybeRestartAutohide()
        }
    }
    onRetryButtonVisibleChanged: {
        if (retryButtonVisible) {
            controlsVisible = true
            autohide.stop()
            focusZone = "errorRetry"
        } else if (focusZone === "errorRetry") {
            focusZone = defaultZone
        }
    }

    onVisibleChanged: resetForVisibility()
    // Built by the play that needs it, the overlay starts out on screen and
    // has missed both that and the session starting.
    Component.onCompleted: {
        if (visible)
            resetForVisibility()
        if (player.sessionActive && audioOnly)
            showControls("actions")
    }
    onScrubbingChanged: if (!scrubbing)
                            maybeRestartAutohide()
    onSegmentPromptVisibleChanged: if (!segmentPromptVisible && input.segmentFocused)
                                       focusZone = promptAllowed ? defaultZone : "actions"
    onUpNextScrubbingChanged: App.setUpNextScrubbing(upNextScrubbing)
    onUpNextVisibleChanged: {
        if (upNextVisible && !controlsVisible)
            focusZone = "upNext"
        else if (!upNextVisible && focusZone === "upNext") {
            focusZone = defaultZone
            maybeRestartAutohide()
        }
    }

    // Everything that shows the playback clock is part of the controls, so the
    // clock stops following playback while they are hidden rather than laying
    // out text nobody can see four times a second.
    Binding {
        target: overlay
        property: "timelineSeconds"
        value: overlay.syncPlayActive && overlay.syncPlay.pendingSeekSeconds >= 0 ? overlay.syncPlay.pendingSeekSeconds :
                                                                                    overlay.player.positionSeconds
        when: overlay.controlsVisible
        restoreMode: Binding.RestoreNone
    }

    Connections {
        target: Sources

        function onSourceChoicesReady(requestId, itemId, rows) {
            if (requestId !== overlay.sourceOptionsRequest || rows.length === 0)
                return
            // Rows reorder as quality arrives; the highlight stays on its copy.
            const open = overlay.menuKind === "source"
            const index = open ? SourceChoices.followHighlight(overlay.sourceOptions, chrome.menuCurrentIndex(), rows) :
                                 -1
            overlay.sourceOptions = rows
            if (open)
                chrome.resetMenu(Math.max(0, index >= 0 ? index : overlay.sourceOptionIndex(App.playingItemId)))
        }
    }

    Connections {
        target: syncPlay

        function onGroupChanged() {
            if (syncPlay.enabled && overlay.menuKind === "sleep")
                overlay.closeMenu()
        }
    }

    Connections {
        target: player

        function onPlaybackStateChanged() {
            if (player.sessionActive && player.fileLoaded)
                overlay.tooltipSessionHadFile = true
        }

        function onSessionActiveChanged() {
            if (player.sessionActive) {
                overlay.lastObservedSpeed = Number(player.effectivePlaybackSpeed || 1)
                // A now playing stage is only the chrome and the cover, so it
                // opens with the controls already up rather than on a keypress.
                if (overlay.audioOnly)
                    overlay.showControls("actions")
                return
            }
            overlay.lastObservedSpeed = 1
            if (overlay.tooltipSessionHadFile)
                Settings.completePlayerControlTooltipSession()
            overlay.tooltipSessionHadFile = false
        }

        function onEffectivePlaybackSpeedChanged() {
            const speed = Number(player.effectivePlaybackSpeed || 1)
            if (!overlay.hasPlayer || !overlay.visible || overlay.syncPlayActive || !Number.isFinite(speed)) {
                overlay.lastObservedSpeed = Number.isFinite(speed) ? speed : 1
                return
            }
            if (Math.abs(speed - overlay.lastObservedSpeed) < 0.005)
                return
            overlay.lastObservedSpeed = speed
            overlay.showSpeedFeedback(qsTr("Playback speed %1").arg(overlay.formatPlaybackSpeed(speed)))
        }
    }

    PlayerOverlayInput {
        id: input
        overlay: parent
    }

    Timer {
        id: autohide
        interval: overlay.controlAutohideMs
        onTriggered: overlay.hideControls()
    }

    Rectangle {
        id: speedFeedback
        objectName: "playerSpeedFeedback"
        anchors.top: parent.top
        anchors.topMargin: overlay.controlsVisible && x < chrome.backButtonRight + overlay.dp(8) ? chrome.backButtonBottom
                                                                                                   + overlay.dp(8) :
                                                                                                   overlay.dp(52)
        anchors.horizontalCenter: parent.horizontalCenter
        width: Math.min(Math.max(1, parent.width - overlay.dp(24)), speedLabel.implicitWidth + overlay.dp(32))
        height: Math.ceil(speedLabel.implicitHeight) + overlay.dp(20)
        radius: Theme.radiusMedium
        color: "#E0161616"
        visible: overlay.hasPlayer && input.speedFeedback.length > 0
        z: 55

        AppText {
            id: speedLabel
            anchors.centerIn: parent
            width: Math.max(1, parent.width - overlay.dp(32))
            text: input.speedFeedback
            color: "white"
            font.pixelSize: overlay.dp(24)
            font.weight: Font.DemiBold
            horizontalAlignment: Text.AlignHCenter
            wrapMode: Text.WordWrap
        }
    }

    // Built once subtitle settings are opened so playback startup never pays
    // for system font enumeration or panel construction unless needed.
    Loader {
        id: subtitleSettingsLoader

        readonly property var host: overlay

        anchors.fill: parent
        active: overlay.subtitleSettingsVisible || overlay.subtitleSettingsLoaded
        visible: overlay.subtitleSettingsVisible
        enabled: visible
        z: 60
        sourceComponent: SubtitleSettingsPanel {
            overVideo: true
            onDismissed: subtitleSettingsLoader.host.closeSubtitleSettings()
        }
        onLoaded: {
            if (overlay.subtitleSettingsVisible && item) {
                item.forceActiveFocus()
                item.focusRow(0)
            }
        }
    }

    // TODO(ui): the chapters and queue panels are built with every player though most films never open them; measure
    // time-to-first-frame and memory on webOS with both in a Loader, as the browse panel is.
    PlayerChaptersPanel {
        id: chaptersPanel
        anchors.fill: parent
        visible: overlay.chaptersPanelVisible
        enabled: visible
        z: 59
        overlay: overlay
        onDismissed: overlay.closeChaptersPanel()
    }

    PlayerQueuePanel {
        id: queuePanel
        anchors.fill: parent
        visible: overlay.queuePanelVisible && !overlay.browsePanelVisible
        enabled: visible
        z: 59
        overlay: overlay
        controlsRoom: sheet ? chrome.controlsRoom : 0
        controlsTop: sheet ? chrome.controlsTop : height
        onDismissed: overlay.closeQueuePanel()
        onAddRequested: overlay.openBrowsePanel()
    }

    // A dropdown hides the sheet, but its folder, selection and scroll
    // position survive until the queue or the player is explicitly closed.
    Loader {
        id: browsePanelLoader

        // Named rather than written as `overlay: overlay` inside the
        // component: there, the name resolves to the property being assigned
        // and binds it to itself.
        readonly property var host: overlay

        anchors.fill: parent
        active: overlay.browsePanelLoaded
        visible: overlay.browsePanelVisible
        enabled: visible
        z: 59
        sourceComponent: PlayerBrowsePanel {
            overlay: browsePanelLoader.host
            onDismissed: browsePanelLoader.host.closeBrowsePanel()
        }
    }

    transform: Translate {
        y: chrome.pullOffset
    }

    PlayerOverlayChrome {
        id: chrome
        anchors.fill: parent
        anchors.leftMargin: overlay.touchscreenControls ? overlay.SafeArea.margins.left : 0
        anchors.rightMargin: overlay.touchscreenControls ? overlay.SafeArea.margins.right : 0
        anchors.topMargin: overlay.touchscreenControls ? overlay.SafeArea.margins.top : 0
        anchors.bottomMargin: overlay.touchscreenControls ? overlay.SafeArea.margins.bottom : 0
        overlay: parent
    }

    PlayerLiveBanner {
        id: liveBanner
        z: 70
        readonly property real safeLeft: overlay.touchscreenControls ? overlay.SafeArea.margins.left : 0
        readonly property real safeTop: overlay.touchscreenControls ? overlay.SafeArea.margins.top : 0
        anchors.left: parent.left
        anchors.top: parent.top
        anchors.leftMargin: overlay.controlsVisible ? (safeLeft + chrome.backButtonRight + overlay.dp(16)) : (safeLeft
                                                                                                              + Metrics.pageMarginPx)
        anchors.topMargin: overlay.controlsVisible ? (safeTop + chrome.backButtonTop) : (safeTop + Metrics.pageMarginPx)
        maximumWidth: Math.max(Metrics.scaled(120), overlay.width - anchors.leftMargin - Metrics.pageMarginPx)
        live: overlay.liveStream && !overlay.isMenuOpen()
        controlsVisible: overlay.controlsVisible
    }
}
