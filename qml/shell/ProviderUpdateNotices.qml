import QtQuick

// Says when providers were updated. Installs that land within groupWindowMs
// of each other become one notice, and nothing is said while `held` (the
// player has the screen); the notice waits for it.
Item {
    id: root

    property var store: Store
    property bool held: false
    property int groupWindowMs: 1500
    property var pending: []

    // detailsId names a provider with notes or changes to show, else empty.
    signal notify(string message, string detailsId)

    Connections {
        target: root.store
        function onUpdated(id, name, version, background) {
            const notice = {
                "id": id,
                "name": name,
                "version": version
            }
            root.pending = root.pending.filter(entry => entry.id !== id).concat([notice])
            timer.restart()
        }
    }

    Timer {
        id: timer
        interval: root.groupWindowMs
        onTriggered: root.flush()
    }

    onHeldChanged: if (!held && pending.length > 0)
                       timer.restart()

    function flush() {
        const notices = pending
        if (notices.length === 0 || held)
            return
        pending = []
        const names = notices.map(notice => notice.name)
        const together = qsTr("%1 and %2 updated").arg(names.slice(0, -1).join(", ")).arg(names[names.length - 1])
        const message = notices.length === 1 ? qsTr("%1 updated to %2").arg(notices[0].name).arg(notices[0].version) :
                                               together
        const info = store.updateInfo || ({})
        const described = notices.find(notice => {
            const entry = info[notice.id]
            return entry && (String(entry.notes || "").length > 0 || (entry.changes || []).length > 0)
        })
        notify(message, described ? described.id : "")
    }
}
