// SPDX-License-Identifier: EUPL-1.2
// One page of a PDF manual, for Viewer.qml. Only in builds with Qt PDF
// (TREBUCKET_HAVE_PDF): the viewer loads it by name, so a build without
// never parses it. Zoom 1 fits the page on the screen.
import QtQuick
import QtQuick.Pdf

Item {
    id: pp
    property url source
    property real u: 1
    property int page: 0
    property real zoom: 1
    readonly property int pageCount: doc.pageCount
    // QPdfDocument::Status: Error is 4.
    readonly property bool failed: doc.status === 4

    function step(d) {
        const p = Math.max(0, Math.min(pageCount - 1, page + d))
        if (p !== page) {
            page = p
            flick.contentY = d > 0 ? 0 : Math.max(0, flick.contentHeight - flick.height)
        }
    }
    function zoomBy(d) {
        zoom = Math.max(1, Math.min(4, zoom + d))
    }
    // ↑↓ scroll a zoomed page; at its edge they turn it.
    function scroll(d) {
        const max = Math.max(0, flick.contentHeight - flick.height)
        if ((d < 0 && flick.contentY <= 0) || (d > 0 && flick.contentY >= max)) {
            step(d)
            return
        }
        flick.contentY = Math.max(0, Math.min(max, flick.contentY + d * flick.height * 0.25))
    }
    function pan(d) {
        flick.contentX = Math.max(0, Math.min(Math.max(0, flick.contentWidth - flick.width), flick.contentX + d * flick.width * 0.25))
    }

    PdfDocument {
        id: doc
        source: pp.source
    }

    Flickable {
        id: flick
        anchors.fill: parent
        interactive: false
        clip: true
        contentWidth: Math.max(width, img.width)
        contentHeight: Math.max(height, img.height)

        // The image is made once the document has loaded: bound to a
        // document whose source then changes, PdfPageImage warns that the
        // two are in conflict.
        Loader {
            id: img
            readonly property size pt: doc.pageCount > 0 ? doc.pagePointSize(pp.page) : Qt.size(1, 1)
            readonly property real fit: Math.min(flick.width / Math.max(1, pt.width), flick.height / Math.max(1, pt.height))
            width: pt.width * fit * pp.zoom
            height: pt.height * fit * pp.zoom
            x: Math.max(0, (flick.width - width) / 2)
            y: Math.max(0, (flick.height - height) / 2)
            active: doc.status === PdfDocument.Ready
            // White paper: a PDF page is transparent where nothing is drawn.
            sourceComponent: Rectangle {
                color: "#ffffff"
                PdfPageImage {
                    anchors.fill: parent
                    document: doc
                    currentFrame: pp.page
                    sourceSize: Qt.size(Math.ceil(img.width), Math.ceil(img.height))
                    fillMode: Image.PreserveAspectFit
                    asynchronous: true
                    smooth: true
                }
            }
        }
    }
}
