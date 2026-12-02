// SPDX-License-Identifier: EUPL-1.2
// A projectile on the TV: pick it, read what it would do, watch it run in a
// terminal box. Its questions come up in `choice`, the files it asks for in
// `picker`. Enter goes on, Esc backs out (a run is stopped first; what it
// already got stays and applying again goes on from there), ↑↓ scroll.
import QtQuick

Rectangle {
    id: t
    objectName: "terminal"
    property real u: 1
    property var choice: null
    property var picker: null
    property string okKey: "Enter"
    property string backKey: "Esc"
    property string state_: "idle"   // preview, run, ended
    property string file
    property bool wantsNetwork: false
    property string what
    property real fraction: -1
    property bool follow: true

    signal closed

    anchors.fill: parent
    visible: false
    color: Theme.bg

    ListModel { id: lines }

    function say(text) {
        if (lines.count >= 5000)
            lines.remove(0, 500)
        lines.append({line: text})
        if (follow)
            Qt.callLater(() => log.positionViewAtEnd())
    }
    function begin(start) {
        picker.open(qsTr("Choose a projectile"), "projectile", start || "", (f) => {
            file = f
            kiosk.projectileInspect(f)
        })
    }
    function apply(network) {
        state_ = "run"
        lines.clear()
        follow = true
        kiosk.projectileStart(file, kiosk.gamesFolder, network)
    }
    function confirm() {
        if (kiosk.gamesFolder === "") {
            picker.open(qsTr("Where do games go?"), "folder", "", (dir) => {
                kiosk.setGamesFolder(dir)
                confirm()
            })
            return
        }
        if (!wantsNetwork) {
            apply(false)
            return
        }
        choice.ask({purpose: "projectileApply", title: qsTr("Apply this projectile?"),
                    text: qsTr("It wants to download the files listed."),
                    options: [{label: qsTr("Apply and allow downloads"), act: "net"},
                              {label: qsTr("Apply without downloads"), act: "local"},
                              {label: qsTr("Cancel"), act: "cancel"}]},
                   (act) => { if (act !== "cancel") apply(act === "net") })
    }
    function close() {
        visible = false
        state_ = "idle"
        lines.clear()
        closed()
    }
    function scroll(d) {
        follow = false
        log.contentY = Math.max(log.originY, Math.min(log.contentY + d * 120 * u,
                                                      log.originY + log.contentHeight - log.height))
        follow = log.atYEnd && state_ !== "preview"
    }
    function handleKey(e) {
        const enter = e.key === Qt.Key_Return || e.key === Qt.Key_Enter || e.key === Qt.Key_Space
        const back = e.key === Qt.Key_Escape || e.key === Qt.Key_Backspace
        if (e.key === Qt.Key_Up)
            scroll(-1)
        else if (e.key === Qt.Key_Down)
            scroll(1)
        else if (state_ === "preview" && enter)
            confirm()
        else if (state_ === "preview" && back)
            close()
        else if (state_ === "ended" && (enter || back))
            close()
        else if (state_ === "run" && back)
            choice.ask({purpose: "projectileStop", title: qsTr("Stop this run?"),
                        text: qsTr("What it already got stays; applying it again goes on from there."),
                        options: [{label: qsTr("Stop"), act: "stop", danger: true},
                                  {label: qsTr("Keep going"), act: "keep"}], index: 1},
                       (act) => { if (act === "stop") kiosk.projectileCancel() })
    }

    Connections {
        target: kiosk
        function onProjectileInspected(info, error) {
            if (error !== "") {
                t.state_ = "ended"
                lines.clear()
                t.say(error)
            } else {
                t.state_ = "preview"
                lines.clear()
                for (const l of info.lines)
                    lines.append({line: l})
                t.wantsNetwork = info.wantsNetwork
                t.follow = false
                Qt.callLater(() => log.positionViewAtBeginning())
            }
            t.visible = true
        }
        function onProjectileLine(text) { t.say(text) }
        function onProjectileProgress(what, fraction) {
            t.what = what
            t.fraction = fraction
        }
        function onProjectileAsked(kind, text) {
            t.say(text)
            const risky = kind === "mismatch" || kind === "nohash"
            const title = risky ? qsTr("Take this file?") : kind === "config" ? qsTr("Add this game?") : kind === "library" ? qsTr("Install this library?") : qsTr("Projectile")
            t.choice.ask({purpose: "projectileAsk", title: title, text: text,
                          options: [{label: qsTr("Yes"), act: "yes", danger: risky}, {label: qsTr("No"), act: "no"}],
                          index: 1},
                         (act) => { t.say(act === "yes" ? qsTr("> Yes") : qsTr("> No")); kiosk.projectileAnswer(act === "yes") },
                         () => { t.say(qsTr("> No")); kiosk.projectileAnswer(false) })
        }
        function onProjectileFileAsked(text) {
            t.say(text)
            t.picker.open(text, "file", "",
                          (path) => { t.say("> " + path); kiosk.projectileAnswerFile(path) },
                          () => { t.say(qsTr("> (no file)")); kiosk.projectileAnswerFile("") })
        }
        function onProjectileFolderAsked(text) {
            t.say(text)
            t.picker.open(text, "folder", "",
                          (path) => { t.say("> " + path); kiosk.projectileAnswerFile(path) },
                          () => { t.say(qsTr("> (no folder)")); kiosk.projectileAnswerFile("") })
        }
        function onProjectileDiscAsked(text, drives, media) {
            const floppy = media === "floppy"
            const none = floppy ? qsTr("> (no disk)") : qsTr("> (no disc)")
            t.say(text)
            const image = () => t.picker.open(text, "file", "",
                                              (path) => { t.say("> " + path); kiosk.projectileAnswerFile(path) },
                                              () => { t.say(none); kiosk.projectileAnswerFile("") })
            if (drives.length === 0) {
                image()
                return
            }
            let options = []
            let notes = []
            for (const d of drives) {
                options.push({label: qsTr("Rip from %1").arg(d.name), act: d.device})
                notes.push(d.note)
            }
            options.push({label: qsTr("Choose an image…"), act: "\n image"})
            t.choice.ask({purpose: "projectileDisc", title: floppy ? qsTr("Which floppy disk?") : qsTr("Which disc?"),
                          text: text + "\n\n" + notes.join("\n"), options: options, index: 0},
                         (act) => {
                             if (act === "\n image") {
                                 image()
                             } else {
                                 t.say("> " + act)
                                 kiosk.projectileAnswerFile(act)
                             }
                         },
                         () => { t.say(none); kiosk.projectileAnswerFile("") })
        }
        function onProjectileEnded(summary) {
            if (t.choice.visible && t.choice.purpose.startsWith("projectile"))
                t.choice.visible = false
            t.picker.dismiss()
            t.what = ""
            t.fraction = -1
            for (const l of summary)
                t.say(l)
            t.state_ = "ended"
        }
    }

    Text {
        id: head
        x: 60 * t.u
        y: 40 * t.u
        width: parent.width - 120 * t.u
        text: t.state_ === "preview" ? qsTr("What this projectile does")
              : t.state_ === "run" ? qsTr("Applying the projectile") : qsTr("Projectile")
        color: Theme.text
        font.pixelSize: 40 * t.u
        font.bold: true
    }
    Rectangle {
        anchors.top: head.bottom
        anchors.topMargin: 20 * t.u
        anchors.bottom: bar.top
        anchors.bottomMargin: 20 * t.u
        x: head.x
        width: head.width
        radius: 10 * t.u
        color: "#000000"
        border.color: Theme.card
        border.width: 2 * t.u
        ListView {
            id: log
            objectName: "terminalLog"
            anchors.fill: parent
            anchors.margins: 18 * t.u
            clip: true
            model: lines
            delegate: Text {
                required property string line
                width: ListView.view.width
                text: line === "" ? " " : line
                // A script's words are text, never markup.
                textFormat: Text.PlainText
                color: Theme.textSoft
                font.family: "monospace"
                font.pixelSize: 24 * t.u
                wrapMode: Text.WrapAtWordBoundaryOrAnywhere
            }
        }
    }
    Item {
        id: bar
        anchors.bottom: keys.top
        anchors.bottomMargin: 20 * t.u
        x: head.x
        width: head.width
        height: t.what !== "" ? 56 * t.u : 0
        visible: t.what !== ""
        Text {
            width: parent.width
            text: t.what
            textFormat: Text.PlainText
            color: Theme.dim
            font.pixelSize: 24 * t.u
            elide: Text.ElideMiddle
        }
        Rectangle {
            anchors.bottom: parent.bottom
            width: parent.width
            height: 12 * t.u
            radius: height / 2
            color: Theme.card
            Rectangle {
                width: parent.width * Math.max(0, t.fraction)
                height: parent.height
                radius: parent.radius
                color: Theme.accent
            }
        }
    }
    DialogKeys {
        id: keys
        anchors.horizontalCenter: parent.horizontalCenter
        anchors.bottom: parent.bottom
        anchors.bottomMargin: 30 * t.u
        u: t.u * 0.8
        model: t.state_ === "preview"
               ? [{key: "↑↓", label: qsTr("Scroll")}, {key: t.okKey, label: qsTr("Apply")}, {key: t.backKey, label: qsTr("Cancel")}]
               : t.state_ === "run" ? [{key: "↑↓", label: qsTr("Scroll")}, {key: t.backKey, label: qsTr("Stop")}]
                                    : [{key: "↑↓", label: qsTr("Scroll")}, {key: t.okKey, label: qsTr("Close")}]
    }
}
