// SPDX-License-Identifier: EUPL-1.2
#pragma once

#include "padmap.h"

#include <QHash>
#include <QList>

namespace tb::pad {

// Several pads read as one. A button is down while any pad holds it, a
// trigger is as far in as the furthest, and a stick (both of its axes) is
// that of the pad pushing it furthest, so an idle pad's jitter never moves
// what another pad is holding. A pad that goes away lets go of what only it
// held. Each player of a split game has one of these, as has everything that
// treats all pads alike.
class PadMerge {
public:
    struct Change {
        bool isAxis = false;
        int code = 0;          // Button or Axis
        double value = 0;      // an axis' value; a button's is 1 or 0
    };

    QList<Change> button(quint32 pad, int b, bool down);
    QList<Change> axis(quint32 pad, int a, double value);
    QList<Change> remove(quint32 pad);
    // Nothing held: no button down, the sticks and triggers near rest
    // (`slack` of the way out at most, so a resting stick's jitter is rest).
    bool atRest(double slack = 0.25) const;

private:
    struct State {
        bool down[ButtonCount] = {};
        double axes[AxisCount] = {};
    };
    void mergeButton(int b, QList<Change> *out);
    void mergeAxis(int a, QList<Change> *out);
    void mergeStick(int x, int y, QList<Change> *out);
    void set(int a, double value, QList<Change> *out);

    QHash<quint32, State> m_pads;
    bool m_down[ButtonCount] = {};
    double m_axes[AxisCount] = {};
};

} // namespace tb::pad
