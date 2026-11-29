// SPDX-License-Identifier: EUPL-1.2
// Choosing a file or a folder with a pad: no text to type, no pointer.
//   open(title, mode, start, picked(path), cancelled())
// mode: "projectile" (folders and packages), "file" (everything), "folder"
// (folders, and a row to take the one you are in).
// ↑↓ pick, L1/R1 a page, Enter opens or takes it, ← goes up, Esc is cancelled().
import QtQuick

Rectangle {
    id: p
    objectName: "filePicker"
    property real u: 1
    property string title
    property string mode: "file"
    property string path
    property var rows: []
    property var onPicked: null
    property var onCancelled: null
    property string okKey: "Enter"
    property string backKey: "Esc"

    anchors.fill: parent
    visible: false
    color: Theme.bg

    function open(t, m, start, picked, cancelled) {
        title = t
        mode = m
        onPicked = picked || null
        onCancelled = cancelled || null
        load(start)
        visible = true
    }
    // Gone from under it: the run ended while it was open.
    function dismiss() {
        visible = false
        onPicked = null
        onCancelled = null
    }
    function load(folder, from) {
        const r = kiosk.browse(folder, mode)
        path = r.path
        const out = []
        if (mode === "folder")
            out.push({name: qsTr("Use this folder"), path: r.path, take: true})
        if (r.parent !== "")
            out.push({name: "..", path: r.parent, dir: true})
        rows = out.concat(r.entries)
        const i = from ? rows.findIndex(x => x.path === from) : -1
        list.currentIndex = i >= 0 ? i : 0
        list.positionViewAtIndex(list.currentIndex, ListView.Center)
    }
    function up() {
        const r = rows.find(x => x.name === "..")
        if (r)
            load(r.path, path)
    }
    function take() {
        const r = rows[list.currentIndex]
        if (!r)
            return
        if (r.dir) {
            load(r.path, r.name === ".." ? path : "")
            return
        }
        const f = onPicked
        dismiss()
        if (f)
            f(r.path)
    }
    function page(d) {
        const n = Math.max(1, Math.floor(list.height / (64 * u)) - 1)
        list.currentIndex = Math.max(0, Math.min(rows.length - 1, list.currentIndex + d * n))
    }
    function handleKey(e) {
        switch (e.key) {
        case Qt.Key_Up: list.decrementCurrentIndex(); return
        case Qt.Key_Down: list.incrementCurrentIndex(); return
        case Qt.Key_Left: up(); return
        case Qt.Key_Right: if (rows[list.currentIndex] && rows[list.currentIndex].dir) take(); return
        case Qt.Key_Back: case Qt.Key_PageUp: page(-1); return
        case Qt.Key_Forward: case Qt.Key_PageDown: page(1); return
        case Qt.Key_Return: case Qt.Key_Enter: case Qt.Key_Space: take(); return
        case Qt.Key_Escape: case Qt.Key_Backspace: {
            const f = onCancelled
            dismiss()
            if (f)
                f()
            return
        }
        }
    }

    Text {
        id: head
        x: 60 * p.u
        y: 40 * p.u
        width: parent.width - 120 * p.u
        text: p.title
        textFormat: Text.PlainText
        color: Theme.text
        font.pixelSize: 40 * p.u
        font.bold: true
        wrapMode: Text.Wrap
        maximumLineCount: 3
        elide: Text.ElideRight
    }
    Text {
        id: where
        anchors.top: head.bottom
        anchors.topMargin: 10 * p.u
        x: head.x
        width: head.width
        text: p.path
        textFormat: Text.PlainText
        color: Theme.dim
        font.pixelSize: 26 * p.u
        elide: Text.ElideLeft
    }
    ListView {
        id: list
        anchors.top: where.bottom
        anchors.topMargin: 20 * p.u
        anchors.bottom: keys.top
        anchors.bottomMargin: 20 * p.u
        x: head.x
        width: head.width
        clip: true
        model: p.rows
        highlightMoveDuration: 0
        delegate: Rectangle {
            required property var modelData
            required property int index
            readonly property bool sel: ListView.isCurrentItem
            width: ListView.view.width
            height: 64 * p.u
            radius: 10 * p.u
            color: sel ? Theme.accent : "transparent"
            Text {
                anchors.verticalCenter: parent.verticalCenter
                x: 24 * p.u
                width: parent.width - 48 * p.u
                text: parent.modelData.dir && parent.modelData.name !== ".." ? parent.modelData.name + "/"
                                                                             : parent.modelData.name
                textFormat: Text.PlainText
                color: parent.sel ? Theme.bg : parent.modelData.dir || parent.modelData.take ? Theme.text : Theme.textSoft
                font.pixelSize: 30 * p.u
                font.bold: parent.modelData.take === true
                elide: Text.ElideMiddle
            }
        }
    }
    DialogKeys {
        id: keys
        anchors.horizontalCenter: parent.horizontalCenter
        anchors.bottom: parent.bottom
        anchors.bottomMargin: 30 * p.u
        u: p.u * 0.8
        model: [{key: "↑↓", label: qsTr("Pick")}, {key: "←", label: qsTr("Up")},
                {key: p.okKey, label: qsTr("Open")}, {key: p.backKey, label: qsTr("Cancel")}]
    }
}
