// SPDX-License-Identifier: EUPL-1.2
// Who plays a split game. Each pad answers for itself, the way a console
// does: ✕ joins, ←→ changes its player's profile, ○ leaves, Options starts,
// □ plays alone. The keyboard has the buttons at the bottom.
//   open(folder, version, title, maxPlayers)
// kiosk.padPressed() brings the pads' presses here while this is open
// (kiosk.setPadsToDialog); the main page gets none of them.
import QtQuick

Rectangle {
    id: w
    objectName: "whoPlays"
    property real u: 1
    property string okKey: "✕"
    property string backKey: "○"
    property string aloneKey: "□"
    property string startKey: "Options"
    property bool padHints: true

    property string folder
    property string version
    property string title
    property int maxPlayers: 2
    // [{profile: id or "+new", pads: [{key, name}]}]
    property var seats: []
    property string note
    property int button: 0       // 0 start, 1 alone, 2 cancel; for the keyboard
    readonly property bool ready: seats.length > 0 && seats.every(s => s.profile !== "+new")

    signal newProfile(string key)

    anchors.fill: parent
    visible: false
    color: Qt.rgba(0, 0, 0, 0.8)

    function open(f, v, t, max) {
        folder = f
        version = v
        title = t
        maxPlayers = max
        seats = []
        note = ""
        button = 0
        visible = true
        kiosk.setPadsToDialog(true)
    }
    function close() {
        visible = false
        kiosk.setPadsToDialog(false)
    }
    function start() {
        if (!ready) {
            note = seats.length === 0 ? qsTr("Nobody has joined yet") : qsTr("Pick a profile first")
            return
        }
        const f = folder, v = version, list = seats.map(s => ({profile: s.profile, pads: s.pads.map(p => p.key)}))
        close()
        kiosk.playTogether(f, v, list)
    }
    function alone() {
        const f = folder, v = version
        close()
        kiosk.playAlone(f, v)
    }
    function nameOf(id) {
        if (id === "+new")
            return qsTr("New local profile…")
        const p = kiosk.profiles.find(p => p.id === id)
        return p ? p.name : id
    }
    function seatOf(key) { return seats.findIndex(s => s.pads.some(p => p.key === key)) }
    function taken(id) { return seats.some(s => s.profile === id) }
    function changed() { seats = seats.slice() }

    function join(key, name) {
        note = ""
        const owner = kiosk.padOwner(key)
        const at = seats.findIndex(s => s.profile === owner)
        if (owner !== "" && at >= 0) {
            seats[at].pads.push({key: key, name: name})
            changed()
            return
        }
        if (seats.length >= maxPlayers) {
            note = qsTr("%1 takes %2 players at most").arg(title).arg(maxPlayers)
            return
        }
        let id = owner
        if (id === "" && !taken(kiosk.profile))
            id = kiosk.profile
        if (id === "") {
            const free = kiosk.profiles.find(p => !taken(p.id))
            id = free ? free.id : "+new"
        }
        seats.push({profile: id, pads: [{key: key, name: name}]})
        changed()
    }
    function leave(i, key) {
        seats[i].pads = seats[i].pads.filter(p => p.key !== key)
        if (seats[i].pads.length === 0)
            seats.splice(i, 1)
        changed()
    }
    // The next profile nobody else has, then the new one.
    function cycle(i, step) {
        const ids = kiosk.profiles.map(p => p.id).filter(id => id === seats[i].profile || !taken(id))
        ids.push("+new")
        seats[i].profile = ids[(ids.indexOf(seats[i].profile) + step + ids.length) % ids.length]
        changed()
    }

    function padPressed(key, name, what) {
        note = ""
        const i = seatOf(key)
        switch (what) {
        case "ok":
            if (i < 0)
                join(key, name)
            else if (seats[i].profile === "+new")
                newProfile(key)
            break
        case "back":
            if (i >= 0)
                leave(i, key)
            else
                close()
            break
        case "left":
        case "right":
            if (i >= 0)
                cycle(i, what === "left" ? -1 : 1)
            break
        case "start":
            start()
            break
        case "alone":
            alone()
            break
        }
    }
    // The keyboard's new name for the pad's player.
    function profileAdded(key, id) {
        const i = seatOf(key)
        if (i >= 0) {
            seats[i].profile = id
            changed()
        }
    }
    function padsChanged() {
        for (let i = seats.length - 1; i >= 0; --i) {
            seats[i].pads = seats[i].pads.filter(p => kiosk.pads.some(c => c.key === p.key))
            if (seats[i].pads.length === 0)
                seats.splice(i, 1)
        }
        changed()
    }

    function handleKey(e) {
        switch (e.key) {
        case Qt.Key_Left: button = Math.max(0, button - 1); return
        case Qt.Key_Right: button = Math.min(2, button + 1); return
        case Qt.Key_Return: case Qt.Key_Enter: case Qt.Key_Space:
            if (button === 0)
                start()
            else if (button === 1)
                alone()
            else
                close()
            return
        case Qt.Key_Escape: case Qt.Key_Backspace: close(); return
        }
    }

    Rectangle {
        anchors.centerIn: parent
        width: Math.min(parent.width - 100 * w.u, 1100 * w.u)
        height: col.implicitHeight + 90 * w.u
        radius: 18 * w.u
        color: Theme.panel
        border.color: Theme.accent
        border.width: 3 * w.u
        Column {
            id: col
            anchors.centerIn: parent
            width: parent.width - 100 * w.u
            spacing: 20 * w.u
            Text {
                width: parent.width
                text: qsTr("Who is playing %1?").arg(w.title)
                color: Theme.text
                font.pixelSize: 44 * w.u
                font.bold: true
                wrapMode: Text.Wrap
                horizontalAlignment: Text.AlignHCenter
            }
            Repeater {
                model: w.maxPlayers
                Rectangle {
                    required property int index
                    readonly property var seat: index < w.seats.length ? w.seats[index] : null
                    width: col.width
                    height: 92 * w.u
                    radius: 12 * w.u
                    color: seat ? Theme.card : "transparent"
                    border.color: Theme.card
                    border.width: 2 * w.u
                    Text {
                        id: number
                        anchors { left: parent.left; leftMargin: 26 * w.u; verticalCenter: parent.verticalCenter }
                        text: qsTr("Player %1").arg(parent.index + 1)
                        color: Theme.dim
                        font.pixelSize: 26 * w.u
                    }
                    Column {
                        anchors { left: number.right; leftMargin: 32 * w.u; right: parent.right
                                  rightMargin: 26 * w.u; verticalCenter: parent.verticalCenter }
                        Text {
                            width: parent.width
                            text: parent.parent.seat ? "‹  " + w.nameOf(parent.parent.seat.profile) + "  ›"
                                                     : qsTr("Press %1 to join").arg(w.okKey)
                            color: parent.parent.seat ? Theme.text : Theme.dim
                            font.pixelSize: 32 * w.u
                            font.bold: !!parent.parent.seat
                            elide: Text.ElideRight
                        }
                        Text {
                            width: parent.width
                            visible: !!parent.parent.seat
                            text: parent.parent.seat ? parent.parent.seat.pads.map(p => p.name).join(", ") : ""
                            color: Theme.textSoft
                            font.pixelSize: 22 * w.u
                            elide: Text.ElideRight
                        }
                    }
                }
            }
            Text {
                width: parent.width
                visible: w.note !== ""
                text: w.note
                color: Theme.error
                font.pixelSize: 26 * w.u
                wrapMode: Text.Wrap
                horizontalAlignment: Text.AlignHCenter
            }
            Row {
                anchors.horizontalCenter: parent.horizontalCenter
                spacing: 20 * w.u
                Repeater {
                    model: [qsTr("Start"), qsTr("I'm playing alone"), qsTr("Cancel")]
                    Rectangle {
                        required property string modelData
                        required property int index
                        readonly property bool sel: w.button === index
                        width: label.implicitWidth + 60 * w.u
                        height: 70 * w.u
                        radius: 12 * w.u
                        color: sel ? Theme.accent : Theme.card
                        Text {
                            id: label
                            anchors.centerIn: parent
                            text: parent.modelData
                            color: parent.sel ? Theme.bg : Theme.text
                            font.pixelSize: 30 * w.u
                        }
                    }
                }
            }
            DialogKeys {
                visible: w.padHints
                anchors.horizontalCenter: parent.horizontalCenter
                u: w.u * 0.75
                model: [{key: w.okKey, label: qsTr("Join")}, {key: "←→", label: qsTr("Profile")},
                        {key: w.startKey, label: qsTr("Start")}, {key: w.aloneKey, label: qsTr("Alone")},
                        {key: w.backKey, label: qsTr("Leave")}]
            }
        }
    }
}
