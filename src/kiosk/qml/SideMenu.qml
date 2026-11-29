// SPDX-License-Identifier: EUPL-1.2
// The side menu: the app's name and icon, a row of buttons (power,
// settings, search), then who plays and the sections of the library (all,
// recent, favourites, the last search, one per platform). A rail with the
// icon and the sections' icons while the grid has the keys; wide, with
// names and the buttons, while it has them itself.
// Main.qml moves `currentIndex` and acts on the entries (`items`); the
// buttons (`top: true`) come first:
//   {kind: "power" | "settings" | "search" | "profile" | "section" | "header",
//    top, section, label, glyph, count, short}
import QtQuick

Rectangle {
    id: menu
    property real u: 1
    property bool expanded: false
    property var items: []
    property int currentIndex: 0
    // The section the grid shows, marked even while the menu is closed.
    property string activeSection
    property string activePage

    readonly property real railWidth: 112 * u
    readonly property real fullWidth: 440 * u
    readonly property int topCount: { let n = 0; while (n < items.length && items[n].top) ++n; return n }
    readonly property var listItems: items.slice(topCount)
    width: expanded ? fullWidth : railWidth
    Behavior on width { NumberAnimation { duration: 140; easing.type: Easing.OutCubic } }
    color: Theme.panel
    clip: true

    function isActive(it) {
        if (it.kind === "settings")
            return activePage === "settings"
        if (it.kind === "section")
            return activePage !== "settings" && it.section === activeSection
        return false
    }

    // ---- the name, with the icon ---------------------------------------------
    Rectangle {
        id: badge
        objectName: "appIcon"
        x: (menu.railWidth - width) / 2
        anchors { top: parent.top; topMargin: 28 * menu.u }
        width: 56 * menu.u; height: width
        radius: 14 * menu.u
        color: Theme.accent
        Glyph {
            anchors.centerIn: parent
            name: "trebuchet"
            size: 40 * menu.u
            color: Theme.bg
        }
    }
    Text {
        id: brand
        anchors { left: badge.right; leftMargin: 20 * menu.u; verticalCenter: badge.verticalCenter }
        text: "trebucket"
        color: Theme.text
        font.pixelSize: 36 * menu.u
        font.bold: true
        opacity: menu.expanded ? 1 : 0
        Behavior on opacity { NumberAnimation { duration: 140 } }
    }

    // ---- power, settings, search ---------------------------------------------
    // Hidden in the rail; their place stays, so the list does not jump.
    Row {
        id: topRow
        objectName: "menuButtons"
        anchors { left: parent.left; leftMargin: 22 * menu.u; top: badge.bottom; topMargin: 26 * menu.u }
        spacing: 10 * menu.u
        opacity: menu.expanded ? 1 : 0
        Behavior on opacity { NumberAnimation { duration: 140 } }
        Repeater {
            model: menu.items.slice(0, menu.topCount)
            delegate: Rectangle {
                id: button
                required property var modelData
                required property int index
                readonly property bool sel: index === menu.currentIndex && menu.expanded
                readonly property bool active: menu.isActive(modelData)
                width: 84 * menu.u; height: 68 * menu.u
                radius: 12 * menu.u
                color: sel ? Theme.cardHi : (active ? Theme.card : "transparent")
                border.color: Theme.accent
                border.width: sel ? 3 * menu.u : 0
                Glyph {
                    anchors.centerIn: parent
                    name: button.modelData.glyph
                    size: 34 * menu.u
                    color: button.sel || button.active ? Theme.accent : Theme.textSoft
                }
            }
        }
    }
    // The name of the button picked.
    Text {
        objectName: "menuButtonName"
        anchors { left: topRow.right; leftMargin: 16 * menu.u; verticalCenter: topRow.verticalCenter }
        visible: menu.expanded && menu.currentIndex < menu.topCount
        text: visible ? menu.items[menu.currentIndex].label : ""
        color: Theme.textSoft
        font.pixelSize: 24 * menu.u
    }

    onCurrentIndexChanged: ensureVisible()
    function ensureVisible() {
        if (currentIndex < topCount) {
            list.contentY = 0
            return
        }
        const it = entries.itemAt(currentIndex - topCount)
        if (!it)
            return
        const margin = 80 * u
        if (it.y - margin < list.contentY)
            list.contentY = Math.max(0, it.y - margin)
        else if (it.y + it.height + margin > list.contentY + list.height)
            list.contentY = Math.min(Math.max(0, list.contentHeight - list.height), it.y + it.height + margin - list.height)
    }

    // A Repeater, not a ListView: the entries change with the library and
    // the index is Main.qml's to keep.
    Flickable {
        id: list
        objectName: "menuList"
        anchors { left: parent.left; right: parent.right; top: topRow.bottom; bottom: parent.bottom
                  topMargin: 18 * menu.u; bottomMargin: 30 * menu.u }
        interactive: false
        clip: true
        contentHeight: column.height
        Behavior on contentY { NumberAnimation { duration: 100 } }

        Column {
            id: column
            width: list.width
            Repeater {
                id: entries
                model: menu.listItems
                delegate: Item {
                    id: entry
                    required property var modelData
                    required property int index
                    readonly property bool sel: index + menu.topCount === menu.currentIndex && menu.expanded
                    readonly property bool active: menu.isActive(modelData)
                    readonly property bool header: modelData.kind === "header"
                    width: column.width
                    height: header ? (menu.expanded ? 64 * menu.u : 24 * menu.u) : 76 * menu.u

                    Rectangle {
                        visible: !entry.header
                        anchors { fill: parent; leftMargin: 14 * menu.u; rightMargin: 14 * menu.u; topMargin: 4 * menu.u; bottomMargin: 4 * menu.u }
                        radius: 12 * menu.u
                        color: entry.sel ? Theme.cardHi : (entry.active ? Theme.card : "transparent")
                        border.color: Theme.accent
                        border.width: entry.sel ? 3 * menu.u : 0
                        // The section shown, while the menu is closed.
                        Rectangle {
                            visible: entry.active && !menu.expanded
                            anchors { left: parent.left; verticalCenter: parent.verticalCenter }
                            width: 5 * menu.u; height: parent.height * 0.6
                            radius: width / 2
                            color: Theme.accent
                        }
                    }

                    Text {
                        visible: entry.header && menu.expanded
                        anchors { left: parent.left; leftMargin: 40 * menu.u; bottom: parent.bottom; bottomMargin: 10 * menu.u }
                        text: entry.modelData.label
                        color: Theme.dim
                        font.pixelSize: 20 * menu.u
                        font.capitalization: Font.AllUppercase
                        font.letterSpacing: 2 * menu.u
                    }
                    Rectangle {
                        visible: entry.header && !menu.expanded
                        anchors.centerIn: parent
                        width: 40 * menu.u; height: 2 * menu.u
                        color: Theme.cardHi
                    }

                    Item {
                        id: icon
                        visible: !entry.header
                        x: 36 * menu.u
                        anchors.verticalCenter: parent.verticalCenter
                        width: 40 * menu.u; height: width
                        // A platform shows its first letters in the rail; with the
                        // menu open, a screen.
                        Glyph {
                            anchors.centerIn: parent
                            visible: entry.modelData.glyph !== "platform" || menu.expanded
                            name: entry.modelData.glyph || ""
                            size: 34 * menu.u
                            color: entry.sel || entry.active ? Theme.accent : Theme.textSoft
                        }
                        Text {
                            anchors.centerIn: parent
                            visible: entry.modelData.glyph === "platform" && !menu.expanded
                            text: entry.modelData.short || ""
                            color: entry.active ? Theme.accent : Theme.textSoft
                            font.pixelSize: 20 * menu.u
                            font.bold: true
                        }
                        // Someone's initial in a circle.
                        Rectangle {
                            visible: entry.modelData.kind === "profile"
                            anchors.centerIn: parent
                            width: 44 * menu.u; height: width
                            radius: width / 2
                            color: Theme.accent
                            Text {
                                anchors.centerIn: parent
                                text: (entry.modelData.label || "?").charAt(0).toUpperCase()
                                color: Theme.bg
                                font.pixelSize: 24 * menu.u
                                font.bold: true
                            }
                        }
                    }
                    Text {
                        visible: !entry.header && menu.expanded
                        anchors { left: icon.right; leftMargin: 26 * menu.u; right: count.left; rightMargin: 12 * menu.u
                                  verticalCenter: parent.verticalCenter }
                        text: entry.modelData.label
                        color: entry.sel || entry.active ? Theme.text : Theme.textSoft
                        font.pixelSize: 30 * menu.u
                        font.bold: entry.active
                        elide: Text.ElideRight
                    }
                    Text {
                        id: count
                        visible: menu.expanded && entry.modelData.count !== undefined
                        anchors { right: parent.right; rightMargin: 36 * menu.u; verticalCenter: parent.verticalCenter }
                        text: entry.modelData.count !== undefined ? entry.modelData.count : ""
                        color: Theme.dim
                        font.pixelSize: 24 * menu.u
                    }
                }
            }
        }
    }
}
