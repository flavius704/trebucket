// SPDX-License-Identifier: EUPL-1.2
// The side menu's icons, drawn from rectangles and one path so they look
// the same whatever fonts the machine has: search, all, recent, star,
// gear, platform, person, power, volume, mute, offline, and trebuchet (the app's
// own icon).
import QtQuick
import QtQuick.Shapes

Item {
    id: g
    property string name
    property color color: Theme.textSoft
    property real size: 40
    readonly property real t: Math.max(2, size * 0.09)   // line width
    width: size
    height: size

    // search: a lens and its handle
    Item {
        anchors.fill: parent
        visible: g.name === "search"
        Rectangle {
            x: 0; y: 0
            width: g.size * 0.68; height: width
            radius: width / 2
            color: "transparent"
            border.color: g.color
            border.width: g.t
        }
        Rectangle {
            x: g.size * 0.58; y: g.size * 0.7
            width: g.size * 0.42; height: g.t * 1.3
            radius: height / 2
            color: g.color
            rotation: 45
            transformOrigin: Item.Left
        }
    }

    // all: four tiles
    Grid {
        anchors.fill: parent
        anchors.margins: g.size * 0.04
        visible: g.name === "all"
        columns: 2
        spacing: g.size * 0.14
        Repeater {
            model: 4
            Rectangle {
                width: g.size * 0.39; height: width
                radius: g.size * 0.06
                color: g.color
            }
        }
    }

    // recent: a clock face
    Rectangle {
        anchors.fill: parent
        visible: g.name === "recent"
        radius: width / 2
        color: "transparent"
        border.color: g.color
        border.width: g.t
        Rectangle {
            x: parent.width / 2 - g.t / 2; y: parent.height * 0.2
            width: g.t; height: parent.height * 0.32
            radius: width / 2
            color: g.color
        }
        Rectangle {
            x: parent.width / 2 - g.t / 2; y: parent.height / 2 - g.t / 2
            width: parent.width * 0.26; height: g.t
            radius: height / 2
            color: g.color
        }
    }

    // star
    Shape {
        anchors.fill: parent
        visible: g.name === "star" || g.name === "starOutline"
        ShapePath {
            strokeColor: g.color
            strokeWidth: g.name === "star" ? 0 : g.t
            fillColor: g.name === "star" ? g.color : "transparent"
            joinStyle: ShapePath.RoundJoin
            PathPolyline {
                path: {
                    const pts = []
                    const c = g.size / 2, R = g.size * 0.5, r = g.size * 0.21
                    for (let i = 0; i <= 10; ++i) {
                        const a = -Math.PI / 2 + i * Math.PI / 5
                        const d = i % 2 === 0 ? R : r
                        pts.push(Qt.point(c + d * Math.cos(a), c + 0.06 * g.size + d * Math.sin(a)))
                    }
                    return pts
                }
            }
        }
    }

    // gear: teeth around a ring
    Item {
        anchors.fill: parent
        visible: g.name === "gear"
        Repeater {
            model: 4   // each bar is two opposite teeth
            Rectangle {
                required property int index
                x: g.size / 2 - width / 2; y: g.size * 0.02
                width: g.size * 0.19; height: g.size * 0.96
                radius: g.size * 0.03
                color: g.color
                rotation: index * 45
            }
        }
        Rectangle {
            anchors.centerIn: parent
            width: g.size * 0.68; height: width
            radius: width / 2
            color: g.color
        }
        Rectangle {
            anchors.centerIn: parent
            width: g.size * 0.3; height: width
            radius: width / 2
            color: Theme.panel
        }
    }

    // platform: a screen on a stand
    Item {
        anchors.fill: parent
        visible: g.name === "platform"
        Rectangle {
            x: 0; y: g.size * 0.1
            width: g.size; height: g.size * 0.62
            radius: g.size * 0.07
            color: "transparent"
            border.color: g.color
            border.width: g.t
        }
        Rectangle {
            x: g.size * 0.44; y: g.size * 0.72
            width: g.size * 0.12; height: g.size * 0.14
            color: g.color
        }
        Rectangle {
            x: g.size * 0.24; y: g.size * 0.84
            width: g.size * 0.52; height: g.t
            radius: height / 2
            color: g.color
        }
    }

    // person: head and shoulders
    Item {
        anchors.fill: parent
        visible: g.name === "person"
        clip: true
        Rectangle {
            x: g.size * 0.3; y: g.size * 0.04
            width: g.size * 0.4; height: width
            radius: width / 2
            color: g.color
        }
        Rectangle {
            x: g.size * 0.1; y: g.size * 0.54
            width: g.size * 0.8; height: g.size * 0.8
            radius: width / 2
            color: g.color
        }
    }

    // power: a ring open at the top, a bar through the gap
    Item {
        anchors.fill: parent
        visible: g.name === "power"
        Shape {
            anchors.fill: parent
            ShapePath {
                strokeColor: g.color
                strokeWidth: g.t
                fillColor: "transparent"
                capStyle: ShapePath.RoundCap
                PathAngleArc {
                    centerX: g.size / 2; centerY: g.size * 0.54
                    radiusX: g.size * 0.4; radiusY: radiusX
                    startAngle: -55; sweepAngle: 290
                }
            }
        }
        Rectangle {
            x: g.size / 2 - g.t / 2; y: g.size * 0.02
            width: g.t; height: g.size * 0.46
            radius: width / 2
            color: g.color
        }
    }

    // volume and mute: a speaker; sound waves beside it, or a cross
    Item {
        anchors.fill: parent
        visible: g.name === "volume" || g.name === "mute"
        Shape {
            anchors.fill: parent
            ShapePath {   // the speaker
                strokeColor: "transparent"
                fillColor: g.color
                startX: g.size * 0.08; startY: g.size * 0.36
                PathLine { x: g.size * 0.28; y: g.size * 0.36 }
                PathLine { x: g.size * 0.52; y: g.size * 0.14 }
                PathLine { x: g.size * 0.52; y: g.size * 0.86 }
                PathLine { x: g.size * 0.28; y: g.size * 0.64 }
                PathLine { x: g.size * 0.08; y: g.size * 0.64 }
                PathLine { x: g.size * 0.08; y: g.size * 0.36 }
            }
        }
        Shape {
            anchors.fill: parent
            visible: g.name === "volume"
            ShapePath {
                strokeColor: g.color
                strokeWidth: g.t
                fillColor: "transparent"
                capStyle: ShapePath.RoundCap
                PathAngleArc {
                    centerX: g.size * 0.52; centerY: g.size / 2
                    radiusX: g.size * 0.18; radiusY: radiusX
                    startAngle: -50; sweepAngle: 100
                }
            }
            ShapePath {
                strokeColor: g.color
                strokeWidth: g.t
                fillColor: "transparent"
                capStyle: ShapePath.RoundCap
                PathAngleArc {
                    centerX: g.size * 0.52; centerY: g.size / 2
                    radiusX: g.size * 0.38; radiusY: radiusX
                    startAngle: -50; sweepAngle: 100
                }
            }
        }
        Shape {
            anchors.fill: parent
            visible: g.name === "mute"
            ShapePath {
                strokeColor: g.color
                strokeWidth: g.t
                fillColor: "transparent"
                capStyle: ShapePath.RoundCap
                startX: g.size * 0.66; startY: g.size * 0.36
                PathLine { x: g.size * 0.92; y: g.size * 0.64 }
            }
            ShapePath {
                strokeColor: g.color
                strokeWidth: g.t
                fillColor: "transparent"
                capStyle: ShapePath.RoundCap
                startX: g.size * 0.92; startY: g.size * 0.36
                PathLine { x: g.size * 0.66; y: g.size * 0.64 }
            }
        }
    }

    // offline: a globe struck through
    Item {
        anchors.fill: parent
        visible: g.name === "offline"
        Rectangle {
            anchors.centerIn: parent
            width: g.size * 0.84; height: width
            radius: width / 2
            color: "transparent"
            border.color: g.color
            border.width: g.t
        }
        Rectangle {   // a meridian
            anchors.centerIn: parent
            width: g.size * 0.38; height: g.size * 0.84
            radius: width / 2
            color: "transparent"
            border.color: g.color
            border.width: g.t * 0.8
        }
        Rectangle {   // the equator
            anchors.centerIn: parent
            width: g.size * 0.84; height: g.t * 0.8
            color: g.color
        }
        Rectangle {   // the stroke through it
            anchors.centerIn: parent
            width: g.size * 1.12; height: g.t * 1.4
            radius: height / 2
            color: g.color
            rotation: -45
        }
    }

    // trebuchet: a frame on a wheeled beam, the arm on its pivot, the
    // counterweight hanging from the short end, the stone in its sling at
    // the long one
    Item {
        anchors.fill: parent
        visible: g.name === "trebuchet"
        Shape {
            anchors.fill: parent
            ShapePath {   // beam and frame
                strokeColor: g.color
                strokeWidth: g.t * 1.1
                fillColor: "transparent"
                capStyle: ShapePath.RoundCap
                joinStyle: ShapePath.RoundJoin
                startX: g.size * 0.06; startY: g.size * 0.84
                PathLine { x: g.size * 0.94; y: g.size * 0.84 }
                PathMove { x: g.size * 0.3; y: g.size * 0.84 }
                PathLine { x: g.size * 0.54; y: g.size * 0.34 }
                PathLine { x: g.size * 0.76; y: g.size * 0.84 }
            }
            ShapePath {   // the arm, and the hinge of the counterweight
                strokeColor: g.color
                strokeWidth: g.t * 1.25
                fillColor: "transparent"
                capStyle: ShapePath.RoundCap
                startX: g.size * 0.22; startY: g.size * 0.56
                PathLine { x: g.size * 0.92; y: g.size * 0.08 }
                PathMove { x: g.size * 0.21; y: g.size * 0.56 }
                PathLine { x: g.size * 0.21; y: g.size * 0.61 }
            }
            ShapePath {   // the sling, slack under the arm's end
                strokeColor: g.color
                strokeWidth: g.t * 0.6
                fillColor: "transparent"
                capStyle: ShapePath.RoundCap
                startX: g.size * 0.92; startY: g.size * 0.08
                PathQuad { x: g.size * 0.84; y: g.size * 0.37; controlX: g.size * 0.97; controlY: g.size * 0.3 }
            }
        }
        Rectangle {   // counterweight
            x: g.size * 0.09; y: g.size * 0.59
            width: g.size * 0.24; height: g.size * 0.15
            radius: g.size * 0.03
            color: g.color
        }
        Rectangle {   // pivot
            x: g.size * 0.54 - width / 2; y: g.size * 0.34 - height / 2
            width: g.t * 2; height: width
            radius: width / 2
            color: g.color
        }
        Rectangle {   // stone
            x: g.size * 0.84 - width / 2; y: g.size * 0.38 - height / 2
            width: g.size * 0.13; height: width
            radius: width / 2
            color: g.color
        }
        Repeater {   // wheels
            model: [0.2, 0.8]
            Rectangle {
                required property real modelData
                x: g.size * modelData - width / 2; y: g.size * 0.84 - height / 2
                width: g.size * 0.17; height: width
                radius: width / 2
                color: g.color
            }
        }
    }
}
