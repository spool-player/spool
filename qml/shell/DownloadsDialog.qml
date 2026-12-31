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
    sheet: Metrics.sheetMenus
    sheetFills: rowMenus && list.visible

    signal signIn(string accountId)
    property var downloads: Downloads
    property var sources: Sources
    property var app: App
    property bool destinationExpanded: false
    property bool inputActive: true
    property bool choosingAgain: false
    property string selectedJobId: ""
    // What is being asked about: "", "pause", "cancel", "delete", "remove",
    // "cancelAll" or "removeEnded". The first four are about confirmedJob.
    property string confirming: ""
    property var confirmedJob: ({})
    // The title whose actions are open, on a phone.
    property string menuJobId: ""
    // A copy: every look into the service's own list converts it again.
    readonly property var jobs: Array.from(root.downloads.jobs)
    readonly property string itemId: root.downloads.selectionItemId
    readonly property var itemStatus: {
        void jobs
        return itemId ? root.downloads.statusFor(itemId, root.downloads.selectionCoveredItemIds) : ({})
    }
    readonly property bool selecting: root.downloads.enabled && !!itemId && (!itemStatus.id || choosingAgain)
    // One version choice applies to every file in the list.
    readonly property bool musicList: ["MusicAlbum", "Playlist"].includes(root.downloads.selectionAbout.type)
    readonly property var episodes: root.downloads.selectionEpisodes
    readonly property bool severalEpisodes: Object.keys(episodes).length > 0
    readonly property int missingEpisodes: Number(episodes.total || 0) - Number(episodes.present || 0)
    readonly property bool tooLarge: severalEpisodes && root.downloads.freeBytes >= 0 && Number(episodes.bytes)
                                     > root.downloads.freeBytes
    readonly property string selectionTitle: String(root.downloads.selectionAbout.title || "")
    readonly property var options: {
        if (!selecting || (severalEpisodes && missingEpisodes <= 0))
            return []
        const height = root.downloads.selectionAbout.videoHeight
        return root.sources.downloadOptions(itemId).filter(option => !(height > 0 && option.maxHeight > height))
    }
    readonly property var visibleJobs: itemId ? jobs.filter(job => job.itemId === itemId || job.id === itemStatus.id) :
                                                jobs
    readonly property var selectedJob: visibleJobs.find(job => job.id === selectedJobId) || visibleJobs[0] || ({})
    readonly property bool listing: !editingDestination && !selecting
    // Actions on the whole list, not on one title's own download.
    readonly property bool listingAll: listing && !itemId
    readonly property bool offersFolder: listingAll && !!downloads.lostNotice && !downloads.mobile && !Platform.isWebOS
    // A phone has no room for one title's buttons under the list of all.
    readonly property bool rowMenus: sheet && listingAll
    readonly property var unfinishedJobs: root.jobs.filter(DownloadStatus.unfinished)
    readonly property int pausedCount: unfinishedJobs.filter(job => job.state === "paused").length
    readonly property int endedCount: root.jobs.filter(DownloadStatus.ended).length
    readonly property int failedCount: root.jobs.filter(job => job.state === "failed" && !job.elsewhere).length
    readonly property var offered: listing ? DownloadStatus.offers(selectedJob, root.downloads.enabled) : []
    readonly property Item exitButton: sheet ? sheetCloseButton : closeButton
    readonly property string selectedState: String(selectedJob.state || "")
    readonly property bool folderControls: root.downloads.enabled && root.downloads.canChooseFolder && (
                                               !root.downloads.mobile || destinationExpanded)
    readonly property bool editingDestination: destinationExpanded && folderControls
    readonly property bool folderBrowsing: editingDestination && Platform.isWebOS
    readonly property string browsingPath: folderBrowsing ? folderPath.text : ""
    onBrowsingPathChanged: folderDelay.restart()
    Timer {
        id: folderDelay
        interval: 150
        onTriggered: if (root.folderBrowsing)
                         root.downloads.listFolder(root.browsingPath)
    }
    readonly property var rows: folderBrowsing ? root.downloads.folderEntries : selecting ? options :
                                                                                            DownloadStatus.grouped(
                                                                                                visibleJobs)

    property bool reconcilingRows: false

    ListModel {
        id: downloadRows
    }

    // Keep delegates and selection alive while byte counts change.
    // TODO(ui): each progress announcement walks every row, with a search along the list for each; count calls per
    // second during one download and touch only the row whose bytes changed.
    function syncRows() {
        const keepId = selectedJobId
        const previousIndex = list.currentIndex
        reconcilingRows = true
        let heading = ""
        for (let index = 0; index < rows.length; ++index) {
            if (rows[index].section)
                heading = rows[index].series
            // Under its series' name an episode does without it.
            const headed = !selecting && heading !== "" && rows[index].series === heading
            const rowKey = selecting ? "option:" + index : String(rows[index].id)
            let existing = index
            while (existing < downloadRows.count && downloadRows.get(existing).entryKey !== rowKey)
                ++existing
            if (existing === downloadRows.count)
                downloadRows.insert(index, {
                                        entryKey: rowKey,
                                        headed: headed,
                                        record: rows[index]
                                    })
            else {
                if (existing !== index)
                    downloadRows.move(existing, index, 1)
                downloadRows.setProperty(index, "headed", headed)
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
    function jobAction(job) {
        const phase = DownloadStatus.phase(job)
        if (job.elsewhere || phase === "removing")
            return ""
        if (job.waiting === "signIn")
            return "signIn"
        if (job.waiting === "credentials")
            return "unlock"
        if (phase === "paused")
            return "resume"
        if (phase === "failed" || job.state === "cancelled")
            return "retry"
        if (phase === "done" && !job.missing)
            return "play"
        return rowMenus ? "menu" : ""
    }

    function activateJob(job) {
        const action = jobAction(job)
        if (action === "menu")
            menuJobId = job.id
        else if (action)
            act(action, job)
    }

    // One of DownloadStatus.offers.
    function act(action, job) {
        // What is lost for good is asked about, when there is anything.
        if (action === "delete" || (action === "pause" && job.restarts) || (action === "remove" && job.missing
                                                                            === "drive") || ((action === "cancel"
                                                                                              || action === "remove")
                                                                                             && DownloadStatus.partial(
                                                                                                 job) > 0))
            confirm(action, job)
        else if (action === "signIn")
            root.signIn(job.accountId)
        else if (action === "now")
            root.downloads.downloadNow(job.id)
        else if (action === "play")
            play(job)
        else
            root.downloads[action](job.id)
    }

    function play(job) {
        const offlineId = root.downloads.offlineItemId(job.id)
        if (offlineId) {
            root.downloads.close()
            root.app.playItemId(offlineId)
        }
    }

    function confirm(question, job) {
        confirmedJob = job || {}
        confirming = question
    }

    function summary() {
        const running = unfinishedJobs.filter(job => job.state === "preparing" || job.state === "downloading").length
        const waiting = unfinishedJobs.filter(job => job.state === "queued").length
        const kept = jobs.filter(job => DownloadStatus.phase(job) === "done" && !job.missing).reduce((sum, job) => sum
                                                                                                                   + Number(job.received),
        0)
        return [running > 0 ? qsTr("%n downloading", "", running) : "", waiting > 0 ? qsTr("%n waiting", "", waiting) : "",
                kept > 0 ? qsTr("%1 on this device").arg(Format.bytes(kept)) : "", root.downloads.freeBytes >= 0 ? qsTr(
                                                                                                                       "%1 free").arg(
                                                                                                                       Format.bytes(
                                                                                                                           root.downloads.freeBytes)) :
                                                                                                                   ""].filter(
                    Boolean).join(" · ")
    }

    // "12 episodes · 2 already in Downloads · about 14.2 GB · 31.0 GB free"
    function episodesText() {
        if (episodes.loading)
            return musicList ? qsTr("Counting items…") : qsTr("Counting episodes…")
        if (episodes.failed)
            return musicList ? qsTr("Spool could not load this list. Check the connection and try again.") : qsTr(
                                   "Spool could not list these episodes. Check the connection and try again.")
        const total = Number(episodes.total)
        const present = Number(episodes.present)
        const bytes = Number(episodes.bytes)
        const free = root.downloads.freeBytes
        if (tooLarge)
            return qsTr("The original files need about %1. %2 free.").arg(Format.bytes(bytes)).arg(Format.bytes(free))
        return [musicList ? qsTr("%n items", "", total) : qsTr("%n episodes", "", total), present > 0 ? qsTr(
                                                                                                            "%n already in Downloads",
                                                                                                            "", present) :
                                                                                                        "", bytes > 0
                ? qsTr("originals about %1").arg(Format.bytes(bytes)) : "", free >= 0 ? qsTr("%1 free").arg(Format.bytes(
                                                                                                                free)) : ""].filter(
                    Boolean).join(" · ")
    }

    property var pendingDownload: null

    function choose(option) {
        if (downloads.askDestination) {
            pendingDownload = option
            confirming = "destination"
            return
        }
        startDownload(option)
    }

    function answerDestination(folder) {
        confirming = ""
        downloads.answerDestination(folder)
    }

    Connections {
        target: root.downloads
        function onDestinationChosen() {
            const option = root.pendingDownload
            root.pendingDownload = null
            if (option)
                root.startDownload(option)
        }
    }

    function startDownload(option) {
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

    function optionSize(option) {
        if (severalEpisodes)
            return ""
        const about = downloads.selectionAbout
        if (option.mode === "original")
            return about.size > 0 ? Format.bytes(about.size) : ""
        const bytes = Number(about.runtimeTicks) / 10000000 * Number(option.maxBitrate) / 8
        return bytes > 0 ? qsTr("about %1").arg(Format.bytes(bytes)) : ""
    }

    function statusText(job) {
        const received = Format.bytes(job.received)
        if (job.elsewhere)
            return DownloadStatus.waiting(job)
        switch (job.state) {
        case "removing":
            return DownloadStatus.label(job)
        case "queued":
            return DownloadStatus.waiting(job) || qsTr("Waiting")
        case "paused":
            if (job.error)
                return conciseError(job.error)
            if (job.restarts)
                return qsTr("Paused · %1").arg(DownloadStatus.restartNotice())
            return Number(job.total) > 0 ? qsTr("Paused · %1 of %2").arg(received).arg(Format.bytes(job.total)) : qsTr(
                                               "Paused · %1 received").arg(received)
        case "preparing":
            return DownloadStatus.waiting(job) || qsTr("Preparing…")
        case "downloading":
            if (Number(job.total) > 0)
                return qsTr("%1% · %2 of %3").arg(DownloadStatus.percent(job)).arg(received).arg(Format.bytes(
                                                                                                     job.total))

            if (Number(job.estimated) > 0)
                return qsTr("%1% · %2 of about %3").arg(DownloadStatus.percent(job)).arg(received).arg(Format.bytes(
                                                                                                           job.estimated))
            return qsTr("%1 received · Downloading…").arg(received)
        case "complete":
            return job.missing === "drive" ? conciseError(job.error) : job.missing ? qsTr("Failed · %1").arg(conciseError(
                                                                                                                 job.error)) :
                                                                                     qsTr("Downloaded · %1").arg(
                                                                                         received)
        case "failed":
            return job.error ? qsTr("Failed · %1").arg(conciseError(job.error)) : qsTr("Failed")
        case "cancelled":
            return qsTr("Cancelled")
        default:
            return ""
        }
    }

    function focusInitial() {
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
            InputKeys.focus(exitButton)
        }
    }

    function focusAfterRemoval() {
        if (!confirming)
            focusInitial()
    }

    function focusJobAction() {
        if (!inputActive)
            return
        InputKeys.focus([signInButton, unlockButton, pauseButton, resumeButton, cancelButton, playButton,
                         retryButton].find(button => button.visible) || exitButton)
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

    function folderUrl(path) {
        return path.startsWith("/") ? "file://" + path.split("/").map(encodeURIComponent).join("/") : path
    }

    function savePath() {
        root.downloads.setDestination(folderUrl(folderPath.text.trim()))
    }

    function moveFocus(current, forward) {
        // Arrow navigation must include buttons even when the OS Tab chain skips them.
        const controls = [downloadButton, chooseFolderButton, resetFolderButton, folderPath, saveFolderButton]
        for (let index = 0; index < destinationChoices.count; ++index)
            controls.push(destinationChoices.itemAt(index))
        if (list.count > 0)
            controls.push(list)
        controls.push(signInButton, unlockButton, downloadNowButton, pauseButton, resumeButton, cancelButton,
                      retryButton, keepButton, chooseVersionButton, playButton, removeButton, resumeAllButton,
                      cancelAllButton, retryAllButton, removeEndedButton, openFolderButton, exitButton)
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
        if (rowMenu.item)
            return rowMenu.item.routeKey(key, phase, repeat)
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
        if (rowMenus && list.activeFocus && key === Qt.Key_Right) {
            menuJobId = selectedJobId
            return true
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
        if (rowMenu.item) {
            rowMenu.item.activate()
            return
        }
        const current = InputKeys.focusedChild(root)
        if (list.activeFocus && list.currentItem)
            list.currentItem.activated()
        else if (current && typeof current.activate === "function")
            current.activate()
        else if (current && typeof current.clicked === "function")
            current.clicked()
    }

    function back() {
        if (confirming === "destination") {
            answerDestination(false)
        } else if (confirming) {
            const asked = {
                "pause": pauseButton,
                "cancel": cancelButton,
                "delete": removeButton,
                "remove": removeButton,
                "cancelAll": cancelAllButton,
                "removeEnded": removeEndedButton
            }[confirming]
            confirming = ""
            Qt.callLater(() => InputKeys.focus(asked.visible ? asked : list))
        } else if (rowMenu.item) {
            menuJobId = ""
            Qt.callLater(() => InputKeys.focus(list))
        } else if (folderPath.editing) {
            Qt.inputMethod.hide()
            InputKeys.focus(chooseFolderButton)
            return true
        } else if (choosingAgain) {
            choosingAgain = false
            Qt.callLater(focusInitial)
        } else if (editingDestination) {
            destinationExpanded = false
            Qt.callLater(focusInitial)
        } else {
            root.downloads.close()
        }
        return true
    }

    // Beside rows sized for a phone, the system's own text size is too large.
    component Note: SecondaryText {
        Binding on font.pixelSize {
            when: Metrics.mobileLayout
            value: Metrics.metaSizePx + Metrics.scaled(1)
        }
    }

    onDismissed: back()
    onInputActiveChanged: if (inputActive)
                              Qt.callLater(focusInitial)
    onRowsChanged: Qt.callLater(syncRows)
    // A season's versions show once its episodes are counted.
    readonly property bool answerable: selecting && options.length > 0
    onAnswerableChanged: if (answerable)
                             Qt.callLater(function () {
                                 syncRows()
                                 focusInitial()
                             })
    onSelectingChanged: Qt.callLater(function () {
        syncRows()
        focusInitial()
    })
    onSelectedStateChanged: {
        const current = root.Window.window ? root.Window.window.activeFocusItem : null
        if (current === signInButton || current === unlockButton || current === cancelButton || current === retryButton
                || current === keepButton || current === playButton || current === pauseButton || current
                === resumeButton)

            Qt.callLater(focusJobAction)
    }
    Component.onCompleted: {
        syncRows()
        Qt.callLater(focusInitial)
    }

    RowLayout {
        Layout.fillWidth: true
        AppText {
            objectName: "downloadsTitle"
            Layout.fillWidth: true
            text: root.editingDestination ? qsTr("Download folder") : !root.selecting ? qsTr("Downloads") : root.severalEpisodes
                                                                                        ? qsTr("Download %1").arg(
                                                                                              root.selectionTitle) :
                                                                                          qsTr("Download")
            wrapMode: Text.WordWrap
            font.pixelSize: Metrics.titleSizePx
            font.weight: Font.DemiBold
        }
        IconButton {
            id: sheetCloseButton
            objectName: "closeDownloadsSheet"
            visible: root.sheet
            iconName: "close"
            accessibleName: root.editingDestination ? qsTr("Done") : qsTr("Close")
            chromeless: true
            onClicked: root.back()
        }
    }

    Note {
        objectName: "downloadsSummary"
        Layout.fillWidth: true
        visible: text.length > 0
        text: root.editingDestination ? Platform.isWebOS ? qsTr("USB drives work only if this TV lets apps see them.") :
                                                           qsTr("Folder changes apply only to new downloads. Existing files stay where they are.") :
                                                           !root.downloads.enabled ? qsTr(
                                                                                         "Downloads are off. Enable Allow downloads in Settings → Downloads to save new files. Existing files remain available offline.") :
                                                                                     root.selecting
                                                                                     ? root.severalEpisodes
                                                                                       ? root.episodesText() : qsTr(
                                                                                             "Choose the version to save. Converted versions are prepared by your server.") :
                                                                                         root.listingAll
                                                                                         && root.jobs.length > 0
                                                                                         ? root.summary() : ""
        color: root.tooLarge ? Theme.errorText : Theme.textSecondary
        wrapMode: Text.WordWrap
    }

    Note {
        Layout.fillWidth: true
        visible: !!root.downloads.problem
        text: root.conciseError(root.downloads.problem)
        color: Theme.errorText
        wrapMode: Text.WordWrap
        maximumLineCount: 2
        elide: Text.ElideRight
        Accessible.name: text
    }

    Note {
        Layout.fillWidth: true
        visible: !root.downloads.mobile || root.destinationExpanded
        text: qsTr("Save new downloads to: %1").arg(root.downloads.mobile ? root.downloads.folderLabel :
                                                                            root.downloads.destination)
        wrapMode: Text.WrapAnywhere
        maximumLineCount: 2
        elide: Text.ElideMiddle
        Accessible.name: qsTr("Save new downloads to %1").arg(root.downloads.mobile ? root.downloads.folderLabel :
                                                                                      root.downloads.destination)
    }

    Note {
        Layout.fillWidth: true
        visible: !root.editingDestination && root.selecting && root.options.length === 1
        text: visible ? [root.options[0].label, root.optionSize(root.options[0])].filter(Boolean).join(" · ") : ""
        wrapMode: Text.WordWrap
    }

    ActionButton {
        id: downloadButton
        objectName: "startDownloadButton"
        visible: !root.editingDestination && root.selecting && root.options.length === 1
        text: !root.severalEpisodes ? qsTr("Download") : root.musicList ? qsTr("Download %n items", "",
                                                                               root.missingEpisodes) : qsTr(
                                                                              "Download %n episodes", "",
                                                                              root.missingEpisodes)
        kind: "primary"
        onClicked: root.choose(root.options[0])
    }

    Note {
        Layout.fillWidth: true
        visible: root.downloads.mobile && !root.downloads.canChooseFolder && !Platform.isTV
        text: qsTr("Stored in Spool on this device.")
        wrapMode: Text.WordWrap
    }

    Flow {
        Layout.fillWidth: true
        visible: root.folderControls
        spacing: Metrics.scaled(8)
        ActionButton {
            id: chooseFolderButton
            // As in OptionPickerDialog.
            readonly property bool activatesOnRelease: true
            text: root.downloads.mobile ? qsTr("Use a folder") : qsTr("Choose folder…")
            iconName: "folder"
            onClicked: root.chooseDestination()
        }
        ActionButton {
            id: resetFolderButton
            text: root.downloads.mobile ? qsTr("Keep in Spool") : qsTr("Use default folder")
            onClicked: root.downloads.resetDestination()
        }
    }

    TextFieldRow {
        id: folderPath
        objectName: "downloadFolderPath"
        Layout.fillWidth: true
        visible: root.folderControls && root.destinationExpanded && Platform.isWebOS
        label: qsTr("Download folder path")
        placeholderText: "/tmp/usb/sda/sda1"
        text: root.downloads.destination
        inputMethodHints: Qt.ImhUrlCharactersOnly | Qt.ImhNoPredictiveText
        onAccepted: root.savePath()
    }

    ActionButton {
        id: saveFolderButton
        visible: folderPath.visible
        text: qsTr("Use this folder")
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

    Note {
        Layout.fillWidth: true
        visible: root.destinationExpanded && root.downloads.mobile
        text: qsTr("Where new downloads are saved. Downloads kept in Spool are removed with the app.")
        wrapMode: Text.WordWrap
    }

    ListView {
        id: list
        ReaderView {
            content: list.contentItem
        }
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
            required property bool headed
            required property var record
            readonly property var modelData: record
            readonly property bool activatesOnRelease: job
            holdKey: job ? InputKeys.actionKey(null, "menu", true, modelData.id) : undefined
            function activationKey() {
                if (!job)
                    return InputKeys.actionKey(modelData, [modelData.mode, modelData.path, modelData.label], actionable,
                                               root.itemId)
                return InputKeys.actionKey(null, root.jobAction(modelData), true, modelData.id)
            }
            readonly property bool active: !modelData.elsewhere && (modelData.state === "preparing" || modelData.state
                                                                    === "downloading")
            readonly property bool unknown: active && (modelData.state === "preparing" || DownloadStatus.percent(
                                                           modelData) < 0)
            // The button beside the row is not part of it: each has its own taps.
            width: list.width - (root.rowMenus && !section ? rowMenuButton.width : 0)
            rowHeight: Metrics.scaled(root.folderBrowsing ? 56 : root.selecting ? 76 : active ? 100 : 80)
            readonly property bool job: !root.folderBrowsing && !root.selecting
            section: job && modelData.section === true
            label: root.folderBrowsing || root.selecting ? String(modelData.label) : String(headed && modelData.titleInSeries
                                                                                            || modelData.title)
            detail: job ? root.statusText(modelData) : root.selecting ? root.optionSize(modelData) : ""
            detailLines: job ? 3 : 1
            iconName: root.folderBrowsing ? "folder" : job ? DownloadStatus.icon(modelData) : "download"
            // A finger leaves no focus behind, and the buttons below act on
            // this row.
            highlighted: list.currentIndex === index && list.activeFocus
            selectionShown: Metrics.keyboardFocusActive ? highlighted : list.currentIndex === index && job &&
                                                          !root.rowMenus
            Accessible.name: section ? modelData.spoken : label
            Accessible.description: !detail && root.selecting && modelData.mode === "original" ? qsTr("Original file") :
                                                                                                 detail

            // Crossing the list to reach a button must not change which title
            // the button is for.
            onHovered: if (!job)
                           list.currentIndex = index
            onHeld: if (job) {
                        root.selectRow(index)
                        if (root.rowMenus)
                            root.menuJobId = modelData.id
                    }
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
            IconButton {
                id: rowMenuButton
                function activationKey() {
                    return downloadRow.holdKey
                }
                Accessible.ignored: !visible
                objectName: "downloadRowMenuButton"
                x: parent.width
                height: parent.height
                visible: root.rowMenus && !downloadRow.section
                iconName: "more_vert"
                accessibleName: qsTr("More for %1").arg(downloadRow.label)
                chromeless: true
                focusOnClick: false
                onClicked: root.menuJobId = downloadRow.modelData.id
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
                Accessible.ignored: !visible
                Accessible.role: Accessible.ProgressBar
                Accessible.name: root.statusText(downloadRow.modelData)
                Accessible.description: qsTr("Download progress")
                Rectangle {
                    width: parent.width * Math.max(0, DownloadStatus.percent(downloadRow.modelData)) / 100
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
                Accessible.ignored: !visible
                Accessible.role: Accessible.ProgressBar
                Accessible.name: root.statusText(downloadRow.modelData)
                running: visible && !Theme.reducedMotion
                color: Theme.textMuted
            }
        }
        ListScrollBar {
            // Its strip would take the taps meant for the buttons beside the rows.
            interactive: !root.rowMenus
            anchors.top: parent.top
            anchors.right: parent.right
            anchors.bottom: parent.bottom
            flickable: list
        }

        TouchScroll {
            view: list
        }
    }

    Note {
        objectName: "downloadsEmptyNote"
        Layout.fillWidth: true
        visible: !root.editingDestination && list.count === 0 && !root.severalEpisodes
        text: root.selecting ? qsTr("No download versions are available for this item.") : root.downloads.lostNotice || (
                                   root.downloads.elsewhere ? qsTr("Downloads are managed in your other Spool window.") :
                                                              qsTr("Nothing downloaded yet. Open a film or an episode and press Download."))
        wrapMode: Text.WordWrap
    }

    Flow {
        id: footerRow
        objectName: "downloadsFooter"
        Layout.fillWidth: true
        visible: !root.rowMenus || root.unfinishedJobs.length > 1 || root.endedCount > 0 || root.offersFolder
        spacing: Metrics.scaled(8)
        JobButton {
            id: signInButton
            objectName: "signInDownloadButton"
            action: "signIn"
        }
        JobButton {
            id: unlockButton
            objectName: "unlockDownloadButton"
            action: "unlock"
        }
        JobButton {
            id: downloadNowButton
            objectName: "downloadNowButton"
            action: "now"
            onClicked: Qt.callLater(root.focusJobAction)
        }
        JobButton {
            id: pauseButton
            objectName: "pauseDownloadButton"
            action: "pause"
        }
        JobButton {
            id: resumeButton
            objectName: "resumeDownloadButton"
            action: "resume"
        }
        JobButton {
            id: cancelButton
            objectName: "cancelDownloadButton"
            action: "cancel"
        }
        JobButton {
            id: retryButton
            action: "retry"
        }
        JobButton {
            id: keepButton
            objectName: "keepDownloadButton"
            action: "keep"
        }
        ActionButton {
            id: chooseVersionButton
            visible: root.downloads.enabled && root.listing && !!root.itemId && root.selectedJob.state === "failed"
            text: qsTr("Choose another version")
            onClicked: root.choosingAgain = true
        }
        JobButton {
            id: playButton
            objectName: "downloadsPlayOffline"
            action: "play"
            iconName: "play_arrow"
            kind: "primary"
        }
        JobButton {
            id: removeButton
            objectName: "removeDownloadButton"
            action: root.offered.includes("remove") ? "remove" : "delete"
            onClicked: Qt.callLater(root.focusAfterRemoval)
        }
        ActionButton {
            id: resumeAllButton
            objectName: "resumeAllDownloadsButton"
            visible: root.listingAll && root.downloads.enabled && root.pausedCount > 1
            text: qsTr("Resume all")
            onClicked: {
                root.downloads.resumeAll()
                Qt.callLater(root.focusInitial)
            }
        }
        ActionButton {
            id: cancelAllButton
            objectName: "cancelAllDownloadsButton"
            visible: root.listingAll && root.unfinishedJobs.length > 1
            text: qsTr("Cancel all")
            onClicked: root.confirm("cancelAll", null)
        }
        ActionButton {
            id: retryAllButton
            objectName: "retryAllDownloadsButton"
            visible: root.listingAll && root.downloads.enabled && root.failedCount > 1
            text: qsTr("Try all again")
            onClicked: {
                root.downloads.retryAll()
                Qt.callLater(root.focusInitial)
            }
        }
        ActionButton {
            id: removeEndedButton
            objectName: "removeFailedDownloadsButton"
            visible: root.listingAll && root.endedCount > 0
            text: qsTr("Remove failed")
            onClicked: root.confirm("removeEnded", null)
        }
        ActionButton {
            id: openFolderButton
            objectName: "openDownloadFolderButton"
            visible: root.offersFolder
            text: qsTr("Open folder")
            onClicked: Qt.openUrlExternally(root.folderUrl(root.downloads.destination))
        }
        ActionButton {
            id: closeButton
            objectName: "closeDownloadsButton"
            visible: !root.sheet
            text: root.editingDestination ? qsTr("Done") : qsTr("Close")
            onClicked: {
                if (root.editingDestination) {
                    root.destinationExpanded = false
                    Qt.callLater(root.focusInitial)
                } else {
                    root.downloads.close()
                }
            }
        }
    }
    component JobButton: ActionButton {
        required property string action
        function activationKey() {
            return InputKeys.actionKey(root.selectedJob, action, visible && enabled, root.selectedJob.id)
        }
        visible: !root.rowMenus && root.offered.includes(action)
        text: DownloadStatus.actionInfo(action).label
        onClicked: root.act(action, root.selectedJob)
    }

    Loader {
        id: rowMenu
        // Without a size of its own: the sheet has one.
        objectName: "downloadRowMenu"
        parent: root
        readonly property var job: root.jobs.find(job => job.id === root.menuJobId)
        active: root.rowMenus && !!job
        onActiveChanged: if (!active)
                             Qt.callLater(() => root.menuJobId = "")
        sourceComponent: DownloadActionsSheet {
            title: rowMenu.job ? String(rowMenu.job.title) : ""
            offered: rowMenu.job ? DownloadStatus.offers(rowMenu.job, root.downloads.enabled).join(",") : ""
            onChosen: action => {
                const job = rowMenu.job
                root.menuJobId = ""
                root.act(action, job)
            }
            onSheetDismissed: root.back()
        }
    }

    Loader {
        id: folderDialog
        active: false
        source: active ? Qt.resolvedUrl("../pages/DesktopFolderDialog.qml") : ""
        onLoaded: {
            item.title = qsTr("Choose download folder")
            item.open()
        }
    }

    Connections {
        target: folderDialog.item
        function onFolderSelected(folder) {
            root.downloads.setDestination(folder)
            root.focusInitial()
        }
        function onDismissed() {
            root.focusInitial()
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
            // The count and the size follow the list while the question stands.
            readonly property string question: root.confirming
            readonly property var asked: question === "cancelAll" ? root.unfinishedJobs : question === "removeEnded"
                                                                    ? root.jobs.filter(DownloadStatus.ended) :
                                                                      root.jobs.filter(job => job.id
                                                                                              === root.confirmedJob.id)
            readonly property int count: asked.length
            readonly property bool listOnly: question === "remove" && root.confirmedJob.missing === "drive"
            readonly property var unavailable: {
                if (question !== "removeEnded")
                    return []
                return asked.filter(job => job.missing === "drive").map(job => job.id)
            }
            readonly property real partial: {
                const discarded = asked.filter(job => !unavailable.includes(job.id))
                return discarded.reduce((sum, job) => sum + DownloadStatus.partial(job), 0)
            }
            readonly property string loss: partial > 0 ? qsTr("%1 downloaded so far will be discarded.").arg(Format.bytes(
                                                                                                                 partial)) :
                                                         ""
            readonly property bool destination: question === "destination"
            focusConfirm: destination
            title: ({
                        "destination": qsTr("Where should downloads go?"),
                        "pause": qsTr("Pause download?"),
                        "cancel": qsTr("Cancel download?"),
                        "delete": qsTr("Delete downloaded file?"),
                        "remove": qsTr("Remove this download?"),
                        "cancelAll": qsTr("Cancel %n downloads?", "", count),
                        "removeEnded": qsTr("Remove %n failed downloads from the list?", "", count)
                    })[question] || ""
            message: {
                if (destination)
                    return qsTr("Use a folder only if other apps or a computer should open them too.")
                if (question === "pause")
                    return DownloadStatus.restartNotice()
                if (listOnly)
                    return qsTr(
                                "Only the list entry will be removed. The file will stay on the drive if it reconnects.")
                if (question === "delete")
                    return qsTr("Delete “%1” from this device? The server copy is not changed.").arg(String(
                                                                                                         root.confirmedJob.title))
                if (question === "removeEnded") {
                    const kept = unavailable.length ? qsTr(
                                                          "Only list entries will be removed for disconnected drives. The files will stay on those drives.") :
                                                      qsTr("Downloaded files stay on this device.")
                    return [loss, kept].filter(Boolean).join(" ")
                }
                return loss || qsTr("Nothing has been downloaded yet.")
            }
            confirmText: ({
                              "destination": qsTr("Keep in Spool"),
                              "pause": qsTr("Pause"),
                              "cancel": qsTr("Cancel download"),
                              "delete": qsTr("Delete file"),
                              "remove": qsTr("Remove"),
                              "cancelAll": qsTr("Cancel all"),
                              "removeEnded": qsTr("Remove")
                          })[question] || ""
            alternativeText: destination ? qsTr("Use a folder") : ""
            onAlternativeChosen: root.answerDestination(true)
            cancelText: destination ? "" : ["pause", "cancel", "cancelAll"].includes(question) ? qsTr(
                                                                                                     "Keep downloading") :
                                                                                                 qsTr("Cancel")
            destructive: !destination && question !== "pause"
            onAccepted: {
                if (destination) {
                    root.answerDestination(false)
                    return
                }
                const id = String(root.confirmedJob.id || "")
                const keepFile = listOnly
                const keepFiles = unavailable
                root.confirming = ""
                if (question === "cancelAll")
                    root.downloads.cancelAll()
                else if (question === "removeEnded")
                    root.downloads.clearFinished(keepFiles)
                else if (question === "pause")
                    root.downloads.pause(id)
                else if (question === "cancel")
                    root.downloads.cancel(id)
                else
                    root.downloads.remove(id, keepFile)
                Qt.callLater(root.focusInitial)
            }
            onDismissed: root.back()
        }
    }
}
