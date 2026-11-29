// SPDX-License-Identifier: EUPL-1.2
#include "padmerge.h"

#include <algorithm>

namespace tb::pad {

QList<PadMerge::Change> PadMerge::button(quint32 pad, int b, bool down)
{
    QList<Change> out;
    if (b < 0 || b >= ButtonCount)
        return out;
    m_pads[pad].down[b] = down;
    mergeButton(b, &out);
    return out;
}

QList<PadMerge::Change> PadMerge::axis(quint32 pad, int a, double value)
{
    QList<Change> out;
    if (a < 0 || a >= AxisCount)
        return out;
    m_pads[pad].axes[a] = value;
    mergeAxis(a, &out);
    return out;
}

QList<PadMerge::Change> PadMerge::remove(quint32 pad)
{
    QList<Change> out;
    if (!m_pads.remove(pad))
        return out;
    for (int b = 0; b < ButtonCount; ++b)
        mergeButton(b, &out);
    mergeAxis(LeftX, &out);
    mergeAxis(RightX, &out);
    mergeAxis(TriggerL, &out);
    mergeAxis(TriggerR, &out);
    return out;
}

bool PadMerge::atRest(double slack) const
{
    for (bool d : m_down)
        if (d)
            return false;
    for (double v : m_axes)
        if (v > slack || v < -slack)
            return false;
    return true;
}

void PadMerge::mergeButton(int b, QList<Change> *out)
{
    const bool down = std::any_of(m_pads.cbegin(), m_pads.cend(), [b](const State &s) { return s.down[b]; });
    if (down == m_down[b])
        return;
    m_down[b] = down;
    out->append({false, b, down ? 1.0 : 0.0});
}

void PadMerge::mergeAxis(int a, QList<Change> *out)
{
    if (a == LeftX || a == LeftY) {
        mergeStick(LeftX, LeftY, out);
    } else if (a == RightX || a == RightY) {
        mergeStick(RightX, RightY, out);
    } else {
        double most = 0;
        for (const State &s : m_pads)
            most = std::max(most, s.axes[a]);
        set(a, most, out);
    }
}

void PadMerge::mergeStick(int x, int y, QList<Change> *out)
{
    double reach = -1, bx = 0, by = 0;
    for (const State &s : m_pads) {
        const double r = s.axes[x] * s.axes[x] + s.axes[y] * s.axes[y];
        if (r > reach) {
            reach = r;
            bx = s.axes[x];
            by = s.axes[y];
        }
    }
    set(x, bx, out);
    set(y, by, out);
}

void PadMerge::set(int a, double value, QList<Change> *out)
{
    if (value == m_axes[a])
        return;
    m_axes[a] = value;
    out->append({true, a, value});
}

} // namespace tb::pad
