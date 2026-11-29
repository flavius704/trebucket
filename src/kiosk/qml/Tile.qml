// SPDX-License-Identifier: EUPL-1.2
// One game in the grid: its first cover (or its title), the title below
// (unless the profile hides titles), a star on a favourite, a badge while a
// session runs.
import QtQuick

Item {
    id: tile
    required property int index
    required property string folder
    required property string title
    required property string subtitle
    required property string cover
    required property string playTime
    required property string lastPlayed
    required property var versions
    required property int defaultVersion
    required property bool running
    required property string runningVersion
    required property string sessionState
    required property bool favorite

    property real u: 1
    property bool showTitle: true
    readonly property bool current: GridView.isCurrentItem

    width: GridView.view.cellWidth
    height: GridView.view.cellHeight
    z: current ? 1 : 0

    Rectangle {
        id: card
        anchors.fill: parent
        anchors.margins: 16 * tile.u
        radius: 10 * tile.u
        color: Theme.card
        border.width: tile.current ? 5 * tile.u : 0
        border.color: Theme.accent
        scale: tile.current ? 1.06 : 1.0
        Behavior on scale { NumberAnimation { duration: 120 } }

        Item {
            id: art
            anchors { left: parent.left; right: parent.right; top: parent.top
                      bottom: tile.showTitle ? label.top : parent.bottom }
            anchors.margins: 10 * tile.u

            Image {
                id: img
                anchors.fill: parent
                source: tile.cover
                fillMode: Image.PreserveAspectFit
                asynchronous: true
                smooth: true
                mipmap: true
                // Decode at the size shown, not at the scan's size.
                sourceSize: Qt.size(Math.ceil(width), Math.ceil(height))
                visible: status === Image.Ready
            }
            Text {
                anchors.fill: parent
                visible: img.status !== Image.Ready
                text: tile.title
                color: Theme.dim
                font.pixelSize: 34 * tile.u
                font.bold: true
                wrapMode: Text.Wrap
                horizontalAlignment: Text.AlignHCenter
                verticalAlignment: Text.AlignVCenter
            }
        }

        Text {
            id: label
            anchors { left: parent.left; right: parent.right; bottom: parent.bottom }
            anchors.margins: 10 * tile.u
            text: tile.title
            // Without a cover the title already fills the tile. (Opacity, not
            // visible: the art's size must not hang on whether it loaded.)
            visible: tile.showTitle
            opacity: img.status === Image.Ready ? 1 : 0
            color: tile.current ? Theme.text : Theme.textSoft
            font.pixelSize: 24 * tile.u
            elide: Text.ElideRight
            horizontalAlignment: Text.AlignHCenter
        }

        Rectangle {
            visible: tile.running
            anchors { left: parent.left; top: parent.top; margins: 14 * tile.u }
            radius: 6 * tile.u
            color: tile.sessionState === "running" ? Theme.ok : Theme.busy
            width: badge.implicitWidth + 20 * tile.u
            height: badge.implicitHeight + 8 * tile.u
            Text {
                id: badge
                anchors.centerIn: parent
                text: Theme.stateText(tile.sessionState)
                color: "#ffffff"
                font.pixelSize: 20 * tile.u
                font.bold: true
            }
        }

        // A favourite: a star in the corner, on a dark disc so it shows on
        // any cover.
        Rectangle {
            visible: tile.favorite
            anchors { right: parent.right; top: parent.top; margins: 14 * tile.u }
            width: 46 * tile.u; height: width
            radius: width / 2
            color: Qt.rgba(0, 0, 0, 0.6)
            Glyph {
                anchors.centerIn: parent
                name: "star"
                size: 30 * tile.u
                color: Theme.accent
            }
        }
    }
}
