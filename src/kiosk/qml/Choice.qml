// SPDX-License-Identifier: EUPL-1.2
// A question with a few answers, one under the other: stop a game, the
// PS button's menu over a running game, power off, a profile's actions.
//   ask({purpose, title, text, options: [{label, act, danger, disabled,
//        detail, image}], index}, picked(act), cancelled())
// `detail`: grey text at the right; `image`: a picture at the left (a
// save state's); a disabled one is shown greyed and skipped. Many answers
// scroll. ↑↓ pick, Enter takes it, Esc is cancelled().
import QtQuick

Rectangle {
    id: c
    objectName: "choice"
    property real u: 1
    property string purpose
    property string title
    property string text
    property var options: []
    property int index: 0
    property var onPicked: null
    property var onCancelled: null
    property string okKey: "Enter"
    property string backKey: "Esc"

    anchors.fill: parent
    visible: false
    color: Qt.rgba(0, 0, 0, 0.7)

    function ask(q, picked, cancelled) {
        purpose = q.purpose || ""
        title = q.title || ""
        text = q.text || ""
        options = q.options
        index = q.index || 0
        if (!usable(index))
            index = step(index, 1)
        onPicked = picked || null
        onCancelled = cancelled || null
        visible = true
    }
    function close(act) {
        visible = false
        const f = act === undefined ? onCancelled : onPicked
        onPicked = null
        onCancelled = null
        if (f)
            act === undefined ? f() : f(act)
    }
    function usable(i) { return i >= 0 && i < options.length && !options[i].disabled }
    // The next answer that can be taken that way, or `i` if none.
    function step(i, by) {
        for (let j = i + by; j >= 0 && j < options.length; j += by)
            if (usable(j))
                return j
        return i
    }
    function handleKey(e) {
        switch (e.key) {
        case Qt.Key_Up: case Qt.Key_Left: index = step(index, -1); return
        case Qt.Key_Down: case Qt.Key_Right: index = step(index, 1); return
        case Qt.Key_Return: case Qt.Key_Enter: case Qt.Key_Space:
            if (usable(index))
                close(options[index].act)
            return
        case Qt.Key_Escape: case Qt.Key_Backspace: close(); return
        }
    }

    Rectangle {
        anchors.centerIn: parent
        width: Math.min(parent.width - 100 * c.u, 900 * c.u)
        height: col.implicitHeight + 90 * c.u
        radius: 18 * c.u
        color: Theme.panel
        border.color: Theme.accent
        border.width: 3 * c.u
        Column {
            id: col
            anchors.centerIn: parent
            width: parent.width - 100 * c.u
            spacing: 22 * c.u
            Text {
                width: parent.width
                text: c.title
                textFormat: Text.PlainText
                color: Theme.text
                font.pixelSize: 46 * c.u
                font.bold: true
                wrapMode: Text.Wrap
                horizontalAlignment: Text.AlignHCenter
            }
            Text {
                width: parent.width
                visible: c.text !== ""
                text: c.text
                textFormat: Text.PlainText   // a projectile's question among others
                color: Theme.textSoft
                font.pixelSize: 28 * c.u
                wrapMode: Text.Wrap
                maximumLineCount: 16
                elide: Text.ElideRight
                horizontalAlignment: Text.AlignHCenter
            }
            Item { width: 1; height: 6 * c.u }
            ListView {
                id: list
                readonly property real rowH: 76 * c.u
                width: col.width
                // Seven rows, then it scrolls.
                height: Math.min(count, 7) * (rowH + spacing) - spacing
                spacing: 22 * c.u
                clip: true
                interactive: false
                model: c.options
                currentIndex: c.index
                highlightFollowsCurrentItem: false
                onCurrentIndexChanged: positionViewAtIndex(currentIndex, ListView.Contain)
                delegate: Rectangle {
                    id: row
                    required property var modelData
                    required property int index
                    readonly property bool sel: c.index === index
                    readonly property bool off: !!modelData.disabled
                    width: list.width
                    height: list.rowH
                    radius: 12 * c.u
                    color: sel ? (modelData.danger ? Theme.error : Theme.accent) : Theme.card
                    opacity: off ? 0.45 : 1
                    Image {
                        id: pic
                        visible: !!row.modelData.image
                        source: row.modelData.image || ""
                        anchors.left: parent.left
                        anchors.leftMargin: 8 * c.u
                        anchors.verticalCenter: parent.verticalCenter
                        height: parent.height - 12 * c.u
                        width: visible ? height * 16 / 9 : 0
                        fillMode: Image.PreserveAspectFit
                        asynchronous: true
                        cache: false
                    }
                    Text {
                        anchors.centerIn: parent
                        width: parent.width - 2 * Math.max(pic.width + 24 * c.u, detail.implicitWidth + 32 * c.u)
                        horizontalAlignment: Text.AlignHCenter
                        elide: Text.ElideRight
                        text: row.modelData.label
                        textFormat: Text.PlainText
                        color: row.sel ? Theme.bg : Theme.text
                        font.pixelSize: 32 * c.u
                        font.bold: row.sel
                    }
                    Text {
                        id: detail
                        visible: text !== ""
                        anchors.right: parent.right
                        anchors.rightMargin: 24 * c.u
                        anchors.verticalCenter: parent.verticalCenter
                        text: row.modelData.detail || ""
                        textFormat: Text.PlainText
                        color: row.sel ? Theme.bg : Theme.textSoft
                        font.pixelSize: 26 * c.u
                    }
                }
            }
            Item { width: 1; height: 4 * c.u }
            DialogKeys {
                anchors.horizontalCenter: parent.horizontalCenter
                u: c.u * 0.8
                model: [{key: "↑↓", label: qsTr("Pick")}, {key: c.okKey, label: qsTr("OK")},
                        {key: c.backKey, label: qsTr("Cancel")}]
            }
        }
    }
}
