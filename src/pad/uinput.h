// SPDX-License-Identifier: EUPL-1.2
#pragma once

#include "core/padmapper.h"

#include <QString>

namespace tb::pad {

// A pad::Sink that types and moves the mouse through /dev/uinput: a
// "trebucket keyboard" and a "trebucket mouse", so the compositor and Wine
// see an ordinary keyboard and mouse. Needs write access to /dev/uinput
// (dist/udev/70-trebucket-gamepads.rules gives it to the seat's user).
class UinputSink : public Sink {
public:
    UinputSink() = default;
    ~UinputSink() override;
    UinputSink(const UinputSink &) = delete;
    UinputSink &operator=(const UinputSink &) = delete;

    bool open(QString *err);
    void close();
    bool isOpen() const { return m_kbd >= 0 && m_mouse >= 0; }

    void key(int code, bool down) override;
    void move(int dx, int dy) override;
    void wheel(int vertical, int horizontal) override;
    void sync() override;

    static QString devicePath() { return QStringLiteral("/dev/uinput"); }
    // Why the helper could not create its devices here, or empty.
    static QString problem();

private:
    void emitEvent(int fd, int type, int code, int value);

    int m_kbd = -1, m_mouse = -1;
    bool m_kbdDirty = false, m_mouseDirty = false;
};

// A pad of the game's, for a player a game should see as one (Mapping's
// virtualPad). It keeps being there when the real one changes, so a player
// can swap pads mid-game. An Xbox 360 pad, the one everything knows; its
// version (kVirtualPadVersion) is how a SdlReader tells it from a real one.
class VirtualPad {
public:
    VirtualPad() = default;
    ~VirtualPad();
    VirtualPad(const VirtualPad &) = delete;
    VirtualPad &operator=(const VirtualPad &) = delete;

    bool open(int player, QString *err);
    void close();
    void button(Button b, bool down);
    void axis(Axis a, double value);
    void sync();
    // Nothing held, the sticks in the middle.
    void release();

private:
    void hat();

    int m_fd = -1;
    bool m_up = false, m_down = false, m_left = false, m_right = false;
    QList<int> m_held;
};

} // namespace tb::pad
