// SPDX-License-Identifier: EUPL-1.2
// trebucket kiosk. Everything is sized from `u` (1 = a 1920×1080 layout), so
// the page looks the same at 1080p, at 4K and at any scale factor.
//
// One handler (handleKey) decides what every key does, so focus never gets
// lost. What is on top takes the keys first: the on-screen keyboard, a
// question (Choice), the file picker, a projectile's terminal box, the
// update and missing-files boxes, a game starting,
// the side menu, then the page (grid, details, settings, profiles, viewer).
//
//   grid      arrows move (← from the first column opens the menu), Enter
//             opens, F favourite, S stops, / or Ctrl+F search, Tab and
//             Shift+Tab the next/previous section, + and - bigger/smaller
//             covers, Esc the menu
//   menu      ↑↓ move (a section shows at once), Enter/→ open, Esc closes;
//             ↑ from the top entry to the buttons (power, settings,
//             search), ←→ between them
//   details   ↑↓ pick, Enter does it, ←→ previous/next game, F, S, Esc back
//   settings  ↑↓ move, ←→ change, Enter does it, Esc the menu
//   profiles  ←→ pick who is playing, Enter takes it, Esc back (P from the
//             grid; it opens by itself while nobody is picked)
//   viewer    ←→ previous/next (screenshots, PDF pages), ↑↓ scroll,
//             +/- zoom a PDF, Esc back
//   terminal  a projectile: ↑↓ scroll, Enter applies and closes, Esc backs
//             out or stops the run
//   always    F5 reloads the library, Ctrl+Q quits, Ctrl+Alt+↑/↓ and the
//             volume keys louder/quieter, Ctrl+Alt+M (or the mute key) mute
//
// A gamepad sends keys (padinput.h): ✕ Enter, ○ Esc, □ S, △ F, Options
// Menu, Share Search, L1/R1 Back/Forward (section on the grid, game on the
// details page, page in the viewer), L2/R2 zoom, d-pad/stick arrows.
// PS opens the game menu, from in the game too (gameMenuAsked), and closes it;
// PS held with d-pad ↑/↓ changes the volume, with ← mutes (padinput.h).
import QtQuick
import QtQuick.Window

