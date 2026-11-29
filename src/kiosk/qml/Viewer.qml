// SPDX-License-Identifier: EUPL-1.2
// A page for looking at something of a game: its screenshots (←→), a
// text document or its notes (↑↓ scroll), or a PDF manual (←→ or L1/R1
// turn the page, ↑↓ scroll, L2/R2 or -/+ zoom). Main.qml opens it and
// closes it on Esc.
import QtQuick

Rectangle {
    id: v
    property real u: 1
    property string kind     // images, text, pdf
    property string title
    property var images: []
    property int index: 0
    property string body
    property bool markdown: false
    property url source

    readonly property Item pdf: pdfLoader.item

    color: "#08090b"

    function showImages(t, list, i) {
        kind = "images"
        title = t
        images = list
        index = Math.max(0, Math.min(list.length - 1, i))
    }
    function showText(t, text, md) {
        kind = "text"
        title = t
        body = text
        markdown = md
        flick.contentY = 0
    }
    function showPdf(t, url) {
        kind = "pdf"
        title = t
        source = url
    }
    function clear() {
        kind = ""
        source = ""
        body = ""
        images = []
    }

    // The keys it takes; false for the rest (Esc closes it in Main.qml).
    function handleKey(e) {
        const k = e.key
        if (kind === "images") {
            if (k === Qt.Key_Left || k === Qt.Key_Back)
                index = Math.max(0, index - 1)
            else if (k === Qt.Key_Right || k === Qt.Key_Forward)
                index = Math.min(images.length - 1, index + 1)
            else
                return false
            return true
        }
        if (kind === "text") {
            const max = Math.max(0, flick.contentHeight - flick.height)
            let d = 0
            if (k === Qt.Key_Up) d = -flick.height * 0.15
            else if (k === Qt.Key_Down) d = flick.height * 0.15
            else if (k === Qt.Key_PageUp || k === Qt.Key_Back || k === Qt.Key_Left) d = -flick.height * 0.9
            else if (k === Qt.Key_PageDown || k === Qt.Key_Forward || k === Qt.Key_Right) d = flick.height * 0.9
            else if (k === Qt.Key_Home) d = -flick.contentY
            else if (k === Qt.Key_End) d = max
            else return false
            flick.contentY = Math.max(0, Math.min(max, flick.contentY + d))
            return true
        }
        if (kind === "pdf" && pdf) {
            switch (k) {
            case Qt.Key_Left: case Qt.Key_Back: case Qt.Key_PageUp: pdf.step(-1); return true
            case Qt.Key_Right: case Qt.Key_Forward: case Qt.Key_PageDown: pdf.step(1); return true
            case Qt.Key_Up: pdf.scroll(-1); return true
            case Qt.Key_Down: pdf.scroll(1); return true
            case Qt.Key_ZoomIn: case Qt.Key_Plus: case Qt.Key_Equal: pdf.zoomBy(0.5); return true
            case Qt.Key_ZoomOut: case Qt.Key_Minus: pdf.zoomBy(-0.5); return true
            case Qt.Key_Home: pdf.step(-pdf.page); return true
            case Qt.Key_End: pdf.step(pdf.pageCount); return true
            }
        }
        return false
    }

    // ---- screenshots ------------------------------------------------------
    Image {
        anchors.fill: parent
        anchors.margins: 40 * v.u
        anchors.bottomMargin: 110 * v.u
        visible: v.kind === "images"
        source: v.kind === "images" && v.images.length > 0 ? v.images[v.index] : ""
        fillMode: Image.PreserveAspectFit
        asynchronous: true
        smooth: true
        sourceSize: Qt.size(Math.ceil(width), Math.ceil(height))
    }

    // ---- text and notes ---------------------------------------------------
    Flickable {
        id: flick
        anchors { top: parent.top; bottom: parent.bottom; horizontalCenter: parent.horizontalCenter
                  topMargin: 50 * v.u; bottomMargin: 110 * v.u }
        width: Math.min(parent.width - 120 * v.u, 1500 * v.u)
        visible: v.kind === "text"
        interactive: false
        clip: true
        contentHeight: textBody.implicitHeight
        Behavior on contentY { NumberAnimation { duration: 120 } }
        Text {
            id: textBody
            width: flick.width
            text: v.kind === "text" ? v.body : ""
            textFormat: v.markdown ? Text.MarkdownText : Text.PlainText
            color: Theme.textSoft
            font.pixelSize: 30 * v.u
            font.family: v.markdown ? Qt.application.font.family : "monospace"
            wrapMode: Text.Wrap
            lineHeight: 1.15
        }
    }

    // ---- PDF ----------------------------------------------------------------
    Loader {
        id: pdfLoader
        anchors.fill: parent
        anchors.bottomMargin: 90 * v.u
        active: v.kind === "pdf" && kiosk.canShowPdf
        source: active ? "PdfPage.qml" : ""
        onLoaded: {
            item.u = Qt.binding(() => v.u)
            item.source = Qt.binding(() => v.source)
        }
    }
    Text {
        anchors.centerIn: parent
        visible: v.kind === "pdf" && v.pdf !== null && v.pdf.failed
        text: qsTr("This PDF cannot be read.")
        color: Theme.error
        font.pixelSize: 36 * v.u
    }

    // ---- what it is, and where -------------------------------------------
    Rectangle {
        anchors { left: parent.left; right: parent.right; bottom: parent.bottom }
        height: 90 * v.u
        color: Qt.rgba(0.09, 0.11, 0.13, 0.92)
        Text {
            anchors { left: parent.left; leftMargin: 50 * v.u; verticalCenter: parent.verticalCenter
                      right: where.left; rightMargin: 40 * v.u }
            text: v.title
            color: Theme.text
            font.pixelSize: 30 * v.u
            font.bold: true
            elide: Text.ElideRight
        }
        Text {
            id: where
            objectName: "viewerWhere"
            anchors { right: parent.right; rightMargin: 50 * v.u; verticalCenter: parent.verticalCenter }
            color: Theme.dim
            font.pixelSize: 28 * v.u
            text: {
                if (v.kind === "images")
                    return qsTr("%1 / %2").arg(v.index + 1).arg(v.images.length)
                if (v.kind === "pdf" && v.pdf && v.pdf.pageCount > 0)
                    return qsTr("Page %1 / %2").arg(v.pdf.page + 1).arg(v.pdf.pageCount)
                        + (v.pdf.zoom > 1 ? "  ·  " + Math.round(v.pdf.zoom * 100) + "%" : "")
                return ""
            }
        }
    }
}
