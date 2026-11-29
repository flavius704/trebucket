// SPDX-License-Identifier: EUPL-1.2
// The volume bar over a game: a window of its own (volumeoverlay.h places
// it and keeps it above), shown by flash() and hidden once the bar fades;
// or a line in its place, shown by say() ("Saved to slot 3").
import QtQuick
import QtQuick.Window

Window {
    id: w
    objectName: "volumeOverlay"
    color: "transparent"
    visible: false

    function flash() {
        message.hide()
        if (!visible)
            visible = true
        bar.flash()
    }
    function say(text, error) {
        bar.visible = false
        if (!visible)
            visible = true
        message.show(text, error)
    }

    VolumeBar {
        id: bar
        anchors.fill: parent
        level: kiosk.volume.level
        muted: kiosk.volume.muted
        onFaded: if (!message.visible) w.visible = false
    }

    Rectangle {
        id: message
        objectName: "overlayMessage"
        property bool error: false
        function show(t, e) {
            label.text = t
            error = e
            visible = true
            hideTimer.restart()
        }
        function hide() {
            hideTimer.stop()
            visible = false
        }
        readonly property real u: height
        anchors.fill: parent
        visible: false
        radius: u * 0.22
        color: Theme.panel
        border.color: error ? Theme.error : Theme.cardHi
        border.width: Math.max(1, Math.round(u * 0.025))
        Text {
            id: label
            objectName: "overlayMessageText"
            anchors.fill: parent
            anchors.margins: message.u * 0.18
            horizontalAlignment: Text.AlignHCenter
            verticalAlignment: Text.AlignVCenter
            textFormat: Text.PlainText
            wrapMode: Text.Wrap
            fontSizeMode: Text.Fit
            minimumPixelSize: 10
            font.pixelSize: message.u * 0.32
            font.weight: Font.DemiBold
            color: message.error ? Theme.error : Theme.text
        }
        Timer {
            id: hideTimer
            interval: 2500
            onTriggered: {
                message.visible = false
                w.visible = false
            }
        }
    }
}
