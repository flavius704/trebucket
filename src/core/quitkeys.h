// SPDX-License-Identifier: EUPL-1.2
#pragma once

#include <QList>
#include <QString>
#include <QStringList>

namespace tb {

// A version's processes.quitKeys: key combinations ("esc", "ctrl+f9") typed
// in order to ask a game to quit before it is sent SIGTERM, for programs
// that ignore the signal or lose what they would save on quitting (MAME's
// nvram). Each is a list of Linux key codes pressed together. Empty on error
// (with why); mouse buttons and wheel steps are not keys here.
QList<QList<int>> parseQuitKeys(const QStringList &keys, QString *err = nullptr);

// A keyboard of the session's own, "trebucket quit keys", through
// /dev/uinput. It is made when the game starts, so the compositor knows it
// by the time it is typed on; the keys go to whatever has the focus.
class QuitKeyboard {
public:
    QuitKeyboard() = default;
    ~QuitKeyboard();
    QuitKeyboard(const QuitKeyboard &) = delete;
    QuitKeyboard &operator=(const QuitKeyboard &) = delete;

    bool open(QString *err);
    void close();
    bool isOpen() const { return m_fd >= 0; }
    // Presses and lets go of each combination in turn (blocks ~0.1 s each).
    void type(const QList<QList<int>> &combos);

private:
    void emitEvent(int type, int code, int value);
    int m_fd = -1;
};

} // namespace tb
