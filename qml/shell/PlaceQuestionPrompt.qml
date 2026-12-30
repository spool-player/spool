pragma ComponentBehavior: Bound

import QtQuick
import "../primitives"
import "../primitives/Clock.js" as Clock

// Play was pressed on a film that went on elsewhere while it was paused here.
// The film waits, paused, for the viewer to say where to go on.
Loader {
    id: root
    objectName: "placeQuestion"

    required property var player
    readonly property var question: player.placeQuestion || ({})
    signal closePlayer

    anchors.fill: parent
    active: question.hereSeconds !== undefined

    sourceComponent: ConfirmationDialog {
        readonly property bool finished: Boolean(root.question.finished)
        readonly property string stay: qsTr("Stay at %1").arg(Clock.format(root.question.hereSeconds))
        title: finished ? qsTr("Finished on another device") : qsTr("Watched on another device")
        cancelText: ""
        confirmText: finished ? stay : qsTr("Continue at %1").arg(Clock.format(root.question.seconds))
        extraChoices: [finished ? qsTr("Close") : stay]

        Accessible.role: Accessible.Dialog
        Accessible.name: title
        Component.onCompleted: Qt.callLater(function () {
            if (root.active)
                Accessible.announce(title, Accessible.Assertive)
        })
        onAccepted: if (!unread.running)
                        root.player.answerPlaceQuestion(!finished)
        onExtraChosen: if (!unread.running)
                           finished ? root.closePlayer() : root.player.answerPlaceQuestion(false)
        onDismissed: root.player.dismissPlaceQuestion()

        // A second tap on Play, or an OK meant for the player, comes too early
        // to be an answer.
        Timer {
            id: unread
            interval: 700
            running: true
        }
    }
}
