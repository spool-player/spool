pragma ComponentBehavior: Bound
import QtQuick
import Spool
import "../theme"
import "../primitives"

FocusScope {
    id: root
    objectName: "subtitleSearchPanel"
    required property var player
    property var settings: Settings
    property var languages: []
    property var names: []
    property var codes: []
    property var candidates: []
    property int chip: 0
    property int activeLanguage: 0
    property bool choosing: false
    property bool onChips: true
    property bool incomplete: false
    property bool searching: false
    property string downloading: ""
    property string error: ""
    readonly property var rows: {
        const result = candidates.filter(entry => entry.language === languages[activeLanguage])
        if (incomplete || error.length)
            result.push({
                            retry: true,
                            title: qsTr("Try again")
                        })
        return result
    }
    readonly property string statusText: {
        if (choosing)
            return ""
        if (searching)
            return qsTr("Searching…")
        if (error)
            return error
        if (incomplete)
            return qsTr("Some sources did not answer.")
        return rows.length ? "" : qsTr("No subtitles found in %1.").arg(label(languages[activeLanguage]))
    }
    signal dismissed
    signal loaded(bool saved)

    function label(code) {
        const index = codes.indexOf(code)
        return index > 0 ? names[index] : String(code || "").toUpperCase()
    }
    function open() {
        codes = Array.from(settings.subtitleLanguageCodes())
        names = Array.from(settings.subtitleLanguageOptions)
        languages = Array.from(player.preferredSubtitleLanguages())
        chip = 0
        activeLanguage = 0
        choosing = false
        onChips = true
        InputKeys.focus(root)
        search()
    }
    function search() {
        error = ""
        incomplete = false
        candidates = []
        searching = true
        player.searchSubtitles(languages)
    }
    function back() {
        if (choosing) {
            choosing = false
            onChips = true
            return true
        }
        return closePanel()
    }
    function closePanel() {
        choosing = false
        player.cancelSubtitleSearch()
        downloading = ""
        searching = false
        dismissed()
        return true
    }
    function choose(index) {
        if (downloading)
            return
        chip = index
        if (index === languages.length) {
            choosing = true
            onChips = false
        } else {
            activeLanguage = index
            onChips = true
        }
        list.currentIndex = list.count ? 0 : -1
    }
    function activate() {
        if (downloading)
            return
        if (choosing) {
            picker.activate()
            return
        }
        if (onChips) {
            choose(chip)
            return
        }
        const row = rows[list.currentIndex]
        if (!row)
            return
        if (row.retry) {
            onChips = true
            search()
        } else {
            downloading = row.id
            error = ""
            player.downloadSubtitle(row.id, row.language)
        }
    }
    function routeKey(key, phase, repeat) {
        if (phase === "release")
            return true
        if (InputKeys.isBack(key))
            return repeat || back()
        if (downloading)
            return true
        if (InputKeys.isAccept(key, true)) {
            if (!repeat)
                activate()
        } else if (choosing) {
            picker.routeKey(key, phase, repeat)
        } else if (onChips) {
            if (key === Qt.Key_Left || key === Qt.Key_Right)
                chip = Math.max(0, Math.min(languages.length, chip + (key === Qt.Key_Left ? -1 : 1)))
            else if (key === Qt.Key_Down && list.count) {
                onChips = false
                list.currentIndex = 0
            }
        } else if (key === Qt.Key_Left)
            back()
        else
            list.routeKey(key, phase, repeat)
        return true
    }
    function message(code) {
        switch (code) {
        case "subtitle_unavailable":
            return qsTr("That subtitle is no longer available. Search again.")
        case "subtitle_quota":
            return qsTr("The subtitle service’s daily limit is reached. Try again tomorrow.")
        case "forbidden":
            return qsTr("This account may not search or download subtitles.")
        case "http_429":
        case "rate_limited":
            return qsTr("Too many requests. Try again in a moment.")
        case "subtitle_not_added":
            return qsTr("The server did not add the subtitle.")
        case "subtitle_encoding_unsupported":
            return qsTr("This subtitle uses a text encoding Spool cannot read.")
        case "origin_denied":
            return qsTr("Access to the subtitle host was denied.")
        case "subtitle_too_large":
            return qsTr("The subtitle file is too large.")
        case "subtitle_format_unsupported":
            return qsTr("This subtitle format is not supported.")
        case "subtitle_invalid":
            return qsTr("The subtitle file is invalid.")
        default:
            return searching ? qsTr("Could not search for subtitles.") : qsTr("Could not load the subtitle.")
        }
    }
    Connections {
        target: root.player
        enabled: root.visible
        ignoreUnknownSignals: true
        function onSubtitleResults(results, partial) {
            root.candidates = Array.from(results)
            root.incomplete = partial
            root.searching = false
        }
        function onSubtitleFailed(code) {
            root.error = root.message(code)
            root.downloading = ""
            root.searching = false
        }
        function onSubtitleLoaded(saved) {
            root.loaded(saved)
            root.closePanel()
        }
    }
    OptionPickerDialog {
        id: picker
        title: qsTr("Other language")
        options: root.names.slice(1)
        currentIndex: Math.max(0, root.codes.indexOf(root.languages[root.activeLanguage]) - 1)
        visible: root.choosing
        anchorItem: chips
        onSelected: index => {
            root.choosing = false
            root.activeLanguage = 0
            root.chip = 0
            root.languages = [root.codes[index + 1]]
            root.onChips = true
            InputKeys.focus(root)
            root.search()
        }
        onDismissed: root.back()
    }
    MouseArea {
        anchors.fill: parent
        onClicked: root.back()
    }
    Surface {
        id: panel
        anchors.right: parent.right
        anchors.top: parent.top
        anchors.bottom: parent.bottom
        anchors.margins: Metrics.scaled(12)
        width: Math.min(root.width - Metrics.scaled(24), Metrics.scaled(540))
        baseColor: Theme.floatingPanel
        elevated: true
        MouseArea {
            anchors.fill: parent
        }
        Item {
            anchors.fill: parent
            anchors.margins: Metrics.scaled(16)
            AppText {
                id: title
                anchors.left: parent.left
                anchors.right: close.left
                height: close.height
                verticalAlignment: Text.AlignVCenter
                text: qsTr("Search for subtitles")
                font.pixelSize: Metrics.titleSizePx
                font.weight: Font.DemiBold
                elide: Text.ElideRight
            }
            IconButton {
                id: close
                anchors.right: parent.right
                iconName: "close"
                accessibleName: qsTr("Back")
                chromeless: true
                onClicked: root.back()
            }
            Flow {
                id: chips
                anchors.top: title.bottom
                anchors.topMargin: Metrics.scaled(10)
                width: parent.width
                spacing: Metrics.scaled(6)

                Repeater {
                    model: root.languages.concat([""])
                    delegate: Rectangle {
                        required property int index
                        required property string modelData
                        readonly property bool current: root.activeLanguage === index
                        color: current ? Theme.accentPanel : Theme.bgRaised
                        radius: height / 2
                        border.color: root.onChips && root.chip === index ? Theme.accent : Theme.borderStrong
                        border.width: root.onChips && root.chip === index ? 2 : 1
                        width: Math.min(chips.width, chipText.implicitWidth + Metrics.scaled(26))
                        height: Math.max(Metrics.touchTargetPx, Metrics.scaled(38))
                        AppText {
                            id: chipText
                            anchors.centerIn: parent
                            width: parent.width - Metrics.scaled(16)
                            horizontalAlignment: Text.AlignHCenter
                            text: parent.modelData ? root.label(parent.modelData) : qsTr("Other language…")
                            font.pixelSize: Metrics.bodySizePx
                            font.weight: parent.current ? Font.DemiBold : Font.Normal
                            elide: Text.ElideRight
                        }
                        TapHandler {
                            onTapped: root.choose(parent.index)
                        }
                    }
                }
            }
            AppText {
                id: status
                anchors.top: chips.bottom
                anchors.topMargin: Metrics.scaled(12)
                width: parent.width
                text: root.statusText
                color: root.error ? Theme.errorText : Theme.textSecondary
                font.pixelSize: Metrics.bodySizePx
                wrapMode: Text.Wrap
                height: text.length ? implicitHeight : 0
            }
            MenuListView {
                id: list
                objectName: "subtitleResults"
                anchors.top: status.bottom
                anchors.topMargin: Metrics.scaled(8)
                anchors.bottom: parent.bottom
                width: parent.width
                model: root.rows
                dismissOnBack: false
                dismissOnHorizontal: false
                onEdgeUp: if (!root.choosing)
                              root.onChips = true
                onAccepted: root.activate()
                delegate: Rectangle {
                    id: row
                    required property int index
                    required property var modelData
                    objectName: "subtitleRow" + index
                    width: ListView.view.width
                    readonly property bool highlighted: !root.onChips && list.currentIndex === index
                    readonly property bool busy: root.downloading.length > 0 && modelData.id === root.downloading
                    height: Math.max(Metrics.touchTargetPx, contents.implicitHeight + Metrics.scaled(24))
                    radius: Theme.radiusSmall
                    color: highlighted ? Theme.focusedFill : hover.hovered ? Theme.bgHover : "transparent"
                    border.color: highlighted ? Theme.accent : "transparent"
                    border.width: 2
                    Accessible.role: Accessible.Button
                    Accessible.name: modelData.title
                    Accessible.onPressAction: chooseRow()
                    readonly property var badges: {
                        const tags = []
                        if (modelData.exactMatch)
                            tags.push(qsTr("Exact match"))
                        if (modelData.hearingImpaired)
                            tags.push(qsTr("SDH"))
                        if (modelData.forced)
                            tags.push(qsTr("Forced"))
                        if (modelData.machineTranslated)
                            tags.push(qsTr("Machine translated"))
                        return tags
                    }
                    Column {
                        id: contents
                        anchors.verticalCenter: parent.verticalCenter
                        anchors.left: parent.left
                        anchors.right: parent.right
                        anchors.margins: Metrics.scaled(12)
                        spacing: Metrics.scaled(6)
                        AppText {
                            width: parent.width
                            text: row.modelData.title
                            font.pixelSize: Math.max(Metrics.bodySizePx, 14)
                            font.weight: Font.DemiBold
                            elide: Text.ElideRight
                            maximumLineCount: 1
                        }
                        Flow {
                            width: parent.width
                            spacing: Metrics.scaled(6)
                            AppText {
                                visible: text.length > 0
                                text: row.busy ? qsTr("Loading…") : row.modelData.source || ""
                                width: Math.min(parent.width, implicitWidth)
                                height: Math.max(Metrics.scaled(22), 18)
                                verticalAlignment: Text.AlignVCenter
                                font.pixelSize: Math.max(Metrics.metaSizePx, 12)
                                color: row.busy ? Theme.accent : Theme.textSecondary
                                elide: Text.ElideRight
                            }
                            Repeater {
                                model: row.busy ? [] : row.badges
                                delegate: Rectangle {
                                    required property string modelData
                                    height: Math.max(Metrics.scaled(22), 18)
                                    width: badge.implicitWidth + Metrics.scaled(12)
                                    radius: Metrics.scaled(5)
                                    color: Theme.accentPanel
                                    AppText {
                                        id: badge
                                        anchors.centerIn: parent
                                        text: parent.modelData
                                        font.pixelSize: Math.max(Metrics.metaSizePx, 11)
                                        color: Theme.textPrimary
                                    }
                                }
                            }
                        }
                    }
                    HoverHandler {
                        id: hover
                    }
                    TapHandler {
                        onTapped: row.chooseRow()
                    }
                    function chooseRow() {
                        root.onChips = false
                        list.currentIndex = index
                        root.activate()
                    }
                }
            }
        }
    }
}
