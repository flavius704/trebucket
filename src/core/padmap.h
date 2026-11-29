// SPDX-License-Identifier: EUPL-1.2
#pragma once

#include "schema.h"

#include <QHash>
#include <QJsonObject>
#include <QList>
#include <QMap>
#include <QString>
#include <QStringList>
#include <optional>

namespace tb {

struct LibInfo;
struct Version;

// A gamepad mapped to keyboard and mouse while a game runs (padmapper.h
// turns pad input into the actions, the `__padmap` helper sends them through
// uinput). What a game uses comes from these levels, each over the one
// before:
//
//   the runner's default    configDir()/gamepad.json {"runners": {"wine": {…}}}
//   the libraries'          lib.json "gamepad" of the shared libraries the
//                           version takes (libs.h), in layer order
//   the game                trebucket.json "gamepad"
//   the version             versions[].gamepad (false: no mapping)
//   a split game's player   "playerNMapping" of the game, then of the version
//                           (core/players.h), with "virtualPad": true when
//                           that player gets a pad of their own (pad/uinput.h)
//
// Only games that opt in are mapped: a game- or version-level "gamepad"
// object, even {} (the runner's default as it is), or a library with a
// "gamepad" (whose keys it binds in the emulator's config); a version's
// "gamepad": false opts out. Merging is per button,
// per stick field and per layer, so a level changes just what it names.
//
// A mapping:
//   {"buttons":    {"south": "mouse_left", "l2": {"layer": "alt"}, …},
//    "dpad":       "arrows",                       (up/down/left/right buttons)
//    "leftStick":  "mouse",  "rightStick": {"mode": "wheel", "speed": 8},
//    "layers":     {"alt": {"buttons": {…}, "leftStick": …}},
//    "passthrough": false,
//    "virtualPad": false}
//
// Buttons are positional, as SDL names them: south (✕ / A), east, west,
// north, l1 r1 l2 r2 l3 r3, select, start, touchpad, up down left right.
// The PS / Guide button is the kiosk's and cannot be mapped.
//
// An action is a key or combination ("ctrl+s", "f5"), a mouse button
// ("mouse_left"), a wheel step ("wheel_up"), "none", or an object
// {"key": …, "turbo": 12, "toggle": true} (turbo: presses per second while
// held; toggle: a press holds it down until the next press) or
// {"layer": "name"} (while held, that layer's mapping is on top).
//
// A stick is "mouse", "wheel", "arrows", "wasd", "none" or
// {"mode": "mouse" | "wheel" | "keys" | "none", "speed": …, "deadzone": …,
//  "threshold": …, "up": action, "down": …, "left": …, "right": …}.
namespace pad {

enum Button {
    South, East, West, North,
    L1, R1, L2, R2, L3, R3,
    Select, Start, Touchpad,
    Up, Down, Left, Right,
    Guide,            // reserved for the kiosk, never mapped
    ButtonCount
};
enum Axis { LeftX, LeftY, RightX, RightY, TriggerL, TriggerR, AxisCount };

QString buttonName(Button b);
std::optional<Button> buttonFromName(const QString &name);
QStringList mappableButtonNames();

// What the outputs are. Keys and mouse buttons are Linux input codes
// (EV_KEY); the wheel steps are these pseudo codes.
enum : int { WheelUp = -1, WheelDown = -2, WheelLeft = -3, WheelRight = -4 };

// "ctrl+s" → its codes in press order. Empty on error (with why).
QList<int> parseCombo(const QString &s, QString *err = nullptr);
QString comboName(const QList<int> &codes);
// Every key/mouse/wheel name understood, for help and the GUI.
QStringList keyNames();
QString keyName(int code);

struct Action {
    QList<int> codes;       // keys pressed together; empty = nothing
    double turbo = 0;       // presses per second while held; 0 = off
    bool toggle = false;
    QString layer;          // a layer button: no codes
    QString disc;           // changes the disc: next|previous|eject|N (core/discs.h); no codes
    QString discDrive;      // its drive letter; empty: the default one
    bool isNone() const { return codes.isEmpty() && layer.isEmpty() && disc.isEmpty(); }
    bool operator==(const Action &) const = default;
};

struct StickMap {
    enum Mode { None, Mouse, Wheel, Keys };
    Mode mode = None;
    double speed = 0;       // mouse: pixels/s at full tilt; wheel: steps/s
    double deadzone = 0.15; // of the full range, ignored around the middle
    double threshold = 0.5; // keys: how far it is pushed to press
    Action up, down, left, right;
    static constexpr double kMouseSpeed = 1200;
    static constexpr double kWheelSpeed = 10;
    double effectiveSpeed() const { return speed > 0 ? speed : (mode == Wheel ? kWheelSpeed : kMouseSpeed); }
    bool operator==(const StickMap &) const = default;
};

// How an action or a stick reads ("ctrl+s (turbo 10/s)", "layer alt",
// "disc next", "disc 2 e:", "mouse 1500 px/s", "keys w/s/a/d", "none").
QString actionText(const Action &a);
QString stickText(const StickMap &s);

struct Layer {
    QHash<int, Action> buttons;            // by Button
    std::optional<StickMap> left, right;   // unset: the base layer's
};

struct Mapping {
    Layer base;
    QMap<QString, Layer> layers;
    bool passthrough = false;              // the game sees the real pad too
    bool virtualPad = false;               // the pads feed a virtual pad, nothing is mapped
    bool needsMotion() const;              // a stick moves the mouse or wheel
    bool hasTurbo() const;
};

// The three levels merged (see above); later ones win.
QJsonObject merge(const QJsonObject &lower, const QJsonObject &upper);

// Parses a merged mapping. Problems go to `issues` (paths below `path`);
// whatever could not be read is left unmapped.
Mapping parse(const QJsonObject &o, Issues *issues = nullptr, const QString &path = QString());

// configDir()/gamepad.json and its runners' defaults.
QString defaultsFile();
QJsonObject loadDefaults(QString *err = nullptr);
bool saveDefaults(const QJsonObject &doc, QString *err = nullptr);
QJsonObject runnerDefault(const QJsonObject &defaults, const QString &runner);

// The runner a version's default comes from: its runner ("wine",
// "dosbox-x", …), or for "custom"/"native" the executable when that is a
// bare runner name.
QString runnerKey(const Version &v);

// The game's and the version's "gamepad" values as written.
struct Levels {
    QJsonValue game;
    QJsonValue version;
};
// The libraries' "gamepad" merged in layer order.
QJsonObject libsDefault(const QList<LibInfo> &libs);
// What the game's and version's levels go over: the runner's default with
// the libraries' on top. `fromLibs`: whether a library gave one.
QJsonObject versionDefault(const QJsonObject &defaults, const Version &v, bool *fromLibs = nullptr);

// Whether the version is mapped, and the merged object if it is. `optedIn`:
// mapped even without a game or version object (a library's default).
std::optional<QJsonObject> resolve(const QJsonObject &base, const Levels &levels, bool optedIn = false);
std::optional<QJsonObject> resolve(const QJsonObject &gameDoc, const Version &v, const QJsonObject &defaults);
// What player `n` (from 1) of a split game gets: the levels above, then the
// game's and the version's "playerNMapping". Having one of those is opting
// in, like a "gamepad"; false at the last level that has one: not mapped.
std::optional<QJsonObject> resolvePlayer(const QJsonObject &gameDoc, const Version &v, const QJsonObject &defaults, int n);
// A virtual pad as SDL's device lists name it ("0xVVVV/0xPPPP"), and how a
// reader knows it from the real thing: the version no real one has.
constexpr quint16 kVirtualPadVendor = 0x045e, kVirtualPadProduct = 0x028e, kVirtualPadVersion = 0x7b01;
QString virtualPadSdlId();
// The player numbers a game or version object has a playerNMapping for.
QList<int> playerMappings(const QJsonObject &level);

// Semantic checks (key names, layers that exist, …) of one level as written.
void check(const QJsonValue &level, const QString &path, Issues &out, const QStringList &knownLayers = {});

} // namespace pad
} // namespace tb
