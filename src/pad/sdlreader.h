// SPDX-License-Identifier: EUPL-1.2
#pragma once

#include "core/padmerge.h"

#include <QElapsedTimer>
#include <QHash>
#include <QList>
#include <QObject>
#include <QString>
#include <QVariantMap>

class QFileSystemWatcher;
class QTimer;

namespace tb::pad {

// A gamepad SDL has open.
struct PadDevice {
    quint32 id = 0;          // SDL_JoystickID
    QString name;
    quint16 vendor = 0, product = 0;
    QString path;            // /dev/hidrawN (read through hidraw) or /dev/input/eventN
    QString serial;          // as SDL reports it, often empty
    bool hidraw() const { return path.startsWith(QLatin1String("/dev/hidraw")); }
    // What names this pad to a profile (Profile::pads): its serial, which
    // lasts, or what it is and where, which lasts until it is unplugged.
    QString key() const;
};

// Reads every gamepad with SDL3 and reports pad::Button / pad::Axis
// (core/padmap.h) changes, all pads as one (core/padmerge.h), and each pad's
// own in padButton() and padAxis(). The kiosk turns them into keys
// (kiosk/sdlpad.h), the `__padmap` helper into uinput keys and mouse
// (pad/helper.h), and the editor and `trebucket pad test` show them. A
// virtual pad of ours (pad/uinput.h) is the game's and is left alone.
//
// SDL has to be pumped, so it is pumped only while a pad is open, every
// interval() ms, or every idleInterval() ms once the pads have been left
// alone for kIdleAfterMs (nothing pressed, nothing held), until they are
// touched again. Without a pad an inotify watch on /dev/input wakes it when
// one arrives, for a short burst of pumps while SDL picks it up.
//
// Sony pads give their PS button and lightbar only through hidraw; without
// access there (dist/udev/install-gamepad-rules.sh) SDL falls back to evdev.
class SdlReader : public QObject {
    Q_OBJECT
public:
    static constexpr int kHotplugMs = 100;
    static constexpr int kHotplugPumps = 30;   // three seconds after a hotplug
    static constexpr int kIdleAfterMs = 2000;

    explicit SdlReader(QObject *parent = nullptr);
    ~SdlReader() override;

    // Starts SDL's gamepad subsystem; false (with why) when it cannot.
    // `hidapi` false keeps SDL off hidraw (evdev only).
    bool start(QString *err, bool hidapi = true);
    void setInterval(int ms);
    int interval() const { return m_interval; }
    // The pump's interval while the pads are idle; 0 (the default) or one
    // not longer than interval() keeps it at interval().
    void setIdleInterval(int ms);
    int idleInterval() const { return m_idleInterval; }

    bool connected() const { return !m_pads.isEmpty(); }
    QList<PadDevice> devices() const;
    // The pad of this id, with id 0 when it is not open.
    PadDevice device(quint32 id) const;
    // What the buttons are called on the pad used last ({south, east, west,
    // north, start, select, l1, r1, l2, r2, l3, r3, touchpad, home}), empty
    // without one.
    QVariantMap labels() const { return m_labels; }

Q_SIGNALS:
    void button(int b, bool down);      // pad::Button
    void axis(int a, double value);     // pad::Axis: sticks -1..1, triggers 0..1
    // One pad's own changes; each comes just before what it does to the merge.
    void padButton(quint32 pad, int b, bool down);
    void padAxis(quint32 pad, int a, double value);
    void added(const tb::pad::PadDevice &d);
    void removed(quint32 id);
    void reset();                       // the last pad went away: let go of everything
    void connectedChanged();
    void labelsChanged();

private:
    void pump();
    void schedule();
    void burst();
    void add(quint32 id);
    void remove(quint32 id);
    void setLabels(quint32 id);
    void send(const QList<PadMerge::Change> &changes);

    QTimer *m_timer = nullptr;
    QFileSystemWatcher *m_watch = nullptr;
    QHash<quint32, void *> m_pads;   // SDL_JoystickID -> SDL_Gamepad *
    PadMerge m_merge;
    QVariantMap m_labels;
    quint32 m_labelsFor = 0;
    int m_interval = 16;
    int m_idleInterval = 0;
    QElapsedTimer m_touched;   // since the pads were last pressed or held
    int m_burst = 0;
    bool m_started = false;
};

// What a pad of this SDL_GamepadType calls its buttons (see labels()).
QVariantMap labelsForType(int sdlGamepadType);

} // namespace tb::pad
