// SPDX-License-Identifier: EUPL-1.2
// Settings → Network: whether the internet answers, the Wi-Fi networks in
// reach (Enter connects, or offers to disconnect, give a new passphrase or
// forget; any network, also one the kiosk did not connect), each network
// device (Wi-Fi, cable, mobile) with its connection, addresses and
// gateway, and the name servers (kiosk.network, network.h). Main.qml does
// the asking (networkAction()). Read while the page shows.
import QtQuick

RowList {
    id: s
    objectName: "network"

    readonly property var net: kiosk.network

    onVisibleChanged: visible ? net.start() : net.stop()
    onChoose: (row, value) => { if (row.key === "wifiRadio") net.setWifiEnabled(value) }

    function kindName(k) {
        return {wifi: qsTr("Wi-Fi"), ethernet: qsTr("Cable"), modem: qsTr("Mobile broadband")}[k] || qsTr("Other")
    }
    function band(mhz) {
        if (mhz >= 5925) return qsTr("6 GHz")
        if (mhz >= 4900) return qsTr("5 GHz")
        if (mhz >= 2400) return qsTr("2.4 GHz")
        return ""
    }
    function managerName() {
        return net.backend === "networkmanager" ? qsTr("NetworkManager") : net.backend === "iwd" ? "iwd" : ""
    }
    function stateText(l) {
        switch (l.state) {
        case "connected": return l.connection !== "" ? l.connection : qsTr("Connected")
        case "connecting": return l.connection !== "" ? qsTr("Connecting to %1…").arg(l.connection) : qsTr("Connecting…")
        case "off": return qsTr("Switched off")
        case "unmanaged":
            return managerName() !== "" ? qsTr("Not managed by %1").arg(managerName()) : qsTr("Not managed")
        case "unavailable": return l.kind === "ethernet" ? qsTr("No cable") : qsTr("Not available")
        }
        return l.kind === "ethernet" ? qsTr("Not connected: is the cable in?") : qsTr("Not connected")
    }
    function linkDetail(l) {
        const parts = []
        if (l.kind === "wifi" && l.state === "connected") {
            if (l.signal >= 0)
                parts.push(qsTr("Signal %1%").arg(l.signal))
            if (band(l.frequency) !== "")
                parts.push(band(l.frequency))
            if (l.bitrate > 0)
                parts.push(qsTr("%1 Mb/s").arg(l.bitrate))
        } else if (l.speed > 0) {
            parts.push(qsTr("%1 Mb/s").arg(l.speed))
        }
        if (l.primary)
            parts.push(qsTr("The way to the internet"))
        return parts.join(" · ")
    }
    function securityName(sec) {
        return {open: qsTr("Open"), owe: qsTr("Open, encrypted"), psk: "WPA2", sae: "WPA3", "psk-sae": "WPA2/WPA3",
                wpa: "WPA", wep: "WEP", eap: qsTr("Enterprise")}[sec] || sec
    }
    // It takes a passphrase (typed on the kiosk; enterprise is not).
    function secured(sec) {
        return sec === "psk" || sec === "sae" || sec === "psk-sae" || sec === "wpa"
    }
    function busyText(b) {
        return {connect: qsTr("Connecting…"), disconnect: qsTr("Disconnecting…"), forget: qsTr("Forgetting…")}[b] || ""
    }
    function wifiRow(n) {
        const parts = []
        if (n.known)
            parts.push(qsTr("Saved"))
        parts.push(securityName(n.security))
        if (band(n.frequency) !== "")
            parts.push(band(n.frequency))
        const status = n.busy !== "" ? busyText(n.busy)
                     : n.connected ? qsTr("Connected")
                     : n.signal >= 0 ? qsTr("Signal %1%").arg(n.signal) : ""
        return {kind: "action", act: "wifi", id: "wifi:" + n.id, net: n, label: n.ssid, detail: parts.join(" · "),
                status: status, statusColor: n.connected || n.busy !== "" ? Theme.accent : undefined}
    }
    function nameServerRow() {
        const ns = net.nameServers
        if (!ns.editable)
            return ns.reason ? {kind: "info", label: ns.reason} : null
        const own = ns.servers || []
        return {kind: "action", act: "dnsEdit", id: "dnsEdit",
                label: own.length > 0 ? own.join(" · ") : qsTr("The network's own"),
                detail: own.length > 0 ? qsTr("Set by hand for %1").arg(ns.connection) : qsTr("For %1").arg(ns.connection),
                status: qsTr("Change")}
    }
    function internetRow() {
        const t = {online: qsTr("Online"), limited: qsTr("Limited: NetworkManager's check of the internet fails"),
                   portal: qsTr("Behind a sign-in page"), offline: qsTr("Offline")}[net.internet] || qsTr("Not known")
        const by = managerName() !== "" ? qsTr("Managed by %1").arg(managerName())
                                        : qsTr("Neither NetworkManager nor iwd runs: as the kernel sees it")
        return {kind: "action", act: "internet", label: t, detail: by}
    }

    rows: {
        const r = []
        if (net.backend === "") {
            r.push({kind: "info", label: qsTr("Reading…")})
            return r
        }
        r.push({kind: "header", label: qsTr("Internet")})
        r.push(internetRow())
        if (net.notice !== "")
            r.push({kind: "info", label: net.notice})
        if (net.wifiManaged)
            r.push({kind: "choice", key: "wifiRadio", label: qsTr("Wi-Fi"), values: [true, false],
                    names: [qsTr("On"), qsTr("Off")], value: !net.wifiOff})
        else if (net.wifiOff)
            r.push({kind: "info", label: qsTr("Wi-Fi is switched off")})
        if (net.wifiManaged && !net.wifiOff) {
            r.push({kind: "header", label: qsTr("Wi-Fi networks")})
            if (net.wifi.length === 0)
                r.push({kind: "info", label: net.scanning ? qsTr("Searching…") : qsTr("None in reach")})
            for (const n of net.wifi)
                r.push(wifiRow(n))
            r.push({kind: "action", act: "scan", label: net.scanning ? qsTr("Searching…") : qsTr("Search again")})
            r.push({kind: "action", act: "hidden", label: qsTr("Hidden network…"),
                    detail: qsTr("One that does not show its name")})
        }
        const links = net.links
        if (links.length === 0)
            r.push({kind: "info", label: qsTr("No network devices")})
        for (const l of links) {
            r.push({kind: "header", label: kindName(l.kind) + " · " + l.name})
            r.push({kind: "action", act: "link", id: "link:" + l.name, label: stateText(l), detail: linkDetail(l),
                    status: l.state === "connected" ? qsTr("Connected") : "", statusColor: Theme.accent})
            if (l.addresses.length > 0)
                r.push({kind: "action", act: "addresses", id: "addresses:" + l.name, label: l.addresses[0],
                        detail: l.addresses.slice(1).join(" · "),
                        status: l.addresses.length > 1 ? qsTr("Addresses") : qsTr("Address")})
            if (l.gateways.length > 0)
                r.push({kind: "action", act: "gateway", id: "gateway:" + l.name, label: l.gateways[0],
                        detail: l.gateways.slice(1).join(" · "), status: qsTr("Gateway")})
            if (l.mac !== "")
                r.push({kind: "action", act: "mac", id: "mac:" + l.name, label: l.mac, status: qsTr("Hardware address")})
        }
        r.push({kind: "header", label: qsTr("Name servers")})
        if (net.dns.length === 0)
            r.push({kind: "info", label: qsTr("None in /etc/resolv.conf")})
        for (const d of net.dns)
            r.push({kind: "action", act: "dns", id: "dns:" + d, label: d, status: qsTr("In use")})
        const own = nameServerRow()
        if (own)
            r.push(own)
        if (kiosk.gamesNetworkBlocked)
            r.push({kind: "info", label: qsTr("Games are kept off the network (Settings → Games reach the network)")})
        return r
    }
}
