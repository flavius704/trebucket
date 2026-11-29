// SPDX-License-Identifier: EUPL-1.2
#include "volumekeys.h"

#include <QCoreApplication>
#include <QDBusArgument>
#include <QDBusMessage>
#include <QDBusMetaType>
#include <QDBusObjectPath>
#include <QDBusPendingCallWatcher>
#include <QDBusPendingReply>
#include <QDBusVariant>
#include <QDir>
#include <QFile>
#include <QFileSystemWatcher>
#include <QGuiApplication>
#include <QSet>
#include <QSocketNotifier>
#include <QTimer>

#include <cerrno>
#include <cstdio>
#include <fcntl.h>
#include <linux/input.h>
#include <sys/ioctl.h>
#include <unistd.h>
#include <utility>

#ifdef TREBUCKET_HAVE_X11
#include <X11/Xlib.h>
#include <X11/keysym.h>
#include <xcb/xcb.h>
#endif

// The portal's a(sa{sv}): a shortcut's id and its properties.
namespace {
struct PortalShortcut {
    QString id;
    QVariantMap props;
};
} // namespace
Q_DECLARE_METATYPE(PortalShortcut)

namespace {
QDBusArgument &operator<<(QDBusArgument &a, const PortalShortcut &s)
{
    a.beginStructure();
    a << s.id << s.props;
    a.endStructure();
    return a;
}
const QDBusArgument &operator>>(const QDBusArgument &a, PortalShortcut &s)
{
    a.beginStructure();
    a >> s.id >> s.props;
    a.endStructure();
    return a;
}
} // namespace

