import QtQuick
import "../primitives"

ConfirmationDialog {
    id: root
    required property var request
    Component.onCompleted: Qt.inputMethod.hide()
    title: {
        const kind = root.request.kind
        if (kind === "signIn")
            return qsTr("Unencrypted connection")
        if (kind === "lan")
            return qsTr("Search local network?")
        if (kind === "domain")
            return qsTr("Allow %1 and its servers?").arg(String(root.request.domain || ""))
        return qsTr("Allow provider connection?")
    }
    message: {
        const consent = root.request
        const owner = String(consent.provider || "") + (consent.account ? " — " + consent.account : "")
        if (consent.kind === "signIn")
            return qsTr("Anyone on the network could read your sign-in details and what you watch on %1.").arg(
                        consent.origin)
        if (consent.kind === "lan")
            return qsTr(
                        "%1 wants to search nearby private networks for servers.\n\nThis sends bounded, unauthenticated HTTP requests. It does not sign in or allow authenticated connections to discovered servers.").arg(
                        owner)
        if (consent.kind === "domain")
            return qsTr(
                        "%1 wants permission to connect to %2 and every server under it, over HTTPS, for this account.\n\nAllow only if you trust this destination.").arg(
                        owner).arg(String(consent.domain || ""))
        const request = qsTr("%1 wants permission to connect to this address:\n\n%2").arg(owner).arg(String(
                                                                                                         consent.origin
                                                                                                         || ""))
        const warning = consent.unencrypted ? "\n\n" + qsTr(
                                                  "This connection is unencrypted. Other people on the network may be able to read or change its traffic.") :
                                              ""
        const home = consent.leadsHome ? "\n\n" + qsTr("This address points to a device on the same network as you.") :
                                         ""
        return request + warning + home + "\n\n" + qsTr("Allow only if you trust this destination.")
    }
    confirmText: root.request.kind === "signIn" ? qsTr("Go on without encryption") : root.request.kind === "lan" ? qsTr(
                                                                                                                       "Search") :
                                                                                                                   qsTr("Allow")
}
