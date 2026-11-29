// SPDX-License-Identifier: EUPL-1.2
// Settings: who plays (profiles), how the kiosk looks (kept per profile,
// kioskprefs.h) and the machine (reload, Bluetooth, the network, the sound
// output, the games' network, projectiles, sync; power
// and quit are the menu's power button). ↑↓ move,
// ←→ change a choice, Enter does an action: act(row) for Main.qml, which
// asks first where it should.
import QtQuick

RowList {
    id: s
    objectName: "settings"

    onChoose: (row, value) => row.key === "gameNetwork" ? kiosk.setGamesNetworkBlocked(value)
                             : row.key === "gameNetworkOverride" ? kiosk.setGamesMayLiftNetworkBlock(value)
                             : row.key === "audioForce" ? (kiosk.audio.force = value)
                             : kiosk.setPref(row.key, value)

    readonly property var prefs: kiosk.prefs
    rows: {
        const r = []
        const p = s.prefs
        if (kiosk.profiles.length > 0 || kiosk.canManageProfiles) {
            r.push({kind: "header", label: qsTr("Profiles")})
            for (const pr of kiosk.profiles)
                r.push({kind: "profile", id: pr.id, label: pr.name,
                        detail: pr.id === kiosk.profile ? qsTr("Playing") : ""})
            if (kiosk.canManageProfiles)
                r.push({kind: "action", act: "addProfile", label: qsTr("Add a profile…")})
            if (kiosk.profiles.length > 0) {
                r.push({kind: "action", act: "addLocal", label: qsTr("Add a guest…"),
                        detail: qsTr("A Local profile: no password, no remote access")})
                r.push({kind: "action", act: "pads", label: qsTr("Gamepads…"), detail: qsTr("Whose each one is")})
            }
        }
        r.push({kind: "header", label: kiosk.profileName !== ""
                ? qsTr("The kiosk for %1").arg(kiosk.profileName) : qsTr("The kiosk")})
        r.push({kind: "choice", key: "columns", label: qsTr("Covers in a row"),
                values: [3, 4, 5, 6, 7, 8, 9], names: ["3", "4", "5", "6", "7", "8", "9"], value: p.columns})
        r.push({kind: "choice", key: "sort", label: qsTr("Order"),
                values: ["title", "recent", "year", "playtime"],
                names: [qsTr("Title"), qsTr("Last played"), qsTr("Year"), qsTr("Play time")], value: p.sort})
        r.push({kind: "choice", key: "titles", label: qsTr("Titles under the covers"),
                values: [true, false], names: [qsTr("Shown"), qsTr("Hidden")], value: p.titles})
        r.push({kind: "choice", key: "hideUnplayable", label: qsTr("Games that cannot run here"),
                values: [false, true], names: [qsTr("Shown"), qsTr("Hidden")], value: p.hideUnplayable})
        r.push({kind: "choice", key: "clock", label: qsTr("Clock"),
                values: ["locale", "24h", "12h", "off"],
                names: [qsTr("As the system"), qsTr("24-hour"), qsTr("12-hour"), qsTr("Off")], value: p.clock})
        r.push({kind: "header", label: qsTr("System")})
        r.push({kind: "action", act: "reload", label: qsTr("Reload the library")})
        r.push({kind: "action", act: "bluetooth", label: qsTr("Bluetooth…"),
                detail: qsTr("Gamepads, headsets and the like")})
        r.push({kind: "action", act: "network", label: qsTr("Network…"),
                detail: qsTr("Wi-Fi, cable, addresses")})
        const a = kiosk.audio
        if (a.available) {
            r.push({kind: "action", act: "audioOutput", label: qsTr("Sound output…"),
                    detail: a.currentLabel !== "" ? a.currentLabel : qsTr("None found")})
            // Kept to on every launch, and whenever the output comes back.
            r.push({kind: "choice", key: "audioForce", label: qsTr("Always use the chosen output"),
                    values: [false, true], names: [qsTr("Off"), qsTr("On")], value: a.force})
            if (a.force && a.chosen !== "" && a.chosen !== a.current)
                r.push({kind: "info", label: qsTr("%1 is not connected: the sound goes to %2 until it is")
                        .arg(a.chosenLabel).arg(a.currentLabel !== "" ? a.currentLabel : qsTr("nothing"))})
        }
        r.push({kind: "choice", key: "gameNetwork", label: qsTr("Games reach the network"),
                values: [false, true], names: [qsTr("Allowed"), qsTr("Blocked")], value: kiosk.gamesNetworkBlocked})
        if (kiosk.gamesNetworkBlocked)
            r.push({kind: "choice", key: "gameNetworkOverride", label: qsTr("A game's own config"),
                    values: [false, true], names: [qsTr("Blocked too"), qsTr("Can allow it")],
                    value: kiosk.gamesMayLiftNetworkBlock})
        if (kiosk.canManageProfiles && kiosk.codeExecutionAllowed)
            r.push({kind: "action", act: "projectile", label: qsTr("Apply a projectile…"),
                    detail: qsTr("Builds a game folder")})
        if (kiosk.syncEnabled)
            r.push({kind: "action", act: "sync", label: qsTr("Sync now"),
                    detail: kiosk.offlineNotice !== "" ? kiosk.offlineNotice : kiosk.syncStatus})
        if (kiosk.codeExecutionAllowed)
            r.push({kind: "action", act: "forbidCode", label: qsTr("Forbid running games on this machine…")})
        else
            r.push({kind: "info", label: qsTr("Running games is forbidden on this machine")})
        r.push({kind: "info", label: qsTr("trebucket %1").arg(kiosk.version)})
        return r
    }
}
