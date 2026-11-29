// SPDX-License-Identifier: EUPL-1.2
#include "quitkeys.h"

#include "padmap.h"

#include <cerrno>
#include <cstring>
#include <fcntl.h>
#include <linux/uinput.h>
#include <sys/ioctl.h>
#include <time.h>
#include <unistd.h>

namespace tb {

namespace {

void sleepMs(int ms)
{
    struct timespec ts{ms / 1000, (ms % 1000) * 1000L * 1000L};
    while (nanosleep(&ts, &ts) != 0 && errno == EINTR) {
    }
}

} // namespace

QList<QList<int>> parseQuitKeys(const QStringList &keys, QString *err)
{
    QList<QList<int>> out;
    for (const QString &k : keys) {
        QString e;
        const QList<int> codes = pad::parseCombo(k, &e);
        if (codes.isEmpty()) {
            if (err)
                *err = e;
            return {};
        }
        for (int c : codes)
            if (c < KEY_ESC || c > KEY_MICMUTE) {
                if (err)
                    *err = QStringLiteral("'%1': only keyboard keys, not mouse buttons or the wheel").arg(k);
                return {};
            }
        out << codes;
    }
    return out;
}

QuitKeyboard::~QuitKeyboard() { close(); }

bool QuitKeyboard::open(QString *err)
{
    close();
    const int fd = ::open("/dev/uinput", O_WRONLY | O_NONBLOCK | O_CLOEXEC);
    if (fd < 0) {
        *err = QStringLiteral("/dev/uinput: %1").arg(QString::fromLocal8Bit(strerror(errno)));
        return false;
    }
    bool ok = ioctl(fd, UI_SET_EVBIT, EV_KEY) == 0;
    for (int c = KEY_ESC; c <= KEY_MICMUTE; ++c)
        ok = ok && ioctl(fd, UI_SET_KEYBIT, c) == 0;
    struct uinput_setup us;
    std::memset(&us, 0, sizeof(us));
    us.id.bustype = BUS_VIRTUAL;
    us.id.vendor = 0x7462;   // "tb", as the pad helper's devices
    us.id.product = 0x0010;
    us.id.version = 1;
    std::strncpy(us.name, "trebucket quit keys", UINPUT_MAX_NAME_SIZE - 1);
    ok = ok && ioctl(fd, UI_DEV_SETUP, &us) == 0 && ioctl(fd, UI_DEV_CREATE) == 0;
    if (!ok) {
        *err = QStringLiteral("cannot create a keyboard through /dev/uinput: %1").arg(QString::fromLocal8Bit(strerror(errno)));
        ::close(fd);
        return false;
    }
    m_fd = fd;
    return true;
}

void QuitKeyboard::close()
{
    if (m_fd < 0)
        return;
    ioctl(m_fd, UI_DEV_DESTROY);
    ::close(m_fd);
    m_fd = -1;
}

void QuitKeyboard::emitEvent(int type, int code, int value)
{
    struct input_event ev;
    std::memset(&ev, 0, sizeof(ev));
    ev.type = quint16(type);
    ev.code = quint16(code);
    ev.value = value;
    [[maybe_unused]] const ssize_t n = ::write(m_fd, &ev, sizeof(ev));
}

void QuitKeyboard::type(const QList<QList<int>> &combos)
{
    if (m_fd < 0)
        return;
    for (const QList<int> &codes : combos) {
        for (int c : codes) {
            emitEvent(EV_KEY, c, 1);
            emitEvent(EV_SYN, SYN_REPORT, 0);
            sleepMs(10);
        }
        // Long enough for programs that poll the keyboard once a frame.
        sleepMs(60);
        for (auto it = codes.crbegin(); it != codes.crend(); ++it) {
            emitEvent(EV_KEY, *it, 0);
            emitEvent(EV_SYN, SYN_REPORT, 0);
        }
        sleepMs(60);
    }
}

} // namespace tb
