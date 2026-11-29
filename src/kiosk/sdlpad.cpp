// SPDX-License-Identifier: EUPL-1.2
#include "sdlpad.h"

#include "core/padmap.h"
#include "pad/sdlreader.h"
#include "padinput.h"

namespace tb {

SdlPad::SdlPad(PadInput *input, QObject *parent) : QObject(parent), m_input(input), m_reader(new pad::SdlReader(this))
{
    connect(m_reader, &pad::SdlReader::button, this, &SdlPad::button);
    connect(m_reader, &pad::SdlReader::axis, this, &SdlPad::axis);
    connect(m_reader, &pad::SdlReader::reset, this, [this] {
        m_x = m_y = 0;
        m_l2 = m_r2 = false;
        m_input->reset();
    });
    connect(m_reader, &pad::SdlReader::padButton, this, &SdlPad::rawButton);
    connect(m_reader, &pad::SdlReader::padAxis, this, &SdlPad::rawAxis);
    connect(m_reader, &pad::SdlReader::added, this, &SdlPad::padsChanged);
    connect(m_reader, &pad::SdlReader::removed, this, [this](quint32 id) {
        m_stick.remove(id);
        Q_EMIT padsChanged();
    });
    connect(m_reader, &pad::SdlReader::connectedChanged, this, &SdlPad::connectedChanged);
    connect(m_reader, &pad::SdlReader::labelsChanged, this, &SdlPad::labelsChanged);
}

bool SdlPad::start(QString *err)
{
    if (!m_reader->start(err))
        return false;
    m_reader->setIdleInterval(kIdleMs);
    schedule();
    return true;
}

bool SdlPad::connected() const { return m_reader->connected(); }
QVariantMap SdlPad::labels() const { return m_reader->labels(); }

QVariantList SdlPad::pads() const
{
    QVariantList out;
    for (const pad::PadDevice &d : m_reader->devices())
        out << QVariantMap{{QStringLiteral("key"), d.key()}, {QStringLiteral("name"), d.name}};
    return out;
}

void SdlPad::setRaw(bool on)
{
    if (on == m_raw)
        return;
    m_raw = on;
    m_stick.clear();
    // What was held counts for nobody now.
    m_x = m_y = 0;
    m_l2 = m_r2 = false;
    m_input->reset();
}

void SdlPad::say(quint32 id, const QString &what)
{
    const pad::PadDevice d = m_reader->device(id);
    if (d.id)
        Q_EMIT pressed(d.key(), d.name, what);
}

void SdlPad::rawButton(quint32 id, int b, bool down)
{
    if (b == pad::Guide && down)
        m_homePad = m_reader->device(id).key();
    if (!m_raw || !down)
        return;
    switch (b) {
    case pad::South: say(id, QStringLiteral("ok")); break;
    case pad::East: say(id, QStringLiteral("back")); break;
    case pad::West: say(id, QStringLiteral("alone")); break;
    case pad::Start: say(id, QStringLiteral("start")); break;
    case pad::Left: say(id, QStringLiteral("left")); break;
    case pad::Right: say(id, QStringLiteral("right")); break;
    default: break;
    }
}

void SdlPad::rawAxis(quint32 id, int a, double value)
{
    if (!m_raw || a != pad::LeftX)
        return;
    int &held = m_stick[id];
    const int now = value > 0.6 ? 1 : value < -0.6 ? -1 : qAbs(value) < 0.3 ? 0 : held;
    if (now != held && now != 0)
        say(id, now > 0 ? QStringLiteral("right") : QStringLiteral("left"));
    held = now;
}

void SdlPad::setWindow(QWindow *w)
{
    if (m_window)
        disconnect(m_window, nullptr, this, nullptr);
    m_window = w;
    if (w)
        connect(w, &QWindow::activeChanged, this, &SdlPad::schedule);
    schedule();
}

void SdlPad::schedule() { m_reader->setInterval(m_window && m_window->isActive() ? kFastMs : kSlowMs); }

void SdlPad::button(int b, bool down)
{
    if (m_raw && b != pad::Guide)
        return;
    PadInput::Button out;
    switch (b) {
    case pad::South: out = PadInput::South; break;
    case pad::East: out = PadInput::East; break;
    case pad::West: out = PadInput::West; break;
    case pad::North: out = PadInput::North; break;
    case pad::Select: out = PadInput::Back; break;
    case pad::Guide: out = PadInput::Guide; break;
    case pad::Start: out = PadInput::Start; break;
    case pad::L1: out = PadInput::LeftShoulder; break;
    case pad::R1: out = PadInput::RightShoulder; break;
    case pad::L2: out = PadInput::LeftTrigger; break;
    case pad::R2: out = PadInput::RightTrigger; break;
    case pad::Up: out = PadInput::DpadUp; break;
    case pad::Down: out = PadInput::DpadDown; break;
    case pad::Left: out = PadInput::DpadLeft; break;
    case pad::Right: out = PadInput::DpadRight; break;
    default: return;
    }
    m_input->button(out, down);
}

void SdlPad::axis(int a, double value)
{
    if (m_raw)
        return;
    if (a == pad::LeftX)
        m_x = value;
    else if (a == pad::LeftY)
        m_y = value;
    else if (a == pad::TriggerL || a == pad::TriggerR) {
        // An analogue trigger is a button past half way (and up again
        // below a third, so it does not flicker).
        bool &held = a == pad::TriggerL ? m_l2 : m_r2;
        if (held ? value < 0.3 : value > 0.5) {
            held = !held;
            m_input->button(a == pad::TriggerL ? PadInput::LeftTrigger : PadInput::RightTrigger, held);
        }
        return;
    } else
        return;
    m_input->stick(m_x, m_y);
}

} // namespace tb
