// SPDX-License-Identifier: EUPL-1.2
// The page of one game: its cover over a dimmed screenshot, what is known
// about it, its notes, and a list of what can be done: play each version
// (back to it while it runs), stop it, favourite it, read the notes, look
// at the screenshots, open the manuals and other links. ↑↓ pick, Enter
// does it (Main.qml), ←→ walk the games.
//   game  the game's row (GameList::get), info  Kiosk::details()
import QtQuick

Rectangle {
    id: page
    property var game: ({})
    property var info: ({})
    property real u: 1
    property int current: 0
    property string stopKey: "S"

    readonly property var shots: info.screenshots || []
    readonly property var actions: {
        const a = []
        const g = page.game
        if (!g.folder)
            return a
        const vs = g.versions || []
        for (let i = 0; i < vs.length; ++i) {
            const v = vs[i]
            const running = g.running && (g.runningVersion === "" || g.runningVersion === v.label || g.runningVersion === v.id)
            let label = running ? qsTr("Back to the game") : vs.length > 1 ? qsTr("Play %1").arg(v.label) : qsTr("Play")
            let detail = v.problem !== "" ? v.problem : (vs.length > 1 && v.isDefault ? qsTr("Default version") : "")
            if (running && vs.length > 1)
                detail = v.label
            if (v.offline && v.problem === "")
                detail = detail !== "" ? qsTr("%1 · without the network").arg(detail) : qsTr("Without the network")
            a.push({kind: "play", version: i, label: label, detail: detail, problem: v.problem !== "", glyph: "play",
                    offline: v.offline === true})
        }
        if (g.running)
            a.push({kind: "stop", label: qsTr("Stop the game"), detail: qsTr("%1 on the pad or keyboard").arg(page.stopKey), glyph: "stop"})
        a.push({kind: "favorite", label: g.favorite ? qsTr("Remove from favourites") : qsTr("Add to favourites"),
                glyph: g.favorite ? "star" : "starOutline"})
        if (info.notes)
            a.push({kind: "about", label: qsTr("About the game"), glyph: "text"})
        if (page.shots.length > 0)
            a.push({kind: "shots", label: qsTr("Screenshots"), detail: qsTr("%n picture(s)", "", page.shots.length), glyph: "image"})
        for (const l of (info.links || [])) {
            const what = {pdf: qsTr("PDF"), text: qsTr("Text"), image: qsTr("Picture"),
                          web: qsTr("Web page: open it on a computer"), other: qsTr("Open it in the trebucket window")}[l.kind]
            a.push({kind: "link", link: l.index, linkKind: l.kind, label: l.title, detail: what,
                    glyph: l.kind === "pdf" || l.kind === "text" ? "book" : l.kind === "image" ? "image" : "link",
                    problem: l.kind === "web" || l.kind === "other" || (l.kind === "pdf" && !kiosk.canShowPdf)})
        }
        return a
    }
    readonly property var action: actions[current]

    function move(d) { current = Math.max(0, Math.min(actions.length - 1, current + d)) }
    // On the default version (or the one running).
    function reset() {
        const vs = game.versions || []
        let i = game.defaultVersion || 0
        if (game.running)
            i = Math.max(0, actions.findIndex(x => x.kind === "play" && x.label === qsTr("Back to the game")))
        current = Math.min(i, Math.max(0, actions.length - 1))
        list.positionViewAtIndex(current, ListView.Contain)
    }

    color: Theme.bg
    clip: true

    // ---- backdrop -----------------------------------------------------------
    Image {
        id: backdrop
        anchors.fill: parent
        source: page.info.backdrop || ""
        fillMode: Image.PreserveAspectCrop
        asynchronous: true
        sourceSize: Qt.size(Math.ceil(width / 3), Math.ceil(height / 3))
        smooth: true
        opacity: status === Image.Ready ? 0.22 : 0
        Behavior on opacity { NumberAnimation { duration: 250 } }
    }
    Rectangle {
        anchors.fill: parent
        gradient: Gradient {
            orientation: Gradient.Horizontal
            GradientStop { position: 0.0; color: Qt.rgba(0.06, 0.07, 0.09, 0.9) }
            GradientStop { position: 0.6; color: Qt.rgba(0.06, 0.07, 0.09, 0.3) }
            GradientStop { position: 1.0; color: Qt.rgba(0.06, 0.07, 0.09, 0.6) }
        }
    }
    Rectangle {
        anchors { left: parent.left; right: parent.right; bottom: parent.bottom }
        height: parent.height * 0.4
        gradient: Gradient {
            GradientStop { position: 0.0; color: "transparent" }
            GradientStop { position: 1.0; color: Theme.bg }
        }
    }

    // ---- cover --------------------------------------------------------------
    Item {
        id: coverBox
        anchors { left: parent.left; top: parent.top; leftMargin: 70 * page.u; topMargin: 30 * page.u }
        width: parent.width * 0.27
        height: parent.height - 60 * page.u - (strip.visible ? strip.height + 30 * page.u : 0)

        Image {
            id: big
            anchors { left: parent.left; right: parent.right; top: parent.top }
            height: Math.min(parent.height, implicitHeight > 0 ? width * implicitHeight / implicitWidth : parent.height)
            source: page.game.cover || ""
            fillMode: Image.PreserveAspectFit
            verticalAlignment: Image.AlignTop
            asynchronous: true
            smooth: true
            mipmap: true
            sourceSize.width: Math.ceil(width)
            visible: status === Image.Ready
        }
        Rectangle {
            anchors { left: parent.left; right: parent.right; top: parent.top }
            height: Math.min(parent.height, width * 1.35)
            visible: big.status !== Image.Ready
            color: Theme.card
            radius: 14 * page.u
            Text {
                anchors.fill: parent
                anchors.margins: 30 * page.u
                text: page.game.title || ""
                color: Theme.dim
                font.pixelSize: 56 * page.u
                font.bold: true
                wrapMode: Text.Wrap
                horizontalAlignment: Text.AlignHCenter
                verticalAlignment: Text.AlignVCenter
            }
        }
    }

    // ---- what it is ------------------------------------------------------------
    Column {
        id: head
        anchors { left: coverBox.right; right: parent.right; top: parent.top
                  leftMargin: 60 * page.u; rightMargin: 70 * page.u; topMargin: 30 * page.u }
        spacing: 14 * page.u

        Row {
            spacing: 20 * page.u
            width: parent.width
            Glyph {
                visible: page.game.favorite === true
                anchors.verticalCenter: parent.verticalCenter
                name: "star"
                size: 44 * page.u
                color: Theme.accent
            }
            Text {
                width: parent.width - (page.game.favorite ? 64 * page.u : 0)
                text: page.game.title || ""
                color: Theme.text
                font.pixelSize: 66 * page.u
                font.bold: true
                wrapMode: Text.Wrap
                maximumLineCount: 2
                elide: Text.ElideRight
            }
        }
        // Developer · year · …, then what this profile has played.
        Flow {
            width: parent.width
            spacing: 14 * page.u
            Repeater {
                model: page.info.facts || []
                Rectangle {
                    required property var modelData
                    height: factText.implicitHeight + 14 * page.u
                    width: factText.implicitWidth + 30 * page.u
                    radius: height / 2
                    color: Qt.rgba(1, 1, 1, 0.07)
                    Text {
                        id: factText
                        anchors.centerIn: parent
                        textFormat: Text.StyledText
                        text: "<font color='" + Theme.dim + "'>" + parent.modelData.label + "</font>  " + parent.modelData.value
                        color: Theme.textSoft
                        font.pixelSize: 24 * page.u
                    }
                }
            }
        }
        Rectangle {
            visible: page.game.running === true
            width: runningText.implicitWidth + 40 * page.u
            height: runningText.implicitHeight + 18 * page.u
            radius: 8 * page.u
            color: page.game.sessionState === "running" ? Theme.ok : Theme.busy
            Text {
                id: runningText
                anchors.centerIn: parent
                text: {
                    if (!page.game.running)
                        return ""
                    const v = page.game.runningVersion
                    return v !== "" ? qsTr("%1: %2").arg(Theme.stateText(page.game.sessionState)).arg(v)
                                    : Theme.stateText(page.game.sessionState)
                }
                color: "#ffffff"
                font.pixelSize: 26 * page.u
                font.bold: true
            }
        }
    }

    // ---- what can be done ------------------------------------------------------
    ListView {
        id: list
        objectName: "actions"
        anchors { left: head.left; top: head.bottom; topMargin: 30 * page.u
                  bottom: strip.visible ? strip.top : parent.bottom; bottomMargin: 30 * page.u }
        width: notes.visible ? head.width * 0.5 : Math.min(head.width, 900 * page.u)
        model: page.actions
        currentIndex: page.current
        spacing: 10 * page.u
        clip: true
        interactive: false
        highlightMoveDuration: 100
        highlightRangeMode: ListView.ApplyRange
        preferredHighlightBegin: 0
        preferredHighlightEnd: height
        highlight: Item {}

        delegate: Rectangle {
            id: act
            required property var modelData
            required property int index
            readonly property bool sel: index === page.current
            width: ListView.view.width
            height: Math.max(78 * page.u, actText.implicitHeight + 26 * page.u)
            radius: 12 * page.u
            color: sel ? Theme.cardHi : Qt.rgba(0.11, 0.13, 0.15, 0.85)
            border.width: sel ? 4 * page.u : 0
            border.color: Theme.accent

            // ▶ ■ ★ and friends
            Item {
                id: mark
                x: 26 * page.u
                anchors.verticalCenter: parent.verticalCenter
                width: 34 * page.u; height: width
                readonly property color tint: act.sel ? Theme.accent : (act.modelData.problem ? Theme.dim : Theme.textSoft)
                Glyph {
                    anchors.centerIn: parent
                    visible: ["star", "starOutline", "search"].indexOf(act.modelData.glyph) >= 0
                    name: act.modelData.glyph
                    size: 32 * page.u
                    color: mark.tint
                }
                Text {
                    anchors.centerIn: parent
                    visible: ["star", "starOutline", "search"].indexOf(act.modelData.glyph) < 0
                    text: ({play: "▶", stop: "■", text: "¶", image: "▣", book: "▤", link: "↗"})[act.modelData.glyph] || "•"
                    color: mark.tint
                    font.pixelSize: 30 * page.u
                }
            }
            // A version cut off the network (core/gamenetwork.h)
            Glyph {
                id: offlineMark
                objectName: "offlineMark"
                visible: act.modelData.offline === true
                anchors { right: parent.right; rightMargin: 26 * page.u; verticalCenter: parent.verticalCenter }
                name: "offline"
                size: 34 * page.u
                color: act.sel ? Theme.accent : Theme.dim
            }
            Column {
                id: actText
                anchors { left: mark.right; leftMargin: 22 * page.u; right: offlineMark.visible ? offlineMark.left : parent.right
                          rightMargin: 24 * page.u; verticalCenter: parent.verticalCenter }
                Text {
                    width: parent.width
                    text: act.modelData.label
                    color: act.modelData.problem ? Theme.dim : Theme.text
                    font.pixelSize: 31 * page.u
                    font.bold: act.sel
                    elide: Text.ElideRight
                }
                Text {
                    width: parent.width
                    visible: !!act.modelData.detail
                    text: act.modelData.detail || ""
                    color: act.modelData.problem && act.modelData.kind === "play" ? Theme.error : Theme.dim
                    font.pixelSize: 22 * page.u
                    wrapMode: Text.Wrap
                    maximumLineCount: 2
                    elide: Text.ElideRight
                }
            }
        }
    }

    // ---- the notes, as far as they fit ---------------------------------------
    Text {
        id: notes
        anchors { left: list.right; leftMargin: 50 * page.u; right: head.right; top: list.top
                  bottom: list.bottom }
        visible: !!page.info.notes
        text: page.info.notes || ""
        textFormat: page.info.markdown ? Text.MarkdownText : Text.PlainText
        color: Theme.textSoft
        font.pixelSize: 26 * page.u
        wrapMode: Text.Wrap
        elide: Text.ElideRight
        lineHeight: 1.12
        clip: true
    }

    // ---- screenshots -------------------------------------------------------------
    Row {
        id: strip
        anchors { left: coverBox.left; bottom: parent.bottom; bottomMargin: 30 * page.u }
        visible: page.shots.length > 0
        height: 190 * page.u
        spacing: 20 * page.u
        Repeater {
            model: page.shots.slice(0, Math.max(1, Math.floor((page.width - 140 * page.u) / (330 * page.u))))
            Rectangle {
                required property string modelData
                width: 320 * page.u
                height: strip.height
                radius: 10 * page.u
                color: Theme.card
                clip: true
                Image {
                    anchors.fill: parent
                    source: parent.modelData
                    fillMode: Image.PreserveAspectCrop
                    asynchronous: true
                    sourceSize: Qt.size(Math.ceil(width), Math.ceil(height))
                    smooth: true
                }
            }
        }
    }
}
