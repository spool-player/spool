import QtQuick
import QtQuick.Layouts
import QtQuick.Controls
import QtQuick.Dialogs
import "../theme"
import "../primitives"
import "../pages"

FocusScope {
    id: root
    required property var shell
    property bool blocked: false
    readonly property bool opened: phase !== ""
    property string phase: ""
    // Each is { urls, playNow }.
    property var pendingDrops: []
    // Opened for Spool from another app: that already says "play this now".
    property bool playNow: false
    readonly property bool openingFromOutside: playNow || pendingDrops.some(drop => drop.playNow)
    property var packages: []
    property var media: []
    property var preview: ({})
    property string errorMessage: ""
    property var returnFocus: null
    property string classificationRequestId: ""
    property string inspectionRequestId: ""
    property string installationToken: ""
    property string installationModuleId: ""
    readonly property bool installationProgressVisible: installationToken.length > 0 && Store.transfers.some(transfer
                                                                                                             => String(
                                                                                                                    transfer.operationToken
                                                                                                                    || "")
                                                                                                                === installationToken)
    readonly property var buttons: [cancelButton, inspectButton, playButton, appendButton, installButton,
        nextButton].filter(b => b.visible && b.enabled)
    anchors.fill: parent
    visible: opened && !blocked && (phase !== "installing" || !installationProgressVisible)

    function submitUrls(urls, playNow = false) {
        const ordered = []
        for (let i = 0; i < urls.length; ++i)
            ordered.push(urls[i])
        if (ordered.length === 0)
            return
        pendingDrops = pendingDrops.concat([
                                               {
                                                   "urls": ordered,
                                                   "playNow": playNow
                                               }
                                           ])
        drain()
    }
    function drain() {
        // Whatever is still open from the last request, nobody is going to use.
        if (!opened)
            Store.releaseFiles()
        if (blocked || opened || (filePicker.item && filePicker.item.visible) || pendingDrops.length === 0)
            return
        const drop = pendingDrops[0]
        playNow = drop.playNow
        pendingDrops = pendingDrops.slice(1)
        packages = []
        media = []
        returnFocus = root.Window.window ? root.Window.window.activeFocusItem : null
        errorMessage = ""
        showPhase("classifying")
        classificationRequestId = Store.classifyFiles(drop.urls)
    }
    function chooseClassifiedFiles() {
        if (packages.length > 0 && media.length > 0)
            showPhase("mixed")
        else if (packages.length > 0)
            inspectNext()
        else if (Player.sessionActive && !playNow)
            showPhase("media")
        else {
            const urls = media.slice()
            finish()
            App.playLocalFiles(urls, false)
        }
    }
    function showPhase(value) {
        phase = value
        Qt.callLater(function () {
            if (root.visible)
                cancelButton.forceActiveFocus()
        })
    }
    function inspectNext() {
        media = []
        if (packages.length === 0) {
            finish()
            return
        }
        preview = ({})
        errorMessage = ""
        showPhase("inspecting")
        inspectionRequestId = Store.inspectFile(packages[0])
    }
    function finish() {
        const operationId = installationToken || String(preview.token || "") || inspectionRequestId
        if (operationId)
            Store.cancelInspection(operationId)
        phase = ""
        preview = ({})
        classificationRequestId = ""
        inspectionRequestId = ""
        installationToken = ""
        installationModuleId = ""
        packages = []
        media = []
        playNow = false
        if (returnFocus && !blocked)
            InputKeys.focus(returnFocus)
        returnFocus = null
        Qt.callLater(drain)
    }
    function playFiles(append) {
        const urls = media.slice()
        finish()
        App.playLocalFiles(urls, append)
    }
    function install() {
        if (phase !== "consent" || !preview.token)
            return
        installationToken = String(preview.token)
        installationModuleId = String(preview.id)
        showPhase("installing")
        Store.installInspected(installationToken)
    }
    function openFiles() {
        if (blocked || opened || (filePicker.item && filePicker.item.visible))
            return
        const useSystemDialog = Qt.platform.os !== "osx" || Settings.values["appearance/systemFileDialogs"] !== false
        const options = useSystemDialog ? 0 : FileDialog.DontUseNativeDialog
        if (!filePicker.item || filePicker.item.options !== options) {
            const currentFolder = filePicker.item ? filePicker.item.currentFolder : null
            filePicker.active = false
            filePicker.active = true
            filePicker.item.options = options
            if (currentFolder)
                filePicker.item.currentFolder = currentFolder
        }
        filePicker.item.open()
    }
    function back() {
        if (phase !== "installing")
            finish()
        return true
    }
    function routeKey(key, inputPhase, repeat) {
        if (InputKeys.isBack(key, false, false))
            return false
        const selected = buttons.findIndex(b => b.activeFocus)
        if (InputKeys.isAccept(key)) {
            if (inputPhase === "press" && !repeat && selected < 0)
                cancelButton.forceActiveFocus()
            return true
        }
        if (InputKeys.isDirection(key) && inputPhase === "press") {
            if (selected < 0) {
                cancelButton.forceActiveFocus()
                return true
            }
            if (key === Qt.Key_Up || key === Qt.Key_Down)
                details.contentItem.contentY = Math.max(0, Math.min(details.contentItem.contentHeight - details.height,
                                                                    details.contentItem.contentY + (key === Qt.Key_Down
                                                                                                    ? 1 : -1)
                                                                    * Metrics.scaled(80)))
            else
                buttons[Math.max(0, Math.min(buttons.length - 1, selected + (key === Qt.Key_Right ? 1 :
                                                                                                    -1)))].forceActiveFocus(
                            )
        }
        return true
    }
    function activate() {
        // KeyRouter owns fresh-press/held-key suppression; opening releases never activate.
        const button = buttons.find(b => b.activeFocus)
        if (!button) {
            cancelButton.forceActiveFocus()
            return
        }
        button.clicked()
    }
    function describeList(label, values) {
        return label + ":\n" + (values && values.length ? values.map(v => "• " + String(v)).join("\n") :
                                                          "None declared") + "\n\n"
    }
    function packageDescription() {
        const p = preview
        const source = p.host ? (p.linkHost && p.linkHost !== p.host ? qsTr(
                                                                           "download from %1, through a link on %2").arg(
                                                                           String(p.host)).arg(String(p.linkHost)) :
                                                                       qsTr("download from %1").arg(String(p.host))) :
                                qsTr("local file")
        const versionText = p.isUpdate ? qsTr("%1 → %2").arg(String(p.installedVersion)).arg(String(p.version || "")) : String(
                                             p.version || "")
        return qsTr(
                    "Provider: %1\nID: %2\nPublisher (not verified): %3\nSource: %4 — unverified executable provider code\nInstalled source: %5\nVersion: %6\n\n%7\n\n%8%9%10%11%12%13%14SHA-256 (byte integrity only, not publisher authentication):\n%15\n\n%16\n\nInstallation approval does not approve sign-in, PIN access or network destinations.").arg(
                    String(p.name || "")).arg(String(p.id || "")).arg(String(p.publisher || qsTr("Not supplied"))).arg(
                    source).arg(String(p.installedProvenance || qsTr("Not installed"))).arg(versionText).arg(String(
                                                                                                                 p.summary
                                                                                                                 || "")).arg(
                    describeList(qsTr("Capabilities"), p.capabilities)).arg(describeList(qsTr("Network origins"),
                                                                                         p.origins)).arg(
                    p.unknownCapabilities && p.unknownCapabilities.length ? describeList(qsTr(
                                                                                             "Asks for features this version of Spool does not have"),
                                                                                         p.unknownCapabilities) :
                                                                            "").arg(describeList(qsTr(
                                                                                                     "Added capabilities"),
                                                                                                 p.addedCapabilities)).arg(
                    describeList(qsTr("Removed capabilities"), p.removedCapabilities)).arg(describeList(qsTr(
                                                                                                            "Added origins"),
                                                                                                        p.addedOrigins)).arg(
                    describeList(qsTr("Removed origins"), p.removedOrigins)).arg(String(p.sha256 || "")).arg(String(
                                                                                                                 p.warning
                                                                                                                 || qsTr("Installing a provider runs code that may access accounts and credentials you approve. Active accounts may restart. Install only if you trust this exact file.")))
    }
    onBlockedChanged: {
        if (!blocked) {
            Qt.callLater(function () {
                if (root.visible)
                    cancelButton.forceActiveFocus()
                else
                    root.drain()
            })
        }
    }
    Connections {
        target: Store
        function onFilesClassified(requestId, packages, media, error) {
            if (root.phase !== "classifying" || requestId !== root.classificationRequestId)
                return
            root.classificationRequestId = ""
            if (error) {
                root.finish()
                App.showErrorToast(String(error))
                return
            }
            root.packages = packages
            root.media = media
            root.chooseClassifiedFiles()
        }
        function onFileInspectionFinished(requestId, preview, error) {
            if (root.phase !== "inspecting" || requestId !== root.inspectionRequestId)
                return
            root.inspectionRequestId = ""
            if (error) {
                root.errorMessage = String(error)
                root.showPhase("error")
                return
            }
            root.preview = preview
            root.showPhase("consent")
        }
        function onFileInstallationFinished(token, moduleId, error) {
            if (root.phase !== "installing" || token !== root.installationToken || (moduleId.length > 0 && moduleId
                                                                                    !== root.installationModuleId))
                return
            root.installationToken = ""
            root.installationModuleId = ""
            if (error) {
                root.errorMessage = String(error)
                root.showPhase("error")
                return
            }
            root.packages = root.packages.slice(1)
            root.inspectNext()
        }
    }
    Loader {
        id: filePicker
        active: false
        sourceComponent: DesktopFileDialog {
            title: qsTr("Open files or Spool provider packages (.szo)")
            fileMode: FileDialog.OpenFiles
            nameFilters: [qsTr("All files (*)")]
            onAccepted: root.submitUrls(selectedFiles)
            onVisibleChanged: if (!visible)
                                  Qt.callLater(root.drain)
        }
    }
    Rectangle {
        anchors.fill: parent
        color: "#99000000"
        MouseArea {
            anchors.fill: parent
        }
    }
    Surface {
        anchors.centerIn: parent
        width: Math.min(parent.width - 24, Metrics.scaled(760))
        height: Math.min(parent.height - 24, Metrics.scaled(700))
        elevated: true
        baseColor: Theme.bgPanel
        PopupShield {}
        ColumnLayout {
            anchors.fill: parent
            anchors.margins: Math.min(Metrics.scaled(24), parent.width / 12)
            spacing: Metrics.scaled(12)
            AppText {
                Layout.fillWidth: true
                text: root.phase === "consent" ? (root.preview.isUpdate ? qsTr("Update provider?") : qsTr(
                                                                              "Install provider?")) : root.phase
                                                 === "mixed" ? qsTr("Providers and media were dropped together") :
                                                               root.phase === "media" ? qsTr("Open local media") :
                                                                                        root.phase === "error" ? qsTr(
                                                                                                                     "Could not install provider") :
                                                                                                                 root.phase
                                                                                                                 === "installing"
                                                                                                                 ? qsTr("Installing provider…") :
                                                                                                                   root.phase
                                                                                                                   === "classifying"
                                                                                                                   ? qsTr("Checking files…") :
                                                                                                                     qsTr("Inspecting provider…")
                textFormat: Text.PlainText
                font.pixelSize: Metrics.titleSizePx
                wrapMode: Text.Wrap
            }
            ScrollView {
                id: details
                Layout.fillWidth: true
                Layout.fillHeight: true
                clip: true
                contentWidth: availableWidth
                AppText {
                    width: details.availableWidth
                    textFormat: Text.PlainText
                    wrapMode: Text.WrapAnywhere
                    text: root.phase === "consent" ? root.packageDescription() : root.phase === "error"
                                                     ? root.errorMessage : root.phase === "mixed" ? qsTr(
                                                                                                        "%1, %2. Choose one operation; nothing has been installed or played. Each provider is inspected and approved separately.").arg(
                                                                                                        qsTr("%n provider packages",
                                                                                                             "", root.packages.length)).arg(
                                                                                                        qsTr("%n media files",
                                                                                                             "", root.media.length)) :
                                                                                                    root.phase
                                                                                                    === "media" ? qsTr(
                                                                                                                      "Play %n files in their supplied order, or add them to the current local queue. Play now replaces the current playback. Playlist formats are handled by mpv. Mounted shares and UNC paths are preserved; availability and network protocol support depend on mpv.",
                                                                                                                      "", root.media.length)
                                                                                                                  + (Player.localPlaylist
                                                                                                                     ? "" : "\n\n"
                                                                                                                       + qsTr("Add to queue is available for local file sessions, not provider or group sessions.")) :
                                                                                                                  root.phase
                                                                                                                  === "inspecting"
                                                                                                                  ? qsTr("Reading the package without executing its JavaScript or QML. Cancel is the default.") :
                                                                                                                    root.phase
                                                                                                                    === "classifying"
                                                                                                                    ? qsTr("Checking package contents away from the interface thread. Nothing is installed or played until classification finishes.") :
                                                                                                                      qsTr("Installing the exact approved package. See installation progress.")
                    font.pixelSize: Metrics.bodySizePx
                }
            }
            Flow {
                Layout.fillWidth: true
                Layout.preferredHeight: childrenRect.height
                spacing: Metrics.scaled(8)
                ActionButton {
                    id: cancelButton
                    text: qsTr("Cancel")
                    enabled: root.phase !== "installing"
                    onClicked: root.finish()
                }
                ActionButton {
                    id: inspectButton
                    text: qsTr("Inspect providers")
                    visible: root.phase === "mixed"
                    onClicked: root.inspectNext()
                }
                ActionButton {
                    id: playButton
                    text: qsTr("Play now")
                    visible: root.phase === "mixed" || root.phase === "media"
                    onClicked: root.playFiles(false)
                }
                ActionButton {
                    id: appendButton
                    text: qsTr("Add to queue")
                    visible: root.phase === "mixed" || root.phase === "media"
                    enabled: Player.localPlaylist
                    onClicked: root.playFiles(true)
                }
                ActionButton {
                    id: installButton
                    text: root.preview.isUpdate ? qsTr("Trust and update") : qsTr("Trust and install")
                    visible: root.phase === "consent"
                    onClicked: root.install()
                }
                ActionButton {
                    id: nextButton
                    text: qsTr("Skip this package")
                    visible: root.phase === "error" && root.packages.length > 1
                    onClicked: {
                        root.packages = root.packages.slice(1)
                        root.inspectNext()
                    }
                }
            }
        }
    }
}
