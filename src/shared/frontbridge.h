// SPDX-License-Identifier: EUPL-1.2
#pragma once

#include "core/quitkeys.h"

#include <QJsonArray>
#include <QJsonObject>
#include <QObject>
#include <QString>

#include <functional>

namespace tb {

class AudioOutputs;
class FrontControl;
class GameKeys;
class Power;
class SessionManager;
class Volume;

// What the kiosk and the window answer on the front socket (frontcontrol.h)
// for `trebucket serve`, and so for Home Assistant. The common part is here;
// what differs comes as Parts.
//
// Requests (each answered {"ok": true, ...} or {"error", "message"}):
//   launch  {folder, version?, profile?, update?}   for that profile, or the one
//           in use; update: a remote game fetches the server's changes first
//   stop    {folder?}                      the last running game by default
//   pause   {folder?, paused?: bool}       types pauseKeys; absent: toggles
//   key     {key}                          a button (see keyNames()) or key
//   volume  {step?: up|down|mute, level?: 0..100, muted?: bool}
//   output  {name}                         the sound output (a sink name)
//   power   {action: suspend|reboot|poweroff}   refused while a game runs
//   profile {profile}                      who plays here
//   disc    {folder?, drive?, target}      as `trebucket disc`
// Events besides the state: {"event": "ended", folder, report} and
// {"event": "disc", folder, ok, message}.
class FrontBridge : public QObject {
    Q_OBJECT
public:
    struct Parts {
        QString kind;   // "kiosk" or "window"
        SessionManager *sessions = nullptr;
        Volume *volume = nullptr;          // null: no volume here
        AudioOutputs *audio = nullptr;     // null: no outputs here
        Power *power = nullptr;
        GameKeys *gameKeys = nullptr;
        // Starts a game (for `profile`, empty: the one in use); returns why
        // not, or empty.
        std::function<QString(const QString &folder, const QString &version, const QString &profile, bool update)> launch;
        std::function<QString(const QString &folder)> stop;
        // Who plays here: id, and picking another (returns why not).
        std::function<QString()> profile;
        std::function<QString(const QString &id)> pickProfile;
        // The front end, not a game, has the focus: buttons go to it.
        std::function<bool()> uiInFront;
        // A button for the front end itself (a Qt key); "home" is home().
        std::function<void(int qtKey)> uiKey;
        std::function<void()> home;   // the PS button; null: none
        // What is being started: {folder, title, status, progress}, or empty.
        std::function<QJsonObject()> starting;
    };

    explicit FrontBridge(Parts parts, QObject *parent = nullptr);
    ~FrontBridge() override;

    bool listen(QString *err);
    FrontControl *control() const { return m_control; }
    // The state changed in a way only the front end knows (profile, what is
    // starting, the focus).
    void changed();
    QJsonObject state() const;

    // The buttons a remote has: up, down, left, right, enter, back, menu,
    // view, home, prev, next, x, y.
    static QStringList keyNames();
    // The Qt key a button is in the front end, 0 if none.
    static int uiKeyFor(const QString &name);
    // The key combination typed into a game for a button (or the name as
    // it is: any key or combination `trebucket pad keys` lists).
    static QString gameKeyFor(const QString &name);

    // The batteries of the gamepads plugged in or paired (the kernel's
    // power_supply devices of scope Device): [{name, level (0-100, -1: not
    // known), status}], read from `root` (/sys/class/power_supply).
    static QJsonArray readGamepads(const QString &root = QStringLiteral("/sys/class/power_supply"));

private:
    void setUp();
    QJsonObject volumeJson() const;

    Parts m_parts;
    FrontControl *m_control = nullptr;
    QuitKeyboard m_keyboard;
    QString m_keyboardError;
    QJsonArray m_gamepads;   // re-read every minute
};

} // namespace tb
