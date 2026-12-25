pragma ComponentBehavior: Bound

import QtQuick
import QtQuick.Layouts
import "../theme"
import "../primitives"
import "../browse"
import "../shell/ItemActivation.js" as ItemActivation

FocusScope {
    id: root

    property var shell
    readonly property bool directionRelease: true
    readonly property bool queryReady: Search.query.length >= Search.minimumQueryLength || Search.submitted
    readonly property bool showSuggestions: !queryReady && Search.suggestions.count > 0
    readonly property bool showSearchFailure: queryReady && Search.failed && !Search.busy
    readonly property var results: resultsLoader.item
    readonly property var suggestionsRow: suggestionsLoader.item
    readonly property bool partial: queryReady && !Search.busy && !Search.failed && Search.warning.length > 0
    readonly property Item retryButton: failureLoader.item && Search.canRetry ? failureLoader.item.action : null
    readonly property Item accountsButton: failureLoader.item && Search.needsAccounts ? failureLoader.item.accounts :
                                                                                        null
    readonly property Item firstAction: retryButton || accountsButton
    readonly property bool accountsFocused: Boolean(accountsButton && accountsButton.activeFocus)
    readonly property bool actionFocused: accountsFocused || Boolean(retryButton && retryButton.activeFocus)

    function rowBadge(kind, model) {
        return Search.clipped.includes(kind) ? {
                                                   "iconUrl": "",
                                                   "text": qsTr("Showing the first %1").arg(model.count)
                                               } : null
    }

    function seeAllAction(kind, title) {
        if (!Search.clipped.includes(kind))
            return null
        return function () {
            preferredKind = kind
            App.openSearchKind(Search.query, kind, qsTr("%1 · %2").arg(title).arg(Search.query))
            if (shell)
                shell.pushRoute("libraryGrid", {
                                    "returnRoute": "search"
                                })
        }
    }

    function openAccounts() {
        if (Metrics.keyboardFocusActive)
            field.focusRow()
        if (shell)
            shell.pushRoute("accounts")
    }
    // Keep the last result kind while the search page is resident.
    property string preferredKind: "movies"

    focus: true

    // The field and Search.query follow each other one step at a time. An
    // edit used to come straight back trimmed, which ate the space just typed
    // and, on Android, reset the keyboard mid-word: the reset commits the
    // word as a second edit inside the first, and the write then lands over
    // it, emptying the field. While either side is being applied, the other
    // does not answer.
    property bool syncingQuery: false

    function sendQuery() {
        if (syncingQuery)
            return
        syncingQuery = true
        Search.setQuery(field.displayText)
        syncingQuery = false
    }

    function showQuery() {
        if (syncingQuery || field.displayText === Search.query)
            return
        syncingQuery = true
        field.text = Search.query
        syncingQuery = false
    }

    Component.onCompleted: {
        Search.loadSuggestions()
        showQuery()
        field.focusField()
    }

    Connections {
        target: Search

        function onQueryChanged() {
            root.showQuery()
        }
        function onResultsChanged() {
            if (root.results && root.results.activeFocus)
                Qt.callLater(root.repairResultFocus)
        }
    }

    function repairResultFocus() {
        if (results && results.activeFocus && !results.repair())
            field.focusField()
    }

    function sourceBadge(item) {
        if (!Sources.multipleSources)
            return null
        const itemId = String(item.movieId || "")
        // A title merged from several sources belongs to none of them.
        if (Sources.alternatesOf(itemId).length > 1)
            return null
        const origin = Sources.originOf(itemId)
        if (!origin || !origin.serverName)
            return null
        const server = String(origin.serverName)
        const user = String(origin.userName || "")
        const text = origin.duplicateServer && user.length > 0 && user !== server ? server + " (" + user + ")" : server
        return {
            "iconUrl": origin.iconUrl,
            "text": text
        }
    }

    function activateResult(section, index, item) {
        if (!section)
            return
        preferredKind = String(section.key || "")
        ItemActivation.open(item, {
                                "source": "search",
                                "returnRoute": "search",
                                "browseRoute": "libraryGrid"
                            }, App, shell, section.model, index)
    }

    function routeKey(key, phase, repeat) {
        if (actionFocused) {
            if (phase !== "release") {
                if (key === Qt.Key_Up)
                    field.focusField()
                else if (key === Qt.Key_Down && partial && results)
                    results.focusPreferred(preferredKind)
                else if (key === Qt.Key_Right && accountsButton)
                    InputKeys.focus(accountsButton)
                else if (key === Qt.Key_Left && retryButton)
                    InputKeys.focus(retryButton)
            }
            return InputKeys.isDirection(key)
        }
        if (phase === "release" && InputKeys.isDirection(key)) {
            if (results && results.activeFocus)
                results.routeKey(key, phase, repeat)
            else if (suggestionsRow && suggestionsRow.activeFocus)
                suggestionsRow.routeKey(key, phase, repeat)
            return true
        }
        if (suggestionsRow && suggestionsRow.activeFocus) {
            if (key === Qt.Key_Up) {
                field.focusField()
                return true
            }
            if (key === Qt.Key_Down)
                return true
            return suggestionsRow.routeKey(key, phase, repeat)
        }

        if (results && results.activeFocus)
            return results.routeKey(key, phase, repeat)

        if (key === Qt.Key_Up && !field.editing && (field.activeFocus || field.trailingFocused)) {
            if (shell)
                shell.focusNavBar()
            return true
        }
        if (key !== Qt.Key_Down || !(field.activeFocus || field.editing || field.trailingFocused))
            return false
        if (firstAction) {
            InputKeys.focus(firstAction)
            return true
        }
        if (queryReady)
            return Boolean(results && results.focusPreferred(preferredKind))
        return Boolean(suggestionsRow && showSuggestions && suggestionsRow.focusList())
    }

    function activateSuggestion(index) {
        if (index < 0)
            return
        ItemActivation.open(Search.suggestions.get(index), {
                                "source": "suggestion",
                                "returnRoute": "search",
                                "browseRoute": ""
                            }, App, shell, Search.suggestions, index)
    }

    function activate() {
        if (accountsFocused) {
            openAccounts()
            return
        }
        if (retryButton && retryButton.activeFocus) {
            retrySearch()
            return
        }
        if (field.activeFocus && !field.editing) {
            field.activate()
            return
        }
        if (suggestionsRow && suggestionsRow.activeFocus) {
            activateSuggestion(suggestionsRow.currentIndex)
            return
        }
        if (results)
            results.activate()
    }

    function currentMediaItem() {
        if (suggestionsRow && suggestionsRow.activeFocus && suggestionsRow.currentIndex >= 0)
            return suggestionsRow.itemAt(suggestionsRow.currentIndex)
        return results && results.activeFocus ? results.currentItem() : ({})
    }

    function longPress() {
        return Boolean(results && results.activeFocus && results.longPress())
    }

    function back() {
        if (!(suggestionsRow && suggestionsRow.activeFocus) && !(results && results.activeFocus) && !actionFocused)
            return false
        field.focusField()
        return true
    }

    function retrySearch() {
        field.focusField()
        Search.retry()
    }

    readonly property real keyboardInset: {
        if (!Qt.inputMethod.visible)
            return 0
        const keyboard = Qt.inputMethod.keyboardRectangle
        if (keyboard.height <= 0)
            return 0
        const pageBottom = root.mapToItem(null, 0, root.height).y
        return Math.max(0, Math.min(root.height, pageBottom - keyboard.y))
    }

    // Keep the row selection and scroll offset after the first visit.
    component RetainedLoader: Loader {
        active: false
        onVisibleChanged: if (visible)
                              active = true
        Component.onCompleted: if (visible)
                                   active = true
    }

    ColumnLayout {
        anchors.fill: parent
        anchors.margins: Metrics.pageMarginPx
        anchors.bottomMargin: Metrics.pageMarginPx + root.keyboardInset
        spacing: Metrics.gapPx

        Behavior on anchors.bottomMargin {
            enabled: !Theme.reducedMotion
            NumberAnimation {
                duration: 120
                easing.type: Easing.OutCubic
            }
        }

        Item {
            Layout.fillWidth: true
            Layout.preferredHeight: field.implicitHeight

            TextFieldRow {
                id: field

                anchors.fill: parent
                iconName: "search"
                clearable: true
                placeholderText: qsTr("Search everything")
                inputMethodHints: Qt.ImhNoPredictiveText | Qt.ImhNoAutoUppercase
                enterKeyType: Qt.EnterKeySearch
                // Search what the viewer sees, the keyboard's unfinished word
                // included, as Android's own text fields do.
                onDisplayTextChanged: root.sendQuery()
                onAccepted: Search.submit()
            }

            RetainedLoader {
                anchors.right: parent.right
                anchors.verticalCenter: parent.verticalCenter
                anchors.rightMargin: Metrics.scaled(18) + field.trailingWidth
                width: Metrics.scaled(28)
                height: width
                visible: Search.busy
                sourceComponent: BusySpinner {
                    running: Search.busy
                }
            }
        }

        SecondaryText {
            objectName: "searchHint"
            Layout.fillWidth: true
            visible: !root.queryReady && field.displayText.trim().length > 0
            text: {
                const hint = Metrics.mobileLayout || !Theme.textEntryFollowsFocus ? qsTr(
                                                                                        "Type at least %1 characters, or press Search on the keyboard") :
                                                                                    qsTr("Type at least %1 characters, or press Enter")
                return hint.arg(Search.minimumQueryLength)
            }
            color: Theme.textMuted
            font.pixelSize: Metrics.bodySizePx
            wrapMode: Text.Wrap
            Accessible.role: Accessible.StaticText
            Accessible.name: text
        }

        RetainedLoader {
            id: suggestionsLoader

            Layout.fillWidth: true
            Layout.preferredHeight: implicitHeight
            visible: root.showSuggestions

            sourceComponent: MediaRow {
                title: qsTr("Suggestions")
                model: Search.suggestions
                shell: root.shell
                cardBadge: root.sourceBadge
                cardWidth: Metrics.cardWidth(root.width)
                cardGap: Metrics.gapPx
                enabledRow: !root.queryReady
                onActivated: index => root.activateSuggestion(index)
            }
        }

        // Nothing else fills the page while the suggestions are up, and a
        // layout spreads what it has over all the height it is given.
        Item {
            Layout.fillHeight: true
            visible: root.showSuggestions
        }

        EmptyPlaceholder {
            Layout.fillWidth: true
            Layout.fillHeight: true
            visible: !root.queryReady && !root.showSuggestions && !Search.suggestionsBusy
            title: qsTr("Start typing")
            detail: qsTr("Type a title or a name.")
        }

        Loader {
            id: failureLoader
            Layout.fillWidth: true
            Layout.fillHeight: root.showSearchFailure
            visible: root.showSearchFailure || root.partial
            active: visible

            sourceComponent: ColumnLayout {
                id: failure
                property alias action: retryAction
                property alias accounts: failureAccounts
                spacing: Metrics.scaled(14)

                Item {
                    visible: root.showSearchFailure
                    Layout.fillHeight: true
                }

                AppText {
                    visible: root.showSearchFailure
                    Layout.fillWidth: true
                    text: qsTr("Couldn't search")
                    font.pixelSize: Metrics.titleSizePx
                    font.weight: Font.DemiBold
                    horizontalAlignment: Text.AlignHCenter
                    wrapMode: Text.Wrap
                }

                readonly property bool inlineWarning: root.partial && width >= Metrics.scaled(760)
                Component.onCompleted: Accessible.announce(reason.text, Accessible.Polite)

                Reason {
                    id: reason
                    visible: !failure.inlineWarning
                    Layout.fillWidth: true
                }

                RowLayout {
                    Layout.alignment: root.showSearchFailure ? Qt.AlignHCenter : Qt.AlignLeft
                    Layout.fillWidth: false
                    Layout.maximumWidth: parent.width
                    spacing: Metrics.gapPx

                    Reason {
                        visible: failure.inlineWarning
                        Layout.fillWidth: false
                        Layout.maximumWidth: Math.max(0, failureLoader.width - (retryAction.visible
                                                                                ? retryAction.implicitWidth
                                                                                  + Metrics.gapPx : 0) - (
                                                          failureAccounts.visible ? failureAccounts.implicitWidth
                                                                                    + Metrics.gapPx : 0))
                    }
                    ActionButton {
                        id: retryAction
                        visible: Search.canRetry
                        text: qsTr("Try again")
                        iconName: "refresh"
                        Accessible.description: Search.warning
                        onClicked: root.retrySearch()
                    }
                    ActionButton {
                        id: failureAccounts
                        visible: Search.needsAccounts
                        Accessible.description: Search.warning
                        text: qsTr("Accounts")
                        onClicked: root.openAccounts()
                    }
                }

                Item {
                    visible: root.showSearchFailure
                    Layout.fillHeight: true
                }
            }
        }

        SecondaryText {
            Layout.fillWidth: true
            visible: root.queryReady && !Search.busy && Search.limitNotice.length > 0
            text: Search.limitNotice
            font.pixelSize: Metrics.bodySizePx
            wrapMode: Text.Wrap
            Accessible.role: Accessible.StaticText
            Accessible.name: text
            onVisibleChanged: if (visible && text)
                                  Accessible.announce(text, Accessible.Polite)
        }

        RetainedLoader {
            id: resultsLoader
            Layout.fillWidth: true
            Layout.fillHeight: true
            visible: root.queryReady && !root.showSearchFailure

            sourceComponent: RowStackView {
                id: stack
                sections: [
                    {
                        "key": "movies",
                        "headerBadge": root.rowBadge("movies", Search.movieResults),
                        "trailingAction": root.seeAllAction("movies", qsTr("Movies")),
                        "title": qsTr("Movies"),
                        "model": Search.movieResults,
                        "cardBadge": root.sourceBadge
                    },
                    {
                        "key": "series",
                        "headerBadge": root.rowBadge("series", Search.seriesResults),
                        "trailingAction": root.seeAllAction("series", qsTr("Series")),
                        "title": qsTr("Series"),
                        "model": Search.seriesResults,
                        "cardBadge": root.sourceBadge
                    },
                    {
                        "key": "episodes",
                        "headerBadge": root.rowBadge("episodes", Search.episodeResults),
                        "trailingAction": root.seeAllAction("episodes", qsTr("Episodes")),
                        "title": qsTr("Episodes"),
                        "model": Search.episodeResults,
                        "useSeriesPoster": true,
                        "preferEpisodeTitle": true,
                        "cardBadge": root.sourceBadge
                    },
                    {
                        "key": "people",
                        "headerBadge": root.rowBadge("people", Search.peopleResults),
                        "trailingAction": root.seeAllAction("people", qsTr("People")),
                        "title": qsTr("People"),
                        "model": Search.peopleResults,
                        "cardBadge": root.sourceBadge
                    },
                    {
                        "key": "music",
                        "headerBadge": root.rowBadge("music", Search.musicResults),
                        "trailingAction": root.seeAllAction("music", qsTr("Music")),
                        "title": qsTr("Music"),
                        "model": Search.musicResults,
                        "cardBadge": root.sourceBadge
                    },
                    {
                        "key": "other",
                        "headerBadge": root.rowBadge("other", Search.otherResults),
                        "trailingAction": root.seeAllAction("other", qsTr("More")),
                        "title": qsTr("More"),
                        "model": Search.otherResults,
                        "cardBadge": root.sourceBadge
                    }
                ]
                shell: root.shell
                contextReturnRoute: "search"
                rowSpacing: Metrics.sectionGapPx

                onCurrentSectionChanged: {
                    const section = sectionAt(currentSection)
                    if (section && activeFocus)
                        root.preferredKind = String(section.key || "")
                }
                onEdgeUp: root.partial ? InputKeys.focus(root.firstAction) : field.focusField()
                onActivated: (section, index, item) => root.activateResult(section, index, item)

                footer: Item {
                    width: stack.width
                    height: stack.height
                    visible: Search.resultCount === 0 && !Search.busy && !root.partial

                    AppText {
                        anchors.horizontalCenter: parent.horizontalCenter
                        anchors.verticalCenter: parent.verticalCenter
                        text: qsTr("No Results")
                        font.pixelSize: Metrics.bodySizePx + Metrics.scaled(10)
                        font.weight: Font.DemiBold
                    }
                }
            }
        }
    }

    component Reason: SecondaryText {
        text: Search.warning || qsTr("Check your connection to the server, then try again.")
        font.pixelSize: Metrics.bodySizePx
        color: root.partial ? Theme.textPrimary : Theme.textSecondary
        Accessible.role: Accessible.StaticText
        Accessible.name: text
        horizontalAlignment: root.showSearchFailure ? Text.AlignHCenter : Text.AlignLeft
        wrapMode: Text.Wrap
    }
}
