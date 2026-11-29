// SPDX-License-Identifier: EUPL-1.2
// Settings → Bluetooth: the adapter on or off, the devices connected and
// paired, and a search for new ones (kiosk.bluetooth, bluetooth.h). Enter
// on a device: act(row) for Main.qml, which offers what can be done with
// it. BlueZ is read only while the page shows; leaving it ends a search.
import QtQuick

RowList {
    id: s
    objectName: "bluetooth"

    readonly property var bt: kiosk.bluetooth
    // A search this page started; others' searches do not list new devices.
    property bool searching: false

    onVisibleChanged: {
        if (visible) {
            bt.start()
        } else {
            stopSearch()
            bt.stop()
        }
    }
    onChoose: (row, value) => { if (row.key === "power") bt.setPowered(value) }

    function startSearch() {
        searching = true
        bt.setDiscovery(true)
        searchTimer.restart()
    }
    function stopSearch() {
        if (!searching)
            return
        searching = false
        searchTimer.stop()
        bt.setDiscovery(false)
    }

    // A search goes on for three minutes at most.
    Timer { id: searchTimer; interval: 180000; onTriggered: s.stopSearch() }

    Connections {
        target: s.bt
        function onStateChanged() { if (!s.bt.powered) s.stopSearch() }
        function onFinished(op, path, name, error) { if (op === "discovery" && error !== "") s.stopSearch() }
    }

    function kindOf(icon) {
        if (icon === "input-gaming") return qsTr("Gamepad")
        if (icon === "audio-headset" || icon === "audio-headphones") return qsTr("Headset")
        if (icon === "audio-card") return qsTr("Speaker")
        if (icon === "input-keyboard") return qsTr("Keyboard")
        if (icon === "input-mouse") return qsTr("Mouse")
        if (icon === "input-tablet") return qsTr("Tablet")
        if (icon === "phone") return qsTr("Phone")
        if (icon === "computer") return qsTr("Computer")
        return ""
    }
    function busyText(b) {
        return {connect: qsTr("Connecting…"), disconnect: qsTr("Disconnecting…"), pair: qsTr("Pairing…"),
                forget: qsTr("Forgetting…")}[b] || ""
    }
    function deviceRow(d, status, color) {
        const parts = []
        const k = kindOf(d.icon)
        if (k !== "")
            parts.push(k)
        if (d.battery >= 0)
            parts.push(qsTr("Battery %1%").arg(d.battery))
        return {kind: "action", act: "device", device: d, label: d.name, detail: parts.join(" · "),
                status: d.busy !== "" ? busyText(d.busy) : status, statusColor: d.busy !== "" ? Theme.accent : color}
    }

    rows: {
        const r = []
        if (!bt.available) {
            r.push({kind: "info", label: qsTr("No Bluetooth here: BlueZ is not running, or there is no adapter")})
            return r
        }
        r.push({kind: "choice", key: "power", label: qsTr("Bluetooth"), values: [true, false],
                names: [qsTr("On"), qsTr("Off")], value: bt.powered})
        if (!bt.powered)
            return r
        const devs = bt.devices
        const conn = devs.filter(d => d.connected)
        const paired = devs.filter(d => d.paired && !d.connected)
        // Unpaired ones being paired stay in view after the search ends.
        const found = devs.filter(d => !d.paired && (s.searching || d.busy !== ""))
        if (conn.length > 0) {
            r.push({kind: "header", label: qsTr("Connected")})
            for (const d of conn)
                r.push(deviceRow(d, qsTr("Connected"), Theme.accent))
        }
        if (paired.length > 0) {
            r.push({kind: "header", label: qsTr("Paired")})
            for (const d of paired)
                r.push(deviceRow(d, "", ""))
        }
        r.push({kind: "header", label: qsTr("New devices")})
        if (s.searching) {
            r.push({kind: "action", act: "stopSearch", label: qsTr("Stop searching"),
                    detail: qsTr("Put the device in pairing mode. A DualShock 4: hold Share and PS until the light flashes")})
        } else {
            r.push({kind: "action", act: "search", label: qsTr("Search for devices…"),
                    detail: qsTr("To pair a gamepad, a headset and the like")})
        }
        for (const d of found)
            r.push(deviceRow(d, d.busy !== "" ? "" : qsTr("Pair"), Theme.accent))
        if (s.searching && found.length === 0)
            r.push({kind: "info", label: qsTr("Searching…")})
        return r
    }
}
