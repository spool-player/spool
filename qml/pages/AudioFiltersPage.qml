pragma ComponentBehavior: Bound

import QtQuick
import QtQuick.Layouts
import Spool
import "../theme"
import "../primitives"

FocusScope {
    id: root

    property var shell
    readonly property bool contentReady: true
    property var settingsController: Settings
    property var syncController: SettingsSync
    property string selectedId: ""
    readonly property int selectedIndex: settingsController.audioFilters.findIndex(filter => filter.id === selectedId)
    readonly property var selected: selectedIndex < 0 ? null : settingsController.audioFilters[selectedIndex]
    property bool removing: false
    property var draft: null
    property string issue: ""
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
            return [
                        {
                            action: "enable",
                            label: selected.enabled ? qsTr("Disable filter") : qsTr("Enable filter")
                        },
                        {
                            action: "star",
                            label: selected.starred ? qsTr("Remove star") : qsTr("Star filter")
                        },
                        {
                            action: "up",
                            label: qsTr("Move up"),
                            actionable: selectedIndex > 0
                        },
                        {
                            action: "down",
                            label: qsTr("Move down"),
                            actionable: selectedIndex + 1 < settingsController.audioFilters.length
                        },
                        {
                            action: "edit",
                            label: qsTr("Edit filter")
                        },
                        {
                            action: "confirmRemove",
                            label: qsTr("Remove filter…")
                        }
                    ]
        }
        const filters = settingsController.audioFilters.map(filter => ({
            action: "select",
            id: filter.id,
            label: filter.name,
            icon: filter.starred ? "star" : "",
            checked: filter.enabled,
            detail: filter.description || (filter.enabled ? qsTr("Enabled") : qsTr("Disabled"))
        }))
        filters.push({
                         action: "add",
                         label: qsTr("New filter"),
                         icon: "add"
                     })
        return filters
    }

    function focusEntry() {
        InputKeys.focus(draft ? fieldRepeater.itemAt(0) : menu)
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
        if (draft) {
            for (let i = 0; i < fieldRepeater.count; ++i) {
                if (fieldRepeater.itemAt(i).releaseTextInput())
                    return true
            }
            closeEditor(false)
        } else if (removing) {
            removing = false
        } else if (selectedId.length) {
            const index = selectedIndex
            selectedId = ""
            issue = ""
            menu.currentIndex = Math.max(0, index)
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
        switch (row.action) {
        case "select":
            selectedId = row.id
            menu.currentIndex = 0
            break
        case "add":
        case "edit":
            openEditor(selected)
            break
        case "enable":
            issue = settingsController.setAudioFilterEnabled(selectedId, !selected.enabled)
            break
        case "star":
            issue = settingsController.setAudioFilterStarred(selectedId, !selected.starred)
            break
        case "up":
        case "down":
            issue = settingsController.moveAudioFilter(selectedId, row.action === "up" ? -1 : 1)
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

    function formControls() {
        const controls = []
        for (let i = 0; i < fieldRepeater.count; ++i)
            controls.push(fieldRepeater.itemAt(i))
        return controls.concat([saveButton, cancelButton])
    }

    function moveForm(direction) {
        const controls = formControls()
        const index = controls.findIndex(control => control.activeFocus)
        const target = controls[Math.max(0, Math.min(index + direction, controls.length - 1))]
        const y = target.mapToItem(editor.contentItem, 0, 0).y
        editor.contentY = Math.max(0, Math.min(y, editor.contentHeight - editor.height))
        InputKeys.focus(target)
    }

    function activate() {
        if (!draft) {
            menu.activate()
            return
        }
        if (saveButton.activeFocus)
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
        if (!draft)
            return menu.routeKey(key, phase, repeat)
        if (key !== Qt.Key_Up && key !== Qt.Key_Down)
            return false
        if (phase === "press")
            moveForm(key === Qt.Key_Up ? -1 : 1)
        return true
    }

    onVisibleChanged: if (!visible && draft)
                          closeEditor(false)
    Component.onDestruction: if (draft)
                                 syncController.endEdit("settings/audioFilters", false)

    ColumnLayout {
        anchors.fill: parent
        anchors.margins: Metrics.pageMarginPx
        spacing: Metrics.scaled(12)

        AppText {
            Layout.fillWidth: true
            text: root.draft ? (root.draft.id.length ? qsTr("Edit audio filter") : qsTr("New audio filter")) :
                               root.removing ? qsTr("Remove %1?").arg(root.selected ? root.selected.name : "") :
                                               root.selected ? root.selected.name : qsTr("Audio filters")
            elide: Text.ElideRight
            font.pixelSize: Metrics.titleSizePx
            font.weight: Font.DemiBold
        }

        SecondaryText {
            Layout.fillWidth: true
            visible: root.issue.length > 0
            text: root.issue
            wrapMode: Text.Wrap
            Accessible.role: Accessible.AlertMessage
        }

        MenuListView {
            id: menu
            objectName: "audioFilterMenu"
            Layout.fillWidth: true
            Layout.fillHeight: true
            visible: !root.draft
            dismissOnBack: false
            dismissOnHorizontal: false
            model: root.rows
            entryProvider: index => root.rows[index]
            onAccepted: index => root.activateRow(index)
            onEdgeUp: if (!root.selected && root.shell)
                          root.shell.focusNavBar()
            delegate: MenuRow {
                required property int index
                required property var modelData
                width: menu.width
                label: modelData.label
                detail: modelData.detail || ""
                iconName: modelData.icon || ""
                checked: Boolean(modelData.checked)
                actionable: modelData.actionable !== false
                highlighted: menu.currentIndex === index && menu.activeFocus
                onActivated: {
                    menu.currentIndex = index
                    InputKeys.focus(menu)
                    root.activateRow(index)
                }
            }
        }

        Flickable {
            id: editor
            Layout.fillWidth: true
            Layout.fillHeight: true
            visible: Boolean(root.draft)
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
            }
        }
    }
}
