// SPDX-License-Identifier: EUPL-1.2
// The keys a popup answers to, shown in the popup itself: a row of
// [key] label pairs, e.g. [{key: "✕", label: "Stop"}, {key: "○", label: "Back"}].
import QtQuick

Row {
    id: keys
    property var model: []
    property real u: 1
    spacing: 48 * u

    Repeater {
        model: keys.model
        Row {
            required property var modelData
            spacing: 14 * keys.u
            Rectangle {
                anchors.verticalCenter: parent.verticalCenter
                width: Math.max(height, keyText.implicitWidth + 28 * keys.u)
                height: keyText.implicitHeight + 14 * keys.u
                radius: height / 2
                color: Theme.cardHi
                border.color: Theme.accent
                border.width: 2 * keys.u
                Text {
                    id: keyText
                    anchors.centerIn: parent
                    text: parent.parent.modelData.key
                    color: Theme.accent
                    font.pixelSize: 28 * keys.u
                    font.bold: true
                }
            }
            Text {
                anchors.verticalCenter: parent.verticalCenter
                text: parent.modelData.label
                color: Theme.text
                font.pixelSize: 30 * keys.u
            }
        }
    }
}
