pragma ComponentBehavior: Bound

import QtQuick
import QtQuick.Layouts
import QtQuick.Dialogs
import Spool
import "../theme"
import "../primitives"

FocusScope {
    id: root

    property var shell
    readonly property bool contentReady: true
    readonly property Item backButton: header.backButton
    property var settingsController: Settings
    property var syncController: SettingsSync
    property string output: settingsController.currentAudioFilterOutput
    property bool choosingOutput: false
    property bool showingLibrary: false
    property int stepField: -1
    property int stepIndex: -1
    property var steps: []
    readonly property var library: settingsController.audioFilters
    readonly property var stack: {
        // Reading the library binds this call to the same change notification.
        return library ? settingsController.audioFilterStack(output) : []
    }
    readonly property var visibleFilters: showingLibrary ? library : stack
    readonly property string outputLabel: settingsController.audioFilterOutputs[output] || qsTr("Default output chains")
    readonly property bool hasOutputStack: library && settingsController.hasAudioFilterStack(output)
    property string selectedId: ""
    readonly property int selectedIndex: visibleFilters.findIndex(filter => filter.id === selectedId)
    readonly property var selected: selectedIndex < 0 ? null : visibleFilters[selectedIndex]
    property bool removing: false
    property var draft: null
    property var filterPreview: null
    property string issue: ""
    property string shareMode: ""
    property bool showingCatalog: false
    // Share to catalog: choose what the chain is for, then review and consent.
    property bool submitting: false
    property var submission: null
    property bool submissionConsent: false
    readonly property var uses: [
        {
            use: "night",
            label: qsTr("Night mode")
        },
        {
            use: "speaker-eq",
            label: qsTr("Speaker EQ")
        },
        {
            use: "headphones",
            label: qsTr("Headphones")
        },
        {
            use: "dialogue",
            label: qsTr("Dialogue")
        },
        {
            use: "loudness",
            label: qsTr("Loudness")
        },
        {
            use: "other",
            label: qsTr("Other")
        }
    ]
    property string shareStatus: ""
    readonly property bool fileDialogsAvailable: !Platform.isTV
    readonly property string title: {
        if (filterPreview)
            return filterPreview.name
        if (shareMode === "share")
            return qsTr("Share audio filter")
        if (shareMode === "code")
            return qsTr("Import audio filter")
        if (submitting)
            return qsTr("Share to the Spool catalog")
        if (showingCatalog)
            return qsTr("Audio filter catalog")
        if (stepField >= 0)
            return qsTr("Reorder filter steps")
        if (draft)
            return draft.id.length ? qsTr("Edit audio filter") : qsTr("New audio filter")
        if (removing && selected)
            return qsTr("Remove %1?").arg(selected.name)
        if (selected)
            return selected.name
        if (choosingOutput)
            return qsTr("Output chains")
        return showingLibrary ? qsTr("Chain library") : qsTr("Audio filters")
    }
    readonly property var fields: [
        {
            key: "name",
            label: qsTr("Name")
        },
        {
            key: "description",
            label: qsTr("Description")
        },
        {
            key: "author",
            label: qsTr("Author")
        },
        {
            key: "version",
            label: qsTr("Version")
        },
        {
            key: "tags",
            label: qsTr("Tags, separated by commas")
        },
        {
            key: "chain",
            label: qsTr("Audio chain"),
            hint: "equalizer=f=1000:t=q:w=1:g=-3"
        },
        {
            key: "finalizer",
            label: qsTr("Finalizer chain"),
            hint: qsTr("Optional, runs after all main chains")
        }
    ]
    readonly property var rows: {
        if (stepField >= 0)
            return stepRows()
        if (choosingOutput)
            return outputRows()
        if (submitting && !submission) {
            const choices = uses.map(entry => ({
                action: "submitUse",
                use: entry.use,
                label: entry.label
            }))
            return choices
        }
        if (showingCatalog) {
            const catalog = settingsController.audioFilterCatalog.map(filter => ({
                action: "catalogImport",
                filter: filter,
                label: filter.name,
                checked: filter.libraryState === "installed",
                detail: [useLabel(filter.use), filter.author, libraryStateLabel(filter.libraryState)].filter(Boolean).join(
                    " · ")
            }))
            return catalog
        }
        if (removing)
            return [
                        {
                            action: "cancelRemove",
                            label: qsTr("Cancel")
                        },
                        {
                            action: "remove",
                            label: qsTr("Remove filter")
                        }
                    ]
        if (selected) {
            const actions = [
                      {
                          action: "enable",
                          label: showingLibrary ? qsTr("Add to output chains") : selected.enabled ? qsTr(
                                                                                                        "Disable chain") :
                                                                                                    qsTr("Enable chain"),
                          actionable: !showingLibrary || !stack.some(filter => filter.id === selected.id)
                      },
                      {
                          action: "star",
                          label: selected.starred ? qsTr("Remove star") : qsTr("Star filter")
                      },
                      {
                          action: "edit",
                          label: qsTr("Edit filter")
                      },
                      {
                          action: "share",
                          label: qsTr("Share filter")
                      },
                      {
                          action: "submit",
                          label: qsTr("Share to the Spool catalog…")
                      },
                      {
                          action: showingLibrary ? "confirmRemove" : "removeFromStack",
                          label: showingLibrary ? qsTr("Delete chain from library…") : qsTr("Remove from output chains")
                      }
                  ]
            if (!showingLibrary)
                actions.splice(2, 0, {
                                   action: "up",
                                   label: qsTr("Move chain up"),
                                   actionable: selectedIndex > 0
                               }, {
                                   action: "down",
                                   label: qsTr("Move chain down"),
                                   actionable: selectedIndex + 1 < stack.length
                               })
            return actions
        }
        const filters = visibleFilters.map(filter => ({
            action: "select",
            id: filter.id,
            label: filter.name,
            mark: filter.starred ? "star" : "",
            value: showingLibrary ? "" : filter.enabled ? qsTr("On") : qsTr("Off"),
            detail: filter.syncNote || qsTranslate("AudioFilters", filter.description || "")
        }))
        if (!showingLibrary) {
            filters.unshift({
                                action: "outputs",
                                label: qsTr("Choose output"),
                                detail: outputLabel
                            })
            if (output.length)
                filters.push({
                                 action: "toggleStack",
                                 label: hasOutputStack ? qsTr("Use default chains for this output") : qsTr(
                                                             "Customize this output’s chains")
                             })
            filters.push({
                             action: "library",
                             label: qsTr("Open chain library")
                         })
            return filters
        }
        filters.push({
                         action: "add",
                         label: qsTr("New filter"),
                         heading: qsTr("Add a filter")
                     })
        filters.push({
                         action: "code",
                         label: qsTr("Import share code or link")
                     })
        if (fileDialogsAvailable)
            filters.push({
                             action: "importFile",
                             label: qsTr("Import filter file")
                         })
        filters.push({
                         action: "catalog",
                         label: qsTr("Browse the Spool catalog")
                     })
        return filters
    }

    // What lies behind a row: another list, a form or a file to pick.
    readonly property var openingActions: ["outputs", "library", "select", "step", "add", "edit", "code", "share",
        "catalog", "catalogImport", "submit", "submitUse", "importFile", "confirmRemove"]

    function stepRows() {
        const entries = steps.map((step, index) => ({
            action: "step",
            label: step,
            stepIndex: index
        }))
        if (stepIndex < 0)
            return entries
        return [
                    {
                        action: "stepUp",
                        label: qsTr("Move filter up"),
                        actionable: stepIndex > 0
                    },
                    {
                        action: "stepDown",
                        label: qsTr("Move filter down"),
                        actionable: stepIndex + 1 < steps.length
                    }
                ]
    }

    function outputRows() {
        const devices = settingsController.audioFilterOutputs
        const entries = Object.keys(devices).map(id => ({
            action: "output",
            id: id,
            label: devices[id],
            checked: output === id,
            detail: id === settingsController.currentAudioFilterOutput ? qsTr("Current output") : ""
        }))
        entries.unshift({
                            action: "output",
                            id: "",
                            label: qsTr("Default output chains"),
                            checked: !output.length
                        })
        return entries
    }

    function useLabel(use) {
        const entry = uses.find(candidate => candidate.use === use)
        return entry ? entry.label : ""
    }

    function libraryStateLabel(state) {
        if (state === "installed")
            return qsTr("In your library")
        if (state === "differs")
            return qsTr("Your copy differs")
        return ""
    }

    function previewActionLabel(filter) {
        if (!filter)
            return ""
        if (filter.id)
            return showingLibrary ? qsTr("Add chain") : qsTr("Enable chain")
        if (filter.libraryState === "differs")
            return qsTr("Replace with catalog version")
        if (filter.libraryState === "installed")
            return qsTr("Add again")
        if (filter.slug)
            return qsTr("Add to library")
        return qsTr("Import chain")
    }

    function closeSubmission() {
        submitting = false
        submission = null
        submissionConsent = false
        menu.currentIndex = 0
        InputKeys.focus(menu)
    }

    function prepareSubmission(use) {
        const prepared = settingsController.prepareAudioFilterSubmission(selectedId, use, selected.author || "")
        issue = prepared.error || ""
        if (issue.length)
            return
        submission = prepared
        InputKeys.focus(consentButton)
    }

    function focusEntry() {
        InputKeys.focus(filterPreview ? confirmPreviewButton : draft && stepField < 0 ? fieldRepeater.itemAt(0) :
                                                                                        shareMode.length ? shareInput :
                                                                                                           menu)
    }

    function openEditor(filter) {
        syncController.beginEdit("settings/audioFilters")
        issue = ""
        draft = {
            id: filter ? filter.id : ""
        }
        for (let i = 0; i < fields.length; ++i) {
            const field = fields[i]
            const input = fieldRepeater.itemAt(i)
            input.text = !filter ? "" : field.key === "tags" ? filter.tags.join(", ") : filter[field.key]
        }
        editor.contentY = 0
        focusEntry()
    }

    function closeEditor(changed) {
        Qt.inputMethod.hide()
        draft = null
        stepField = -1
        stepIndex = -1
        issue = ""
        syncController.endEdit("settings/audioFilters", changed)
        InputKeys.focus(menu)
    }

    function save() {
        const definition = {}
        for (let i = 0; i < fields.length; ++i) {
            const key = fields[i].key
            const value = fieldRepeater.itemAt(i).text.trim()
            definition[key] = key === "tags" ? value.split(",").map(tag => tag.trim()).filter(Boolean) : value
        }
        issue = settingsController.saveAudioFilter(draft.id, definition)
        if (!issue.length)
            closeEditor(true)
    }

    function back() {
        if (filterPreview) {
            closePreview()
            return true
        }
        if (submitting) {
            issue = ""
            if (submission) {
                submission = null
                submissionConsent = false
                InputKeys.focus(menu)
            } else {
                closeSubmission()
            }
            return true
        }
        if (shareMode.length) {
            if (!shareInput.releaseTextInput()) {
                Qt.inputMethod.hide()
                shareMode = ""
                issue = ""
                InputKeys.focus(menu)
            }
            return true
        }
        if (stepField >= 0) {
            if (stepIndex >= 0) {
                const index = stepIndex
                stepIndex = -1
                menu.currentIndex = index
            } else {
                fieldRepeater.itemAt(stepField).text = steps.join(",")
                stepField = -1
                InputKeys.focus(reorderMainButton)
            }
        } else if (choosingOutput) {
            choosingOutput = false
            menu.currentIndex = 0
        } else if (draft) {
            for (let i = 0; i < fieldRepeater.count; ++i) {
                if (fieldRepeater.itemAt(i).releaseTextInput())
                    return true
            }
            closeEditor(false)
        } else if (showingCatalog) {
            showingCatalog = false
            issue = ""
            shareStatus = ""
            menu.currentIndex = 0
        } else if (removing) {
            removing = false
        } else if (selectedId.length) {
            const index = selectedIndex
            selectedId = ""
            issue = ""
            menu.currentIndex = Math.max(0, index)
        } else if (showingLibrary) {
            showingLibrary = false
            menu.currentIndex = 0
        } else {
            return false
        }
        return true
    }

    function activateRow(index) {
        const row = rows[index]
        if (!row || row.actionable === false)
            return
        issue = ""
        shareStatus = ""
        switch (row.action) {
        case "outputs":
            choosingOutput = true
            menu.currentIndex = 0
            break
        case "output":
            output = row.id
            choosingOutput = false
            menu.currentIndex = 0
            break
        case "library":
            showingLibrary = true
            menu.currentIndex = 0
            break
        case "toggleStack":
            issue = settingsController.setAudioFilterStack(output, !hasOutputStack)
            break
        case "step":
            stepIndex = row.stepIndex
            menu.currentIndex = stepIndex > 0 ? 0 : 1
            break
        case "stepUp":
        case "stepDown":
        {
            const next = stepIndex + (row.action === "stepUp" ? -1 : 1)
            const reordered = steps.slice()
            reordered.splice(next, 0, reordered.splice(stepIndex, 1)[0])
            steps = reordered
            stepIndex = next
            menu.clampEnabled()
            break
        }
        case "select":
            selectedId = row.id
            menu.currentIndex = 0
            break
        case "add":
        case "edit":
            openEditor(selected)
            break
        case "code":
        case "share":
            openShare(row.action)
            break
        case "catalog":
            settingsController.browseAudioFilterCatalog()
            showingCatalog = true
            menu.currentIndex = 0
            break
        case "submit":
            submitting = true
            submission = null
            submissionConsent = false
            menu.currentIndex = 0
            break
        case "submitUse":
            prepareSubmission(row.use)
            break
        case "importFile":
            importFileDialog.open()
            break
        case "catalogImport":
            showPreview(row.filter)
            break
        case "enable":
            if (selected.enabled)
                issue = settingsController.setAudioFilterEnabled(selectedId, false, output)
            else
                showPreview(selected)
            break
        case "star":
            issue = settingsController.setAudioFilterStarred(selectedId, !selected.starred)
            break
        case "up":
        case "down":
            issue = settingsController.moveAudioFilter(selectedId, row.action === "up" ? -1 : 1, output)
            break
        case "removeFromStack":
            issue = settingsController.removeAudioFilterFromStack(selectedId, output)
            if (!issue.length) {
                selectedId = ""
                menu.currentIndex = 0
            }
            break
        case "confirmRemove":
            removing = true
            menu.currentIndex = 0
            break
        case "cancelRemove":
            removing = false
            break
        case "remove":
            issue = settingsController.removeAudioFilter(selectedId)
            if (!issue.length) {
                removing = false
                selectedId = ""
                menu.currentIndex = 0
            }
            break
        }
        if (selected && !removing && !draft && ["enable", "star", "up", "down"].includes(row.action)) {
            menu.currentIndex = rows.findIndex(candidate => candidate.action === row.action)
            menu.clampEnabled()
        }
    }

    function openShare(mode) {
        issue = ""
        shareStatus = ""
        shareMode = mode
        shareInput.text = mode === "share" ? settingsController.audioFilterShareCode(selectedId) : ""
        InputKeys.focus(shareInput)
    }

    function submitShare() {
        if (shareMode === "code") {
            showPreview(settingsController.previewAudioFilterCode(shareInput.text))
            return
        }
        Qt.inputMethod.hide()
        shareMode = ""
        menu.currentIndex = 0
        InputKeys.focus(menu)
    }

    function showPreview(filter) {
        issue = filter.error || ""
        if (issue.length)
            return
        Qt.inputMethod.hide()
        shareMode = ""
        filterPreview = filter
        previewChain.contentY = 0
        focusEntry()
    }

    function closePreview() {
        settingsController.endAudioFilterTrial()
        filterPreview = null
        issue = ""
        InputKeys.focus(menu)
    }

    Connections {
        target: root.settingsController
        ignoreUnknownSignals: true
        function onAudioFilterTrialEnded(reason) {
            if (reason.length)
                root.issue = reason
        }
    }

    function toggleTrial() {
        if (settingsController.audioFilterTrial === filterPreview.slug)
            settingsController.endAudioFilterTrial()
        else
            issue = settingsController.tryAudioFilterFromCatalog(filterPreview.slug)
    }

    function previewControls() {
        return [confirmPreviewButton, tryPreviewButton, cancelPreviewButton].filter(control => control.visible)
    }

    function confirmPreview() {
        settingsController.endAudioFilterTrial()
        const filter = filterPreview
        if (filter.id) {
            if (!selected || selected.id !== filter.id || selected.chain !== filter.chain || selected.finalizer
                    !== filter.finalizer) {
                closePreview()
                issue = qsTr("The filter changed. Open it again to review the current chain.")
                return
            }
            issue = settingsController.setAudioFilterEnabled(filter.id, true, output)
        } else if (filter.slug) {
            issue = settingsController.addAudioFilterFromCatalog(filter.slug)
            if (!issue.length)
                shareStatus = qsTr("Added %1. It is in your chain library.").arg(filter.name)
        } else {
            issue = settingsController.saveAudioFilter("", filter)
            if (!issue.length)
                shareStatus = qsTr("Imported %1 into your chain library.").arg(filter.name)
        }
        if (!issue.length)
            closePreview()
    }

    function shareControls() {
        return [shareInput, shareSubmit, copyCodeButton, copyLinkButton, exportButton].filter(control
                                                                                              => control.visible)

    }

    function submissionControls() {
        return [consentButton, openSubmissionButton, submissionQr].filter(control => control.visible)
    }

    // Scrolls a flickable just enough to show the whole of item.
    function reveal(view, item) {
        const top = item.mapToItem(view.contentItem, 0, 0).y
        const bottom = top + item.height
        if (top < view.contentY)
            view.contentY = Math.max(0, top)
        else if (bottom > view.contentY + view.height)
            view.contentY = Math.min(bottom - view.height, Math.max(0, view.contentHeight - view.height))
    }

    readonly property var formButtons: [saveButton, cancelButton, reorderMainButton, reorderFinalizerButton]

    function formControls() {
        const controls = []
        for (let i = 0; i < fieldRepeater.count; ++i)
            controls.push(fieldRepeater.itemAt(i))
        return controls.concat(formButtons)
    }

    function openSteps(key) {
        const index = fields.findIndex(field => field.key === key)
        const chain = fieldRepeater.itemAt(index).text
        steps = settingsController.audioFilterSteps(chain)
        if (steps.length < 2) {
            issue = qsTr("Enter at least two filters to change their order.")
            return
        }
        issue = ""
        stepField = index
        stepIndex = -1
        menu.currentIndex = 0
        InputKeys.focus(menu)
    }

    // Up and Down pass over the buttons beside the focused one, which Left and
    // Right (alongLine) walk through.
    function moveForm(direction, alongLine) {
        const controls = submission ? submissionControls() : shareMode.length ? shareControls() : formControls()
        const index = controls.findIndex(control => control.activeFocus || control.editing)
        const line = control => formButtons.includes(control) ? control.y : -1
        let next = Math.max(0, index + direction)
        while (!alongLine && line(controls[index]) >= 0 && line(controls[next]) === line(controls[index]))
            next += direction
        const target = controls[next]
        if (!target || alongLine && line(target) < 0)
            return
        if (submission) {
            reveal(submissionView, target)
        } else if (!shareMode.length) {
            const y = target.mapToItem(editor.contentItem, 0, 0).y
            editor.contentY = Math.max(0, Math.min(y, editor.contentHeight - editor.height))
        }
        InputKeys.focus(target)
    }

    function activate() {
        if (backButton.activeFocus) {
            backButton.clicked()
            return
        }
        if (filterPreview) {
            if (cancelPreviewButton.activeFocus)
                closePreview()
            else if (tryPreviewButton.activeFocus)
                toggleTrial()
            else
                confirmPreview()
            return
        }
        if (submission) {
            const control = submissionControls().find(candidate => candidate.activeFocus)
            if (control && control !== submissionQr)
                control.clicked()
            return
        }
        if (shareMode.length) {
            const control = shareControls().find(candidate => candidate.activeFocus)
            if (control === shareInput) {
                if (!shareInput.editing)
                    shareInput.activate()
            } else if (control) {
                control.clicked()
            }
            return
        }
        if (!draft || stepField >= 0) {
            menu.activate()
            return
        }
        if (reorderMainButton.activeFocus)
            openSteps("chain")
        else if (reorderFinalizerButton.activeFocus)
            openSteps("finalizer")
        else if (saveButton.activeFocus)
            save()
        else if (cancelButton.activeFocus)
            closeEditor(false)
        else {
            const field = formControls().find(control => control.activeFocus)
            if (field && !field.editing)
                field.activate()
        }
    }

    function routeKey(key, phase, repeat) {
        if (backButton.activeFocus && InputKeys.isDirection(key)) {
            if (phase === "press") {
                if (key === Qt.Key_Down)
                    focusEntry()
                else if (key === Qt.Key_Up && shell)
                    shell.focusNavBar()
            }
            return true
        }
        if (filterPreview && InputKeys.isDirection(key)) {
            if (phase === "press") {
                if (key === Qt.Key_Left || key === Qt.Key_Right) {
                    const controls = previewControls()
                    const index = controls.findIndex(control => control.activeFocus)
                    const next = Math.max(0, Math.min(controls.length - 1, index + (key === Qt.Key_Left ? -1 : 1)))
                    InputKeys.focus(controls[next])
                } else
                    previewChain.contentY = Math.max(0, Math.min(previewChain.contentY + (key === Qt.Key_Up ? -1 : 1)
                                                                 * previewChain.height / 2, previewChain.contentHeight
                                                                 - previewChain.height))
            }
            return true
        }
        if ((!draft || stepField >= 0) && !shareMode.length && !submission)
            return menu.routeKey(key, phase, repeat)
        const alongLine = InputKeys.isHorizontal(key) && formButtons.some(button => button.activeFocus)
        if (key !== Qt.Key_Up && key !== Qt.Key_Down && !alongLine)
            return false
        if (phase === "press")
            moveForm(key === Qt.Key_Up || key === Qt.Key_Left ? -1 : 1, alongLine)
        return true
    }

    onVisibleChanged: if (!visible) {
                          settingsController.endAudioFilterTrial()
                          if (draft)
                              closeEditor(false)
                          if (shareMode.length)
                              shareMode = ""
                          filterPreview = null
                      }
    Component.onDestruction: if (draft)
                                 syncController.endEdit("settings/audioFilters", false)

    ColumnLayout {
        anchors.top: parent.top
        anchors.bottom: parent.bottom
        anchors.horizontalCenter: parent.horizontalCenter
        anchors.topMargin: Metrics.pageMarginPx
        anchors.bottomMargin: Metrics.pageMarginPx
        width: Metrics.formColumnWidth(root.width)
        spacing: Metrics.scaled(12)

        PageHeader {
            id: header
            Layout.fillWidth: true
            title: root.title
            onBackRequested: {
                if (!root.back() && root.shell)
                    root.shell.back()
            }
        }

        SecondaryText {
            Layout.fillWidth: true
            visible: root.issue.length > 0
            text: root.issue
            wrapMode: Text.Wrap
            Accessible.role: Accessible.AlertMessage
        }

        SecondaryText {
            Layout.fillWidth: true
            visible: text.length > 0
            text: root.shareStatus || (root.showingCatalog ? root.settingsController.audioFilterCatalogLoading ? qsTr(
                                                                                                                     "Loading catalog…") :
                                                                                                                 root.settingsController.audioFilterCatalogError :
                                                                                                                 "")
            wrapMode: Text.Wrap
        }

        MenuListView {
            id: menu
            objectName: "audioFilterMenu"
            Layout.fillWidth: true
            Layout.fillHeight: true
            visible: (!root.draft || root.stepField >= 0) && !root.shareMode.length && !root.filterPreview &&
                     !root.submission
            dismissOnBack: false
            dismissOnHorizontal: false
            spacing: Metrics.scaled(10)
            model: root.rows
            entryProvider: index => root.rows[index]
            onAccepted: index => root.activateRow(index)
            onEdgeUp: InputKeys.focus(root.backButton)
            delegate: Column {
                id: entry
                required property int index
                required property var modelData
                readonly property bool current: ListView.isCurrentItem && menu.activeFocus
                width: menu.width

                GroupHeader {
                    width: parent.width
                    height: implicitHeight + Metrics.scaled(24)
                    visible: title.length > 0
                    title: entry.modelData.heading || ""
                }
                SettingRow {
                    width: parent.width
                    title: entry.modelData.label
                    description: entry.modelData.detail || ""
                    valueText: entry.modelData.value || ""
                    markName: entry.modelData.mark || ""
                    indicatorName: entry.modelData.checked ? "done" : root.openingActions.includes(
                                                                 entry.modelData.action) ? "chevron_right" : ""
                    Accessible.checkable: entry.modelData.checked !== undefined
                    Accessible.checked: Boolean(entry.modelData.checked)
                    enabled: entry.modelData.actionable !== false
                    focus: false
                    focusPolicy: Qt.NoFocus
                    rowFocus: entry.current
                    onClicked: {
                        menu.currentIndex = entry.index
                        InputKeys.focus(menu)
                        root.activateRow(entry.index)
                    }
                }
            }
        }

        Flickable {
            id: previewChain
            Layout.fillWidth: true
            Layout.fillHeight: true
            visible: Boolean(root.filterPreview)
            contentHeight: previewContent.height
            boundsBehavior: Flickable.StopAtBounds
            clip: true

            ColumnLayout {
                id: previewContent
                width: previewChain.width

                SecondaryText {
                    Layout.fillWidth: true
                    visible: text.length > 0
                    text: root.filterPreview ? [root.filterPreview.author, root.filterPreview.description].filter(
                                                   Boolean).join(" · ") : ""
                    wrapMode: Text.Wrap
                }
                SecondaryText {
                    Layout.fillWidth: true
                    visible: text.length > 0
                    text: root.filterPreview && root.filterPreview.importNotes ? root.filterPreview.importNotes.join(
                                                                                     "\n") : ""
                    wrapMode: Text.Wrap
                }
                AppText {
                    Layout.fillWidth: true
                    text: qsTr("Audio chain")
                    font.weight: Font.DemiBold
                }
                SecondaryText {
                    objectName: "audioFilterPreviewChain"
                    Layout.fillWidth: true
                    text: root.filterPreview ? root.settingsController.audioFilterSteps(root.filterPreview.chain).join(
                                                   "\n") : ""

                    wrapMode: Text.Wrap
                }
                AppText {
                    Layout.fillWidth: true
                    visible: finalizerPreview.text.length > 0
                    text: qsTr("Finalizer chain")
                    font.weight: Font.DemiBold
                }
                SecondaryText {
                    id: finalizerPreview
                    objectName: "audioFilterPreviewFinalizer"
                    Layout.fillWidth: true
                    visible: text.length > 0
                    text: root.filterPreview ? root.settingsController.audioFilterSteps(
                                                   root.filterPreview.finalizer).join("\n") : ""
                    wrapMode: Text.Wrap
                }
            }

            TouchScroll {
                view: previewChain
            }
        }

        RowLayout {
            visible: Boolean(root.filterPreview)
            ActionButton {
                id: confirmPreviewButton
                text: root.previewActionLabel(root.filterPreview)
                kind: "primary"
                onClicked: root.confirmPreview()
            }
            ActionButton {
                id: tryPreviewButton
                objectName: "audioFilterTryButton"
                // A/B on the current output; nothing is saved.
                visible: Boolean(root.filterPreview && root.filterPreview.slug)
                text: root.filterPreview && settingsController.audioFilterTrial === root.filterPreview.slug ? qsTr(
                                                                                                                  "Stop trying") :
                                                                                                              qsTr("Try it now")
                onClicked: root.toggleTrial()
            }
            ActionButton {
                id: cancelPreviewButton
                text: qsTr("Cancel")
                onClicked: root.closePreview()
            }
        }

        ColumnLayout {
            Layout.fillWidth: true
            Layout.fillHeight: true
            visible: root.shareMode.length > 0
            TextFieldRow {
                id: shareInput
                objectName: "audioFilterShareInput"
                Layout.fillWidth: true
                label: qsTr("Share code or link")
                readOnly: root.shareMode === "share"
                inputMethodHints: Qt.ImhNoAutoUppercase | Qt.ImhNoPredictiveText
                onAccepted: root.shareMode === "share" ? root.moveForm(1) : root.submitShare()
            }
            ActionButton {
                id: shareSubmit
                visible: root.shareMode !== "share"
                text: qsTr("Review filter")
                kind: "primary"
                onClicked: root.submitShare()
            }
            ActionButton {
                id: copyCodeButton
                visible: root.shareMode === "share" && root.settingsController.audioFilterClipboardAvailable
                text: qsTr("Copy share code")
                onClicked: {
                    if (root.settingsController.copyAudioFilterCode(root.selectedId, false))
                        root.shareStatus = qsTr("Share code copied")
                }
            }
            ActionButton {
                id: copyLinkButton
                visible: copyCodeButton.visible
                text: qsTr("Copy share link")
                onClicked: {
                    if (root.settingsController.copyAudioFilterCode(root.selectedId, true))
                        root.shareStatus = qsTr("Share link copied")
                }
            }
            ActionButton {
                id: exportButton
                visible: root.shareMode === "share" && root.fileDialogsAvailable
                text: qsTr("Export filter file")
                onClicked: exportFileDialog.open()
            }
            Item {
                Layout.fillHeight: true
            }
        }

        Flickable {
            id: submissionView
            objectName: "audioFilterSubmissionView"
            Layout.fillWidth: true
            Layout.fillHeight: true
            visible: Boolean(root.submission)
            contentHeight: submissionContent.height
            boundsBehavior: Flickable.StopAtBounds
            clip: true

            ColumnLayout {
                id: submissionContent
                width: submissionView.width
                spacing: Metrics.scaled(8)

                SecondaryText {
                    Layout.fillWidth: true
                    text: qsTr(
                              "This file and your GitHub account name will be public. Spool adds no device or account identifiers. A maintainer reviews every chain before it reaches the catalog.")
                    wrapMode: Text.Wrap
                }
                SecondaryText {
                    Layout.fillWidth: true
                    visible: Boolean(root.submission) && !root.submission.catalogChecked
                    text: qsTr("The catalog could not be checked for a chain with the same name. Review will catch it.")
                    wrapMode: Text.Wrap
                }
                ActionButton {
                    id: consentButton
                    objectName: "audioFilterSubmissionConsent"
                    text: root.submissionConsent ? qsTr("✓ Released under CC0 1.0 (public domain)") : qsTr(
                                                       "Release this chain under CC0 1.0 (public domain)")
                    onClicked: root.submissionConsent = !root.submissionConsent
                }
                ActionButton {
                    id: openSubmissionButton
                    objectName: "audioFilterSubmissionOpen"
                    visible: root.submissionConsent && !Platform.isTV
                    text: qsTr("Open the pull request page in your browser")
                    kind: "primary"
                    onClicked: {
                        if (Qt.openUrlExternally(root.submission.url))
                            root.shareStatus = qsTr("Finish on GitHub in your browser.")
                    }
                }
                // On a TV the QR sits beside the file so it is on screen
                // without scrolling; elsewhere it follows the file.
                GridLayout {
                    Layout.fillWidth: true
                    columns: Platform.isTV ? 2 : 1
                    columnSpacing: Metrics.scaled(16)
                    rowSpacing: Metrics.scaled(8)

                    SecondaryText {
                        objectName: "audioFilterSubmissionFile"
                        Layout.fillWidth: true
                        Layout.alignment: Qt.AlignTop
                        text: root.submission ? root.submission.file : ""
                        font.family: "monospace"
                        wrapMode: Text.WrapAnywhere
                    }
                    ColumnLayout {
                        Layout.alignment: Qt.AlignTop
                        visible: root.submissionConsent
                        spacing: Metrics.scaled(8)
                        SecondaryText {
                            Layout.preferredWidth: submissionQr.Layout.preferredWidth
                            text: qsTr("Scan with your phone to open the pull request page:")
                            wrapMode: Text.Wrap
                        }
                        Image {
                            id: submissionQr
                            objectName: "audioFilterSubmissionQr"
                            // A focus stop, so the remote can bring it on screen.
                            activeFocusOnTab: true
                            visible: root.submissionConsent && source.toString().length > 0
                            Layout.preferredWidth: Math.min(submissionView.width / (Platform.isTV ? 2 : 1), Metrics.scaled(
                                                                360))
                            Layout.preferredHeight: Layout.preferredWidth
                            source: root.submission ? root.submission.qr : ""
                            sourceSize: Qt.size(Layout.preferredWidth, Layout.preferredWidth)
                            smooth: false
                            fillMode: Image.PreserveAspectFit
                            Rectangle {
                                anchors.fill: parent
                                anchors.margins: -Theme.focusBorderWidth
                                color: "transparent"
                                visible: Metrics.keyboardFocusActive && submissionQr.activeFocus
                                border.width: Theme.focusBorderWidth
                                border.color: Theme.textPrimary
                            }
                        }
                    }
                }
            }

            TouchScroll {
                view: submissionView
            }
        }

        Flickable {
            id: editor
            Layout.fillWidth: true
            Layout.fillHeight: true
            visible: Boolean(root.draft) && root.stepField < 0
            contentHeight: form.height
            boundsBehavior: Flickable.StopAtBounds
            clip: true

            ColumnLayout {
                id: form
                width: editor.width
                spacing: Metrics.scaled(8)

                Repeater {
                    id: fieldRepeater
                    model: root.fields
                    delegate: TextFieldRow {
                        required property int index
                        required property var modelData
                        objectName: "audioFilterField_" + modelData.key
                        Layout.fillWidth: true
                        label: modelData.label
                        placeholderText: modelData.hint || ""
                        inputMethodHints: Qt.ImhNoPredictiveText | Qt.ImhNoAutoUppercase
                        onAccepted: root.moveForm(1)
                    }
                }

                Flow {
                    Layout.fillWidth: true
                    Layout.topMargin: Metrics.scaled(8)
                    spacing: Metrics.scaled(10)

                    ActionButton {
                        id: saveButton
                        text: qsTr("Save filter")
                        kind: "primary"
                        onClicked: root.save()
                    }
                    ActionButton {
                        id: cancelButton
                        text: qsTr("Cancel")
                        onClicked: root.closeEditor(false)
                    }
                    ActionButton {
                        id: reorderMainButton
                        text: qsTr("Reorder main filters")
                        onClicked: root.openSteps("chain")
                    }
                    ActionButton {
                        id: reorderFinalizerButton
                        text: qsTr("Reorder finalizer filters")
                        onClicked: root.openSteps("finalizer")
                    }
                }
            }

            TouchScroll {
                view: editor
            }
        }
    }

    DesktopFileDialog {
        id: importFileDialog
        title: qsTr("Import audio filter")
        nameFilters: [qsTr("Audio filter files (*.spoolfilter *.json)")]
        onAccepted: root.showPreview(root.settingsController.previewAudioFilterFile(selectedFile))
    }
    DesktopFileDialog {
        id: exportFileDialog
        title: qsTr("Export audio filter")
        fileMode: FileDialog.SaveFile
        defaultSuffix: "spoolfilter"
        nameFilters: [qsTr("Audio filter files (*.spoolfilter)")]
        onAccepted: {
            root.issue = root.settingsController.exportAudioFilterFile(root.selectedId, selectedFile)
            if (!root.issue.length)
                root.shareStatus = qsTr("Filter file saved")
        }
    }
}
