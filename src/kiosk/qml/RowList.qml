// SPDX-License-Identifier: EUPL-1.2
// A page of rows, as Settings and the Bluetooth page show them:
//   {kind: "header"|"info", label}
//   {kind: "action"|"profile", label, detail?, status?, statusColor?}: Enter
//       → act(row)
//   {kind: "choice", key, label, values, names, value}: ←→ or Enter →
//       choose(row, value)
// A row with `device` ({path}) is told apart by its path, the others by
// id, key, act or label.
// ↑↓ move over the headers and info lines.
import QtQuick

Item {
    id: s
    property real u: 1
    property int current: 1
    property var rows: []

    signal act(var row)
    signal choose(var row, var value)

    readonly property var row: rows[current]

    // The selection stays on its row while rows come and go (a device
    // connects, a sync row appears).
    property string selected: ""
    function idOf(r) {
        if (!r) return ""
        if (r.device) return "device:" + r.device.path
        return r.kind + ":" + (r.id || r.key || r.act || r.label)
    }
    onRowsChanged: {
        const i = selected !== "" ? rows.findIndex(r => idOf(r) === selected) : -1
        if (i >= 0 && selectable(rows[i]))
            current = i
        else if (current >= rows.length || !selectable(rows[current]))
            move(1)
        selected = idOf(rows[current])
    }
    onCurrentChanged: {
        selected = idOf(rows[current])
        ensureVisible()
    }

    function selectable(r) { return r !== undefined && r.kind !== "header" && r.kind !== "info" }
    function first() {
        current = 0
        move(1)
        flick.contentY = 0
    }
    function move(d) {
        let i = current + d
        while (i >= 0 && i < rows.length && !selectable(rows[i]))
            i += d
        if (i >= 0 && i < rows.length)
            current = i
        else if (!selectable(rows[current]))
            current = Math.max(0, rows.findIndex(selectable))
    }
    // ←→ on a choice: the next value, saved at once.
    function adjust(d) {
        const r = row
        if (!r || r.kind !== "choice")
            return false
        const i = r.values.findIndex(x => x === r.value)
        const j = Math.max(0, Math.min(r.values.length - 1, i + d))
        if (j !== i)
            s.choose(r, r.values[j])
        return true
    }
    function activate() {
        if (!row)
            return
        if (row.kind === "choice") {
            // Enter goes round the values.
            const i = row.values.findIndex(x => x === row.value)
            choose(row, row.values[(i + 1) % row.values.length])
            return
        }
        act(row)
    }
    function ensureVisible() {
        const it = items.itemAt(current)
        if (!it)
            return
        const margin = 120 * u
        if (it.y - margin < flick.contentY)
            flick.contentY = Math.max(0, it.y - margin)
        else if (it.y + it.height + margin > flick.contentY + flick.height)
            flick.contentY = Math.min(Math.max(0, flick.contentHeight - flick.height), it.y + it.height + margin - flick.height)
    }

    Flickable {
        id: flick
        // (The page's header above says what this is.)
        anchors { top: parent.top; bottom: parent.bottom; horizontalCenter: parent.horizontalCenter
                  bottomMargin: 20 * s.u }
        width: Math.min(parent.width - 120 * s.u, 1200 * s.u)
        interactive: false
        clip: true
        contentHeight: column.height
        Behavior on contentY { NumberAnimation { duration: 100 } }

        Column {
            id: column
            width: flick.width
            Repeater {
                id: items
                model: s.rows
                delegate: Item {
                    id: row
                    required property var modelData
                    required property int index
                    readonly property bool sel: index === s.current
                    readonly property string kind: modelData.kind
                    width: column.width
                    height: kind === "header" ? 86 * s.u : kind === "info" ? 80 * s.u
                          : (modelData.detail ? 104 * s.u : 80 * s.u)

                    Text {
                        visible: row.kind === "header" || row.kind === "info"
                        anchors { left: parent.left; leftMargin: 8 * s.u; bottom: parent.bottom; bottomMargin: 14 * s.u }
                        text: row.modelData.label
                        color: Theme.dim
                        font.pixelSize: row.kind === "header" ? 22 * s.u : 24 * s.u
                        font.capitalization: row.kind === "header" ? Font.AllUppercase : Font.MixedCase
                        font.letterSpacing: row.kind === "header" ? 2 * s.u : 0
                    }

                    Rectangle {
                        visible: row.kind !== "header" && row.kind !== "info"
                        anchors { fill: parent; topMargin: 4 * s.u; bottomMargin: 4 * s.u }
                        radius: 12 * s.u
                        color: row.sel ? Theme.cardHi : Theme.card
                        border.color: Theme.accent
                        border.width: row.sel ? 3 * s.u : 0

                        Column {
                            anchors { left: parent.left; leftMargin: 30 * s.u; verticalCenter: parent.verticalCenter
                                      right: value.visible ? value.left : status.left; rightMargin: 30 * s.u }
                            Text {
                                width: parent.width
                                text: row.modelData.label
                                color: Theme.text
                                font.pixelSize: 30 * s.u
                                elide: Text.ElideRight
                            }
                            Text {
                                width: parent.width
                                visible: !!row.modelData.detail
                                text: row.modelData.detail || ""
                                color: row.kind === "profile" ? Theme.accent : Theme.dim
                                font.pixelSize: 22 * s.u
                                elide: Text.ElideRight
                            }
                        }

                        // Any other row: its status on the right ("Connected").
                        Text {
                            id: status
                            anchors { right: parent.right; rightMargin: 30 * s.u; verticalCenter: parent.verticalCenter }
                            visible: row.kind !== "choice" && !!row.modelData.status
                            width: visible ? implicitWidth : 0
                            text: row.modelData.status || ""
                            color: row.modelData.statusColor || Theme.textSoft
                            font.pixelSize: 26 * s.u
                        }

                        // A choice: ‹ value ›
                        Row {
                            id: value
                            anchors { right: parent.right; rightMargin: 30 * s.u; verticalCenter: parent.verticalCenter }
                            spacing: 18 * s.u
                            visible: row.kind === "choice"
                            readonly property int at: row.kind === "choice"
                                                      ? row.modelData.values.findIndex(x => x === row.modelData.value) : -1
                            Text {
                                text: "‹"
                                color: value.at > 0 && row.sel ? Theme.accent : Theme.cardHi
                                font.pixelSize: 40 * s.u
                                anchors.verticalCenter: parent.verticalCenter
                            }
                            Text {
                                width: 220 * s.u
                                text: value.at >= 0 ? row.modelData.names[value.at] : ""
                                color: row.sel ? Theme.text : Theme.textSoft
                                font.pixelSize: 30 * s.u
                                font.bold: row.sel
                                horizontalAlignment: Text.AlignHCenter
                                anchors.verticalCenter: parent.verticalCenter
                            }
                            Text {
                                text: "›"
                                color: row.kind === "choice" && value.at < row.modelData.values.length - 1 && row.sel
                                       ? Theme.accent : Theme.cardHi
                                font.pixelSize: 40 * s.u
                                anchors.verticalCenter: parent.verticalCenter
                            }
                        }
                    }
                }
            }
        }
    }
}
