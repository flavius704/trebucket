// SPDX-License-Identifier: EUPL-1.2
// The volume bar: a speaker, how loud, and the level or "Muted". flash()
// shows it; it fades out a moment after the last change. Sized by its
// height (the width is about 5.5 heights).
import QtQuick

Rectangle {
    id: b
    property int level: 0
    property bool muted: false
    // Gone again after fading out.
    signal faded()

    function flash() {
        fade.stop()
        opacity = 1
        visible = true
        hideTimer.restart()
    }

    readonly property real u: height
    visible: false
    opacity: 0
    radius: u * 0.22
    color: Theme.panel
    border.color: Theme.cardHi
    border.width: Math.max(1, Math.round(u * 0.025))

    Glyph {
        id: icon
        name: b.muted || b.level === 0 ? "mute" : "volume"
        size: b.u * 0.52
        color: b.muted ? Theme.dim : Theme.text
        x: b.u * 0.28
        anchors.verticalCenter: parent.verticalCenter
    }

    Rectangle {
        id: track
        anchors.left: icon.right
        anchors.leftMargin: b.u * 0.24
        anchors.right: label.left
        anchors.rightMargin: b.u * 0.24
        anchors.verticalCenter: parent.verticalCenter
        height: Math.max(4, b.u * 0.13)
        radius: height / 2
        color: Theme.cardHi
        Rectangle {
            width: parent.width * Math.max(0, Math.min(1, b.level / 100))
            height: parent.height
            radius: height / 2
            color: b.muted ? Theme.dim : Theme.accent
            Behavior on width { NumberAnimation { duration: 90 } }
        }
    }

    Text {
        id: label
        objectName: "volumeLabel"
        anchors.right: parent.right
        anchors.rightMargin: b.u * 0.3
        anchors.verticalCenter: parent.verticalCenter
        width: b.u * 1.3
        horizontalAlignment: Text.AlignRight
        text: b.muted ? qsTr("Muted") : b.level + "%"
        color: b.muted ? Theme.dim : Theme.text
        font.pixelSize: b.u * 0.32
        font.weight: Font.DemiBold
    }

    Timer { id: hideTimer; interval: 1500; onTriggered: fade.start() }
    NumberAnimation {
        id: fade
        target: b
        property: "opacity"
        to: 0
        duration: 300
        onFinished: {
            b.visible = false
            b.faded()
        }
    }
}
