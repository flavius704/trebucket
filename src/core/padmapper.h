// SPDX-License-Identifier: EUPL-1.2
#pragma once

#include "padmap.h"

#include <QHash>
#include <QList>
#include <QSet>
#include <QString>

#include <functional>

namespace tb::pad {

// Where a mapper's output goes: uinput (the `__padmap` helper), a printout
// (`trebucket pad test`) or a test's list.
class Sink {
public:
    virtual ~Sink() = default;
    virtual void key(int code, bool down) = 0;   // Linux EV_KEY code
    virtual void move(int dx, int dy) = 0;       // pixels
    virtual void wheel(int vertical, int horizontal) = 0;   // steps; up/right positive
    virtual void sync() = 0;                     // end of one batch
    // A disc button was pressed (Action::disc, Action::discDrive).
    virtual void disc(const QString &target, const QString &drive) { (void)target; (void)drive; }
};

// In front of the real sink when several mappers share it: a key two players
// hold goes up when the second lets go.
class SharedSink : public Sink {
public:
    explicit SharedSink(Sink *out) : m_out(out) {}
    void key(int code, bool down) override;
    void move(int dx, int dy) override { m_out->move(dx, dy); }
    void wheel(int vertical, int horizontal) override { m_out->wheel(vertical, horizontal); }
    void sync() override { m_out->sync(); }
    // Disc buttons go here rather than to the sink behind.
    std::function<void(const QString &target, const QString &drive)> onDisc;
    void disc(const QString &target, const QString &drive) override
    {
        if (onDisc)
            onDisc(target, drive);
        else
            m_out->disc(target, drive);
    }

private:
    Sink *m_out;
    QHash<int, int> m_held;
};

// PS held with the d-pad is the kiosk's volume (kiosk/padinput.h): those
// d-pad presses, and their releases, are kept from the game.
class GuideChord {
public:
    // True when this button event is to be dropped.
    bool filter(Button b, bool down);
    void reset() { m_guide = false; m_held.clear(); }

private:
    bool m_guide = false;
    QSet<int> m_held;   // d-pad buttons that went down with PS
};

// Turns pad input into a Mapping's actions. Times are milliseconds on any
// monotonic clock; tick() moves the mouse and wheel and runs turbo, so call
// it often (every few ms) while wantsTicks().
//
// A button's action is picked when it is pressed (the top layer's, else the
// base one's) and the same one is let go on release, whatever layer is on
// by then. Keys pressed by several buttons at once go up when the last one
// lets go. Triggers count as pressed past kTriggerPress. PS and the d-pad
// pressed with it do nothing (GuideChord).
class Mapper {
public:
    static constexpr double kTriggerPress = 0.5;
    static constexpr double kTriggerRelease = 0.35;
    static constexpr double kKeyRelease = 0.1;   // a stick key lets go this much under its threshold
    static constexpr qint64 kMaxStepMs = 50;

    Mapper(const Mapping &m, Sink *sink);

    void button(Button b, bool down, qint64 nowMs);
    // Sticks -1..1 (down and right positive), triggers 0..1.
    void axis(Axis a, double value, qint64 nowMs);
    void tick(qint64 nowMs);
    // Lets go of everything (the pad went away, the game ended).
    void releaseAll();

    bool wantsTicks() const;
    QString activeLayer() const { return m_layers.isEmpty() ? QString() : m_layers.last(); }
    // What a button would do right now ("ctrl+s", "layer alt", "none").
    QString describe(Button b) const;

private:
    struct Held {
        Action action;
        bool down = false;      // turbo: the keys are down now
        qint64 next = 0;        // turbo: when to flip
    };
    struct StickState {
        double x = 0, y = 0;
        double fx = 0, fy = 0;  // fractions of a pixel / step not sent yet
        bool keys[4] = {};      // up down left right held as keys
        Action held[4];
    };

    const Action &actionFor(Button b) const;
    const StickMap *stickFor(int stick) const;
    void press(const Action &a);
    void release(const Action &a);
    void updateStickKeys(int stick);
    void releaseStickKeys(int stick);
    void flush();

    Mapping m_map;
    Sink *m_sink;
    QHash<int, Held> m_held;          // by Button
    QHash<int, int> m_count;          // key code -> buttons holding it
    QSet<QString> m_toggled;          // combos a toggle holds down
    QStringList m_layers;             // held layer buttons' layers, last on top
    StickState m_sticks[2];
    bool m_trigger[2] = {};
    qint64 m_lastTick = 0;
    bool m_dirty = false;
    GuideChord m_chord;
};

} // namespace tb::pad
