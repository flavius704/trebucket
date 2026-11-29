// SPDX-License-Identifier: EUPL-1.2
pragma Singleton
import QtQuick

QtObject {
    readonly property color bg: "#0f1216"
    readonly property color panel: "#161b22"
    readonly property color card: "#1b2027"
    readonly property color cardHi: "#242b34"
    readonly property color accent: "#e8a33d"
    readonly property color text: "#f0f3f6"
    readonly property color textSoft: "#c9d1d9"
    readonly property color dim: "#8b949e"
    readonly property color ok: "#2ea043"
    readonly property color busy: "#1f6feb"
    readonly property color error: "#e5534b"

    function stateText(s) {
        switch (s) {
        case "starting":
        case "preparing": return qsTr("Starting")
        case "running": return qsTr("Running")
        case "saving": return qsTr("Saving")
        }
        return s
    }
}
