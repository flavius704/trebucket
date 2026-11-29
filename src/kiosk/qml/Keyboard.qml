// SPDX-License-Identifier: EUPL-1.2
// An on-screen keyboard for the pad, for searching, naming profiles and
// Wi-Fi passphrases (#+= switches to the symbols; what is typed shows).
// The arrows move, ✕ (Enter) presses the key, □ deletes, △ adds a space,
// Start is Done and ○ cancels. A real keyboard just types: its keys carry
// text, the pad's do not (padinput.h), which is how the two are told apart.
import QtQuick

Rectangle {
    id: kb
    objectName: "keyboard"
    property real u: 1
    property string title
    property string text
    property string purpose      // what the text is for (Main.qml decides)
    property bool shift: false
    property bool symbols: false
    property int row: 1
    property int col: 0
    property int maxLength: 60
    // The pad's button names, for the hints.
    property string pressKey: "Enter"
    property string deleteKey: "⌫"
    property string spaceKey: "Space"
    property string doneKey: "Enter"
    property string cancelKey: "Esc"

    signal edited(string text)
    signal done(string text)
    signal cancelled()

    function keys(chars) { return chars.split("").map(c => ({label: c, act: "char", w: 1})) }
    readonly property var rows: [
        keys("1234567890"),
        keys(symbols ? "!@#$%^&*()" : "qwertyuiop"),
        keys(symbols ? "~`_=+[]{}|" : "asdfghjkl'"),
        keys(symbols ? "\\;:\"<>/?,." : "zxcvbnm,.-"),
        [{label: "⇧", act: "shift", w: 2}, {label: symbols ? "abc" : "#+=", act: "symbols", w: 2},
         {label: qsTr("Space"), act: "space", w: 2}, {label: "⌫", act: "back", w: 2},
         {label: qsTr("Done"), act: "done", w: 2}]
    ]

    anchors.fill: parent
    visible: false
    color: Qt.rgba(0, 0, 0, 0.6)

    // `max`: the longest text (60).
    function open(t, initial, why, max) {
        title = t
        maxLength = max || 60
        text = initial || ""
        purpose = why
        shift = false
        symbols = false
        row = 1
        col = 0
        visible = true
    }

    function setText(t) {
        if (t.length > maxLength)
            return
        text = t
        edited(text)
    }

    function finish(ok) {
        visible = false
        if (ok)
            done(text)
        else
            cancelled()
    }

    function center(r, c) {
        let x = 0
        for (let i = 0; i < c; ++i)
            x += rows[r][i].w
        return x + rows[r][c].w / 2
    }

    // The key below or above: the one nearest under the same spot.
    function moveRow(d) {
        const r = row + d
        if (r < 0 || r >= rows.length)
            return
        const x = center(row, col)
        let best = 0, dist = 1e9
        for (let c = 0; c < rows[r].length; ++c) {
            const dd = Math.abs(center(r, c) - x)
            if (dd < dist) {
                dist = dd
                best = c
            }
        }
        row = r
        col = best
    }

    function press() {
        const k = rows[row][col]
        switch (k.act) {
        case "char": setText(text + (shift ? k.label.toUpperCase() : k.label)); break
        case "space": setText(text + " "); break
        case "back": setText(text.slice(0, -1)); break
        case "shift": shift = !shift; break
        case "symbols": symbols = !symbols; break
        case "done": finish(true); break
        }
    }

    function handleKey(e) {
        const pad = e.text === ""
        switch (e.key) {
        case Qt.Key_Left: col = (col + rows[row].length - 1) % rows[row].length; return
        case Qt.Key_Right: col = (col + 1) % rows[row].length; return
        case Qt.Key_Up: moveRow(-1); return
        case Qt.Key_Down: moveRow(1); return
        case Qt.Key_Escape: finish(false); return
        case Qt.Key_Backspace: setText(text.slice(0, -1)); return
        case Qt.Key_Menu: finish(true); return
        }
        if (e.key === Qt.Key_Return || e.key === Qt.Key_Enter) {
            if (pad)
                press()
            else
                finish(true)
            return
        }
        if (pad) {
            // □ and △ on the pad.
            if (e.key === Qt.Key_S)
                setText(text.slice(0, -1))
            else if (e.key === Qt.Key_F)
                setText(text + " ")
            return
        }
        if (e.text.length > 0 && e.text.charCodeAt(0) >= 32 && !(e.modifiers & Qt.ControlModifier))
            setText(text + e.text)
    }

    Rectangle {
        id: box
        anchors { horizontalCenter: parent.horizontalCenter; bottom: parent.bottom; bottomMargin: 60 * kb.u }
        width: Math.min(parent.width - 80 * kb.u, 1240 * kb.u)
        height: body.implicitHeight + 70 * kb.u
        radius: 18 * kb.u
        color: Theme.panel
        border.color: Theme.accent
        border.width: 3 * kb.u

        Column {
            id: body
            anchors { left: parent.left; right: parent.right; top: parent.top; margins: 35 * kb.u }
            spacing: 18 * kb.u

            Text {
                text: kb.title
                color: Theme.dim
                font.pixelSize: 26 * kb.u
            }
            Rectangle {
                width: parent.width
                height: field.implicitHeight + 28 * kb.u
                radius: 10 * kb.u
                color: Theme.bg
                Text {
                    id: field
                    objectName: "keyboardText"
                    anchors { left: parent.left; right: parent.right; verticalCenter: parent.verticalCenter; margins: 22 * kb.u }
                    text: kb.text
                    color: Theme.text
                    font.pixelSize: 40 * kb.u
                    elide: Text.ElideLeft
                }
                Rectangle {
                    id: caret
                    x: field.x + Math.min(field.width, field.contentWidth) + 4 * kb.u
                    anchors.verticalCenter: parent.verticalCenter
                    width: 3 * kb.u; height: 44 * kb.u
                    color: Theme.accent
                    SequentialAnimation on opacity {
                        running: kb.visible
                        loops: Animation.Infinite
                        NumberAnimation { from: 1; to: 0; duration: 500 }
                        NumberAnimation { from: 0; to: 1; duration: 500 }
                    }
                }
            }
            Column {
                width: parent.width
                spacing: 10 * kb.u
                Repeater {
                    model: kb.rows.length
                    Row {
                        id: keyRow
                        required property int index
                        readonly property var keys: kb.rows[index]
                        readonly property real unit: (body.width - 9 * spacing) / 10
                        spacing: 10 * kb.u
                        Repeater {
                            model: keyRow.keys.length
                            Rectangle {
                                required property int index
                                readonly property var key: keyRow.keys[index]
                                readonly property bool sel: kb.row === keyRow.index && kb.col === index
                                width: keyRow.unit * key.w + keyRow.spacing * (key.w - 1)
                                height: 72 * kb.u
                                radius: 10 * kb.u
                                color: sel ? Theme.accent : ((key.act === "shift" && kb.shift) || (key.act === "symbols" && kb.symbols) ? Theme.cardHi : Theme.card)
                                Text {
                                    anchors.centerIn: parent
                                    text: parent.key.act === "char" && kb.shift ? parent.key.label.toUpperCase() : parent.key.label
                                    color: parent.sel ? Theme.bg : Theme.text
                                    font.pixelSize: 32 * kb.u
                                    font.bold: parent.sel
                                }
                            }
                        }
                    }
                }
            }
            KeyHint {
                u: kb.u
                model: [{key: kb.pressKey, label: qsTr("Type")}, {key: kb.deleteKey, label: qsTr("Delete")},
                        {key: kb.spaceKey, label: qsTr("Space")}, {key: kb.doneKey, label: qsTr("Done")},
                        {key: kb.cancelKey, label: qsTr("Cancel")}]
            }
        }
    }
}
