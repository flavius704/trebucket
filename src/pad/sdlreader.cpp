// SPDX-License-Identifier: EUPL-1.2
#include "sdlreader.h"

#include "core/padmap.h"

#include <QFileSystemWatcher>
#include <QTimer>

#include <SDL3/SDL.h>

namespace tb::pad {

namespace {

int toButton(Uint8 b)
{
    switch (b) {
    case SDL_GAMEPAD_BUTTON_SOUTH: return South;
    case SDL_GAMEPAD_BUTTON_EAST: return East;
    case SDL_GAMEPAD_BUTTON_WEST: return West;
    case SDL_GAMEPAD_BUTTON_NORTH: return North;
    case SDL_GAMEPAD_BUTTON_BACK: return Select;
    case SDL_GAMEPAD_BUTTON_GUIDE: return Guide;
    case SDL_GAMEPAD_BUTTON_START: return Start;
    case SDL_GAMEPAD_BUTTON_LEFT_STICK: return L3;
    case SDL_GAMEPAD_BUTTON_RIGHT_STICK: return R3;
    case SDL_GAMEPAD_BUTTON_LEFT_SHOULDER: return L1;
    case SDL_GAMEPAD_BUTTON_RIGHT_SHOULDER: return R1;
    case SDL_GAMEPAD_BUTTON_DPAD_UP: return Up;
    case SDL_GAMEPAD_BUTTON_DPAD_DOWN: return Down;
    case SDL_GAMEPAD_BUTTON_DPAD_LEFT: return Left;
    case SDL_GAMEPAD_BUTTON_DPAD_RIGHT: return Right;
    case SDL_GAMEPAD_BUTTON_TOUCHPAD: return Touchpad;
    default: return -1;
    }
}

int toAxis(Uint8 a)
{
    switch (a) {
    case SDL_GAMEPAD_AXIS_LEFTX: return LeftX;
    case SDL_GAMEPAD_AXIS_LEFTY: return LeftY;
    case SDL_GAMEPAD_AXIS_RIGHTX: return RightX;
    case SDL_GAMEPAD_AXIS_RIGHTY: return RightY;
    case SDL_GAMEPAD_AXIS_LEFT_TRIGGER: return TriggerL;
    case SDL_GAMEPAD_AXIS_RIGHT_TRIGGER: return TriggerR;
    default: return -1;
    }
}

} // namespace

QString PadDevice::key() const
{
    QString s;
    for (const QChar c : serial)
        if (c.isLetterOrNumber())
            s += c.toLower();
    // Clones often all report zeros.
    if (s.isEmpty() || s.count(QLatin1Char('0')) == s.size())
        return QStringLiteral("%1:%2:%3").arg(vendor, 4, 16, QLatin1Char('0')).arg(product, 4, 16, QLatin1Char('0')).arg(path);
    return s;
}

QVariantMap labelsForType(int type)
{
    const auto map = [](std::initializer_list<const char *> v) {
        static const char *const keys[] = {"south", "east",  "west", "north", "start", "select", "l1",
                                           "r1",    "l2",    "r2",   "l3",    "r3",    "touchpad", "home"};
        QVariantMap m;
        int i = 0;
        for (const char *s : v)
            m.insert(QString::fromLatin1(keys[i++]), QString::fromUtf8(s));
        return m;
    };
    switch (type) {
    case SDL_GAMEPAD_TYPE_PS3:
    case SDL_GAMEPAD_TYPE_PS4:
    case SDL_GAMEPAD_TYPE_PS5:
        return map({"✕", "○", "□", "△", "Options", type == SDL_GAMEPAD_TYPE_PS3 ? "Select" : "Share", "L1", "R1",
                    "L2", "R2", "L3", "R3", "Touchpad", "PS"});
    case SDL_GAMEPAD_TYPE_NINTENDO_SWITCH_PRO:
    case SDL_GAMEPAD_TYPE_NINTENDO_SWITCH_JOYCON_LEFT:
    case SDL_GAMEPAD_TYPE_NINTENDO_SWITCH_JOYCON_RIGHT:
    case SDL_GAMEPAD_TYPE_NINTENDO_SWITCH_JOYCON_PAIR:
        return map({"B", "A", "Y", "X", "+", "−", "L", "R", "ZL", "ZR", "L stick", "R stick", "Capture", "Home"});
    default:
        return map({"A", "B", "X", "Y", "Start", "Back", "LB", "RB", "LT", "RT", "L stick", "R stick", "Touchpad",
                    "Guide"});
    }
}

SdlReader::SdlReader(QObject *parent) : QObject(parent)
{
    m_timer = new QTimer(this);
    m_timer->setTimerType(Qt::PreciseTimer);
    connect(m_timer, &QTimer::timeout, this, &SdlReader::pump);
}

SdlReader::~SdlReader()
{
    if (!m_started)
        return;
    for (void *pad : std::as_const(m_pads))
        SDL_CloseGamepad(static_cast<SDL_Gamepad *>(pad));
    SDL_QuitSubSystem(SDL_INIT_GAMEPAD);
    SDL_Quit();
}

bool SdlReader::start(QString *err, bool hidapi)
{
    // Qt handles SIGINT/SIGTERM, not SDL. There is no SDL window to have
    // focus, and a game in front is exactly when the pad matters. Plain
    // reports keep a Bluetooth DualShock 4 readable by evdev for games that
    // do not use hidraw.
    SDL_SetHint(SDL_HINT_NO_SIGNAL_HANDLERS, "1");
    SDL_SetHint(SDL_HINT_JOYSTICK_ALLOW_BACKGROUND_EVENTS, "1");
    SDL_SetHint(SDL_HINT_JOYSTICK_ENHANCED_REPORTS, "auto");
    if (!hidapi)
        SDL_SetHint(SDL_HINT_JOYSTICK_HIDAPI, "0");
    if (!SDL_Init(SDL_INIT_GAMEPAD)) {
        if (err)
            *err = QString::fromUtf8(SDL_GetError());
        return false;
    }
    m_started = true;
    m_watch = new QFileSystemWatcher(this);
    m_watch->addPath(QStringLiteral("/dev/input"));
    connect(m_watch, &QFileSystemWatcher::directoryChanged, this, &SdlReader::burst);
    burst();   // the pads already there come as "added" events
    return true;
}

void SdlReader::setInterval(int ms)
{
    m_interval = qMax(1, ms);
    schedule();
}

void SdlReader::setIdleInterval(int ms)
{
    m_idleInterval = qMax(0, ms);
    schedule();
}

PadDevice SdlReader::device(quint32 id) const
{
    auto *pad = static_cast<SDL_Gamepad *>(m_pads.value(id));
    PadDevice d;
    if (!pad)
        return d;
    d.id = id;
    d.name = QString::fromUtf8(SDL_GetGamepadName(pad));
    d.vendor = SDL_GetGamepadVendor(pad);
    d.product = SDL_GetGamepadProduct(pad);
    d.path = QString::fromUtf8(SDL_GetGamepadPath(pad));
    d.serial = QString::fromUtf8(SDL_GetGamepadSerial(pad));
    return d;
}

QList<PadDevice> SdlReader::devices() const
{
    QList<PadDevice> out;
    for (auto it = m_pads.constBegin(); it != m_pads.constEnd(); ++it)
        out << device(it.key());
    return out;
}

void SdlReader::burst()
{
    m_burst = kHotplugPumps;
    schedule();
}

void SdlReader::schedule()
{
    if (!m_started)
        return;
    int interval = -1;
    if (!m_pads.isEmpty()) {
        const bool idle = m_idleInterval > m_interval && m_touched.isValid() && m_touched.elapsed() >= kIdleAfterMs;
        interval = idle ? m_idleInterval : m_interval;
    }
    else if (m_burst > 0)
        interval = kHotplugMs;
    if (interval < 0) {
        m_timer->stop();
    } else if (!m_timer->isActive() || m_timer->interval() != interval) {
        m_timer->start(interval);
    }
}

void SdlReader::pump()
{
    if (m_burst > 0)
        --m_burst;
    bool pressed = false;
    SDL_Event ev;
    while (SDL_PollEvent(&ev)) {
        switch (ev.type) {
        case SDL_EVENT_GAMEPAD_ADDED:
            add(ev.gdevice.which);
            break;
        case SDL_EVENT_GAMEPAD_REMOVED:
            remove(ev.gdevice.which);
            break;
        case SDL_EVENT_GAMEPAD_BUTTON_DOWN:
        case SDL_EVENT_GAMEPAD_BUTTON_UP: {
            if (ev.gbutton.which != m_labelsFor)
                setLabels(ev.gbutton.which);
            pressed = true;
            const int b = toButton(ev.gbutton.button);
            if (b >= 0 && m_pads.contains(ev.gbutton.which)) {
                Q_EMIT padButton(ev.gbutton.which, b, ev.gbutton.down);
                send(m_merge.button(ev.gbutton.which, b, ev.gbutton.down));
            }
            break;
        }
        case SDL_EVENT_GAMEPAD_AXIS_MOTION: {
            const int a = toAxis(ev.gaxis.axis);
            const double v = qBound(-1.0, ev.gaxis.value / 32767.0, 1.0);
            if (a >= 0 && m_pads.contains(ev.gaxis.which)) {
                Q_EMIT padAxis(ev.gaxis.which, a, v);
                send(m_merge.axis(ev.gaxis.which, a, v));
            }
            break;
        }
        default:
            break;
        }
    }
    // A stick's jitter around rest does not keep it awake.
    if (pressed || !m_merge.atRest() || !m_touched.isValid())
        m_touched.start();
    schedule();
}

void SdlReader::add(quint32 id)
{
    if (m_pads.contains(id))
        return;
    if (SDL_GetGamepadVendorForID(id) == kVirtualPadVendor && SDL_GetGamepadProductForID(id) == kVirtualPadProduct
        && SDL_GetGamepadProductVersionForID(id) == kVirtualPadVersion)
        return;
    SDL_Gamepad *pad = SDL_OpenGamepad(id);
    if (!pad)
        return;
    const bool first = m_pads.isEmpty();
    m_pads.insert(id, pad);
    m_touched.start();
    setLabels(id);
    Q_EMIT added(device(id));
    if (first)
        Q_EMIT connectedChanged();
}

void SdlReader::remove(quint32 id)
{
    void *pad = m_pads.take(id);
    if (!pad)
        return;
    SDL_CloseGamepad(static_cast<SDL_Gamepad *>(pad));
    send(m_merge.remove(id));
    Q_EMIT removed(id);
    if (m_pads.isEmpty()) {
        Q_EMIT reset();
        m_labelsFor = 0;
        m_labels.clear();
        Q_EMIT labelsChanged();
        Q_EMIT connectedChanged();
    } else if (id == m_labelsFor) {
        setLabels(m_pads.constBegin().key());
    }
}

void SdlReader::send(const QList<PadMerge::Change> &changes)
{
    for (const PadMerge::Change &c : changes) {
        if (c.isAxis)
            Q_EMIT axis(c.code, c.value);
        else
            Q_EMIT button(c.code, c.value != 0);
    }
}

void SdlReader::setLabels(quint32 id)
{
    auto *pad = static_cast<SDL_Gamepad *>(m_pads.value(id));
    if (!pad)
        return;
    m_labelsFor = id;
    const QVariantMap l = labelsForType(SDL_GetGamepadType(pad));
    if (l != m_labels) {
        m_labels = l;
        Q_EMIT labelsChanged();
    }
}

} // namespace tb::pad
