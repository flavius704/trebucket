// SPDX-License-Identifier: EUPL-1.2
// The hints bar: what the keys or buttons do on this page, as a row of
// [key] label pairs ({key, label}; a missing key is left out).
import QtQuick

Row {
    id: hint
    property var model: []
    property real u: 1
    spacing: 40 * u

    Repeater {
        model: hint.model.filter(h => h.key !== undefined && h.key !== "")
        Row {
            required property var modelData
            spacing: 12 * hint.u
            Rectangle {
                anchors.verticalCenter: parent.verticalCenter
                width: Math.max(height, keyText.implicitWidth + 22 * hint.u)
                height: keyText.implicitHeight + 8 * hint.u
                radius: height / 2
                color: Theme.cardHi
                Text {
                    id: keyText
                    anchors.centerIn: parent
                    text: parent.parent.modelData.key
                    color: Theme.text
                    font.pixelSize: 22 * hint.u
                    font.bold: true
                }
            }
            Text {
                anchors.verticalCenter: parent.verticalCenter
                text: parent.modelData.label
                color: Theme.dim
                font.pixelSize: 24 * hint.u
            }
        }
    }
}
