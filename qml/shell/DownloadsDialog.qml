pragma ComponentBehavior: Bound

import QtQuick
import QtQuick.Layouts
import Spool
import "../theme"
import "../primitives"
import "DownloadStatus.js" as DownloadStatus

OverlayDialog {
    id: root
    objectName: "downloadsDialog"
    preferredWidth: 680
    minimumHeight: 220
    padding: 20

    property var downloads: Downloads
    property var sources: Sources
    property var app: App
    property bool destinationExpanded: false
    property bool inputActive: true
    property bool choosingAgain: false
    property string selectedJobId: ""
    // What is being asked about: "", "cancel", "delete", "cancelAll" or
    // "removeEnded". The first two are about selectedJob as it was then.
    property string confirming: ""
    property var confirmedJob: ({})
    readonly property string itemId: root.downloads.selectionItemId
    readonly property var itemStatus: {
        const jobs = root.downloads.jobs
        return itemId ? root.downloads.statusFor(itemId, root.downloads.selectionCoveredItemIds) : ({})
    }
    readonly property bool selecting: root.downloads.enabled && !!itemId && (!itemStatus.id || choosingAgain)
    // A season or a series is asked about as one; its rows are the versions
    // every one of its episodes is saved in.
    readonly property var episodes: root.downloads.selectionEpisodes
    readonly property bool severalEpisodes: Object.keys(episodes).length > 0
    readonly property int missingEpisodes: Number(episodes.total || 0) - Number(episodes.present || 0)
    readonly property bool tooLarge: severalEpisodes && root.downloads.freeBytes >= 0 && Number(episodes.bytes)
                                     > root.downloads.freeBytes
    readonly property string selectionTitle: String(root.downloads.selectionAbout.title || "")
    readonly property var options: selecting && (!severalEpisodes || missingEpisodes > 0) ? root.sources.downloadOptions(itemId) :
                                                                                            []
    readonly property var visibleJobs: itemId ? root.downloads.jobs.filter(job => job.itemId === itemId || job.id
                                                                                  === itemStatus.id) :
                                                root.downloads.jobs
    readonly property var selectedJob: visibleJobs.find(job => job.id === selectedJobId) || visibleJobs[0] || ({})
    readonly property bool listing: !editingDestination && !selecting
    // Actions on the whole list, not on one title's own download.
    readonly property bool listingAll: listing && !itemId
    readonly property var unfinishedJobs: root.downloads.jobs.filter(DownloadStatus.unfinished)
    readonly property int endedCount: root.downloads.jobs.filter(DownloadStatus.ended).length
    readonly property bool activeJob: selectedJob.state === "preparing" || selectedJob.state === "downloading"
    readonly property bool pendingJob: activeJob || selectedJob.state === "queued" || selectedJob.state === "paused"
    readonly property string selectedState: String(selectedJob.state || "")
    readonly property bool folderControls: root.downloads.enabled && root.downloads.canChooseFolder && (
                                               !root.downloads.mobile || destinationExpanded)
    readonly property bool editingDestination: destinationExpanded && folderControls
    readonly property bool folderBrowsing: editingDestination && Platform.isWebOS
    readonly property var rows: folderBrowsing ? root.downloads.folderEntries(folderPath.text) : selecting ? options :
                                                                                                             DownloadStatus.grouped(
                                                                                                                 visibleJobs)

    property bool reconcilingRows: false

    ListModel {
        id: downloadRows
    }

    // Keep delegates and selection alive while byte counts change.
    function syncRows() {
        const keepId = selectedJobId
        const previousIndex = list.currentIndex
        reconcilingRows = true
        for (let index = 0; index < rows.length; ++index) {
            const rowKey = selecting ? "option:" + index : String(rows[index].id)
            let existing = index
            while (existing < downloadRows.count && downloadRows.get(existing).entryKey !== rowKey)
                ++existing
            if (existing === downloadRows.count)
                downloadRows.insert(index, {
                                        entryKey: rowKey,
                                        record: rows[index]
                                    })
            else {
                if (existing !== index)
                    downloadRows.move(existing, index, 1)
                downloadRows.setProperty(index, "record", rows[index])
            }
        }
        if (downloadRows.count > rows.length)
            downloadRows.remove(rows.length, downloadRows.count - rows.length)
        const selectedIndex = selecting ? -1 : rows.findIndex(job => job.id === keepId)
        list.currentIndex = selectedIndex >= 0 ? selectedIndex : nearestRow(previousIndex)
        selectedJobId = !selecting && list.currentIndex >= 0 ? rows[list.currentIndex].id : ""
        reconcilingRows = false
    }

    // The row at this place, or the next one that is not a heading.
    function nearestRow(index) {
        if (rows.length === 0)
            return -1
        const wanted = Math.max(0, Math.min(index, rows.length - 1))
        return rows[wanted].section ? wanted + 1 : wanted
    }

    function selectRow(index) {
        list.currentIndex = index
        InputKeys.focus(list)
    }

    // What a tap on a title does: the one thing its state asks for.
    function activateJob(job) {
        const phase = DownloadStatus.phase(job)
        if (phase === "paused")
            root.downloads.resume(job.id)
        else if (phase === "failed" || job.state === "cancelled")
            root.downloads.retry(job.id)
        else if (phase === "done" && !job.missing)
            play(job)
    }

    function play(job) {
        const offlineId = root.downloads.offlineItemId(job.id)
        if (offlineId) {
            root.downloads.close()
            root.app.playItemId(offlineId)
        }
    }

    function confirm(question) {
        confirmedJob = selectedJob
        confirming = question
    }

    function summary() {
        const jobs = root.downloads.jobs
        const running = jobs.filter(job => job.state === "preparing" || job.state === "downloading").length
        const waiting = jobs.filter(job => job.state === "queued").length
        const kept = jobs.filter(job => DownloadStatus.phase(job) === "done" && !job.missing).reduce((sum, job) => sum
                                                                                                                   + Number(job.received),
        0)
        return [running > 0 ? running + " downloading" : "", waiting > 0 ? waiting + " waiting" : "", kept > 0 ? Format.bytes(
                                                                                                                     kept) + " on this device" :
                                                                                                                 "", root.downloads.freeBytes
                >= 0 ? Format.bytes(root.downloads.freeBytes) + " free" : ""].filter(Boolean).join(" · ")
    }

    // "12 episodes · 2 already in Downloads · about 14.2 GB · 31.0 GB free"
    function episodesText() {
        if (episodes.loading)
            return "Counting episodes…"
        if (episodes.failed)
            return "Spool could not list these episodes. Check the connection and try again."
        const total = Number(episodes.total)
        const present = Number(episodes.present)
        const bytes = Number(episodes.bytes)
        const free = root.downloads.freeBytes
        if (tooLarge)
            return "Needs about " + Format.bytes(bytes) + ". " + Format.bytes(free) + " free."
        return [total + (total === 1 ? " episode" : " episodes"), present > 0 ? present + " already in Downloads" : "",
                bytes > 0 ? "about " + Format.bytes(bytes) : "", free >= 0 ? Format.bytes(free) + " free" : ""].filter(
                    Boolean).join(" · ")
    }

    function choose(option) {
        const id = root.itemId
        if (severalEpisodes) {
            root.downloads.startEpisodes(option)
        } else {
            root.downloads.start(id, option)
            // The whole list follows: the buttons are about the new download.
            selectedJobId = String(root.downloads.statusFor(id, []).id || selectedJobId)
        }
        root.choosingAgain = false
    }

    function conciseError(error) {
        return String(error || "").replace(/\s+/g, " ").trim().slice(0, 160)
    }

    function statusText(job) {
        const received = Format.bytes(job.received)
        switch (job.state) {
        case "queued":
            return DownloadStatus.waiting(job) || "Waiting"
        case "paused":
            return "Paused · " + received + (Number(job.total) > 0 ? " of " + Format.bytes(job.total) : " received")
        case "preparing":
            return "Preparing…"
        case "downloading":
            return Number(job.total) > 0 ? Math.min(100, Math.floor(Number(job.received) / Number(job.total) * 100))
                                           + "% · " + received + " of " + Format.bytes(job.total) : received
                                           + " received · Downloading…"

        case "complete":
            return job.missing === "drive" ? conciseError(job.error) : job.missing ? "Failed · " + conciseError(
                                                                                         job.error) : "Downloaded · "
                                                                                     + received
        case "failed":
            return job.error ? "Failed · " + conciseError(job.error) : "Failed"
        case "cancelled":
            return "Cancelled"
        default:
            return ""
        }
    }

    function focusEntry() {
        if (!inputActive)
            return
        if (destinationExpanded && folderControls) {
            InputKeys.focus(chooseFolderButton)
        } else if (selecting && options.length === 1) {
            InputKeys.focus(downloadButton)
        } else if (list.count > 0) {
            list.currentIndex = nearestRow(list.currentIndex)
            if (!selecting && rows[list.currentIndex])
                selectedJobId = rows[list.currentIndex].id
            InputKeys.focus(list)
        } else {
            InputKeys.focus(closeButton)
        }
    }

    function focusJobAction() {
        if (!inputActive)
            return
        if (pauseButton.visible)
            InputKeys.focus(pauseButton)
        else if (resumeButton.visible)
            InputKeys.focus(resumeButton)
        else if (cancelButton.visible)
            InputKeys.focus(cancelButton)
        else if (playButton.visible)
            InputKeys.focus(playButton)
        else if (retryButton.visible)
            InputKeys.focus(retryButton)
        else
            InputKeys.focus(closeButton)
    }

    function chooseDestination() {
        if (!root.downloads.canChooseFolder)
            return
        if (root.downloads.mobile) {
            root.downloads.chooseFolder()
        } else if (Platform.isWebOS) {
            destinationExpanded = true
            Qt.callLater(() => folderPath.focusRow())
        } else if (folderDialog.item) {
            folderDialog.item.open()
        } else {
            folderDialog.active = true
        }
    }

    function savePath() {
        const path = folderPath.text.trim()
        root.downloads.setDestination(path.startsWith("/") ? "file://" + path.split("/").map(encodeURIComponent).join(
                                                                 "/") : path)
    }

    function moveFocus(current, forward) {
        // Arrow navigation must include buttons even when the OS Tab chain skips them.
        const controls = [downloadButton, chooseFolderButton, resetFolderButton, folderPath, saveFolderButton]
        for (let index = 0; index < destinationChoices.count; ++index)
            controls.push(destinationChoices.itemAt(index))
        if (list.count > 0)
            controls.push(list)
        controls.push(downloadNowButton, pauseButton, resumeButton, cancelButton, retryButton, chooseVersionButton,
                      playButton, removeButton, cancelAllButton, removeEndedButton, closeButton)
        const available = controls.filter(control => control && control.visible && control.enabled)
        const index = available.indexOf(current)
        if (index >= 0)
            InputKeys.focus(available[index + (forward ? 1 : -1)])
    }

    function routeKey(key, phase, repeat) {
        if (InputKeys.isBack(key, false, false))
            return false
        if (confirming)
            return deletionDialog.item ? deletionDialog.item.routeKey(key, phase, repeat) : true
        const current = root.Window.window ? root.Window.window.activeFocusItem : null
        if (InputKeys.isAccept(key))
            return !InputKeys.isTextInputItem(current)
        if (!InputKeys.isDirection(key))
            return false
        if (InputKeys.isTextInputItem(current))
            return false
        if (phase !== "press")
            return true
        if (list.activeFocus && (key === Qt.Key_Up || key === Qt.Key_Down)) {
            const step = key === Qt.Key_Down ? 1 : -1
            let nextIndex = list.currentIndex + step
            if (rows[nextIndex] && rows[nextIndex].section)
                nextIndex += step
            if (nextIndex >= 0 && nextIndex < list.count) {
                list.currentIndex = nextIndex
                list.positionViewAtIndex(nextIndex, ListView.Contain)
                return true
            }
        }
        moveFocus(current, key === Qt.Key_Down || key === Qt.Key_Right)
        return true
    }

    function activate() {
        if (confirming) {
            if (deletionDialog.item)
                deletionDialog.item.activate()
            return
        }
        const current = root.Window.window ? root.Window.window.activeFocusItem : null
        if (list.activeFocus && list.currentItem)
            list.currentItem.activated()
        else if (current && typeof current.activate === "function")
            current.activate()
        else if (current && typeof current.clicked === "function")
            current.clicked()
    }

    function back() {
        if (confirming) {
            const asked = {
                "cancel": cancelButton,
                "delete": removeButton,
                "cancelAll": cancelAllButton,
                "removeEnded": removeEndedButton
            }[confirming]
            confirming = ""
            Qt.callLater(() => InputKeys.focus(asked))
        } else if (folderPath.editing) {
            Qt.inputMethod.hide()
            InputKeys.focus(chooseFolderButton)
            return true
        } else if (choosingAgain) {
            choosingAgain = false
            Qt.callLater(focusEntry)
        } else if (editingDestination) {
            destinationExpanded = false
            Qt.callLater(focusEntry)
        } else {
            root.downloads.close()
        }
        return true
    }

    onDismissed: back()
    onInputActiveChanged: if (inputActive)
                              Qt.callLater(focusEntry)
    onRowsChanged: Qt.callLater(syncRows)
    // A season's versions show once its episodes are counted.
    readonly property bool answerable: selecting && options.length > 0
    onAnswerableChanged: if (answerable)
                             Qt.callLater(function () {
                                 syncRows()
                                 focusEntry()
                             })
    onSelectingChanged: Qt.callLater(function () {
        syncRows()
        focusEntry()
    })
    onSelectedStateChanged: {
        const current = root.Window.window ? root.Window.window.activeFocusItem : null
        if (current === cancelButton || current === retryButton || current === playButton || current === pauseButton
                || current === resumeButton)
            Qt.callLater(focusJobAction)
    }
    Component.onCompleted: {
        syncRows()
        Qt.callLater(focusEntry)
    }

    AppText {
        objectName: "downloadsTitle"
        Layout.fillWidth: true
        text: root.editingDestination ? "Download folder" : root.selecting ? root.severalEpisodes ? "Download " + root.selectionTitle :
                                                                                                    "Download" :
                                                                                                    "Downloads"
        wrapMode: Text.WordWrap
        font.pixelSize: Metrics.titleSizePx
        font.weight: Font.DemiBold
    }

    SecondaryText {
        objectName: "downloadsSummary"
        Layout.fillWidth: true
        visible: text.length > 0
        text: root.editingDestination ? Platform.isWebOS
                                        ? "Choose a folder on a USB drive, such as /media/usb/Spool. Avoid the TV's own storage and check free space. Changes apply only to new downloads." :
                                          "Folder changes apply only to new downloads. Existing files stay where they are." :
                                          !root.downloads.enabled
                                          ? "Downloads are off. Enable Allow downloads in Settings → Downloads to save new files. Existing files remain available offline." :
                                            root.selecting ? root.severalEpisodes ? root.episodesText() :
                                                                                    "Choose the version to save. Converted versions are prepared by your server." :
                                                                                    root.listingAll
                                                                                    && root.downloads.jobs.length > 0
                                                                                    ? root.summary() : ""
        color: root.tooLarge ? Theme.errorText : Theme.textSecondary
        wrapMode: Text.WordWrap
    }

    SecondaryText {
        Layout.fillWidth: true
        visible: !!root.downloads.problem
        text: root.conciseError(root.downloads.problem)
        color: Theme.errorText
        wrapMode: Text.WordWrap
        maximumLineCount: 2
        elide: Text.ElideRight
        Accessible.name: text
    }

    SecondaryText {
        Layout.fillWidth: true
        visible: !root.downloads.mobile || root.destinationExpanded
        text: "Save new downloads to: " + root.downloads.destination
        wrapMode: Text.WrapAnywhere
        maximumLineCount: 2
        elide: Text.ElideMiddle
        Accessible.name: "Save new downloads to " + root.downloads.destination
    }

    SecondaryText {
        Layout.fillWidth: true
        visible: !root.editingDestination && root.selecting && root.options.length === 1
        text: visible ? String(root.options[0].label) : ""
        wrapMode: Text.WordWrap
    }

    ActionButton {
        id: downloadButton
        objectName: "startDownloadButton"
        visible: !root.editingDestination && root.selecting && root.options.length === 1
        text: !root.severalEpisodes ? "Download" : root.missingEpisodes === 1 ? "Download 1 episode" : "Download "
                                                                                + root.missingEpisodes + " episodes"
        kind: "primary"
        onClicked: root.choose(root.options[0])
    }

    SecondaryText {
        Layout.fillWidth: true
        visible: root.downloads.mobile && !root.downloads.canChooseFolder
        text: "Stored in Spool on this device."
        wrapMode: Text.WordWrap
    }

    Flow {
        Layout.fillWidth: true
        visible: root.folderControls
        spacing: Metrics.scaled(8)
        ActionButton {
            id: chooseFolderButton
            text: "Choose folder…"
            iconName: "folder"
            onClicked: root.chooseDestination()
        }
        ActionButton {
            id: resetFolderButton
            text: "Use default folder"
            onClicked: root.downloads.resetDestination()
        }
    }

    TextFieldRow {
        id: folderPath
        Layout.fillWidth: true
        visible: root.folderControls && root.destinationExpanded && Platform.isWebOS
        label: "Download folder path"
        placeholderText: "/media/usb/Spool"
        text: root.downloads.destination
        inputMethodHints: Qt.ImhUrlCharactersOnly | Qt.ImhNoPredictiveText
        onAccepted: root.savePath()
    }

    ActionButton {
        id: saveFolderButton
        visible: folderPath.visible
        text: "Use this folder"
        enabled: !!folderPath.text.trim()
        onClicked: root.savePath()
    }

    Repeater {
        id: destinationChoices
        model: root.folderControls && root.destinationExpanded && root.downloads.mobile
               ? root.downloads.destinationChoices : []
        delegate: ActionButton {
            required property var modelData
            Layout.fillWidth: true
            text: String(modelData.label)
            onClicked: root.downloads.setDestination(modelData.url)
        }
    }

    SecondaryText {
        Layout.fillWidth: true
        visible: root.destinationExpanded && root.downloads.mobile
        text: "Folder changes apply only to new downloads. App storage is removed when you uninstall Spool."
        wrapMode: Text.WordWrap
    }

    ListView {
        id: list
        objectName: "downloadsList"
        Layout.fillWidth: true
        Layout.fillHeight: true
        Layout.minimumHeight: 0
        Layout.preferredHeight: count > 0 ? (contentHeight > 0 ? contentHeight : count * Metrics.scaled(80) + Math.max(0,
                                                                                                                       count - 1)
                                                                 * spacing) : 0
        visible: downloadRows.count > 0 && (root.folderBrowsing || (!root.editingDestination && (!root.selecting
                                                                                                 || root.options.length
                                                                                                 > 1)))
        activeFocusOnTab: visible && count > 0
        clip: true
        focus: true
        keyNavigationEnabled: false
        model: downloadRows
        spacing: Metrics.scaled(8)
        currentIndex: 0

        // Ended jobs are removed in place and closing tears the list down:
        // neither may leave it a stale pending row.
        PendingRowGuard {}

        onCurrentIndexChanged: {
            const row = root.rows[currentIndex]
            if (!root.reconcilingRows && !root.selecting && row && !row.section)
                root.selectedJobId = row.id
        }
        delegate: MenuRow {
            id: downloadRow
            required property int index
            required property var record
            readonly property var modelData: record
            readonly property bool active: modelData.state === "preparing" || modelData.state === "downloading"
            readonly property bool unknown: active && (modelData.state === "preparing" || Number(modelData.total) <= 0)
            width: list.width
            rowHeight: Metrics.scaled(root.folderBrowsing ? 56 : root.selecting ? 76 : active ? 100 : 80)
            readonly property bool job: !root.folderBrowsing && !root.selecting
            section: job && modelData.section === true
            label: root.folderBrowsing || root.selecting ? String(modelData.label) : String(modelData.title)
            detail: root.folderBrowsing ? "" : root.selecting ? modelData.mode === "original" ? "Original file" :
                                                                                                "Converted by server" :
                                                                                                root.statusText(
                                                                                                    modelData)
            detailLines: job ? 3 : 1
            iconName: root.folderBrowsing ? "folder" : job ? DownloadStatus.icon(modelData) : "download"
            // A finger leaves no focus behind, and the buttons below act on
            // this row.
            highlighted: list.currentIndex === index && (list.activeFocus || (job && !Metrics.keyboardFocusActive))
            Accessible.name: section ? modelData.spoken : label
            Accessible.description: detail
            // Crossing the list to reach a button must not change which title
            // the button is for.
            onHovered: if (!job)
                           list.currentIndex = index
            onHeld: if (job)
                        root.selectRow(index)
            onActivated: {
                root.selectRow(index)
                if (root.folderBrowsing) {
                    folderPath.text = modelData.path
                    list.currentIndex = 0
                    Qt.callLater(() => InputKeys.focus(list))
                } else if (root.selecting) {
                    root.choose(modelData)
                } else {
                    root.selectedJobId = modelData.id
                    root.activateJob(modelData)
                }
            }
            TapHandler {
                enabled: downloadRow.job && !downloadRow.section
                acceptedButtons: Qt.RightButton
                onTapped: root.selectRow(downloadRow.index)
            }
            Rectangle {
                anchors.left: parent.left
                anchors.right: parent.right
                anchors.bottom: parent.bottom
                anchors.margins: Metrics.scaled(12)
                height: Metrics.scaled(4)
                radius: height / 2
                color: Theme.border
                visible: downloadRow.active && !downloadRow.unknown
                Accessible.role: Accessible.ProgressBar
                Accessible.name: root.statusText(downloadRow.modelData)
                Accessible.description: "Download progress"
                Rectangle {
                    width: parent.width * Math.max(0, Math.min(1, Number(downloadRow.modelData.received) / Math.max(1, Number(
                                                                                                                        downloadRow.modelData.total))))
                    height: parent.height
                    radius: parent.radius
                    color: Theme.accent
                }
            }
            BusySpinner {
                anchors.right: parent.right
                anchors.bottom: parent.bottom
                anchors.margins: Metrics.scaled(10)
                width: Metrics.scaled(18)
                height: width
                visible: downloadRow.unknown
                Accessible.role: Accessible.ProgressBar
                Accessible.name: root.statusText(downloadRow.modelData)
                running: visible && !Theme.reducedMotion
                color: Theme.textMuted
            }
        }
        ListScrollBar {
            anchors.top: parent.top
            anchors.right: parent.right
            anchors.bottom: parent.bottom
            flickable: list
        }
    }

    SecondaryText {
        Layout.fillWidth: true
        visible: !root.editingDestination && list.count === 0 && !root.severalEpisodes
        text: root.selecting ? "No download versions are available for this item." :
                               "Nothing downloaded yet. Open a film or an episode and press Download."
        wrapMode: Text.WordWrap
    }

    Flow {
        id: footerRow
        objectName: "downloadsFooter"
        Layout.fillWidth: true
        spacing: Metrics.scaled(8)
        ActionButton {
            id: downloadNowButton
            objectName: "downloadNowButton"
            visible: root.listing && root.selectedJob.waiting === "wifi"
            text: "Download now"
            onClicked: root.downloads.downloadNow(root.selectedJob.id)
        }
        ActionButton {
            id: pauseButton
            objectName: "pauseDownloadButton"
            visible: !root.editingDestination && !root.selecting && (root.activeJob || root.selectedJob.state
                                                                     === "queued")
            text: "Pause"
            onClicked: root.downloads.pause(root.selectedJob.id)
        }
        ActionButton {
            id: resumeButton
            objectName: "resumeDownloadButton"
            visible: root.downloads.enabled && !root.editingDestination && !root.selecting && root.selectedJob.state
                     === "paused"
            text: "Resume"
            onClicked: root.downloads.resume(root.selectedJob.id)
        }
        ActionButton {
            id: cancelButton
            objectName: "cancelDownloadButton"
            visible: !root.editingDestination && !root.selecting && root.pendingJob
            text: "Cancel download"
            onClicked: {
                if (Number(root.selectedJob.received) > 0)
                    root.confirm("cancel")
                else
                    root.downloads.cancel(root.selectedJob.id)
            }
        }
        ActionButton {
            id: retryButton
            visible: root.downloads.enabled && !root.editingDestination && !root.selecting && (root.selectedJob.state
                                                                                               === "failed"
                                                                                               || root.selectedJob.state
                                                                                               === "cancelled"
                                                                                               || root.selectedJob.missing
                                                                                               === "file")
            text: "Retry"
            onClicked: root.downloads.retry(root.selectedJob.id)
        }
        ActionButton {
            id: chooseVersionButton
            visible: root.downloads.enabled && !root.editingDestination && !root.selecting && !!root.itemId
                     && root.selectedJob.state === "failed"
            text: "Choose another version"
            onClicked: root.choosingAgain = true
        }
        ActionButton {
            id: playButton
            objectName: "downloadsPlayOffline"
            visible: !root.editingDestination && !root.selecting && root.selectedJob.state === "complete" &&
                     !root.selectedJob.missing
            text: "Play offline"
            iconName: "play_arrow"
            kind: "primary"
            onClicked: root.play(root.selectedJob)
        }
        ActionButton {
            id: removeButton
            objectName: "removeDownloadButton"
            visible: !root.editingDestination && !root.selecting && !!root.selectedJob.id && !root.pendingJob
            text: root.selectedJob.state === "complete" && root.selectedJob.missing !== "file" ? "Delete downloaded file" :
                                                                                                 "Remove"
            onClicked: {
                if (root.selectedJob.state === "complete" && root.selectedJob.missing !== "file") {
                    root.confirm("delete")
                } else {
                    root.downloads.remove(root.selectedJob.id)
                    Qt.callLater(root.focusEntry)
                }
            }
        }
        ActionButton {
            id: cancelAllButton
            objectName: "cancelAllDownloadsButton"
            visible: root.listingAll && root.unfinishedJobs.length > 1
            text: "Cancel all"
            onClicked: root.confirm("cancelAll")
        }
        ActionButton {
            id: removeEndedButton
            objectName: "removeFailedDownloadsButton"
            visible: root.listingAll && root.endedCount > 0
            text: "Remove failed"
            onClicked: root.confirm("removeEnded")
        }
        ActionButton {
            id: closeButton
            objectName: "closeDownloadsButton"
            text: root.editingDestination ? "Done" : "Close"
            onClicked: {
                if (root.editingDestination) {
                    root.destinationExpanded = false
                    Qt.callLater(root.focusEntry)
                } else {
                    root.downloads.close()
                }
            }
        }
    }

    Loader {
        id: folderDialog
        active: false
        source: active ? Qt.resolvedUrl("../pages/DesktopFolderDialog.qml") : ""
        onLoaded: {
            item.title = "Choose download folder"
            item.open()
        }
    }

    Connections {
        target: folderDialog.item
        function onFolderSelected(folder) {
            root.downloads.setDestination(folder)
            root.focusEntry()
        }
        function onDismissed() {
            root.focusEntry()
        }
    }

    Loader {
        id: deletionDialog
        objectName: "downloadsQuestion"
        parent: root
        anchors.fill: parent
        z: 10
        active: root.confirming !== ""
        sourceComponent: ConfirmationDialog {
            // Counted once: the list may move on while the question stands.
            readonly property string question: root.confirming
            readonly property int count: question === "cancelAll" ? root.unfinishedJobs.length : root.endedCount
            readonly property real received: question === "cancelAll" ? root.unfinishedJobs.reduce((sum, job) => sum
                                                                                                                 + Number(job.received),
            0) : Number(root.confirmedJob.received)
            title: ({
                        "cancel": "Cancel download?",
                        "delete": "Delete downloaded file?",
                        "cancelAll": "Cancel " + count + " downloads?",
                        "removeEnded": "Remove " + count + " failed " + (count === 1 ? "download" : "downloads")
                                       + " from the list?"
                    })[question] || ""
            message: question === "delete" ? "Delete “" + String(root.confirmedJob.title)
                                             + "” from this device? The server copy is not changed." : question
                                             === "removeEnded" ? "Downloaded files stay on this device." : received > 0
                                                                 ? Format.bytes(received)
                                                                   + " downloaded so far will be discarded." :
                                                                   "Nothing has been downloaded yet."
            confirmText: ({
                              "cancel": "Cancel download",
                              "delete": "Delete file",
                              "cancelAll": "Cancel all",
                              "removeEnded": "Remove"
                          })[question] || ""
            cancelText: question === "cancel" || question === "cancelAll" ? "Keep downloading" : "Cancel"
            destructive: true
            onAccepted: {
                const id = String(root.confirmedJob.id || "")
                root.confirming = ""
                if (question === "cancelAll")
                    root.downloads.cancelAll()
                else if (question === "removeEnded")
                    root.downloads.clearFinished()
                else if (question === "cancel")
                    root.downloads.cancel(id)
                else
                    root.downloads.remove(id)
                Qt.callLater(root.focusEntry)
            }
            onDismissed: root.back()
        }
    }
}
