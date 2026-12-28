import QtQuick
import QtTest
import "../../qml/pages/SourceActions.js" as SourceActions

// The card's one labelled action: eight rules, first match wins.
TestCase {
    name: "SourceActions"

    function row(id, extra) {
        return Object.assign({
                                 id: id,
                                 moduleId: "example.server",
                                 address: "media.lan:8096",
                                 kind: "server",
                                 profileSet: "set",
                                 profile: id,
                                 profiles: true,
                                 providerName: "Jellyfin",
                                 label: id,
                                 detail: "media",
                                 enabled: false,
                                 running: false,
                                 pending: false,
                                 removing: false,
                                 locked: false,
                                 needsSignIn: false,
                                 connectionState: "locked",
                                 issues: []
                             }, extra || {})
    }
    function source(rows) {
        return SourceActions.buildSources(rows)[0]
    }
    function watching(extra) {
        return row("SachK", Object.assign({
                                              enabled: true,
                                              running: true,
                                              connectionState: "active"
                                          }, extra || {}))
    }
    readonly property var errorIssue: ({
                                           code: "addons_broken",
                                           severity: "error",
                                           summary: "No add-on works.",
                                           action: "settings",
                                           actionLabel: "Fix add-ons"
                                       })
    readonly property var warningIssue: ({
                                             code: "addons_blocked",
                                             severity: "warning",
                                             summary: "1 add-on needs a streaming server.",
                                             action: "settings",
                                             actionLabel: "Review add-ons"
                                         })
    readonly property var update: ({
                                       id: "example.server",
                                       version: "0.2.1"
                                   })

    // Nobody is trying: no spinner, and no word of connecting.
    function test_offline() {
        const paused = row("SachK", {
                               enabled: true,
                               connectionState: "offline"
                           })
        const status = SourceActions.statusOf(source([paused]))
        compare(status.text, "Offline")
        verify(!status.busy)
    }

    function test_rules_data() {
        return [
                    {
                        tag: "1 opening beats everything",
                        rows: [watching({
                                            pending: true,
                                            needsSignIn: true,
                                            issues: [errorIssue]
                                        })],
                        update: true,
                        action: "cancel",
                        label: "Cancel"
                    },
                    {
                        tag: "2 needs sign-in beats a failed connection",
                        rows: [row("SachK", {
                                       enabled: true,
                                       needsSignIn: true,
                                       connectionState: "failed",
                                       issues: [errorIssue]
                                   })],
                        update: true,
                        action: "signIn",
                        label: "Sign in again"
                    },
                    {
                        tag: "3 can't connect",
                        rows: [row("SachK", {
                                       enabled: true,
                                       connectionState: "failed",
                                       issues: [errorIssue]
                                   })],
                        update: true,
                        action: "retry",
                        label: "Try again"
                    },
                    {
                        tag: "4 an error issue beats an update",
                        rows: [watching({
                                            issues: [warningIssue, errorIssue]
                                        })],
                        update: true,
                        action: "issue",
                        label: "Fix add-ons"
                    },
                    {
                        tag: "4 an error issue without an action is skipped",
                        rows: [watching({
                                            issues: [Object.assign({}, errorIssue, {
                                                                       action: "",
                                                                       actionLabel: ""
                                                                   }), warningIssue]
                                        })],
                        update: false,
                        action: "issue",
                        label: "Review add-ons"
                    },
                    {
                        tag: "5 an update beats a warning",
                        rows: [watching({
                                            issues: [warningIssue]
                                        })],
                        update: true,
                        action: "update",
                        label: "Update to 0.2.1"
                    },
                    {
                        tag: "6 a warning issue",
                        rows: [watching({
                                            issues: [warningIssue]
                                        })],
                        update: false,
                        action: "issue",
                        label: "Review add-ons"
                    },
                    {
                        tag: "7 nobody watching, one person",
                        rows: [row("SachK")],
                        update: false,
                        action: "watch",
                        label: "Watch as SachK"
                    },
                    {
                        tag: "8 nobody watching, two people",
                        rows: [row("SachK"), row("Alex")],
                        update: false,
                        action: "manage",
                        label: "Manage"
                    },
                    {
                        tag: "8 an info issue changes nothing",
                        rows: [watching({
                                            issues: [
                                                {
                                                    code: "addons_unused",
                                                    severity: "info",
                                                    summary: "1 add-on isn't used by Spool.",
                                                    action: "",
                                                    actionLabel: ""
                                                }
                                            ]
                                        })],
                        update: false,
                        action: "manage",
                        label: "Manage"
                    }
                ]
    }
    function test_rules(data) {
        const primary = SourceActions.primaryAction(source(data.rows), data.update ? update : null)
        compare(primary.action, data.action)
        compare(primary.label, data.label)
    }

    function test_updateNeedsViewer() {
        verify(!SourceActions.updateNeedsViewer(null, "ask"))
        verify(!SourceActions.updateNeedsViewer(update, "auto"))
        verify(SourceActions.updateNeedsViewer(update, "ask"))
        verify(SourceActions.updateNeedsViewer(update, "manual"))
        verify(SourceActions.updateNeedsViewer(Object.assign({
                                                                 review: true
                                                             }, update), "auto"), "review waits under any policy")
    }

    function test_wording() {
        const server = source([watching()])
        compare(server.title, "media")
        compare(server.subtitle, "Jellyfin · media.lan:8096")
        compare(SourceActions.statusOf(server).text, "Watching as SachK")
        compare(SourceActions.addLabel(server), "Add a profile")
        const account = source([row("Stremio", {
                                        kind: "account",
                                        address: "",
                                        providerName: "Stremio",
                                        detail: "alex@example.com",
                                        enabled: true,
                                        running: true,
                                        connectionState: "active"
                                    })])
        compare(account.title, "Stremio")
        compare(account.subtitle, "alex@example.com")
        compare(SourceActions.removeSourceMessage(account),
                "Remove Stremio from Spool on this device? Your Stremio account itself is not deleted.")
        compare(SourceActions.removeSourceMessage(server),
                "Remove media from Spool on this device? Nothing is deleted from the server.")
        compare(SourceActions.statusOf(account).text, "Connected", "a name that adds nothing is not repeated")
        compare(SourceActions.addLabel(account), "Add another account")
    }

    function test_attention() {
        verify(!SourceActions.needsAttention([watching()], [update], "auto"))
        verify(SourceActions.needsAttention([watching()], [update], "ask"))
        verify(SourceActions.needsAttention([row("SachK", {
                                                     needsSignIn: true
                                                 })], [], "auto"))
        verify(SourceActions.needsAttention([watching({
                                                          issues: [warningIssue]
                                                      })], [], "auto"))
        verify(!SourceActions.needsAttention([watching({
                                                           issues: [
                                                               {
                                                                   code: "note",
                                                                   severity: "info",
                                                                   summary: "A note."
                                                               }
                                                           ]
                                                       })], [], "auto"), "an info note is not a reason to look")
        const dismissed = Object.assign({}, update, {
                                            dismissed: true
                                        })
        verify(!SourceActions.needsAttention([watching()], [dismissed], "ask"),
               "an update put off with Not now no longer lights the dot")
        verify(SourceActions.updateNeedsViewer(dismissed, "ask"), "the card still offers it")
    }
}
