// SPDX-License-Identifier: EUPL-1.2
#include "uinput.h"

#include <cerrno>
#include <cstdio>
#include <cstring>
#include <fcntl.h>
#include <linux/uinput.h>
#include <sys/ioctl.h>
#include <unistd.h>

namespace tb::pad {

namespace {

QString errnoText() { return QString::fromLocal8Bit(strerror(errno)); }

bool isMouseCode(int code) { return code >= BTN_MOUSE && code < BTN_JOYSTICK; }

int create(const char *name, quint16 product, bool mouse, QString *err)
{
    const int fd = ::open("/dev/uinput", O_WRONLY | O_NONBLOCK | O_CLOEXEC);
    if (fd < 0) {
        *err = QStringLiteral("/dev/uinput: %1").arg(errnoText());
        return -1;
    }
    bool ok = ioctl(fd, UI_SET_EVBIT, EV_KEY) == 0;
    if (mouse) {
        for (int c = BTN_LEFT; c <= BTN_TASK; ++c)
            ok = ok && ioctl(fd, UI_SET_KEYBIT, c) == 0;
        ok = ok && ioctl(fd, UI_SET_EVBIT, EV_REL) == 0;
        for (int r : {REL_X, REL_Y, REL_WHEEL, REL_HWHEEL})
            ok = ok && ioctl(fd, UI_SET_RELBIT, r) == 0;
    } else {
        // Every ordinary key; no BTN_* so nothing takes it for a pad.
        for (int c = KEY_ESC; c <= KEY_MICMUTE; ++c)
            ok = ok && ioctl(fd, UI_SET_KEYBIT, c) == 0;
    }
    struct uinput_setup us;
    std::memset(&us, 0, sizeof(us));
    us.id.bustype = BUS_VIRTUAL;
    us.id.vendor = 0x7462;   // "tb"
    us.id.product = product;
    us.id.version = 1;
    std::strncpy(us.name, name, UINPUT_MAX_NAME_SIZE - 1);
    ok = ok && ioctl(fd, UI_DEV_SETUP, &us) == 0 && ioctl(fd, UI_DEV_CREATE) == 0;
    if (!ok) {
        *err = QStringLiteral("cannot create the %1 device: %2").arg(QString::fromLatin1(name), errnoText());
        ::close(fd);
        return -1;
    }
    return fd;
}

void writeEvent(int fd, int type, int code, int value)
{
    if (fd < 0)
        return;
    struct input_event ev;
    std::memset(&ev, 0, sizeof(ev));
    ev.type = quint16(type);
    ev.code = quint16(code);
    ev.value = value;
    // A full kernel buffer drops the event; there is nothing better to do.
    [[maybe_unused]] const ssize_t n = ::write(fd, &ev, sizeof(ev));
}

void destroy(int &fd)
{
    if (fd < 0)
        return;
    ioctl(fd, UI_DEV_DESTROY);
    ::close(fd);
    fd = -1;
}

} // namespace

UinputSink::~UinputSink() { close(); }

VirtualPad::~VirtualPad() { close(); }

bool VirtualPad::open(int player, QString *err)
{
    close();
    const int fd = ::open("/dev/uinput", O_WRONLY | O_NONBLOCK | O_CLOEXEC);
    if (fd < 0) {
        *err = QStringLiteral("/dev/uinput: %1").arg(errnoText());
        return false;
    }
    bool ok = ioctl(fd, UI_SET_EVBIT, EV_KEY) == 0 && ioctl(fd, UI_SET_EVBIT, EV_ABS) == 0;
    // What xpad gives an Xbox 360 pad, which is what SDL's mapping for it
    // and Wine expect.
    for (int c : {BTN_A, BTN_B, BTN_X, BTN_Y, BTN_TL, BTN_TR, BTN_SELECT, BTN_START, BTN_MODE, BTN_THUMBL, BTN_THUMBR})
        ok = ok && ioctl(fd, UI_SET_KEYBIT, c) == 0;
    const auto abs = [&](int code, int min, int max, int fuzz, int flat) {
        struct uinput_abs_setup a;
        std::memset(&a, 0, sizeof(a));
        a.code = quint16(code);
        a.absinfo.minimum = min;
        a.absinfo.maximum = max;
        a.absinfo.fuzz = fuzz;
        a.absinfo.flat = flat;
        ok = ok && ioctl(fd, UI_SET_ABSBIT, code) == 0 && ioctl(fd, UI_ABS_SETUP, &a) == 0;
    };
    for (int c : {ABS_X, ABS_Y, ABS_RX, ABS_RY})
        abs(c, -32768, 32767, 16, 128);
    for (int c : {ABS_Z, ABS_RZ})
        abs(c, 0, 255, 0, 0);
    for (int c : {ABS_HAT0X, ABS_HAT0Y})
        abs(c, -1, 1, 0, 0);
    struct uinput_setup us;
    std::memset(&us, 0, sizeof(us));
    us.id.bustype = BUS_USB;
    us.id.vendor = kVirtualPadVendor;
    us.id.product = kVirtualPadProduct;
    us.id.version = kVirtualPadVersion;
    std::snprintf(us.name, UINPUT_MAX_NAME_SIZE, "trebucket pad %d", player);
    ok = ok && ioctl(fd, UI_DEV_SETUP, &us) == 0 && ioctl(fd, UI_DEV_CREATE) == 0;
    if (!ok) {
        *err = QStringLiteral("cannot create a virtual pad: %1").arg(errnoText());
        ::close(fd);
        return false;
    }
    m_fd = fd;
    return true;
}

void VirtualPad::close()
{
    destroy(m_fd);
    m_up = m_down = m_left = m_right = false;
    m_held.clear();
}

void VirtualPad::button(Button b, bool down)
{
    if (m_fd < 0)
        return;
    int code = -1;
    switch (b) {
    case South: code = BTN_A; break;
    case East: code = BTN_B; break;
    case West: code = BTN_X; break;
    case North: code = BTN_Y; break;
    case L1: code = BTN_TL; break;
    case R1: code = BTN_TR; break;
    case L3: code = BTN_THUMBL; break;
    case R3: code = BTN_THUMBR; break;
    case Select: code = BTN_SELECT; break;
    case Start: code = BTN_START; break;
    case Up: m_up = down; hat(); return;
    case Down: m_down = down; hat(); return;
    case Left: m_left = down; hat(); return;
    case Right: m_right = down; hat(); return;
    default: return;    // the triggers are axes, PS is the kiosk's
    }
    m_held.removeAll(code);
    if (down)
        m_held << code;
    writeEvent(m_fd, EV_KEY, code, down ? 1 : 0);
}

void VirtualPad::hat()
{
    writeEvent(m_fd, EV_ABS, ABS_HAT0X, int(m_right) - int(m_left));
    writeEvent(m_fd, EV_ABS, ABS_HAT0Y, int(m_down) - int(m_up));
}

void VirtualPad::axis(Axis a, double value)
{
    if (m_fd < 0)
        return;
    switch (a) {
    case LeftX: writeEvent(m_fd, EV_ABS, ABS_X, qRound(value * 32767)); break;
    case LeftY: writeEvent(m_fd, EV_ABS, ABS_Y, qRound(value * 32767)); break;
    case RightX: writeEvent(m_fd, EV_ABS, ABS_RX, qRound(value * 32767)); break;
    case RightY: writeEvent(m_fd, EV_ABS, ABS_RY, qRound(value * 32767)); break;
    case TriggerL: writeEvent(m_fd, EV_ABS, ABS_Z, qRound(value * 255)); break;
    case TriggerR: writeEvent(m_fd, EV_ABS, ABS_RZ, qRound(value * 255)); break;
    default: break;
    }
}

void VirtualPad::sync()
{
    if (m_fd >= 0)
        writeEvent(m_fd, EV_SYN, SYN_REPORT, 0);
}

void VirtualPad::release()
{
    if (m_fd < 0)
        return;
    for (int code : std::as_const(m_held))
        writeEvent(m_fd, EV_KEY, code, 0);
    m_held.clear();
    m_up = m_down = m_left = m_right = false;
    hat();
    for (Axis a : {LeftX, LeftY, RightX, RightY, TriggerL, TriggerR})
        axis(a, 0);
    sync();
}

QString UinputSink::problem()
{
    if (::access("/dev/uinput", F_OK) != 0)
        return QStringLiteral("/dev/uinput does not exist (a kernel without CONFIG_INPUT_UINPUT, or the uinput "
                              "module is not loaded)");
    if (::access("/dev/uinput", W_OK) != 0)
        return QStringLiteral("no write access to /dev/uinput (install the udev rule: "
                              "share/trebucket/udev/install-gamepad-rules.sh)");
    return {};
}

bool UinputSink::open(QString *err)
{
    close();
    m_kbd = create("trebucket keyboard", 1, false, err);
    if (m_kbd < 0)
        return false;
    m_mouse = create("trebucket mouse", 2, true, err);
    if (m_mouse < 0) {
        destroy(m_kbd);
        return false;
    }
    return true;
}

void UinputSink::close()
{
    destroy(m_kbd);
    destroy(m_mouse);
    m_kbdDirty = m_mouseDirty = false;
}

void UinputSink::emitEvent(int fd, int type, int code, int value) { writeEvent(fd, type, code, value); }

void UinputSink::key(int code, bool down)
{
    if (isMouseCode(code)) {
        emitEvent(m_mouse, EV_KEY, code, down ? 1 : 0);
        m_mouseDirty = true;
    } else {
        emitEvent(m_kbd, EV_KEY, code, down ? 1 : 0);
        m_kbdDirty = true;
    }
}

void UinputSink::move(int dx, int dy)
{
    if (dx)
        emitEvent(m_mouse, EV_REL, REL_X, dx);
    if (dy)
        emitEvent(m_mouse, EV_REL, REL_Y, dy);
    m_mouseDirty = true;
}

void UinputSink::wheel(int vertical, int horizontal)
{
    if (vertical)
        emitEvent(m_mouse, EV_REL, REL_WHEEL, vertical);
    if (horizontal)
        emitEvent(m_mouse, EV_REL, REL_HWHEEL, horizontal);
    m_mouseDirty = true;
}

void UinputSink::sync()
{
    if (m_kbdDirty)
        emitEvent(m_kbd, EV_SYN, SYN_REPORT, 0);
    if (m_mouseDirty)
        emitEvent(m_mouse, EV_SYN, SYN_REPORT, 0);
    m_kbdDirty = m_mouseDirty = false;
}

} // namespace tb::pad