Window {
    id: win
    objectName: "kioskWindow"
    title: "trebucket"
    color: Theme.bg
    visible: false  // shown by C++, full screen or windowed

    readonly property real u: Math.max(0.4, Math.min(width / 1920, height / 1080))
    property string page: kiosk.needsProfile ? "profiles" : "grid"  // grid details settings bluetooth network profiles viewer
    property bool menuOpen: false
    // A gamepad just paired on the Bluetooth page, until it shows up as a
    // pad: {key (its address, as SDL gives it), before (the pad keys then),
    // until (ms)}.
    property var newPad: null
    // The Wi-Fi network being connected to: {id, ssid, hidden, known, text
    // (the passphrase last typed, kept to mend a typo)}.
    property var wifiTarget: ({})
    property int menuIndex: 0
    // The button ↑ goes back to from the list.
    property int menuTop: 0
    property string viewerBack: "details"
    // The section and the words before a search, for when it is cancelled.
    property string beforeSearch: "all"
    property string searchBefore: ""

    readonly property var filter: kiosk.filter
    readonly property var prefs: kiosk.prefs
    readonly property Item current: grid.currentItem

    // The game on the details page, kept by folder: the grid can change
    // under it (a filter, a sort by last played).
    property string detailsFolder
    property int gamesRev: 0
    readonly property var detailsGame: { gamesRev; return detailsFolder !== "" ? kiosk.games.get(detailsFolder) : ({}) }
    property var detailsInfo: ({})

    // The connected pad's button names (south, east, west, north, start,
    // select, l1, r1, l2, r2, home), empty without a pad: hints then name keys.
    readonly property var pad: kiosk.padLabels
    readonly property bool hasPad: pad.south !== undefined
    readonly property string stopKey: hasPad ? pad.west : "S"
    readonly property string okKey: hasPad ? pad.south : "Enter"
    readonly property string backKey: hasPad ? pad.east : "Esc"
    function k(padName, keyName) { return hasPad ? (pad[padName] || "") : keyName }

    // ---- the side menu's entries --------------------------------------------
    readonly property var menuItems: {
        const a = []
        // The buttons first (SideMenu.qml).
        a.push({kind: "power", top: true, label: qsTr("Power"), glyph: "power"})
        a.push({kind: "settings", top: true, label: qsTr("Settings"), glyph: "gear"})
        a.push({kind: "search", top: true, label: qsTr("Search"), glyph: "search"})
        if (kiosk.profiles.length > 0)
            a.push({kind: "profile", label: kiosk.profileName !== "" ? kiosk.profileName : qsTr("Who is playing?"), glyph: ""})
        a.push({kind: "section", section: "all", label: qsTr("All games"), glyph: "all", count: kiosk.games.count})
        a.push({kind: "section", section: "recent", label: qsTr("Recently played"), glyph: "recent"})
        a.push({kind: "section", section: "favorites", label: qsTr("Favourites"), glyph: "star"})
        // The last search, while there is one.
        if (filter.search !== "")
            a.push({kind: "section", section: "search", glyph: "search", label: qsTr("“%1”").arg(filter.search)})
        const pl = kiosk.games.platforms
        if (pl.length > 0) {
            a.push({kind: "header", label: qsTr("Platforms")})
            for (const p of pl)
                a.push({kind: "section", section: "platform:" + p.name, label: p.name, glyph: "platform",
                        count: p.count, short: p.name.replace(/[^A-Za-z0-9]/g, "").slice(0, 3)})
        }
        return a
    }
    readonly property int menuTopCount: 3
    readonly property bool menuOnTop: menuIndex < menuTopCount
    onMenuItemsChanged: if (menuIndex >= menuItems.length) menuIndex = menuItems.length - 1

    function sectionTitle(s) {
        if (s === "all") return qsTr("All games")
        if (s === "recent") return qsTr("Recently played")
        if (s === "favorites") return qsTr("Favourites")
        if (s === "search") return filter.search !== "" ? qsTr("Search: “%1”").arg(filter.search) : qsTr("Search")
        if (s.startsWith("platform:")) return s.slice(9)
        return s
    }

    function openMenu() {
        let i = -1
        if (page === "settings" || page === "bluetooth" || page === "network")
            i = menuItems.findIndex(x => x.kind === "settings")
        else
            i = menuItems.findIndex(x => x.kind === "section" && x.section === filter.section)
        menuIndex = i >= 0 ? i : menuItems.findIndex(x => x.kind === "section")
        if (menuOnTop)
            menuTop = menuIndex
        menuOpen = true
    }

    // ↑↓ in the menu: the next entry that is not a heading; a section
    // shows on the grid at once. ↑ from the first one goes to the buttons,
    // ↓ from the buttons back to the list.
    function menuMove(d) {
        if (menuOnTop) {
            if (d < 0)
                return
            menuTop = menuIndex
        }
        let i = menuOnTop ? menuTopCount : menuIndex + d
        while (i >= menuTopCount && i < menuItems.length && menuItems[i].kind === "header")
            i += d
        if (i < menuTopCount) {
            menuIndex = menuTop
            return
        }
        if (i >= menuItems.length)
            return
        menuIndex = i
        const it = menuItems[i]
        if (it.kind === "section") {
            showSection(it.section)
            page = "grid"
        }
    }
    // ←→ between the buttons; ← from the first closes the menu.
    function menuSide(d) {
        const i = menuIndex + d
        if (i < 0) {
            menuOpen = false
            return
        }
        if (i < menuTopCount)
            menuIndex = menuTop = i
    }

    function menuActivate() {
        const it = menuItems[menuIndex]
        if (!it)
            return
        if (it.kind === "power") {
            powerMenu()   // the menu stays open behind it
            return
        }
        menuOpen = false
        switch (it.kind) {
        case "profile": openProfiles(); break
        case "search": openSearch(); break
        case "settings":
            if (page !== "settings")
                settings.first()
            page = "settings"
            break
        default:
            showSection(it.section)
            page = "grid"
        }
    }

    // The grid's selection follows its game while the list changes under
    // it (a sort, a favourite taken off), and goes to the top on a new
    // section.
    property string gridFolder
    property bool keepGridFolder: true
    function showSection(s) {
        if (filter.section === s)
            return
        keepGridFolder = false
        filter.section = s
        grid.currentIndex = 0
        grid.positionViewAtBeginning()
        keepGridFolder = true
        gridFolder = filter.folderAt(0)
    }
    function restoreGrid() {
        if (gridFolder === "")
            return
        const i = filter.indexOf(gridFolder)
        if (i >= 0 && i !== grid.currentIndex)
            grid.currentIndex = i
    }
    // L1/R1 on the grid: the previous or next section of the menu.
    function stepSection(d) {
        const secs = menuItems.filter(x => x.kind === "section")
        const i = secs.findIndex(x => x.section === filter.section) + d
        if (i < 0 || i >= secs.length)
            return
        showSection(secs[i].section)
    }

    // ---- search -------------------------------------------------------------
    function openSearch() {
        if (filter.section !== "search")
            beforeSearch = filter.section
        searchBefore = filter.search
        menuOpen = false
        page = "grid"
        keyboard.open(qsTr("Search the games"), filter.search, "search")
        showSection("search")
    }

    // Bigger covers are fewer in a row.
    function columnsBy(d) {
        kiosk.setPref("columns", Math.max(3, Math.min(9, prefs.columns + d)))
    }

    // ---- details -------------------------------------------------------------
    function openDetails(folder) {
        if (!folder)
            return
        detailsFolder = folder
        detailsInfo = kiosk.details(folder)
        page = "details"
        details.reset()
    }
    function openCurrent() {
        if (current)
            openDetails(current.folder)
    }
    // The previous (-1) or next (+1) game of the grid, on the details page.
    function stepGame(d) {
        const i = filter.indexOf(detailsFolder) + d
        if (i < 0 || i >= filter.count)
            return
        grid.currentIndex = i
        openDetails(filter.folderAt(i))
    }

    function detailsAction() {
        const a = details.action
        const g = detailsGame
        if (!a || !g.folder)
            return
        switch (a.kind) {
        case "play": play(g, a.version); break
        case "stop": askStop(g.folder, g.title, false); break
        case "favorite": kiosk.toggleFavorite(g.folder); break
        case "about": showViewer(() => viewer.showText(g.title, detailsInfo.notes, detailsInfo.markdown)); break
        case "shots": showViewer(() => viewer.showImages(g.title, details.shots, 0)); break
        case "link": kiosk.openLink(g.folder, a.link); break
        }
    }

    function showViewer(fill) {
        viewerBack = page
        fill()
        page = "viewer"
    }
    function closeViewer() {
        page = viewerBack
        viewer.clear()
    }

    function play(g, versionIndex) {
        if (kiosk.needsProfile) {
            openProfiles()
            return
        }
        const v = g.versions[versionIndex]
        if (!v)
            return
        if (g.running)
            kiosk.play(g.folder, v.id)   // back to it
        else if (v.problem !== "")
            toast.show(v.problem, true)
        else {
            const missing = kiosk.missingSources(g.folder, v.id)
            if (missing.length > 0) {
                missingBox.folder = g.folder
                missingBox.version = v.id
                missingBox.title = g.title
                missingBox.paths = missing
                missingBox.visible = true
            } else {
                kiosk.play(g.folder, v.id)
            }
        }
    }

    // ---- questions ------------------------------------------------------------
    function askStop(folder, title, fromGame) {
        choice.ask({purpose: "stop", title: qsTr("Stop %1?").arg(title),
                    text: qsTr("The game is closed; what it saved is kept."),
                    options: [{label: qsTr("Stop the game"), act: "stop", danger: true},
                              {label: fromGame ? qsTr("Back to the game") : qsTr("Cancel"), act: "cancel"}]},
                   (act) => { if (act === "stop") kiosk.stop(folder); else if (fromGame) kiosk.resumeGame() },
                   () => { if (fromGame) kiosk.resumeGame() })
    }

    // PS: over the game, or in the kiosk while one runs or starts.
    function gameMenu(folder, title, fromGame) {
        const starting = folder === kiosk.startingFolder
        const o = []
        if (!starting)
            o.push({label: qsTr("Back to the game"), act: "resume"})
        if (!starting && kiosk.hasSaveStates(folder)) {
            o.push({label: qsTr("Save game state"), act: "save"})
            o.push({label: qsTr("Load game state"), act: "load"})
        }
        // In a split game the pad that pressed PS can change hands: grab
        // another pad when the battery runs out.
        for (const m of kiosk.padMoves(folder))
            o.push({label: qsTr("Use this controller for Player %1 (%2)").arg(m.player).arg(m.name), act: "pad:" + m.profile})
        const discs = starting ? [] : kiosk.discChoices(folder)
        if (discs.length > 0)
            o.push({label: qsTr("Change disc"), act: "disc"})
        o.push({label: starting ? qsTr("Stop starting it") : qsTr("Stop the game"), act: "stop", danger: true})
        o.push({label: starting ? qsTr("Keep waiting") : qsTr("Stay in the kiosk"), act: "stay"})
        choice.ask({purpose: "game", title: title, text: starting ? qsTr("Being started") : qsTr("Running"), options: o},
                   (act) => {
                       if (act === "resume")
                           kiosk.resumeGame()
                       else if (act.startsWith("pad:")) {
                           const why = kiosk.movePad(act.slice(4))
                           if (why !== "")
                               toast.show(why, true)
                           kiosk.resumeGame()
                       }
                       else if (act === "stop")
                           kiosk.stop(folder)
                       else if (act === "disc")
                           discMenu(folder, title, fromGame)
                       else if (act === "save" || act === "load")
                           slotMenu(folder, title, fromGame, act === "save")
                       else if (act === "stay" && page === "grid") {
                           const i = filter.indexOf(folder)
                           if (i >= 0)
                               grid.currentIndex = i
                       }
                   },
                   () => { if (fromGame) kiosk.resumeGame() })
    }

    // Which disc goes in; then back to the game, which sees the drive empty
    // for a moment and then the new disc.
    function discMenu(folder, title, fromGame) {
        const ds = kiosk.discChoices(folder)
        if (ds.length === 0) {
            toast.show(qsTr("%1 has no discs to change").arg(title), true)
            return
        }
        const o = ds.map((d, i) => ({label: d.inserted ? qsTr("%1 (in the drive)").arg(d.label) : d.label, act: String(i)}))
        choice.ask({purpose: "disc", title: title, text: qsTr("Change disc"), options: o},
                   (act) => {
                       const d = ds[Number(act)]
                       if (!d.inserted)
                           kiosk.changeDisc(folder, d.drive, d.target)
                       if (fromGame)
                           kiosk.resumeGame()
                   },
                   () => { if (fromGame) kiosk.resumeGame() })
    }

    // Which slot to save to or load from: each one's time and picture, the
    // empty ones not offered for loading. Saving over one asks first. Esc
    // goes back to the game's menu.
    function slotMenu(folder, title, fromGame, save) {
        const info = kiosk.stateSlots(folder)
        const slots = info.slots || []
        if (slots.length === 0) {
            toast.show(qsTr("%1 has no save states").arg(title), true)
            return
        }
        // Loading: the newest. Saving: the first empty one, else the oldest.
        let index = 0
        for (let i = 0; i < slots.length; ++i) {
            const s = slots[i], best = slots[index]
            if (save ? (best.used && (!s.used || s.time < best.time)) : (s.time > best.time))
                index = i
        }
        const o = slots.map(s => ({
            label: qsTr("Slot %1").arg(s.slot), act: String(s.slot),
            detail: s.used ? s.when : (info.known ? qsTr("empty") : ""),
            image: s.image, disabled: !save && info.known && !s.used
        }))
        choice.ask({purpose: save ? "saveState" : "loadState", title: title,
                    text: save ? qsTr("Save game state") : qsTr("Load game state"), options: o, index: index},
                   (act) => {
                       const s = slots[Number(act) - 1]
                       if (!save) {
                           kiosk.loadState(folder, s.slot)
                           return
                       }
                       if (!s.used) {
                           kiosk.saveState(folder, s.slot)
                           return
                       }
                       choice.ask({purpose: "overwriteState", title: title,
                                   text: qsTr("Overwrite slot %1 (%2)?").arg(s.slot).arg(s.when),
                                   options: [{label: qsTr("Overwrite"), act: "yes", danger: true},
                                             {label: qsTr("Cancel"), act: "no"}]},
                                  (yes) => {
                                      if (yes === "yes")
                                          kiosk.saveState(folder, s.slot)
                                      else
                                          slotMenu(folder, title, fromGame, save)
                                  },
                                  () => slotMenu(folder, title, fromGame, save))
                   },
                   () => gameMenu(folder, title, fromGame))
    }

    // Settings: whose each connected pad is.
    function padsMenu() {
        const o = kiosk.pads.map(p => ({label: p.ownerName !== "" ? p.name + " · " + p.ownerName : p.name, act: p.key}))
        if (o.length === 0) {
            toast.show(qsTr("No gamepad connected"), false)
            return
        }
        choice.ask({purpose: "pads", title: qsTr("Gamepads"), text: qsTr("Pick a gamepad to give it to a profile."),
                    options: o}, (key) => askPadOwner(key, ""))
    }
    function askPadOwner(key, name) {
        const who_ = kiosk.profiles.map(p => ({label: p.name, act: p.id}))
        who_.push({label: qsTr("Nobody"), act: "-"})
        choice.ask({purpose: "padOwner", title: qsTr("Whose is it?"), text: name, options: who_}, (id) => {
            const why = kiosk.assignPad(key, id === "-" ? "" : id)
            if (why !== "")
                toast.show(why, true)
        })
    }

    // ---- Sound output ---------------------------------------------------------
    function audioMenu() {
        const a = kiosk.audio
        const sinks = a.sinks
        if (sinks.length === 0) {
            toast.show(qsTr("No sound output found"), false)
            return
        }
        const o = sinks.map(s => ({label: s.available ? s.label : qsTr("%1 · not connected").arg(s.label),
                                   act: s.name}))
        const at = Math.max(0, sinks.findIndex(s => s.current))
        choice.ask({purpose: "audioOutput", title: qsTr("Sound output"),
                    text: a.force ? qsTr("Kept to while “Always use the chosen output” is on") : "",
                    options: o, index: at},
                   (name) => {
                       if (!kiosk.audio.choose(name))
                           toast.show(qsTr("That output is gone"), true)
                   })
    }

    // ---- Network --------------------------------------------------------------
    function openNetwork() {
        networkPage.first()
        page = "network"
    }
    function networkAction(row) {
        const net = kiosk.network
        if (net.busy !== "" && row.act !== "scan") {
            toast.show(qsTr("Wait: something else is going on"), true)
            return
        }
        switch (row.act) {
        case "scan":
            net.scan()
            return
        case "hidden":
            keyboard.open(qsTr("Name of the hidden network"), "", "wifiHidden", 32)
            return
        case "dnsEdit": {
            const own = net.nameServers.servers || []
            choice.ask({purpose: "dns", title: qsTr("Name servers"),
                        text: qsTr("For %1. Up to three, by address.").arg(net.nameServers.connection),
                        options: [{label: qsTr("The network's own"), act: "auto"},
                                  {label: qsTr("Set by hand…"), act: "custom"},
                                  {label: qsTr("Cancel"), act: "cancel"}], index: own.length > 0 ? 1 : 0},
                       (a) => {
                if (a === "auto")
                    report(net.setNameServers(""), "")
                else if (a === "custom")
                    keyboard.open(qsTr("Name servers, by address (1.1.1.1, 9.9.9.9)"), own.join(", "), "dns", 160)
            })
            return
        }
        }
        if (row.act !== "wifi")
            return
        const n = row.net
        if (n.busy !== "")
            return
        if (!n.known && !n.connected) {
            wifiConnect(n)
            return
        }
        const o = [n.connected ? {label: qsTr("Disconnect"), act: "disconnect"} : {label: qsTr("Connect"), act: "connect"}]
        if (n.known && networkPage.secured(n.security))
            o.push({label: qsTr("New passphrase…"), act: "passphrase"})
        if (n.known)
            o.push({label: qsTr("Forget"), act: "forget", danger: true})
        o.push({label: qsTr("Cancel"), act: "cancel"})
        choice.ask({purpose: "wifi", title: n.ssid, text: networkPage.wifiRow(n).detail, options: o}, (a) => {
            if (a === "connect") {
                wifiConnect(n)
            } else if (a === "disconnect") {
                net.disconnectWifi(n.id)
            } else if (a === "passphrase") {
                wifiTarget = {id: n.id, ssid: n.ssid, hidden: false, known: true, text: ""}
                keyboard.open(qsTr("New passphrase of %1").arg(n.ssid), "", "wifiPass", 64)
            } else if (a === "forget") {
                choice.ask({purpose: "wifiForget", title: qsTr("Forget %1?").arg(n.ssid),
                            text: qsTr("What is saved for it goes: a passphrase has to be typed again."),
                            options: [{label: qsTr("Forget"), act: "forget", danger: true},
                                      {label: qsTr("Cancel"), act: "cancel"}], index: 1},
                           (b) => { if (b === "forget") net.forgetWifi(n.id) })
            }
        })
    }
    // A new network with a passphrase: typed first, then connected with it.
    // A saved one or an open one: straight away.
    function wifiConnect(n) {
        wifiTarget = {id: n.id, ssid: n.ssid, hidden: false, known: n.known, text: ""}
        if (!n.known && networkPage.secured(n.security))
            keyboard.open(qsTr("Passphrase of %1").arg(n.ssid), "", "wifiPass", 64)
        else
            report(kiosk.network.connectWifi(n.id, ""), "")
    }
    // A connect ended for want of the passphrase: typed (again), and the
    // connect tried again with it.
    function networkRequest(kind, ssid, again) {
        if (kind !== "passphrase" || wifiTarget.ssid !== ssid)
            return
        const title = again ? qsTr("That was not it: the passphrase of %1").arg(ssid)
                    : wifiTarget.known ? qsTr("The saved passphrase did not work: the passphrase of %1").arg(ssid)
                                       : qsTr("Passphrase of %1").arg(ssid)
        keyboard.open(title, again ? wifiTarget.text : "", "wifiPass", 64)
    }
    function networkPassphrase(text) {
        if (text === "") {
            keyboard.open(qsTr("Type the passphrase"), "", "wifiPass", 64)
            return
        }
        const t = wifiTarget
        wifiTarget = {id: t.id, ssid: t.ssid, hidden: t.hidden, known: t.known, text: text}
        const err = t.hidden ? kiosk.network.connectHidden(t.ssid, text) : kiosk.network.connectWifi(t.id, text)
        if (err !== "")
            keyboard.open(err, text, "wifiPass", 64)
    }
    function networkFinished(op, ssid, error) {
        if (error !== "") {
            toast.show(ssid !== "" ? qsTr("%1: %2").arg(ssid).arg(error) : error, true)
            return
        }
        switch (op) {
        case "connect": toast.show(qsTr("Connected to %1").arg(ssid), false); break
        case "disconnect": toast.show(qsTr("Disconnected from %1").arg(ssid), false); break
        case "forget": toast.show(qsTr("%1 forgotten").arg(ssid), false); break
        case "nameServers": toast.show(qsTr("Name servers set"), false); break
        }
    }

    // ---- Bluetooth ------------------------------------------------------------
    function openBluetooth() {
        bluetoothPage.first()
        page = "bluetooth"
    }
    function bluetoothAction(row) {
        const bt = kiosk.bluetooth
        if (row.act === "search") {
            bluetoothPage.startSearch()
            return
        }
        if (row.act === "stopSearch") {
            bluetoothPage.stopSearch()
            return
        }
        const d = row.device
        if (!d || d.busy !== "")
            return
        if (!d.paired) {
            bt.pair(d.path)
            return
        }
        const o = [d.connected ? {label: qsTr("Disconnect"), act: "disconnect"} : {label: qsTr("Connect"), act: "connect"},
                   {label: qsTr("Forget"), act: "forget", danger: true},
                   {label: qsTr("Cancel"), act: "cancel"}]
        choice.ask({purpose: "btDevice", title: d.name, text: d.address, options: o}, (act) => {
            if (act === "connect") {
                bt.connectDevice(d.path)
            } else if (act === "disconnect") {
                // It may be the pad in the hand that drives the kiosk.
                if (d.icon !== "input-gaming") {
                    bt.disconnectDevice(d.path)
                    return
                }
                choice.ask({purpose: "btDisconnect", title: qsTr("Disconnect %1?").arg(d.name),
                            text: qsTr("If it is the gamepad in your hand, the kiosk stops hearing it until its PS button is pressed."),
                            options: [{label: qsTr("Disconnect"), act: "disconnect", danger: true},
                                      {label: qsTr("Cancel"), act: "cancel"}], index: 1},
                           (a) => { if (a === "disconnect") bt.disconnectDevice(d.path) })
            } else if (act === "forget") {
                choice.ask({purpose: "btForget", title: qsTr("Forget %1?").arg(d.name),
                            text: qsTr("It has to be paired again to be used here."),
                            options: [{label: qsTr("Forget"), act: "forget", danger: true},
                                      {label: qsTr("Cancel"), act: "cancel"}], index: 1},
                           (a) => { if (a === "forget") bt.forget(d.path) })
            }
        })
    }
    // Closes what BlueZ was asking, without answering it.
    function closeBluetoothQuestion() {
        if (choice.visible && (choice.purpose === "btAgent" || choice.purpose === "btDisplay")) {
            choice.onCancelled = null
            choice.close()
        }
        if (keyboard.visible && keyboard.purpose === "btPin") {
            keyboard.purpose = ""
            keyboard.finish(false)
        }
    }
    function bluetoothRequest(kind, path, name, value) {
        const bt = kiosk.bluetooth
        closeBluetoothQuestion()
        switch (kind) {
        case "confirm":
        case "authorize":
            choice.ask({purpose: "btAgent", title: qsTr("Pair with %1?").arg(name),
                        text: kind === "confirm" ? qsTr("Does it show %1?").arg(value)
                                                 : qsTr("It asks to pair with this computer."),
                        options: [{label: kind === "confirm" ? qsTr("Yes, pair") : qsTr("Pair"), act: "yes"},
                                  {label: qsTr("Cancel"), act: "no"}]},
                       (a) => bt.answer(a === "yes"), () => bt.answer(false))
            break
        case "display":
            choice.ask({purpose: "btDisplay", title: qsTr("Type %1 on %2").arg(value).arg(name),
                        text: qsTr("Then press Enter there."),
                        options: [{label: qsTr("Cancel pairing"), act: "cancel"}]},
                       () => bt.cancelPairing(path), () => bt.cancelPairing(path))
            break
        case "pin":
            keyboard.open(qsTr("PIN for %1").arg(name), "", "btPin")
            break
        case "passkey":
            keyboard.open(qsTr("The number %1 shows").arg(name), "", "btPin")
            break
        }
    }
    function bluetoothFinished(op, path, name, error) {
        if (op === "pair")
            closeBluetoothQuestion()
        if (error !== "") {
            toast.show(name !== "" ? qsTr("%1: %2").arg(name).arg(error) : error, true)
            return
        }
        switch (op) {
        case "connect": toast.show(qsTr("%1 connected").arg(name), false); break
        case "disconnect": toast.show(qsTr("%1 disconnected").arg(name), false); break
        case "forget": toast.show(qsTr("%1 forgotten").arg(name), false); break
        }
    }
    // A gamepad paired: whose is it, once SDL sees it (within 30 s).
    function bluetoothPaired(path, address, icon) {
        if (icon !== "input-gaming" || kiosk.profiles.length === 0)
            return
        newPad = {key: address.replace(/:/g, "").toLowerCase(), before: kiosk.pads.map(p => p.key),
                  until: Date.now() + 30000}
        checkNewPad()
    }
    function checkNewPad() {
        if (!newPad)
            return
        if (Date.now() > newPad.until) {
            newPad = null
            return
        }
        const n = newPad
        const p = kiosk.pads.find(x => x.key === n.key) || kiosk.pads.find(x => !n.before.includes(x.key))
        if (!p)
            return
        newPad = null
        if (p.owner === "")
            askPadOwner(p.key, p.name)
    }

    function stopCurrent(g) {
        if (g && g.running)
            askStop(g.folder, g.title, false)
        else if (g && g.title)
            toast.show(qsTr("%1 is not running").arg(g.title), false)
    }

    // The power button: sleep, restart and power off (what this machine
    // allows, kiosk.powerActions) and quit; each asks again.
    function powerMenu() {
        const pw = kiosk.powerActions
        const o = []
        if (pw.suspend)
            o.push({label: qsTr("Sleep"), act: "suspend"})
        if (pw.reboot)
            o.push({label: qsTr("Restart"), act: "reboot"})
        if (pw.poweroff)
            o.push({label: qsTr("Power off"), act: "poweroff"})
        o.push({label: qsTr("Quit the kiosk"), act: "quit"})
        choice.ask({purpose: "power", title: qsTr("Power"), options: o},
                   (act) => powerAction(act, o.find(x => x.act === act).label))
    }
    function powerAction(act, label) {
        if (act === "quit") {
            choice.ask({purpose: "quit", title: qsTr("Quit the kiosk?"),
                        options: [{label: qsTr("Quit"), act: "quit", danger: true}, {label: qsTr("Cancel"), act: "cancel"}]},
                       (a) => { if (a === "quit") kiosk.quit() })
            return
        }
        const t = {suspend: qsTr("Put the computer to sleep?"), reboot: qsTr("Restart the computer?"),
                   poweroff: qsTr("Power off the computer?")}[act]
        choice.ask({purpose: act, title: t,
                    options: [{label: label, act: act, danger: act !== "suspend"},
                              {label: qsTr("Cancel"), act: "cancel"}], index: 1},
                   (a) => {
                       if (a === "cancel")
                           return
                       menuOpen = false
                       kiosk.power(a)
                   })
    }

    function settingsAction(row) {
        switch (row.kind === "profile" ? "profile" : row.act) {
        case "profile": profileMenu(row); break
        case "addProfile": keyboard.open(qsTr("Name of the new profile"), "", "addProfile"); break
        case "addLocal": keyboard.open(qsTr("Name of the guest"), "", "addLocal"); break
        case "pads": padsMenu(); break
        case "bluetooth": openBluetooth(); break
        case "network": openNetwork(); break
        case "audioOutput": audioMenu(); break
        case "reload":
            reload()
            toast.show(qsTr("Library reloaded: %n game(s)", "", kiosk.games.count), false)
            break
        case "sync": kiosk.syncNow(); break
        case "projectile": terminal.begin(); break
        case "forbidCode":
            choice.ask({purpose: "forbidCode", title: qsTr("Forbid running games on this machine?"),
                        text: qsTr("Nothing here can undo this: only editing trebucket.conf by hand allows games again."),
                        options: [{label: qsTr("Forbid"), act: "forbid", danger: true},
                                  {label: qsTr("Cancel"), act: "cancel"}], index: 1},
                       (act) => {
                           if (act !== "forbid")
                               return
                           const e = kiosk.forbidCodeExecution()
                           if (e !== "")
                               toast.show(e, true)
                       })
            break
        }
    }

    function profileMenu(row) {
        const o = []
        if (row.id !== kiosk.profile)
            o.push({label: qsTr("Play as %1").arg(row.label), act: "pick"})
        if (kiosk.canManageProfiles) {
            o.push({label: qsTr("Rename"), act: "rename"})
            o.push({label: qsTr("Remove"), act: "remove", danger: true})
        }
        o.push({label: qsTr("Cancel"), act: "cancel"})
        choice.ask({purpose: "profile", title: row.label, options: o}, (act) => {
            if (act === "pick")
                kiosk.pickProfile(row.id)
            else if (act === "rename")
                keyboard.open(qsTr("New name for %1").arg(row.label), row.label, "rename:" + row.id)
            else if (act === "remove")
                // Asked from inside the first answer: Choice clears its
                // callbacks before calling them, so it can be asked again.
                choice.ask({purpose: "removeProfile", title: qsTr("Remove %1?").arg(row.label),
                            text: qsTr("The profile goes; the saves it made stay on disk."),
                            options: [{label: qsTr("Remove"), act: "remove", danger: true},
                                      {label: qsTr("Cancel"), act: "cancel"}], index: 1},
                           (a) => { if (a === "remove") report(kiosk.removeProfile(row.id), qsTr("%1 removed").arg(row.label)) })
        })
    }

    function report(err, ok) {
        if (err !== "")
            toast.show(err, true)
        else if (ok)
            toast.show(ok, false)
    }

    function keyboardDone(text) {
        const p = keyboard.purpose
        const t = text.trim()
        if (p === "search") {
            filter.search = t
            if (t === "")
                showSection(beforeSearch)
            grid.currentIndex = 0
        } else if (p === "addProfile") {
            if (t !== "")
                report(kiosk.addProfile(t), qsTr("%1 added").arg(t))
        } else if (p === "addLocal") {
            if (t !== "") {
                const r = kiosk.addLocalProfile(t)
                if (r.error)
                    toast.show(r.error, true)
            }
        } else if (p.startsWith("local:")) {
            kiosk.setPadsToDialog(true)
            if (t !== "") {
                const r = kiosk.addLocalProfile(t)
                if (r.error)
                    who.note = r.error
                else
                    who.profileAdded(p.slice(6), r.id)
            }
        } else if (p.startsWith("rename:")) {
            if (t !== "")
                report(kiosk.renameProfile(p.slice(7), t), "")
        } else if (p === "btPin") {
            kiosk.bluetooth.answerPin(t)
        } else if (p === "wifiPass") {
            networkPassphrase(text)   // spaces count
        } else if (p === "wifiHidden") {
            if (t === "")
                return
            choice.ask({purpose: "wifiHiddenSecured", title: t, text: qsTr("Has it a passphrase?"),
                        options: [{label: qsTr("Yes"), act: "yes"}, {label: qsTr("No, it is open"), act: "no"},
                                  {label: qsTr("Cancel"), act: "cancel"}]},
                       (a) => {
                if (a === "cancel")
                    return
                wifiTarget = {id: "", ssid: t, hidden: true, known: false, text: ""}
                if (a === "yes")
                    keyboard.open(qsTr("Passphrase of %1").arg(t), "", "wifiPass", 64)
                else
                    report(kiosk.network.connectHidden(t, ""), "")
            })
        } else if (p === "dns") {
            if (t === "")
                report(kiosk.network.setNameServers(""), "")
            else {
                const err = kiosk.network.setNameServers(t)
                if (err !== "")
                    keyboard.open(err, t, "dns", 160)
            }
        }
    }
    function keyboardCancelled() {
        if (keyboard.purpose === "btPin")
            kiosk.bluetooth.answerPin("")
        if (keyboard.purpose.startsWith("local:"))
            kiosk.setPadsToDialog(true)
        if (keyboard.purpose !== "search")
            return
        filter.search = searchBefore
        if (searchBefore === "")
            showSection(beforeSearch)
    }

    function openProfiles() {
        profileList.currentIndex = Math.max(0, kiosk.profiles.findIndex(p => p.id === kiosk.profile))
        menuOpen = false
        page = "profiles"
    }

    function reload() {
        kiosk.reload()
        restoreGrid()
        if (page === "details") {
            if (kiosk.games.indexOf(detailsFolder) < 0)
                page = "grid"
            else
                detailsInfo = kiosk.details(detailsFolder)
        }
    }

    function isEnter(e) { return e.key === Qt.Key_Return || e.key === Qt.Key_Enter || e.key === Qt.Key_Space }
    function isBack(e) { return e.key === Qt.Key_Escape || e.key === Qt.Key_Backspace }
    function isSearch(e) {
        return e.key === Qt.Key_Search || e.key === Qt.Key_Slash
            || (e.key === Qt.Key_F && (e.modifiers & Qt.ControlModifier))
    }

    // Ctrl+Alt+↑/↓/M and the volume keys, whatever is open: "up", "down",
    // "mute" or "".
    function volumeStep(e) {
        const ctrlAlt = (e.modifiers & Qt.ControlModifier) && (e.modifiers & Qt.AltModifier)
        if (e.key === Qt.Key_VolumeUp || (ctrlAlt && e.key === Qt.Key_Up))
            return "up"
        if (e.key === Qt.Key_VolumeDown || (ctrlAlt && e.key === Qt.Key_Down))
            return "down"
        if ((e.key === Qt.Key_VolumeMute || (ctrlAlt && e.key === Qt.Key_M)) && !e.isAutoRepeat)
            return "mute"
        return ""
    }

    function handleKey(e) {
        e.accepted = true
        const step = volumeStep(e)
        if (step !== "") {
            // Read from the keyboard itself already (volumekeys.h, "evdev").
            const ctrlAlt = e.key !== Qt.Key_VolumeUp && e.key !== Qt.Key_VolumeDown && e.key !== Qt.Key_VolumeMute
            if (!(ctrlAlt && kiosk.volumeKeys === "evdev"))
                kiosk.volume.step(step)
            return
        }
        if (e.key === Qt.Key_Q && (e.modifiers & Qt.ControlModifier)) {
            kiosk.quit()
            return
        }
        if (keyboard.visible) {
            keyboard.handleKey(e)
            return
        }
        if (choice.visible) {
            choice.handleKey(e)
            return
        }
        if (picker.visible) {
            picker.handleKey(e)
            return
        }
        if (terminal.visible) {
            terminal.handleKey(e)
            return
        }
        if (who.visible) {
            who.handleKey(e)
            return
        }
        if (updateBox.visible) {
            if (e.key === Qt.Key_Left || e.key === Qt.Key_Right) {
                updateBox.choice = 1 - updateBox.choice
            } else if (isEnter(e)) {
                updateBox.visible = false
                kiosk.launch(updateBox.folder, updateBox.version, updateBox.choice === 0)
            } else if (isBack(e)) {
                updateBox.visible = false
            }
            return
        }
        if (missingBox.visible) {
            if (isEnter(e)) {
                missingBox.visible = false
                kiosk.play(missingBox.folder, missingBox.version)
            } else if (isBack(e)) {
                missingBox.visible = false
            }
            return
        }
        if (kiosk.startingFolder !== "") {
            if (isBack(e) || e.key === Qt.Key_S)
                askStop(kiosk.startingFolder, kiosk.startingTitle, false)
            return
        }
        if (e.key === Qt.Key_F5) {
            reload()
            return
        }
        if (menuOpen) {
            switch (e.key) {
            case Qt.Key_Up: menuMove(-1); return
            case Qt.Key_Down: menuMove(1); return
            case Qt.Key_Right:
                if (menuOnTop)
                    menuSide(1)
                else
                    menuActivate()
                return
            case Qt.Key_Left:
                if (menuOnTop)
                    menuSide(-1)
                else
                    menuOpen = false
                return
            case Qt.Key_Menu: menuOpen = false; return
            }
            if (isEnter(e))
                menuActivate()
            else if (isBack(e))
                menuOpen = false
            else if (isSearch(e))
                openSearch()
            else
                e.accepted = false
            return
        }
        if (page === "viewer") {
            if (viewer.handleKey(e))
                return
            if (isBack(e) || e.key === Qt.Key_Menu)
                closeViewer()
            else
                e.accepted = false
            return
        }
        if (page === "profiles") {
            switch (e.key) {
            case Qt.Key_Left: profileList.decrementCurrentIndex(); return
            case Qt.Key_Right: profileList.incrementCurrentIndex(); return
            }
            if (isEnter(e) && profileList.currentItem) {
                kiosk.pickProfile(kiosk.profiles[profileList.currentIndex].id)
                page = "grid"
            } else if (isBack(e)) {
                page = "grid"   // playing asks again
            } else {
                e.accepted = false
            }
            return
        }
        if (page === "settings") {
            switch (e.key) {
            case Qt.Key_Up: settings.move(-1); return
            case Qt.Key_Down: settings.move(1); return
            case Qt.Key_Left:
                if (!settings.adjust(-1))
                    openMenu()
                return
            case Qt.Key_Right: settings.adjust(1); return
            case Qt.Key_Menu: openMenu(); return
            }
            if (isEnter(e))
                settings.activate()
            else if (isBack(e))
                openMenu()
            else
                e.accepted = false
            return
        }
        if (page === "network") {
            switch (e.key) {
            case Qt.Key_Up: networkPage.move(-1); return
            case Qt.Key_Down: networkPage.move(1); return
            case Qt.Key_Left:
                if (!networkPage.adjust(-1))
                    openMenu()
                return
            case Qt.Key_Right: networkPage.adjust(1); return
            case Qt.Key_Menu: openMenu(); return
            }
            if (isEnter(e))
                networkPage.activate()
            else if (isBack(e))
                page = "settings"
            else
                e.accepted = false
            return
        }
        if (page === "bluetooth") {
            switch (e.key) {
            case Qt.Key_Up: bluetoothPage.move(-1); return
            case Qt.Key_Down: bluetoothPage.move(1); return
            case Qt.Key_Left:
                if (!bluetoothPage.adjust(-1))
                    openMenu()
                return
            case Qt.Key_Right: bluetoothPage.adjust(1); return
            case Qt.Key_Menu: openMenu(); return
            }
            if (isEnter(e))
                bluetoothPage.activate()
            else if (isBack(e))
                page = "settings"
            else
                e.accepted = false
            return
        }
        if (isSearch(e)) {
            openSearch()
            return
        }
        if (e.key === Qt.Key_Menu) {
            openMenu()
            return
        }
        if (e.key === Qt.Key_P && kiosk.profiles.length > 1) {
            openProfiles()
            return
        }
        if (page === "details") {
            switch (e.key) {
            case Qt.Key_Up: details.move(-1); return
            case Qt.Key_Down: details.move(1); return
            case Qt.Key_Left: case Qt.Key_Back: stepGame(-1); return
            case Qt.Key_Right: case Qt.Key_Forward: stepGame(1); return
            case Qt.Key_S: stopCurrent(detailsGame); return
            case Qt.Key_F: kiosk.toggleFavorite(detailsFolder); return
            }
            if (isEnter(e)) {
                detailsAction()
            } else if (isBack(e)) {
                page = "grid"
                const i = filter.indexOf(detailsFolder)
                if (i >= 0)
                    grid.currentIndex = i
            } else {
                e.accepted = false
            }
            return
        }
        // grid
        switch (e.key) {
        case Qt.Key_Left:
            if (grid.count === 0 || grid.currentIndex % grid.columns === 0)
                openMenu()
            else
                grid.moveCurrentIndexLeft()
            return
        case Qt.Key_Right: grid.moveCurrentIndexRight(); return
        case Qt.Key_Up: grid.moveCurrentIndexUp(); return
        case Qt.Key_Down: grid.moveCurrentIndexDown(); return
        case Qt.Key_Home: grid.currentIndex = 0; return
        case Qt.Key_End: grid.currentIndex = grid.count - 1; return
        case Qt.Key_PageUp: grid.currentIndex = Math.max(0, grid.currentIndex - grid.pageStep); return
        case Qt.Key_PageDown: grid.currentIndex = Math.min(grid.count - 1, grid.currentIndex + grid.pageStep); return
        case Qt.Key_Back: case Qt.Key_Backtab: stepSection(-1); return
        case Qt.Key_Forward: case Qt.Key_Tab: stepSection(1); return
        case Qt.Key_ZoomIn: case Qt.Key_Plus: case Qt.Key_Equal: columnsBy(-1); return
        case Qt.Key_ZoomOut: case Qt.Key_Minus: columnsBy(1); return
        case Qt.Key_S: stopCurrent(current); return
        case Qt.Key_F:
            if (current)
                kiosk.toggleFavorite(current.folder)
            return
        }
        if (isEnter(e))
            openCurrent()
        else if (isBack(e))
            openMenu()
        else
            e.accepted = false
    }

    // ---- the hints bar: what the keys do where they are ----------------------
    readonly property var hintModel: {
        if (keyboard.visible || choice.visible || who.visible || updateBox.visible || missingBox.visible
                || kiosk.startingFolder !== "")
            return []   // they show their own
        if (menuOpen)
            return [{key: menuOnTop ? "←→↓" : "↑↓", label: qsTr("Move")}, {key: okKey, label: qsTr("Open")},
                    {key: backKey, label: qsTr("Close")}]
        switch (page) {
        case "viewer":
            if (viewer.kind === "images")
                return [{key: "←→", label: qsTr("Previous / next")}, {key: backKey, label: qsTr("Back")}]
            if (viewer.kind === "pdf")
                return [{key: "←→", label: qsTr("Page")}, {key: "↑↓", label: qsTr("Scroll")},
                        {key: hasPad ? pad.l2 + " " + pad.r2 : "− +", label: qsTr("Zoom")}, {key: backKey, label: qsTr("Back")}]
            return [{key: "↑↓", label: qsTr("Scroll")}, {key: "←→", label: qsTr("Page")}, {key: backKey, label: qsTr("Back")}]
        case "profiles":
            return [{key: "←→", label: qsTr("Pick")}, {key: okKey, label: qsTr("Play as")},
                    {key: backKey, label: qsTr("Back")}]
        case "settings":
            return [{key: "↑↓", label: qsTr("Move")}, {key: "←→", label: qsTr("Change")},
                    {key: okKey, label: qsTr("OK")}, {key: backKey, label: qsTr("Menu")}]
        case "network":
            return [{key: "↑↓", label: qsTr("Move")},
                    {key: networkPage.row && networkPage.row.kind === "choice" ? "←→" : "", label: qsTr("Change")},
                    {key: networkPage.row && networkPage.row.kind === "action"
                          && ["wifi", "scan", "hidden", "dnsEdit"].includes(networkPage.row.act) ? okKey : "",
                     label: qsTr("OK")},
                    {key: backKey, label: qsTr("Back")}]
        case "bluetooth":
            return [{key: "↑↓", label: qsTr("Move")},
                    {key: bluetoothPage.row && bluetoothPage.row.kind === "choice" ? "←→" : "", label: qsTr("Change")},
                    {key: okKey, label: qsTr("OK")}, {key: backKey, label: qsTr("Back")}]
        case "details":
            return [{key: "↑↓", label: qsTr("Pick")}, {key: okKey, label: qsTr("OK")},
                    {key: hasPad ? pad.l1 + " " + pad.r1 : "←→", label: qsTr("Other game")},
                    {key: k("north", "F"), label: qsTr("Favourite")},
                    {key: detailsGame.running ? stopKey : "", label: qsTr("Stop")},
                    {key: backKey, label: qsTr("Back")}]
        }
        return [{key: okKey, label: qsTr("Open")}, {key: k("north", "F"), label: qsTr("Favourite")},
                {key: current && current.running ? stopKey : "", label: qsTr("Stop")},
                {key: k("select", "/"), label: qsTr("Search")},
                {key: hasPad ? pad.l1 + " " + pad.r1 : "Tab", label: qsTr("Section")},
                {key: k("start", "Esc"), label: qsTr("Menu")}]
    }

    Item {
        id: root
        objectName: "root"
        anchors.fill: parent
        focus: true
        Keys.onPressed: (e) => win.handleKey(e)

        // ---- the page, right of the menu's rail ---------------------------------
        Item {
            id: content
            anchors { left: parent.left; right: parent.right; top: parent.top; bottom: hints.top
                      leftMargin: menu.railWidth }

            // ---- header -------------------------------------------------------
            Item {
                id: header
                anchors { left: parent.left; right: parent.right; top: parent.top }
                height: 110 * win.u
                z: 2
                Row {
                    anchors { left: parent.left; leftMargin: 50 * win.u; verticalCenter: parent.verticalCenter }
                    width: parent.width * 0.6
                    spacing: 24 * win.u
                    Text {
                        id: heading
                        objectName: "heading"
                        anchors.verticalCenter: parent.verticalCenter
                        width: Math.min(implicitWidth, parent.width - countText.implicitWidth - 30 * win.u)
                        text: win.page === "details" ? ""
                            : win.page === "settings" ? qsTr("Settings")
                            : win.page === "bluetooth" ? qsTr("Bluetooth")
                            : win.page === "network" ? qsTr("Network")
                            : win.page === "profiles" ? qsTr("Profiles")
                            : win.sectionTitle(win.filter.section)
                        color: Theme.text
                        font.pixelSize: 40 * win.u
                        font.bold: true
                        elide: Text.ElideRight
                    }
                    Text {
                        id: countText
                        objectName: "sectionCount"
                        anchors.verticalCenter: parent.verticalCenter
                        visible: win.page === "grid"
                        text: qsTr("%n game(s)", "", win.filter.count)
                        color: Theme.dim
                        font.pixelSize: 26 * win.u
                    }
                }
                Row {
                    anchors { right: parent.right; rightMargin: 50 * win.u; verticalCenter: parent.verticalCenter }
                    spacing: 50 * win.u
                    Text {
                        objectName: "offlineNotice"
                        anchors.verticalCenter: parent.verticalCenter
                        visible: kiosk.offlineNotice !== ""
                        text: kiosk.offlineNotice
                        color: Theme.accent
                        font.pixelSize: 26 * win.u
                    }
                    Text {
                        objectName: "profileName"
                        anchors.verticalCenter: parent.verticalCenter
                        visible: kiosk.profiles.length > 0
                        text: kiosk.profileName !== "" ? kiosk.profileName : qsTr("Who is playing?")
                        color: kiosk.profileName !== "" ? Theme.textSoft : Theme.accent
                        font.pixelSize: 32 * win.u
                    }
                    // Large and light, in the corner.
                    Text {
                        id: clock
                        objectName: "clock"
                        anchors.verticalCenter: parent.verticalCenter
                        visible: win.prefs.clock !== "off"
                        color: Theme.text
                        font.pixelSize: 56 * win.u
                        font.weight: Font.Light
                        property date now: new Date()
                        text: {
                            const c = win.prefs.clock
                            const f = c === "24h" ? "HH:mm" : c === "12h" ? "h:mm AP" : Qt.locale().timeFormat(Locale.ShortFormat)
                            return Qt.formatTime(now, f)
                        }
                        Timer { interval: 10000; running: clock.visible; repeat: true; onTriggered: clock.now = new Date() }
                    }
                }
            }

            // ---- grid ---------------------------------------------------------
            GridView {
                id: grid
                objectName: "grid"
                anchors { left: parent.left; right: parent.right; top: header.bottom; bottom: parent.bottom
                          leftMargin: 24 * win.u; rightMargin: 40 * win.u }
                visible: win.page === "grid"
                model: win.filter
                readonly property int columns: win.prefs.columns || 6
                readonly property int pageStep: columns * Math.max(1, Math.floor(height / cellHeight))
                cellWidth: Math.floor(width / columns)
                cellHeight: Math.floor(cellWidth * (win.prefs.titles === false ? 1.3 : 1.45))
                interactive: false
                clip: false
                highlight: Item {}
                highlightMoveDuration: 150
                highlightRangeMode: GridView.ApplyRange
                preferredHighlightBegin: 30 * win.u
                preferredHighlightEnd: height - 30 * win.u
                delegate: Tile { u: win.u; showTitle: win.prefs.titles !== false }
                onCurrentIndexChanged: if (win.keepGridFolder && currentIndex >= 0) win.gridFolder = win.filter.folderAt(currentIndex)
            }

            Text {
                objectName: "emptyText"
                anchors.centerIn: grid
                width: grid.width * 0.7
                visible: win.page === "grid" && grid.count === 0
                text: {
                    if (kiosk.games.count === 0)
                        return qsTr("No games yet.\nAdd some with `trebucket add` or the trebucket window, then press F5.")
                    const s = win.filter.section
                    if (s === "favorites")
                        return qsTr("No favourites yet.\n%1 on a game adds it here.").arg(win.k("north", "F"))
                    if (s === "recent")
                        return qsTr("Nothing played yet.")
                    if (s === "search")
                        return win.filter.search !== "" ? qsTr("No game matches “%1”.").arg(win.filter.search) : ""
                    return qsTr("No games here.")
                }
                color: Theme.dim
                font.pixelSize: 34 * win.u
                wrapMode: Text.Wrap
                horizontalAlignment: Text.AlignHCenter
            }

            // ---- settings -----------------------------------------------------
            Settings {
                id: settings
                anchors { left: parent.left; right: parent.right; top: header.bottom; bottom: parent.bottom }
                visible: win.page === "settings"
                u: win.u
                onAct: (row) => win.settingsAction(row)
            }
            Network {
                id: networkPage
                anchors { left: parent.left; right: parent.right; top: header.bottom; bottom: parent.bottom }
                visible: win.page === "network"
                u: win.u
                onAct: (row) => win.networkAction(row)
            }
            Bluetooth {
                id: bluetoothPage
                anchors { left: parent.left; right: parent.right; top: header.bottom; bottom: parent.bottom }
                visible: win.page === "bluetooth"
                u: win.u
                onAct: (row) => win.bluetoothAction(row)
            }

            // ---- who is playing -----------------------------------------------
            Item {
                id: profilesPage
                objectName: "profiles"
                anchors { left: parent.left; right: parent.right; top: header.bottom; bottom: parent.bottom }
                visible: win.page === "profiles"
                Text {
                    anchors { horizontalCenter: parent.horizontalCenter; bottom: profileList.top; bottomMargin: 60 * win.u }
                    text: qsTr("Who is playing?")
                    color: Theme.text
                    font.pixelSize: 64 * win.u
                    font.bold: true
                }
                ListView {
                    id: profileList
                    objectName: "profileList"
                    anchors.centerIn: parent
                    orientation: ListView.Horizontal
                    interactive: false
                    spacing: 50 * win.u
                    height: 300 * win.u
                    width: Math.min(parent.width - 120 * win.u, count * (240 * win.u + spacing) - spacing)
                    model: kiosk.profiles
                    delegate: Item {
                        id: face
                        required property var modelData
                        required property int index
                        readonly property bool sel: ListView.isCurrentItem
                        width: 240 * win.u
                        height: profileList.height
                        Rectangle {
                            id: disc
                            anchors.horizontalCenter: parent.horizontalCenter
                            width: 200 * win.u
                            height: width
                            radius: width / 2
                            color: face.sel ? Theme.cardHi : Theme.card
                            border.color: face.sel ? Theme.accent : "transparent"
                            border.width: 6 * win.u
                            scale: face.sel ? 1.06 : 1
                            Behavior on scale { NumberAnimation { duration: 120 } }
                            Text {
                                anchors.centerIn: parent
                                text: face.modelData.name.charAt(0).toUpperCase()
                                color: face.sel ? Theme.accent : Theme.textSoft
                                font.pixelSize: 96 * win.u
                                font.bold: true
                            }
                        }
                        Text {
                            anchors { horizontalCenter: parent.horizontalCenter; top: disc.bottom; topMargin: 24 * win.u }
                            width: parent.width
                            text: face.modelData.name
                            color: face.sel ? Theme.text : Theme.dim
                            font.pixelSize: 34 * win.u
                            font.bold: face.modelData.id === kiosk.profile
                            elide: Text.ElideRight
                            horizontalAlignment: Text.AlignHCenter
                        }
                    }
                }
            }
        }

        // ---- details: its own title, so over the header ----------------------
        Details {
            id: details
            objectName: "details"
            anchors { left: parent.left; right: parent.right; top: parent.top; bottom: hints.top
                      leftMargin: menu.railWidth }
            visible: win.page === "details"
            game: win.detailsGame
            info: win.detailsInfo
            u: win.u
            stopKey: win.stopKey
        }

        // A dimmed page while the menu is open over it.
        Rectangle {
            anchors { fill: parent; leftMargin: menu.railWidth; bottomMargin: hints.height }
            color: "#000000"
            opacity: win.menuOpen ? 0.5 : 0
            visible: opacity > 0
            Behavior on opacity { NumberAnimation { duration: 140 } }
        }

        // ---- side menu ----------------------------------------------------------
        SideMenu {
            id: menu
            objectName: "sideMenu"
            anchors { left: parent.left; top: parent.top; bottom: hints.top }
            u: win.u
            expanded: win.menuOpen
            items: win.menuItems
            currentIndex: win.menuIndex
            activeSection: win.filter.section
            activePage: win.page === "bluetooth" || win.page === "network" ? "settings" : win.page
        }

        // ---- hints ------------------------------------------------------------
        Rectangle {
            id: hints
            anchors { left: parent.left; right: parent.right; bottom: parent.bottom }
            height: 80 * win.u
            color: Theme.panel
            KeyHint {
                objectName: "hints"
                anchors { left: parent.left; verticalCenter: parent.verticalCenter
                          leftMargin: (win.page === "viewer" ? 0 : menu.railWidth) + 30 * win.u }
                u: win.u
                model: win.hintModel
            }
        }

        // ---- screenshots, notes, manuals --------------------------------------
        Viewer {
            id: viewer
            objectName: "viewer"
            anchors { left: parent.left; right: parent.right; top: parent.top; bottom: hints.top }
            visible: win.page === "viewer"
            u: win.u
        }

        // ---- a game being started (by this kiosk or handed over by the CLI) --
        Rectangle {
            id: starting
            objectName: "starting"
            anchors.fill: parent
            visible: kiosk.startingFolder !== ""
            color: Qt.rgba(0.06, 0.07, 0.09, 0.94)
            Column {
                anchors.centerIn: parent
                width: parent.width * 0.6
                spacing: 30 * win.u
                Text {
                    width: parent.width
                    text: kiosk.startingTitle
                    color: Theme.text
                    font.pixelSize: 64 * win.u
                    font.bold: true
                    wrapMode: Text.Wrap
                    horizontalAlignment: Text.AlignHCenter
                }
                Text {
                    width: parent.width
                    text: kiosk.status !== "" ? kiosk.status : qsTr("Starting…")
                    color: Theme.textSoft
                    font.pixelSize: 32 * win.u
                    wrapMode: Text.Wrap
                    horizontalAlignment: Text.AlignHCenter
                }
                Rectangle {
                    width: parent.width
                    height: 14 * win.u
                    radius: height / 2
                    color: Theme.card
                    visible: kiosk.progress >= 0
                    Rectangle {
                        width: parent.width * Math.min(1, Math.max(0, kiosk.progress))
                        height: parent.height
                        radius: parent.radius
                        color: Theme.accent
                    }
                }
                DialogKeys {
                    anchors.horizontalCenter: parent.horizontalCenter
                    u: win.u * 0.8
                    model: [{key: win.backKey, label: qsTr("Cancel")}]
                }
            }
        }

        // ---- missing sources: launch the kept build anyway? ----------------
        Rectangle {
            id: missingBox
            objectName: "missingSources"
            property string folder
            property string version
            property string title
            property var paths: []
            anchors.fill: parent
            visible: false
            color: Qt.rgba(0, 0, 0, 0.7)
            Rectangle {
                anchors.centerIn: parent
                width: parent.width * 0.6
                height: missingCol.implicitHeight + 100 * win.u
                radius: 16 * win.u
                color: Theme.panel
                border.color: Theme.busy
                border.width: 3 * win.u
                Column {
                    id: missingCol
                    anchors.centerIn: parent
                    width: parent.width - 100 * win.u
                    spacing: 24 * win.u
                    Text {
                        width: parent.width
                        text: qsTr("Some files of %1 are missing").arg(missingBox.title)
                        color: Theme.text
                        font.pixelSize: 44 * win.u
                        font.bold: true
                        wrapMode: Text.Wrap
                        horizontalAlignment: Text.AlignHCenter
                    }
                    Text {
                        width: parent.width
                        text: missingBox.paths.slice(0, 6).join("\n")
                              + (missingBox.paths.length > 6 ? "\n" + qsTr("and %1 more").arg(missingBox.paths.length - 6) : "")
                        color: Theme.dim
                        font.pixelSize: 24 * win.u
                        wrapMode: Text.WrapAnywhere
                        horizontalAlignment: Text.AlignHCenter
                    }
                    Text {
                        width: parent.width
                        text: qsTr("The build kept from the last launch can start as it is.")
                        color: Theme.textSoft
                        font.pixelSize: 28 * win.u
                        wrapMode: Text.Wrap
                        horizontalAlignment: Text.AlignHCenter
                    }
                    DialogKeys {
                        anchors.horizontalCenter: parent.horizontalCenter
                        u: win.u
                        model: [{key: win.okKey, label: qsTr("Launch anyway")}, {key: win.backKey, label: qsTr("Cancel")}]
                    }
                }
            }
        }

        // ---- a remote game's server has an update: take it first? ---------
        Rectangle {
            id: updateBox
            objectName: "updateBox"
            property string folder
            property string version
            property string title
            property string detail
            property int choice: 0   // 0: update and play, 1: play this one
            anchors.fill: parent
            visible: false
            color: Qt.rgba(0, 0, 0, 0.7)
            Rectangle {
                anchors.centerIn: parent
                width: parent.width * 0.55
                height: updateCol.implicitHeight + 100 * win.u
                radius: 16 * win.u
                color: Theme.panel
                border.color: Theme.busy
                border.width: 3 * win.u
                Column {
                    id: updateCol
                    anchors.centerIn: parent
                    width: parent.width - 100 * win.u
                    spacing: 24 * win.u
                    Text {
                        width: parent.width
                        text: qsTr("An update of %1 is available").arg(updateBox.title)
                        color: Theme.text
                        font.pixelSize: 44 * win.u
                        font.bold: true
                        wrapMode: Text.Wrap
                        horizontalAlignment: Text.AlignHCenter
                    }
                    Text {
                        width: parent.width
                        text: updateBox.detail + " " + qsTr("Updating rebuilds the game first; the saves stay.")
                        color: Theme.textSoft
                        font.pixelSize: 28 * win.u
                        wrapMode: Text.Wrap
                        horizontalAlignment: Text.AlignHCenter
                    }
                    Row {
                        anchors.horizontalCenter: parent.horizontalCenter
                        spacing: 40 * win.u
                        Repeater {
                            model: [qsTr("Update and play"), qsTr("Play this one")]
                            Rectangle {
                                required property int index
                                required property string modelData
                                width: choiceText.implicitWidth + 80 * win.u
                                height: choiceText.implicitHeight + 36 * win.u
                                radius: 10 * win.u
                                color: updateBox.choice === index ? Theme.cardHi : Theme.card
                                border.color: Theme.accent
                                border.width: updateBox.choice === index ? 4 * win.u : 0
                                Text {
                                    id: choiceText
                                    anchors.centerIn: parent
                                    text: parent.modelData
                                    color: Theme.text
                                    font.pixelSize: 30 * win.u
                                    font.bold: updateBox.choice === parent.index
                                }
                            }
                        }
                    }
                    DialogKeys {
                        anchors.horizontalCenter: parent.horizontalCenter
                        u: win.u
                        model: [{key: "←→", label: qsTr("Pick")}, {key: win.okKey, label: qsTr("Take")},
                                {key: win.backKey, label: qsTr("Cancel")}]
                    }
                }
            }
        }

        // ---- questions and the keyboard --------------------------------------
        WhoPlays {
            id: who
            u: win.u
            okKey: win.okKey
            backKey: win.backKey
            aloneKey: win.pad.west || ""
            startKey: win.pad.start || ""
            padHints: win.hasPad
            onNewProfile: (key) => {
                kiosk.setPadsToDialog(false)
                keyboard.open(qsTr("Name of the guest"), "", "local:" + key)
            }
        }
        Terminal {
            id: terminal
            u: win.u
            choice: choice
            picker: picker
            okKey: win.okKey
            backKey: win.backKey
        }
        FilePicker {
            id: picker
            u: win.u
            okKey: win.okKey
            backKey: win.backKey
        }
        Choice {
            id: choice
            u: win.u
            okKey: win.okKey
            backKey: win.backKey
        }
        Keyboard {
            id: keyboard
            u: win.u
            pressKey: win.hasPad ? win.okKey : ""   // a keyboard just types
            deleteKey: win.hasPad ? win.pad.west : "⌫"
            spaceKey: win.hasPad ? win.pad.north : ""
            doneKey: win.hasPad ? win.pad.start : "Enter"
            cancelKey: win.backKey
            onEdited: (text) => { if (keyboard.purpose === "search") win.filter.search = text.trim() }
            onDone: (text) => win.keyboardDone(text)
            onCancelled: win.keyboardCancelled()
        }

        // ---- the volume, over everything ----------------------------------
        VolumeBar {
            id: volumeBar
            objectName: "volumeBar"
            z: 100
            height: Math.round(win.height * 0.08)
            width: Math.round(height * 5.5)
            anchors.horizontalCenter: parent.horizontalCenter
            y: Math.round(win.height * 0.05)
            level: kiosk.volume.level
            muted: kiosk.volume.muted
        }

        // ---- toast --------------------------------------------------------
        Rectangle {
            id: toast
            objectName: "toast"
            property string text
            property bool error: false
            function show(t, err) {
                text = t
                error = err
                opacity = 1
                toastTimer.restart()
            }
            // Above the hints; at the top while a box fills the middle.
            anchors.horizontalCenter: parent.horizontalCenter
            y: keyboard.visible || choice.visible || missingBox.visible || updateBox.visible
               ? 30 * win.u : hints.y - height - 40 * win.u
            width: Math.min(parent.width * 0.8, toastText.implicitWidth + 80 * win.u)
            height: toastText.implicitHeight + 40 * win.u
            radius: 12 * win.u
            color: error ? Theme.error : Theme.cardHi
            opacity: 0
            visible: opacity > 0
            Behavior on opacity { NumberAnimation { duration: 200 } }
            Text {
                id: toastText
                anchors.centerIn: parent
                width: Math.min(implicitWidth, win.width * 0.8 - 80 * win.u)
                text: toast.text
                color: "#ffffff"
                font.pixelSize: 28 * win.u
                wrapMode: Text.Wrap
                horizontalAlignment: Text.AlignHCenter
            }
            Timer { id: toastTimer; interval: toast.error ? 8000 : 4000; onTriggered: toast.opacity = 0 }
        }
    }

    Connections {
        target: kiosk
        function onNotify(text, error) { toast.show(text, error) }
        function onVolumeShown() { volumeBar.flash() }
        function onGameMenuAsked(folder, title, fromGame) {
            // PS again: the menu goes, and the game comes back if it was in
            // front.
            if (choice.visible && choice.purpose === "game") {
                choice.close()
                return
            }
            // ... and from one of its menus, back to the game.
            if (choice.visible && ["disc", "saveState", "loadState", "overwriteState"].includes(choice.purpose)) {
                choice.onCancelled = null
                choice.close()
                kiosk.resumeGame()
                return
            }
            if (who.visible)
                who.close()
            updateBox.visible = false
            missingBox.visible = false
            if (keyboard.visible)
                keyboard.finish(false)
            if (choice.visible)
                choice.close()
            win.menuOpen = false
            win.gameMenu(folder, title, fromGame)
        }
        function onWhoPlays(folder, version, title, maxPlayers) {
            who.open(folder, version, title, maxPlayers)
        }
        function onPadPressed(key, name, what) {
            if (who.visible && !keyboard.visible && !choice.visible)
                who.padPressed(key, name, what)
        }
        function onPadsChanged() {
            if (who.visible)
                who.padsChanged()
            win.checkNewPad()
        }
        function onUpdateAvailable(folder, version, title, detail) {
            updateBox.folder = folder
            updateBox.version = version
            updateBox.title = title
            updateBox.detail = detail
            updateBox.choice = 0
            updateBox.visible = true
        }
        function onLinkOpened(folder, index, title, kind, url) {
            if (folder !== win.detailsFolder || win.page !== "details")
                return
            if (kind === "pdf")
                win.showViewer(() => viewer.showPdf(title, url))
            else if (kind === "image")
                win.showViewer(() => viewer.showImages(title, [url], 0))
            else
                win.showViewer(() => viewer.showText(title, kiosk.readText(url), url.toString().toLowerCase().endsWith(".md")))
        }
        function onProfilesChanged() {
            if (win.page === "details" && win.detailsFolder !== "")
                win.detailsInfo = kiosk.details(win.detailsFolder)
        }
    }
    Connections {
        target: kiosk.network
        function onRequest(kind, ssid, again) { win.networkRequest(kind, ssid, again) }
        function onFinished(op, ssid, error) { win.networkFinished(op, ssid, error) }
    }
    Connections {
        target: kiosk.bluetooth
        function onRequest(kind, path, name, value) { win.bluetoothRequest(kind, path, name, value) }
        function onFinished(op, path, name, error) { win.bluetoothFinished(op, path, name, error) }
        function onPaired(path, address, icon) { win.bluetoothPaired(path, address, icon) }
    }
    Connections {
        target: kiosk.games
        function onDataChanged() { win.gamesRev++ }
        function onModelReset() { win.gamesRev++ }
    }
    Connections {
        target: win.filter
        function onLayoutChanged() { Qt.callLater(win.restoreGrid) }
        function onRowsInserted() { Qt.callLater(win.restoreGrid) }
        function onRowsRemoved() { Qt.callLater(win.restoreGrid) }
        function onModelReset() { Qt.callLater(win.restoreGrid) }
    }
}
