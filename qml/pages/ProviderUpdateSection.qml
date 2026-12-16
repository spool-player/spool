pragma ComponentBehavior: Bound

import QtQuick
import QtQuick.Layouts
import "../theme"
import "../primitives"
import "SourceActions.js" as SourceActions

// The provider group of a source's page: which version runs, where it came
// from, and an update when one waits for the viewer. The update engine owns
// the full version of this section; this one keeps its contract so the page
// can mount either.
ColumnLayout {
    id: root

    property string moduleId: ""
    // The page root. The section parents any dialog it opens to this item.
    property Item overlayParent: null
    // True while the section shows a dialog. The page then forwards its
    // routeKey / activate / back to the section.
    readonly property bool modalVisible: false

    // Focusable controls in visual order, for the page's focus chain. Each has
    // `focusKey` (a string starting "update:") and `clicked()`.
    function controls() {
        return [updateButton].filter(item => item.visible && item.enabled)
    }
    function routeKey(key, phase, repeat) {
        return false
    }
    function activate() {
    }
    function back() {
        return false
    }

    readonly property var installedModule: Providers.modules.find(module => module.id === moduleId) || null
    readonly property var provenanceEntry: Store.installedProviders.find(entry => entry.id === moduleId) || null
    readonly property string provenance: provenanceEntry ? String(provenanceEntry.provenance) : "unknown"
    readonly property string provenanceText: ({
                                                  native: "Built into Spool",
                                                  bundled: "Bundled with Spool",
                                                  official: "Spool provider store",
                                                  community: "Community provider store",
                                                  url: "Installed from a provider link",
                                                  file: "Installed from a local file (unverified publisher)",
                                                  unknown: "Installation source not recorded"
                                              })[provenance] || "Installation source not recorded"
    readonly property var updateEntry: {
        const entry = SourceActions.updateFor(Store.updates, moduleId)
        return SourceActions.updateNeedsViewer(entry, Settings.value("providers/updates")) ? entry : null
    }
    readonly property bool busy: Boolean(Store.busy[moduleId])

    spacing: Metrics.scaled(10)
    visible: Boolean(installedModule)

    GroupHeader {
        objectName: "updateSectionHeader"
        Layout.fillWidth: true
        title: (root.installedModule ? root.installedModule.name : "") + " provider"
    }
    AppText {
        objectName: "providerVersion"
        Layout.fillWidth: true
        text: "Version " + (root.installedModule ? root.installedModule.version : "")
        font.pixelSize: Metrics.bodySizePx
        font.weight: Font.Medium
    }
    SecondaryText {
        objectName: "providerProvenance"
        Layout.fillWidth: true
        text: [root.provenanceText, root.installedModule && root.installedModule.publisher ? "by "
                                                                                             + root.installedModule.publisher :
                                                                                             ""].filter(part
                                                                                                        => part.length
                                                                                                           > 0).join(
            " · ")
        color: Theme.textMuted
        wrapMode: Text.WordWrap
    }
    ActionButton {
        id: updateButton
        objectName: "updateButton"
        readonly property string focusKey: "update:install"
        visible: Boolean(root.updateEntry && Store.storeAvailable && root.provenance !== "file")
        enabled: !root.busy
        kind: "secondary"
        iconName: "system_update"
        text: root.busy ? "Updating…" : "Update to " + (root.updateEntry ? root.updateEntry.version : "")
        onClicked: Store.update(root.moduleId)
    }
}
