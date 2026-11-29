// SPDX-License-Identifier: EUPL-1.2
#include "padmapper.h"

#include <algorithm>
#include <cmath>

namespace tb::pad {

namespace {

const Action kNone;

QString toggleKey(const Action &a) { return comboName(a.codes); }

} // namespace

void SharedSink::key(int code, bool down)
{
    int &n = m_held[code];
    if (down) {
        if (n++ == 0)
            m_out->key(code, true);
    } else if (n > 0 && --n == 0) {
        m_out->key(code, false);
    }
}

bool GuideChord::filter(Button b, bool down)
{
    if (b == Guide) {
        m_guide = down;
        return true;
    }
    if (b < Up || b > Right)
        return false;
    if (down) {
        if (!m_guide)
            return false;
        m_held.insert(b);
        return true;
    }
    return m_held.remove(b);
}

Mapper::Mapper(const Mapping &m, Sink *sink) : m_map(m), m_sink(sink) {}

const Action &Mapper::actionFor(Button b) const
{
    for (qsizetype i = m_layers.size() - 1; i >= 0; --i) {
        const auto l = m_map.layers.constFind(m_layers[i]);
        if (l != m_map.layers.constEnd()) {
            const auto a = l->buttons.constFind(b);
            if (a != l->buttons.constEnd())
                return *a;
        }
    }
    const auto a = m_map.base.buttons.constFind(b);
    return a != m_map.base.buttons.constEnd() ? *a : kNone;
}

const StickMap *Mapper::stickFor(int stick) const
{
    for (qsizetype i = m_layers.size() - 1; i >= 0; --i) {
        const auto l = m_map.layers.constFind(m_layers[i]);
        if (l != m_map.layers.constEnd()) {
            const std::optional<StickMap> &s = stick == 0 ? l->left : l->right;
            if (s)
                return &*s;
        }
    }
    const std::optional<StickMap> &s = stick == 0 ? m_map.base.left : m_map.base.right;
    return s ? &*s : nullptr;
}

QString Mapper::describe(Button b) const { return actionText(actionFor(b)); }

void Mapper::press(const Action &a)
{
    for (int c : a.codes) {
        if (c < 0) {
            m_sink->wheel(c == WheelUp ? 1 : c == WheelDown ? -1 : 0, c == WheelRight ? 1 : c == WheelLeft ? -1 : 0);
            m_dirty = true;
        } else if (m_count[c]++ == 0) {
            m_sink->key(c, true);
            m_dirty = true;
        }
    }
}

void Mapper::release(const Action &a)
{
    for (qsizetype i = a.codes.size() - 1; i >= 0; --i) {
        const int c = a.codes[i];
        if (c < 0)
            continue;
        auto it = m_count.find(c);
        if (it == m_count.end())
            continue;
        if (--*it == 0) {
            m_count.erase(it);
            m_sink->key(c, false);
            m_dirty = true;
        }
    }
}

void Mapper::flush()
{
    if (m_dirty) {
        m_sink->sync();
        m_dirty = false;
    }
}

void Mapper::button(Button b, bool down, qint64 nowMs)
{
    if (b < 0 || b > Guide || m_chord.filter(b, down))
        return;
    if (down) {
        if (m_held.contains(b))
            return;
        const Action a = actionFor(b);
        Held h{a, false, 0};
        if (!a.disc.isEmpty()) {
            m_sink->disc(a.disc, a.discDrive);
        } else if (!a.layer.isEmpty()) {
            for (int s = 0; s < 2; ++s)
                releaseStickKeys(s);
            m_layers.removeAll(a.layer);
            m_layers << a.layer;
            for (int s = 0; s < 2; ++s)
                updateStickKeys(s);
        } else if (a.toggle) {
            const QString k = toggleKey(a);
            if (m_toggled.remove(k)) {
                release(a);
            } else {
                m_toggled.insert(k);
                press(a);
            }
        } else {
            press(a);
            h.down = true;
            if (a.turbo > 0)
                h.next = nowMs + qint64(500.0 / a.turbo);
        }
        m_held.insert(b, h);
    } else {
        const auto it = m_held.constFind(b);
        if (it == m_held.constEnd())
            return;
        const Held h = *it;
        m_held.erase(it);
        if (!h.action.layer.isEmpty()) {
            for (int s = 0; s < 2; ++s)
                releaseStickKeys(s);
            m_layers.removeAll(h.action.layer);
            for (int s = 0; s < 2; ++s)
                updateStickKeys(s);
        } else if (!h.action.toggle && h.down) {
            release(h.action);
        }
    }
    flush();
}

void Mapper::axis(Axis a, double value, qint64 nowMs)
{
    if (a == TriggerL || a == TriggerR) {
        const int t = a == TriggerL ? 0 : 1;
        const bool down = m_trigger[t] ? value > kTriggerRelease : value >= kTriggerPress;
        if (down != m_trigger[t]) {
            m_trigger[t] = down;
            button(t == 0 ? L2 : R2, down, nowMs);
        }
        return;
    }
    const int s = (a == LeftX || a == LeftY) ? 0 : 1;
    StickState &st = m_sticks[s];
    const bool wasMoving = wantsTicks();
    if (a == LeftX || a == RightX)
        st.x = std::clamp(value, -1.0, 1.0);
    else
        st.y = std::clamp(value, -1.0, 1.0);
    if (!wasMoving && wantsTicks())
        m_lastTick = nowMs;   // motion starts now, not at the last tick
    updateStickKeys(s);
    flush();
}

void Mapper::updateStickKeys(int s)
{
    StickState &st = m_sticks[s];
    const StickMap *map = stickFor(s);
    if (!map || map->mode != StickMap::Keys) {
        releaseStickKeys(s);
        return;
    }
    const double reach[4] = {-st.y, st.y, -st.x, st.x};
    const Action *acts[4] = {&map->up, &map->down, &map->left, &map->right};
    for (int d = 0; d < 4; ++d) {
        const bool on = st.keys[d] ? reach[d] > map->threshold - kKeyRelease : reach[d] >= map->threshold;
        if (on == st.keys[d])
            continue;
        st.keys[d] = on;
        if (on) {
            st.held[d] = *acts[d];
            press(st.held[d]);
        } else {
            release(st.held[d]);
            st.held[d] = Action();
        }
    }
}

void Mapper::releaseStickKeys(int s)
{
    StickState &st = m_sticks[s];
    for (int d = 0; d < 4; ++d)
        if (st.keys[d]) {
            st.keys[d] = false;
            release(st.held[d]);
            st.held[d] = Action();
        }
}

bool Mapper::wantsTicks() const
{
    for (const Held &h : m_held)
        if (h.action.turbo > 0)
            return true;
    for (int s = 0; s < 2; ++s) {
        const StickMap *map = stickFor(s);
        if (map && (map->mode == StickMap::Mouse || map->mode == StickMap::Wheel)
            && std::hypot(m_sticks[s].x, m_sticks[s].y) > map->deadzone)
            return true;
    }
    return false;
}

void Mapper::tick(qint64 nowMs)
{
    const qint64 dt = std::clamp<qint64>(nowMs - m_lastTick, 0, kMaxStepMs);
    m_lastTick = nowMs;

    for (auto it = m_held.begin(); it != m_held.end(); ++it) {
        Held &h = *it;
        if (h.action.turbo <= 0)
            continue;
        const qint64 half = qMax<qint64>(1, qint64(500.0 / h.action.turbo));
        // A late tick catches up by one flip, not by a burst of them.
        if (nowMs >= h.next) {
            if (h.down)
                release(h.action);
            else
                press(h.action);
            h.down = !h.down;
            h.next = qMax(h.next + half, nowMs + 1);
        }
    }

    for (int s = 0; s < 2; ++s) {
        const StickMap *map = stickFor(s);
        StickState &st = m_sticks[s];
        if (!map || (map->mode != StickMap::Mouse && map->mode != StickMap::Wheel)) {
            st.fx = st.fy = 0;
            continue;
        }
        const double r = std::hypot(st.x, st.y);
        if (r <= map->deadzone) {
            st.fx = st.fy = 0;
            continue;
        }
        // Past the dead zone, speed grows with the square of the push:
        // fine control near the middle, full speed at the edge.
        const double t = std::min(1.0, (r - map->deadzone) / (1.0 - map->deadzone));
        const double v = t * t * map->effectiveSpeed() * double(dt) / 1000.0;
        st.fx += st.x / r * v;
        st.fy += st.y / r * v;
        const int ix = int(std::trunc(st.fx)), iy = int(std::trunc(st.fy));
        if (!ix && !iy)
            continue;
        st.fx -= ix;
        st.fy -= iy;
        if (map->mode == StickMap::Mouse)
            m_sink->move(ix, iy);
        else
            m_sink->wheel(-iy, ix);   // stick up scrolls up
        m_dirty = true;
    }
    flush();
}

void Mapper::releaseAll()
{
    for (int s = 0; s < 2; ++s) {
        releaseStickKeys(s);
        m_sticks[s] = StickState();
    }
    // Keys whatever is holding them: buttons, toggles, turbo.
    const QList<int> codes = m_count.keys();
    for (int c : codes)
        m_sink->key(c, false);
    m_dirty = m_dirty || !codes.isEmpty();
    m_count.clear();
    m_held.clear();
    m_toggled.clear();
    m_layers.clear();
    m_trigger[0] = m_trigger[1] = false;
    m_chord.reset();
    flush();
}

} // namespace tb::pad