namespace tb {

namespace {

const QString kPortal = QStringLiteral("org.freedesktop.portal.Desktop");
const QString kPortalPath = QStringLiteral("/org/freedesktop/portal/desktop");
const QString kShortcuts = QStringLiteral("org.freedesktop.portal.GlobalShortcuts");
const QString kRequest = QStringLiteral("org.freedesktop.portal.Request");

// After /dev/input changes, udev needs a moment to give the node its owner
// and ACL.
constexpr int kRescanMs = 1500;

bool testBit(const unsigned long *bits, int bit)
{
    constexpr int per = int(sizeof(unsigned long) * 8);
    return (bits[bit / per] >> (bit % per)) & 1UL;
}

} // namespace

VolumeKeys::VolumeKeys(QObject *parent)
    : QObject(parent), m_bus(QStringLiteral("trebucket-volumekeys"))
{
}

VolumeKeys::~VolumeKeys()
{
    stopX11();
    for (auto it = m_devices.begin(); it != m_devices.end(); ++it) {
        delete it->notifier;
        if (it.key() >= 0 && !it->path.isEmpty())
            ::close(it.key());
    }
    if (m_bus.isConnected())
        QDBusConnection::disconnectFromBus(m_bus.name());
}

void VolumeKeys::setMode(const QString &mode, const QString &problem)
{
    if (mode == m_mode && problem == m_problem)
        return;
    m_mode = mode;
    m_problem = problem;
    Q_EMIT modeChanged();
}

void VolumeKeys::start()
{
    const QString platform = QGuiApplication::platformName();
    if (platform == QLatin1String("xcb")) {
        if (startX11())
            return;
        if (!startEvdev())
            setMode(QString(), QStringLiteral("another program holds Ctrl+Alt+Up/Down/M, and the keyboards in "
                                              "/dev/input cannot be read"));
        return;
    }
    if (platform.startsWith(QLatin1String("wayland"))) {
        startPortal();
        return;
    }
}

// --- X11 -------------------------------------------------------------------

#ifdef TREBUCKET_HAVE_X11
namespace {
bool g_grabFailed = false;
int grabError(Display *, XErrorEvent *e)
{
    if (e->error_code == BadAccess)
        g_grabFailed = true;
    return 0;
}
// NumLock and CapsLock must not stop the keys: grab with each.
const unsigned kLockVariants[] = {0, LockMask, Mod2Mask, LockMask | Mod2Mask};
} // namespace
#endif

bool VolumeKeys::startX11()
{
#ifdef TREBUCKET_HAVE_X11
    auto *x11 = qGuiApp->nativeInterface<QNativeInterface::QX11Application>();
    Display *dpy = x11 ? x11->display() : nullptr;
    if (!dpy)
        return false;
    const Window root = DefaultRootWindow(dpy);
    QList<unsigned> codes;
    for (KeySym sym : {KeySym(XK_Up), KeySym(XK_Down), KeySym(XK_m)}) {
        const KeyCode c = XKeysymToKeycode(dpy, sym);
        if (!c)
            return false;
        codes << c;
    }
    XSync(dpy, False);
    g_grabFailed = false;
    auto old = XSetErrorHandler(grabError);
    for (unsigned c : codes)
        for (unsigned lock : kLockVariants)
            XGrabKey(dpy, int(c), ControlMask | Mod1Mask | lock, root, True, GrabModeAsync, GrabModeAsync);
    XSync(dpy, False);
    XSetErrorHandler(old);
    m_x11Codes = codes;
    m_x11Root = unsigned(root);
    m_x11 = true;
    if (g_grabFailed) {
        stopX11();
        return false;
    }
    QCoreApplication::instance()->installNativeEventFilter(this);
    setMode(QStringLiteral("x11"));
    return true;
#else
    return false;
#endif
}

void VolumeKeys::stopX11()
{
#ifdef TREBUCKET_HAVE_X11
    if (!m_x11)
        return;
    m_x11 = false;
    QCoreApplication::instance()->removeNativeEventFilter(this);
    auto *x11 = qGuiApp ? qGuiApp->nativeInterface<QNativeInterface::QX11Application>() : nullptr;
    if (Display *dpy = x11 ? x11->display() : nullptr) {
        for (unsigned c : std::as_const(m_x11Codes))
            for (unsigned lock : kLockVariants)
                XUngrabKey(dpy, int(c), ControlMask | Mod1Mask | lock, Window(m_x11Root));
        XFlush(dpy);
    }
#endif
}

bool VolumeKeys::nativeEventFilter(const QByteArray &type, void *message, qintptr *result)
{
#ifdef TREBUCKET_HAVE_X11
    if (!m_x11 || type != "xcb_generic_event_t")
        return false;
    auto *ev = static_cast<xcb_generic_event_t *>(message);
    const int kind = ev->response_type & ~0x80;
    if (kind != XCB_KEY_PRESS && kind != XCB_KEY_RELEASE)
        return false;
    auto *k = reinterpret_cast<xcb_key_press_event_t *>(ev);
    if (k->event != m_x11Root || (k->state & (ControlMask | Mod1Mask)) != (ControlMask | Mod1Mask))
        return false;
    const qsizetype i = m_x11Codes.indexOf(k->detail);
    if (i < 0)
        return false;
    if (kind == XCB_KEY_PRESS)
        Q_EMIT pressed(i == 0 ? QStringLiteral("up") : i == 1 ? QStringLiteral("down") : QStringLiteral("mute"));
    if (result)
        *result = 0;
    return true;
#else
    return false;
#endif
}

// --- the GlobalShortcuts portal --------------------------------------------

// Its own bus connection: the portal tells apps apart by connection, and
// the Registry call naming the app has to be that connection's first.
void VolumeKeys::startPortal()
{
    qDBusRegisterMetaType<PortalShortcut>();
    qDBusRegisterMetaType<QList<PortalShortcut>>();
    m_bus = QDBusConnection::connectToBus(QDBusConnection::SessionBus, QStringLiteral("trebucket-volumekeys"));
    if (!m_bus.isConnected()) {
        portalFailed(QStringLiteral("no D-Bus session bus"));
        return;
    }
    m_bus.connect(kPortal, kPortalPath, kShortcuts, QStringLiteral("Activated"), this,
                  SLOT(onPortalActivated(QDBusMessage)));
    m_bus.connect(kPortal, kPortalPath, kShortcuts, QStringLiteral("ShortcutsChanged"), this,
                  SLOT(onPortalShortcutsChanged(QDBusMessage)));

    QDBusMessage reg = QDBusMessage::createMethodCall(kPortal, kPortalPath, QStringLiteral("org.freedesktop.host.portal.Registry"),
                                                      QStringLiteral("Register"));
    reg << QGuiApplication::desktopFileName() << QVariantMap();
    auto *w = new QDBusPendingCallWatcher(m_bus.asyncCall(reg, 5000), this);
    connect(w, &QDBusPendingCallWatcher::finished, this, [this](QDBusPendingCallWatcher *w) {
        w->deleteLater();   // an older portal has no Registry: go on all the same
        QDBusMessage get = QDBusMessage::createMethodCall(kPortal, kPortalPath, QStringLiteral("org.freedesktop.DBus.Properties"),
                                                          QStringLiteral("Get"));
        get << kShortcuts << QStringLiteral("version");
        auto *v = new QDBusPendingCallWatcher(m_bus.asyncCall(get, 5000), this);
        connect(v, &QDBusPendingCallWatcher::finished, this, [this](QDBusPendingCallWatcher *v) {
            v->deleteLater();
            if (v->isError()) {
                portalFailed(QStringLiteral("no GlobalShortcuts portal"));
                return;
            }
            const QString token = QStringLiteral("trebucket_s%1").arg(++m_token);
            portalCall(QStringLiteral("CreateSession"),
                       {QVariantMap{{QStringLiteral("handle_token"), QStringLiteral("trebucket_r%1").arg(m_token)},
                                    {QStringLiteral("session_handle_token"), token}}},
                       QStringLiteral("trebucket_r%1").arg(m_token), [this](uint response, const QVariantMap &results) {
                           const QVariant h = results.value(QStringLiteral("session_handle"));
                           m_session = h.canConvert<QDBusObjectPath>() ? h.value<QDBusObjectPath>().path() : h.toString();
                           if (response != 0 || m_session.isEmpty()) {
                               portalFailed(QStringLiteral("the GlobalShortcuts portal gave no session"));
                               return;
                           }
                           bindShortcuts();
                       });
        });
    });
}

// Calls a portal method that answers through a Request object's Response
// signal; its path is known ahead from the token, so the answer cannot be
// missed.
void VolumeKeys::portalCall(const QString &method, const QList<QVariant> &args, const QString &token,
                            std::function<void(uint, const QVariantMap &)> done)
{
    QString sender = m_bus.baseService().mid(1);
    sender.replace(QLatin1Char('.'), QLatin1Char('_'));
    const QString path = kPortalPath + QStringLiteral("/request/") + sender + QLatin1Char('/') + token;
    m_requests.insert(path, std::move(done));
    m_bus.connect(kPortal, path, kRequest, QStringLiteral("Response"), this, SLOT(onPortalResponse(QDBusMessage)));
    QDBusMessage call = QDBusMessage::createMethodCall(kPortal, kPortalPath, kShortcuts, method);
    call.setArguments(args);
    auto *w = new QDBusPendingCallWatcher(m_bus.asyncCall(call, 10000), this);
    connect(w, &QDBusPendingCallWatcher::finished, this, [this, path, method](QDBusPendingCallWatcher *w) {
        w->deleteLater();
        if (!w->isError())
            return;
        m_bus.disconnect(kPortal, path, kRequest, QStringLiteral("Response"), this, SLOT(onPortalResponse(QDBusMessage)));
        if (m_requests.remove(path))
            portalFailed(QStringLiteral("the GlobalShortcuts portal refused %1: %2").arg(method, w->error().message()));
    });
}

void VolumeKeys::onPortalResponse(const QDBusMessage &msg)
{
    const QString path = msg.path();
    m_bus.disconnect(kPortal, path, kRequest, QStringLiteral("Response"), this, SLOT(onPortalResponse(QDBusMessage)));
    const auto done = m_requests.take(path);
    if (!done)
        return;
    const QList<QVariant> a = msg.arguments();
    const uint response = a.value(0).toUInt();
    QVariantMap results;
    if (a.size() > 1)
        qvariant_cast<QDBusArgument>(a.at(1)) >> results;
    done(response, results);
}

void VolumeKeys::bindShortcuts()
{
    auto shortcut = [](const QString &id, const QString &what, const QString &trigger) {
        return PortalShortcut{id, {{QStringLiteral("description"), what}, {QStringLiteral("preferred_trigger"), trigger}}};
    };
    const QList<PortalShortcut> list{
        shortcut(QStringLiteral("volume-up"), QStringLiteral("Volume up"), QStringLiteral("CTRL+ALT+Up")),
        shortcut(QStringLiteral("volume-down"), QStringLiteral("Volume down"), QStringLiteral("CTRL+ALT+Down")),
        shortcut(QStringLiteral("volume-mute"), QStringLiteral("Mute"), QStringLiteral("CTRL+ALT+m")),
    };
    const QString token = QStringLiteral("trebucket_r%1").arg(++m_token);
    portalCall(QStringLiteral("BindShortcuts"),
               {QVariant::fromValue(QDBusObjectPath(m_session)), QVariant::fromValue(list), QString(),
                QVariantMap{{QStringLiteral("handle_token"), token}}},
               token, [this](uint response, const QVariantMap &results) {
                   if (response != 0) {
                       portalFailed(QStringLiteral("the volume shortcuts were not accepted"));
                       return;
                   }
                   portalAssigned(results.value(QStringLiteral("shortcuts")));
               });
}

// The portal may take the shortcuts without giving them a key (KDE keeps
// the wanted keys as defaults until they are assigned in its settings):
// then the keyboards are read instead, if they can be, and the session is
// closed so the two never both fire. Otherwise the portal it is, with a
// hint, and ShortcutsChanged tells when the keys come.
void VolumeKeys::portalAssigned(const QVariant &shortcuts)
{
    QList<PortalShortcut> list;
    if (shortcuts.canConvert<QDBusArgument>())
        qvariant_cast<QDBusArgument>(shortcuts) >> list;
    int keyed = 0;
    for (const PortalShortcut &s : std::as_const(list))
        keyed += !s.props.value(QStringLiteral("trigger_description")).toString().isEmpty();
    if (keyed >= 3) {
        setMode(QStringLiteral("portal"));
        return;
    }
    if (m_mode == QLatin1String("portal") || m_mode.isEmpty()) {
        if (m_mode.isEmpty() && startEvdev()) {
            QDBusMessage close = QDBusMessage::createMethodCall(kPortal, m_session, QStringLiteral("org.freedesktop.portal.Session"),
                                                                QStringLiteral("Close"));
            m_bus.asyncCall(close);
            m_session.clear();
            return;
        }
        setMode(QStringLiteral("portal"),
                QStringLiteral("the desktop has not given trebucket Ctrl+Alt+Up/Down/M yet; assign them in its "
                               "shortcut settings (listed under trebucket)"));
    }
}

void VolumeKeys::onPortalShortcutsChanged(const QDBusMessage &msg)
{
    const QList<QVariant> a = msg.arguments();
    if (a.size() < 2 || m_session.isEmpty() || a.at(0).value<QDBusObjectPath>().path() != m_session)
        return;
    portalAssigned(a.at(1));
}

void VolumeKeys::onPortalActivated(const QDBusMessage &msg)
{
    const QList<QVariant> a = msg.arguments();
    if (a.size() < 2 || a.at(0).value<QDBusObjectPath>().path() != m_session)
        return;
    const QString id = a.at(1).toString();
    if (id == QLatin1String("volume-up"))
        Q_EMIT pressed(QStringLiteral("up"));
    else if (id == QLatin1String("volume-down"))
        Q_EMIT pressed(QStringLiteral("down"));
    else if (id == QLatin1String("volume-mute"))
        Q_EMIT pressed(QStringLiteral("mute"));
}

void VolumeKeys::portalFailed(const QString &why)
{
    if (m_mode == QLatin1String("portal") || m_mode == QLatin1String("evdev"))
        return;
    if (!startEvdev())
        setMode(QString(), why + QStringLiteral(", and the keyboards in /dev/input cannot be read"));
}

// --- evdev -----------------------------------------------------------------

bool VolumeKeys::startEvdev()
{
    if (!m_watcher) {
        m_watcher = new QFileSystemWatcher(this);
        m_watcher->addPath(QStringLiteral("/dev/input"));
        m_rescan = new QTimer(this);
        m_rescan->setSingleShot(true);
        m_rescan->setInterval(kRescanMs);
        connect(m_rescan, &QTimer::timeout, this, &VolumeKeys::scanEvdev);
        connect(m_watcher, &QFileSystemWatcher::directoryChanged, m_rescan, qOverload<>(&QTimer::start));
    }
    scanEvdev();
    return m_mode == QLatin1String("evdev");
}

// Opens the keyboards not open yet: devices with arrows, M and Ctrl.
void VolumeKeys::scanEvdev()
{
    QSet<QString> open;
    for (const Device &d : std::as_const(m_devices))
        open.insert(d.path);
    const QStringList nodes = QDir(QStringLiteral("/dev/input")).entryList({QStringLiteral("event*")}, QDir::System);
    for (const QString &n : nodes) {
        const QString path = QStringLiteral("/dev/input/") + n;
        if (open.contains(path))
            continue;
        const int fd = ::open(QFile::encodeName(path).constData(), O_RDONLY | O_NONBLOCK | O_CLOEXEC);
        if (fd < 0)
            continue;
        unsigned long keys[(KEY_MAX + 1) / (8 * sizeof(unsigned long)) + 1] = {};
        if (::ioctl(fd, EVIOCGBIT(EV_KEY, sizeof keys), keys) < 0 || !testBit(keys, KEY_UP) || !testBit(keys, KEY_DOWN)
            || !testBit(keys, KEY_M) || !(testBit(keys, KEY_LEFTCTRL) || testBit(keys, KEY_RIGHTCTRL))) {
            ::close(fd);
            continue;
        }
        Device d;
        d.path = path;
        d.notifier = new QSocketNotifier(fd, QSocketNotifier::Read, this);
        connect(d.notifier, &QSocketNotifier::activated, this, [this, fd] { readEvdev(fd); });
        m_devices.insert(fd, d);
    }
    if (!m_devices.isEmpty())
        setMode(QStringLiteral("evdev"));
    else if (m_mode == QLatin1String("evdev"))
        setMode(QString(), QStringLiteral("no keyboard in /dev/input can be read"));
}

void VolumeKeys::readEvdev(int fd)
{
    input_event ev[64];
    for (;;) {
        const ssize_t n = ::read(fd, ev, sizeof ev);
        if (n < 0) {
            if (errno == EINTR)
                continue;
            if (errno != EAGAIN)
                closeEvdev(fd);   // ENODEV: unplugged
            return;
        }
        if (n == 0) {
            closeEvdev(fd);
            return;
        }
        for (size_t i = 0; i < size_t(n) / sizeof(input_event); ++i)
            if (ev[i].type == EV_KEY)
                evdevKey(fd, ev[i].code, ev[i].value);
    }
}

void VolumeKeys::closeEvdev(int fd)
{
    const auto it = m_devices.find(fd);
    if (it == m_devices.end())
        return;
    // Called from the notifier's own signal: it goes once that returns.
    it->notifier->setEnabled(false);
    it->notifier->deleteLater();
    ::close(fd);
    m_devices.erase(it);
    if (m_devices.isEmpty() && m_mode == QLatin1String("evdev"))
        setMode(QString(), QStringLiteral("no keyboard in /dev/input can be read"));
}

// value: 1 pressed, 2 held (repeats), 0 let go. Each keyboard has its own
// Ctrl and Alt.
void VolumeKeys::evdevKey(int device, int code, int value)
{
    Device &d = m_devices[device];
    const bool down = value != 0;
    switch (code) {
    case KEY_LEFTCTRL: d.ctrl[0] = down; return;
    case KEY_RIGHTCTRL: d.ctrl[1] = down; return;
    case KEY_LEFTALT: d.alt[0] = down; return;
    case KEY_RIGHTALT: d.alt[1] = down; return;
    default: break;
    }
    if (!down || !(d.ctrl[0] || d.ctrl[1]) || !(d.alt[0] || d.alt[1]))
        return;
    if (code == KEY_UP)
        Q_EMIT pressed(QStringLiteral("up"));
    else if (code == KEY_DOWN)
        Q_EMIT pressed(QStringLiteral("down"));
    else if (code == KEY_M && value == 1)
        Q_EMIT pressed(QStringLiteral("mute"));
}

} // namespace tb
