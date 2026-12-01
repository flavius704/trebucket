// SPDX-License-Identifier: EUPL-1.2
// The kiosk on the offscreen platform: its model, its QML and its keys.
// Games are made with the real `trebucket` binary in private XDG dirs;
// launches run through this test binary's own `__supervise` (see main).

#include "core/convert.h"
#include "core/library.h"
#include "core/profiles.h"
#include "core/settings.h"
#include "core/supervisor.h"
#include "shared/audiooutputs.h"
#include "kiosk/bluetooth.h"
#include "kiosk/gamefilter.h"
#include "shared/gamekeys.h"
#include "kiosk/gamelist.h"
#include "kiosk/kiosk.h"
#include "kiosk/network.h"
#include "kiosk/padinput.h"
#include "shared/volume.h"
#include "kiosk/volumekeys.h"
#include "shared/sessionmanager.h"
#include "shared/frontbridge.h"
#include "shared/frontcontrol.h"
#ifdef TREBUCKET_HAVE_SDL
#include "pad/helper.h"
#endif

#include <QDBusArgument>
#include <QDBusConnection>
#include <QDBusMessage>
#include <QDBusMetaType>
#include <QDBusPendingCall>
#include <QDBusPendingCallWatcher>
#include <QDBusVariant>
#include <QDBusVirtualObject>
#include <QDir>
#include <QFile>
#include <QHostAddress>
#include <QGuiApplication>
#include <QImage>
#include <QJsonArray>
#include <QJsonDocument>
#include <QJsonObject>
#include <QPainter>
#include <QPdfWriter>
#include <QProcess>
#include <QQmlApplicationEngine>
#include <QQuickItem>
#include <QQuickWindow>
#include <QScopeGuard>
#include <QSettings>
#include <QSignalSpy>
#include <QStandardPaths>
#include <QTemporaryDir>
#include <QTest>
#include <QtEndian>

#include <algorithm>
#include <cstring>
#include <utility>
#include <fcntl.h>
#include <linux/uinput.h>
#include <sys/ioctl.h>
#include <unistd.h>

using namespace tb;

// The folders Kiosk::startingFolder() took, in order. A launch can get from
// starting to running (which clears it) inside the keyClick() that made it
// (the key events are delivered with the session's), so the tests look at
// what it took rather than at what it is afterwards.
class StartedSpy {
public:
    explicit StartedSpy(Kiosk &kiosk)
        : m_conn(QObject::connect(&kiosk, &Kiosk::startingChanged, [this, &kiosk] {
              if (!kiosk.startingFolder().isEmpty())
                  m_folders.append(kiosk.startingFolder());
          }))
    {
    }
    ~StartedSpy() { QObject::disconnect(m_conn); }
    StartedSpy(const StartedSpy &) = delete;
    StartedSpy &operator=(const StartedSpy &) = delete;
    // What started since the last call.
    QStringList take() { return std::exchange(m_folders, {}); }

private:
    QStringList m_folders;
    QMetaObject::Connection m_conn;
};

// QTest::keyClicks is for widgets only.
static void typeText(QWindow *w, const QString &text)
{
    for (const QChar c : text)
        QTest::keyClick(w, c.toLatin1());
}

// iwd's Station.GetOrderedNetworks: a(on).
struct IwdRanked {
    QDBusObjectPath path;
    qint16 signal = 0;
};
QDBusArgument &operator<<(QDBusArgument &a, const IwdRanked &r)
{
    a.beginStructure();
    a << r.path << r.signal;
    a.endStructure();
    return a;
}
const QDBusArgument &operator>>(const QDBusArgument &a, IwdRanked &r)
{
    a.beginStructure();
    a >> r.path >> r.signal;
    a.endStructure();
    return a;
}
Q_DECLARE_METATYPE(IwdRanked)

namespace {

QTemporaryDir *g_tmp = nullptr;

bool writeFile(const QString &path, const QByteArray &data, bool exec = false)
{
    QDir().mkpath(QFileInfo(path).absolutePath());
    QFile f(path);
    if (!f.open(QIODevice::WriteOnly))
        return false;
    f.write(data);
    f.close();
    if (exec)
        f.setPermissions(f.permissions() | QFile::ExeOwner | QFile::ExeUser);
    return true;
}

int trebucket(const QStringList &args)
{
    QProcess p;
    p.start(QStringLiteral(TREBUCKET_BIN), args);
    if (!p.waitForFinished(30000)) {
        p.kill();
        p.waitForFinished();
        return -1;
    }
    return p.exitStatus() == QProcess::NormalExit ? p.exitCode() : -1;
}

QString game(const char *name)
{
    return g_tmp->filePath(QStringLiteral("games/") + QLatin1String(name));
}

// TREBUCKET_KIOSK_SHOTS=<dir>: keep a picture of the kiosk at this point,
// to look the pages over.
void shot(QQuickWindow *w, const char *name)
{
    const QString dir = qEnvironmentVariable("TREBUCKET_KIOSK_SHOTS");
    if (dir.isEmpty())
        return;
    QTest::qWait(150);
    w->grabWindow().save(dir + QLatin1Char('/') + QLatin1String(name) + QStringLiteral(".png"));
}

// A gamepad as the kernel sees one: SDL takes it for an Xbox pad.
class FakePad {
public:
    FakePad()
    {
        m_fd = ::open("/dev/uinput", O_WRONLY | O_NONBLOCK);
        if (m_fd < 0)
            return;
        ioctl(m_fd, UI_SET_EVBIT, EV_KEY);
        ioctl(m_fd, UI_SET_EVBIT, EV_ABS);
        for (int b : {BTN_SOUTH, BTN_EAST, BTN_NORTH, BTN_WEST, BTN_TL, BTN_TR, BTN_SELECT, BTN_START, BTN_MODE,
                      BTN_THUMBL, BTN_THUMBR})
            ioctl(m_fd, UI_SET_KEYBIT, b);
        uinput_user_dev d{};
        std::strcpy(d.name, "Fake pad");
        d.id = {BUS_USB, 0x045e, 0x02ea, 0x0301};
        for (int a : {ABS_X, ABS_Y, ABS_RX, ABS_RY}) {
            ioctl(m_fd, UI_SET_ABSBIT, a);
            d.absmin[a] = -32768;
            d.absmax[a] = 32767;
        }
        for (int a : {ABS_Z, ABS_RZ}) {
            ioctl(m_fd, UI_SET_ABSBIT, a);
            d.absmax[a] = 1023;
        }
        for (int a : {ABS_HAT0X, ABS_HAT0Y}) {
            ioctl(m_fd, UI_SET_ABSBIT, a);
            d.absmin[a] = -1;
            d.absmax[a] = 1;
        }
        if (::write(m_fd, &d, sizeof d) != sizeof d || ioctl(m_fd, UI_DEV_CREATE) != 0) {
            ::close(m_fd);
            m_fd = -1;
        }
    }
    ~FakePad()
    {
        if (m_fd >= 0) {
            ioctl(m_fd, UI_DEV_DESTROY);
            ::close(m_fd);
        }
    }
    bool ok() const { return m_fd >= 0; }
    void send(int type, int code, int value)
    {
        input_event e{};
        e.type = quint16(type);
        e.code = quint16(code);
        e.value = value;
        (void)!::write(m_fd, &e, sizeof e);
        input_event s{};
        (void)!::write(m_fd, &s, sizeof s);
    }
    void press(int button)
    {
        send(EV_KEY, button, 1);
        QTest::qWait(60);
        send(EV_KEY, button, 0);
        QTest::qWait(60);
    }
    // SDL holds a Guide release back for 250 ms and swallows a press in
    // that time, faster than anybody taps PS twice.
    void tapGuide()
    {
        press(BTN_MODE);
        QTest::qWait(300);
    }

private:
    int m_fd = -1;
};

} // namespace

// org.bluez for the Bluetooth page, on a private dbus-daemon: hci0 with a
// connected pad, a paired headset and, while searching, two new devices.
// Pairing "Wireless Controller" asks the kiosk's agent to confirm 123456,
// "Speaker" asks it to authorize.
class FakeBluez : public QDBusVirtualObject {
public:
    QString address;
    QStringList calls;        // "Method path", as they came
    QString agentOwner;       // who registered the agent, and where
    QString agentPath;
    QProcess daemon;

    bool start()
    {
        daemon.start(QStringLiteral("dbus-daemon"),
                     {QStringLiteral("--session"), QStringLiteral("--nofork"), QStringLiteral("--nopidfile"),
                      QStringLiteral("--print-address=1")});
        if (!daemon.waitForStarted(5000))
            return false;
        while (!daemon.canReadLine())
            if (!daemon.waitForReadyRead(5000))
                return false;
        address = QString::fromUtf8(daemon.readLine()).trimmed();
        QDBusConnection c = QDBusConnection::connectToBus(address, QStringLiteral("fakebluez"));
        if (!c.isConnected() || !c.registerService(QStringLiteral("org.bluez")))
            return false;
        objects[QStringLiteral("/org/bluez/hci0")] = {
            {QStringLiteral("org.bluez.Adapter1"),
             {{QStringLiteral("Address"), QStringLiteral("00:11:22:33:44:55")},
              {QStringLiteral("Powered"), true}, {QStringLiteral("Discovering"), false}}}};
        objects[pad] = device(QStringLiteral("AA:00:00:00:00:01"), QStringLiteral("Pad One"),
                              QStringLiteral("input-gaming"), true, true);
        objects[pad][QStringLiteral("org.bluez.Battery1")] = {{QStringLiteral("Percentage"), QVariant::fromValue(uchar(80))}};
        objects[headset] = device(QStringLiteral("AA:00:00:00:00:02"), QStringLiteral("H2"),
                                  QStringLiteral("audio-headset"), true, false);
        // Nameless: not listed.
        objects[QStringLiteral("/org/bluez/hci0/dev_AA_00_00_00_00_09")] =
            device(QStringLiteral("AA:00:00:00:00:09"), QString(), QString(), false, false);
        return c.registerVirtualObject(QStringLiteral("/"), this, QDBusConnection::SubPath);
    }
    ~FakeBluez() override
    {
        QDBusConnection::disconnectFromBus(QStringLiteral("fakebluez"));
        daemon.kill();
        daemon.waitForFinished();
    }

    QString introspect(const QString &) const override { return QString(); }

    bool handleMessage(const QDBusMessage &m, const QDBusConnection &c) override
    {
        const QString path = m.path();
        const QString method = m.member();
        const QVariantList a = m.arguments();
        calls << method + QLatin1Char(' ') + path;
        if (method == QLatin1String("GetManagedObjects")) {
            BluezObjects out;
            for (auto it = objects.cbegin(); it != objects.cend(); ++it)
                out.insert(QDBusObjectPath(it.key()), it.value());
            c.send(m.createReply(QVariant::fromValue(out)));
        } else if (method == QLatin1String("RegisterAgent")) {
            agentOwner = m.service();
            agentPath = qdbus_cast<QDBusObjectPath>(a.at(0)).path();
            c.send(m.createReply());
        } else if (method == QLatin1String("UnregisterAgent")) {
            agentOwner.clear();
            c.send(m.createReply());
        } else if (method == QLatin1String("Set")) {
            const QString iface = a.at(0).toString();
            set(c, path, iface, a.at(1).toString(), qdbus_cast<QDBusVariant>(a.at(2)).variant());
            c.send(m.createReply());
        } else if (method == QLatin1String("StartDiscovery")) {
            set(c, path, QStringLiteral("org.bluez.Adapter1"), QStringLiteral("Discovering"), true);
            add(c, newPad, device(QStringLiteral("DC:0C:2D:00:00:01"), QStringLiteral("Wireless Controller"),
                                  QStringLiteral("input-gaming"), false, false));
            add(c, speaker, device(QStringLiteral("DC:0C:2D:00:00:02"), QStringLiteral("Speaker"),
                                   QStringLiteral("audio-card"), false, false));
            c.send(m.createReply());
        } else if (method == QLatin1String("StopDiscovery")) {
            set(c, path, QStringLiteral("org.bluez.Adapter1"), QStringLiteral("Discovering"), false);
            c.send(m.createReply());
        } else if (method == QLatin1String("Connect")) {
            if (path == speaker) {
                c.send(m.createErrorReply(QStringLiteral("org.bluez.Error.Failed"), QStringLiteral("Page Timeout")));
            } else {
                set(c, path, QStringLiteral("org.bluez.Device1"), QStringLiteral("Connected"), true);
                c.send(m.createReply());
            }
        } else if (method == QLatin1String("Disconnect")) {
            set(c, path, QStringLiteral("org.bluez.Device1"), QStringLiteral("Connected"), false);
            c.send(m.createReply());
        } else if (method == QLatin1String("RemoveDevice")) {
            const QString dev = qdbus_cast<QDBusObjectPath>(a.at(0)).path();
            const QStringList ifaces = objects.value(dev).keys();
            objects.remove(dev);
            QDBusMessage sig = QDBusMessage::createSignal(QStringLiteral("/"), QStringLiteral("org.freedesktop.DBus.ObjectManager"),
                                                          QStringLiteral("InterfacesRemoved"));
            sig << QVariant::fromValue(QDBusObjectPath(dev)) << ifaces;
            c.send(sig);
            c.send(m.createReply());
        } else if (method == QLatin1String("Pair")) {
            if (agentOwner.isEmpty()) {
                c.send(m.createErrorReply(QStringLiteral("org.bluez.Error.AuthenticationFailed"), QString()));
                return true;
            }
            QDBusMessage ask = QDBusMessage::createMethodCall(agentOwner, agentPath, QStringLiteral("org.bluez.Agent1"),
                                                              path == speaker ? QStringLiteral("RequestAuthorization")
                                                                              : QStringLiteral("RequestConfirmation"));
            ask << QVariant::fromValue(QDBusObjectPath(path));
            if (path != speaker)
                ask << QVariant::fromValue(uint(123456));
            auto *w = new QDBusPendingCallWatcher(c.asyncCall(ask, 60000));
            QObject::connect(w, &QDBusPendingCallWatcher::finished, w, [this, m, c, path](QDBusPendingCallWatcher *w) {
                w->deleteLater();
                QDBusConnection conn = c;
                if (w->isError()) {
                    conn.send(m.createErrorReply(QStringLiteral("org.bluez.Error.AuthenticationRejected"), QString()));
                    return;
                }
                set(conn, path, QStringLiteral("org.bluez.Device1"), QStringLiteral("Paired"), true);
                conn.send(m.createReply());
            });
        } else {
            c.send(m.createErrorReply(QStringLiteral("org.freedesktop.DBus.Error.UnknownMethod"), method));
        }
        return true;
    }

    // A call to the kiosk's agent from someone who is not BlueZ.
    QString askAsStranger()
    {
        QDBusConnection c = QDBusConnection::connectToBus(address, QStringLiteral("stranger"));
        QDBusMessage ask = QDBusMessage::createMethodCall(agentOwner, agentPath, QStringLiteral("org.bluez.Agent1"),
                                                          QStringLiteral("RequestConfirmation"));
        ask << QVariant::fromValue(QDBusObjectPath(newPad)) << QVariant::fromValue(uint(1));
        QDBusPendingCall p = c.asyncCall(ask, 5000);
        QDBusPendingCallWatcher w(p);
        QSignalSpy done(&w, &QDBusPendingCallWatcher::finished);
        done.wait(5000);
        const QString e = p.isError() ? p.error().name() : QStringLiteral("answered");
        QDBusConnection::disconnectFromBus(QStringLiteral("stranger"));
        return e;
    }

    bool has(const QString &path, const char *prop) const
    {
        return objects.value(path).value(QStringLiteral("org.bluez.Device1")).value(QLatin1String(prop)).toBool();
    }
    bool powered() const
    {
        return objects.value(QStringLiteral("/org/bluez/hci0")).value(QStringLiteral("org.bluez.Adapter1"))
            .value(QStringLiteral("Powered")).toBool();
    }

    const QString pad = QStringLiteral("/org/bluez/hci0/dev_AA_00_00_00_00_01");
    const QString headset = QStringLiteral("/org/bluez/hci0/dev_AA_00_00_00_00_02");
    const QString newPad = QStringLiteral("/org/bluez/hci0/dev_DC_0C_2D_00_00_01");
    const QString speaker = QStringLiteral("/org/bluez/hci0/dev_DC_0C_2D_00_00_02");

private:
    QMap<QString, BluezInterfaces> objects;

    static BluezInterfaces device(const QString &addr, const QString &name, const QString &icon, bool paired, bool connected)
    {
        QVariantMap d{{QStringLiteral("Address"), addr},
                      {QStringLiteral("Adapter"), QVariant::fromValue(QDBusObjectPath(QStringLiteral("/org/bluez/hci0")))},
                      {QStringLiteral("Paired"), paired}, {QStringLiteral("Connected"), connected},
                      {QStringLiteral("Trusted"), paired}};
        if (!name.isEmpty()) {
            d.insert(QStringLiteral("Name"), name);
            d.insert(QStringLiteral("Alias"), name);
        }
        if (!icon.isEmpty())
            d.insert(QStringLiteral("Icon"), icon);
        return {{QStringLiteral("org.bluez.Device1"), d}};
    }
    void add(const QDBusConnection &c, const QString &path, const BluezInterfaces &ifaces)
    {
        if (objects.contains(path))
            return;   // seen in an earlier search
        objects[path] = ifaces;
        QDBusMessage sig = QDBusMessage::createSignal(QStringLiteral("/"), QStringLiteral("org.freedesktop.DBus.ObjectManager"),
                                                      QStringLiteral("InterfacesAdded"));
        sig << QVariant::fromValue(QDBusObjectPath(path)) << QVariant::fromValue(ifaces);
        c.send(sig);
    }
    void set(const QDBusConnection &c, const QString &path, const QString &iface, const QString &name, const QVariant &v)
    {
        if (!objects.contains(path))
            return;
        objects[path][iface][name] = v;
        QDBusMessage sig = QDBusMessage::createSignal(path, QStringLiteral("org.freedesktop.DBus.Properties"),
                                                      QStringLiteral("PropertiesChanged"));
        sig << iface << QVariantMap{{name, v}} << QStringList();
        c.send(sig);
    }
};

// NetworkManager and iwd for the Network page, on a private dbus-daemon,
// whichever of the two names it owns. NetworkManager's objects at
// /org/freedesktop: wlan0 on "Home" (saved, Settings/1), which also sees
// Office (enterprise), Cafe (open), Neighbour (WPA2, passphrase `pass`) and
// a hidden one; eth0 without a cable. The secrets are kept apart from the
// settings, as NetworkManager does; activating with none or a wrong one
// asks the registered agent (with REQUEST_NEW when one was there), whose
// error ends it with reason 9. iwd's at /: wlan0 on "Home" (known), Cafe
// and Neighbour in reach, with GetDiagnostics; connecting to a WPA network
// it does not know asks its agent.
class FakeNet : public QDBusVirtualObject {
public:
    QString address;
    QStringList calls;
    QProcess daemon;
    bool wifiEnabled = true;
    bool iwdDenied = false;
    QString dnsMode = QStringLiteral("default");
    QString pass = QStringLiteral("correct horse");
    QString agent;   // the unique name that registered one
    QString agentPath;
    QMap<QString, BluezInterfaces> settings;   // Settings/N
    BluezInterfaces added;     // AddAndActivateConnection's
    BluezInterfaces updated;   // Update's
    QMap<QString, QString> signatures;   // "ipv4.dns" → its D-Bus signature, as Update sent it
    QStringList activated;     // ActivateConnection's (connection, device, access point)
    QStringList deleted;
    QStringList secretErrors;  // the agent's answers that were errors
    QMap<QString, QString> secrets;   // Settings/N → its psk
    bool iwdHomeKnown = true;

    bool start()
    {
        qDBusRegisterMetaType<BluezInterfaces>();
        qDBusRegisterMetaType<QList<uint>>();
        qDBusRegisterMetaType<QList<QList<uint>>>();
        qDBusRegisterMetaType<QList<QByteArray>>();
        qDBusRegisterMetaType<IwdRanked>();
        qDBusRegisterMetaType<QList<IwdRanked>>();
        settings[kSettings + QStringLiteral("1")] = {
            {QStringLiteral("connection"), {{QStringLiteral("id"), QStringLiteral("Home connection")},
                                            {QStringLiteral("type"), QStringLiteral("802-11-wireless")}}},
            {QStringLiteral("802-11-wireless"), {{QStringLiteral("ssid"), QByteArray("Home")}}},
            {QStringLiteral("ipv4"), {{QStringLiteral("method"), QStringLiteral("auto")},
                                      {QStringLiteral("dns"), QVariant::fromValue(QList<uint>())},
                                      {QStringLiteral("addresses"), QVariant::fromValue(kAddresses)}}},
            {QStringLiteral("ipv6"), {{QStringLiteral("method"), QStringLiteral("auto")}}},
            {QStringLiteral("802-11-wireless-security"), {{QStringLiteral("key-mgmt"), QStringLiteral("wpa-psk")},
                                                          {QStringLiteral("psk-flags"), 0u}}}};
        secrets[kSettings + QStringLiteral("1")] = pass;
        daemon.start(QStringLiteral("dbus-daemon"),
                     {QStringLiteral("--session"), QStringLiteral("--nofork"), QStringLiteral("--nopidfile"),
                      QStringLiteral("--print-address=1")});
        if (!daemon.waitForStarted(5000))
            return false;
        while (!daemon.canReadLine())
            if (!daemon.waitForReadyRead(5000))
                return false;
        address = QString::fromUtf8(daemon.readLine()).trimmed();
        QDBusConnection c = QDBusConnection::connectToBus(address, QStringLiteral("fakenet"));
        return c.isConnected() && c.registerVirtualObject(QStringLiteral("/"), this, QDBusConnection::SubPath);
    }
    ~FakeNet() override
    {
        QDBusConnection::disconnectFromBus(QStringLiteral("fakenet"));
        daemon.kill();
        daemon.waitForFinished();
    }
    bool own(const QString &service, bool on)
    {
        QDBusConnection c(QStringLiteral("fakenet"));
        return on ? c.registerService(service) : c.unregisterService(service);
    }

    inline static const QString kSettings = QStringLiteral("/org/freedesktop/NetworkManager/Settings/");
    inline static const QList<QList<uint>> kAddresses = {{0x3e00a8c0u, 24u, 0x0100a8c0u}};
    static QString iwdNet(const char *ssid, const char *type)
    {
        return QStringLiteral("/net/connman/iwd/0/4/") + QString::fromLatin1(QByteArray(ssid).toHex())
             + QLatin1Char('_') + QLatin1String(type);
    }

    QString introspect(const QString &) const override { return QString(); }

    bool handleMessage(const QDBusMessage &m, const QDBusConnection &c) override
    {
        const QString method = m.member();
        const QString p = m.path();
        const QVariantList a = m.arguments();
        calls << method + QLatin1Char(' ') + p;
        const auto ok = [&m, &c](const QVariantList &args = {}) { c.send(m.createReply(args)); };
        if (method == QLatin1String("GetManagedObjects") && p == QLatin1String("/org/freedesktop"))
            ok({QVariant::fromValue(nm())});
        else if (method == QLatin1String("GetManagedObjects") && iwdDenied)
            c.send(m.createErrorReply(QStringLiteral("org.freedesktop.DBus.Error.AccessDenied"), QStringLiteral("Rejected")));
        else if (method == QLatin1String("GetManagedObjects"))
            ok({QVariant::fromValue(iwd())});
        else if (method == QLatin1String("GetDiagnostics"))
            ok({QVariant::fromValue(QVariantMap{{QStringLiteral("RSSI"), QVariant::fromValue(qint16(-60))},
                                                {QStringLiteral("Frequency"), 2412u},
                                                {QStringLiteral("RxBitrate"), 1440u}})});
        else if (method == QLatin1String("Register") || method == QLatin1String("RegisterAgent")) {
            agent = m.service();
            agentPath = a.isEmpty() ? QString() : a.first().value<QDBusObjectPath>().path();
            ok();
        } else if (method == QLatin1String("Unregister") || method == QLatin1String("UnregisterAgent")) {
            agent.clear();
            ok();
        } else if (method == QLatin1String("GetSettings") && settings.contains(p))
            ok({QVariant::fromValue(settings.value(p))});
        else if (method == QLatin1String("GetSecrets") && settings.contains(p)) {
            BluezInterfaces out;
            if (secrets.contains(p))
                out[QStringLiteral("802-11-wireless-security")] = {{QStringLiteral("psk"), secrets.value(p)}};
            ok({QVariant::fromValue(out)});
        } else if (method == QLatin1String("Update")) {
            updated = normalized(qdbus_cast<BluezInterfaces>(a.first()));
            settings[p] = withoutSecrets(p, updated);   // none sent: the old ones stay
            ok();
        } else if (method == QLatin1String("Delete")) {
            deleted << p;
            settings.remove(p);
            ok();
        } else if (method == QLatin1String("Set")) {
            if (a.value(1).toString() == QLatin1String("WirelessEnabled"))
                wifiEnabled = a.value(2).value<QDBusVariant>().variant().toBool();
            ok();
        } else if (method == QLatin1String("ActivateConnection")) {
            for (const QVariant &v : a)
                activated << v.value<QDBusObjectPath>().path();
            const QString conn = a.value(0).value<QDBusObjectPath>().path();
            const QString active = QStringLiteral("/org/freedesktop/NetworkManager/ActiveConnection/%1").arg(m_nextActive++);
            if (secrets.value(conn) == pass) {
                // Its state before the answer, as can happen.
                state(active, 2, 0);
                ok({QVariant::fromValue(QDBusObjectPath(active))});
            } else {
                ok({QVariant::fromValue(QDBusObjectPath(active))});
                activate(conn, active);
            }
        } else if (method == QLatin1String("AddAndActivateConnection")) {
            added = qdbus_cast<BluezInterfaces>(a.first());
            const QString ap = a.value(2).value<QDBusObjectPath>().path();
            BluezInterfaces full = added;
            // NetworkManager fills in the rest from the access point.
            if (ap.endsWith(QLatin1String("/9")) && !full.contains(QStringLiteral("802-11-wireless-security")))
                full[QStringLiteral("802-11-wireless-security")] = {{QStringLiteral("key-mgmt"), QStringLiteral("wpa-psk")}};
            const QString path = kSettings + QString::number(m_nextSettings++);
            settings[path] = withoutSecrets(path, full);
            const QString active = QStringLiteral("/org/freedesktop/NetworkManager/ActiveConnection/%1").arg(m_nextActive++);
            ok({QVariant::fromValue(QDBusObjectPath(path)), QVariant::fromValue(QDBusObjectPath(active))});
            activate(path, active);
        } else if (method == QLatin1String("GetOrderedNetworks"))
            ok({QVariant::fromValue(QList<IwdRanked>{{QDBusObjectPath(iwdNet("Home", "psk")), -6000},
                                                     {QDBusObjectPath(iwdNet("Cafe", "open")), -7000},
                                                     {QDBusObjectPath(iwdNet("Neighbour", "psk")), -8000}})});
        else if (method == QLatin1String("Connect")
                 && (p == iwdNet("Neighbour", "psk") || (p == iwdNet("Home", "psk") && !iwdHomeKnown))) {
            QDBusMessage q = QDBusMessage::createMethodCall(agent, agentPath, QStringLiteral("net.connman.iwd.Agent"),
                                                            QStringLiteral("RequestPassphrase"));
            q << QVariant::fromValue(QDBusObjectPath(p));
            auto *w = new QDBusPendingCallWatcher(QDBusConnection(QStringLiteral("fakenet")).asyncCall(q, 60000), this);
            QObject::connect(w, &QDBusPendingCallWatcher::finished, this, [this, m](QDBusPendingCallWatcher *w) {
                w->deleteLater();
                const QDBusMessage r = w->reply();
                QDBusConnection fc(QStringLiteral("fakenet"));
                if (r.type() == QDBusMessage::ErrorMessage)
                    secretErrors << r.errorName();
                if (r.type() == QDBusMessage::ErrorMessage)
                    fc.send(m.createErrorReply(QStringLiteral("net.connman.iwd.Aborted"), QStringLiteral("Canceled")));
                else if (r.arguments().value(0).toString() != pass)
                    fc.send(m.createErrorReply(QStringLiteral("net.connman.iwd.Failed"), QStringLiteral("Operation failed")));
                else {
                    if (m.path() == iwdNet("Home", "psk"))
                        iwdHomeKnown = true;
                    fc.send(m.createReply());
                }
            });
        } else if (method == QLatin1String("Forget") && p == QLatin1String("/net/connman/iwd/486f6d65_psk")) {
            iwdHomeKnown = false;
            ok();
        } else if (method == QLatin1String("Reapply") || method == QLatin1String("RequestScan")
                   || method == QLatin1String("Disconnect") || method == QLatin1String("Connect")
                   || method == QLatin1String("Forget") || method == QLatin1String("Scan")
                   || method == QLatin1String("ConnectHiddenNetwork"))
            ok();
        else
            c.send(m.createErrorReply(QStringLiteral("org.freedesktop.DBus.Error.UnknownMethod"), method));
        return true;
    }

private:
    int m_nextSettings = 2;
    int m_nextActive = 2;

    static QVariant path(const char *p) { return QVariant::fromValue(QDBusObjectPath(QLatin1String(p))); }
    static QVariant paths(const QStringList &l)
    {
        QList<QDBusObjectPath> out;
        for (const QString &s : l)
            out << QDBusObjectPath(s);
        return QVariant::fromValue(out);
    }
    void state(const QString &active, uint st, uint reason)
    {
        QDBusMessage s = QDBusMessage::createSignal(active, QStringLiteral("org.freedesktop.NetworkManager.Connection.Active"),
                                                    QStringLiteral("StateChanged"));
        s << st << reason;
        QDBusConnection(QStringLiteral("fakenet")).send(s);
    }
    // An activation: open, or the saved passphrase right, or the agent
    // asked (REQUEST_NEW when there was a wrong one).
    void activate(const QString &conn, const QString &active)
    {
        if (!settings.value(conn).contains(QStringLiteral("802-11-wireless-security")) || secrets.value(conn) == pass) {
            state(active, 2, 0);
            return;
        }
        const uint flags = secrets.value(conn).isEmpty() ? 0x1 : 0x1 | 0x2;
        QDBusMessage q = QDBusMessage::createMethodCall(agent, QStringLiteral("/org/freedesktop/NetworkManager/SecretAgent"),
                                                        QStringLiteral("org.freedesktop.NetworkManager.SecretAgent"),
                                                        QStringLiteral("GetSecrets"));
        q << QVariant::fromValue(settings.value(conn)) << QVariant::fromValue(QDBusObjectPath(conn))
          << QStringLiteral("802-11-wireless-security") << QStringList() << flags;
        auto *w = new QDBusPendingCallWatcher(QDBusConnection(QStringLiteral("fakenet")).asyncCall(q, 60000), this);
        QObject::connect(w, &QDBusPendingCallWatcher::finished, this, [=, this](QDBusPendingCallWatcher *w) {
            w->deleteLater();
            const QDBusMessage r = w->reply();
            if (r.type() == QDBusMessage::ErrorMessage)
                secretErrors << r.errorName();
            const BluezInterfaces s = qdbus_cast<BluezInterfaces>(r.arguments().value(0));
            if (r.type() != QDBusMessage::ErrorMessage
                && s.value(QStringLiteral("802-11-wireless-security")).value(QStringLiteral("psk")).toString() == pass)
                state(active, 2, 0);
            else
                state(active, 4, 9);   // NO_SECRETS
        });
    }
    // The psk goes to `secrets`; the settings keep the rest.
    BluezInterfaces withoutSecrets(const QString &conn, BluezInterfaces s)
    {
        const QString key = QStringLiteral("802-11-wireless-security");
        if (s.contains(key) && s[key].contains(QStringLiteral("psk")))
            secrets[conn] = s[key].take(QStringLiteral("psk")).toString();
        return s;
    }
    // What Update sent, its arrays read once (and their signatures noted).
    BluezInterfaces normalized(BluezInterfaces s)
    {
        signatures.clear();
        for (const char *section : {"ipv4", "ipv6"}) {
            QVariantMap &ip = s[QLatin1String(section)];
            for (auto it = ip.begin(); it != ip.end(); ++it) {
                if (it.value().userType() != qMetaTypeId<QDBusArgument>())
                    continue;
                const QDBusArgument arg = it.value().value<QDBusArgument>();
                const QString sig = arg.currentSignature();
                signatures.insert(QLatin1String(section) + QLatin1Char('.') + it.key(), sig);
                if (sig == QLatin1String("au"))
                    it.value() = QVariant::fromValue(qdbus_cast<QList<uint>>(arg));
                else if (sig == QLatin1String("aay"))
                    it.value() = QVariant::fromValue(qdbus_cast<QList<QByteArray>>(arg));
                else if (sig == QLatin1String("aau"))
                    it.value() = QVariant::fromValue(qdbus_cast<QList<QList<uint>>>(arg));
            }
        }
        return s;
    }
    BluezObjects nm() const
    {
        const QString nm = QStringLiteral("/org/freedesktop/NetworkManager");
        const auto ap = [](const char *ssid, int strength, uint freq, uint flags, uint rsn) {
            return QMap<QString, QVariantMap>{{QStringLiteral("org.freedesktop.NetworkManager.AccessPoint"),
                                               {{QStringLiteral("Ssid"), QByteArray(ssid)},
                                                {QStringLiteral("Strength"), QVariant::fromValue(uchar(strength))},
                                                {QStringLiteral("Frequency"), freq},
                                                {QStringLiteral("Flags"), flags},
                                                {QStringLiteral("WpaFlags"), 0u},
                                                {QStringLiteral("RsnFlags"), rsn}}}};
        };
        BluezObjects o;
        o[QDBusObjectPath(nm)] = {{QStringLiteral("org.freedesktop.NetworkManager"),
                                   {{QStringLiteral("Connectivity"), 4u}, {QStringLiteral("WirelessEnabled"), wifiEnabled},
                                    {QStringLiteral("WirelessHardwareEnabled"), true},
                                    {QStringLiteral("PrimaryConnection"),
                                     wifiEnabled ? path("/org/freedesktop/NetworkManager/ActiveConnection/1") : path("/")}}}};
        o[QDBusObjectPath(nm + QStringLiteral("/DnsManager"))] = {
            {QStringLiteral("org.freedesktop.NetworkManager.DnsManager"),
             {{QStringLiteral("Mode"), dnsMode}, {QStringLiteral("RcManager"), QStringLiteral("symlink")}}}};
        QStringList aps;
        for (int i : {7, 8, 9, 10, 11, 12})
            aps << nm + QStringLiteral("/AccessPoint/%1").arg(i);
        o[QDBusObjectPath(nm + QStringLiteral("/Devices/1"))] = {
            {QStringLiteral("org.freedesktop.NetworkManager.Device"),
             {{QStringLiteral("Interface"), QStringLiteral("wlan0")}, {QStringLiteral("IpInterface"), QStringLiteral("wlan0")},
              {QStringLiteral("DeviceType"), 2u}, {QStringLiteral("State"), wifiEnabled ? 100u : 20u},
              {QStringLiteral("Managed"), true},
              {QStringLiteral("ActiveConnection"), wifiEnabled ? path("/org/freedesktop/NetworkManager/ActiveConnection/1") : path("/")}}},
            {QStringLiteral("org.freedesktop.NetworkManager.Device.Wireless"),
             {{QStringLiteral("ActiveAccessPoint"), wifiEnabled ? path("/org/freedesktop/NetworkManager/AccessPoint/7") : path("/")},
              {QStringLiteral("Bitrate"), wifiEnabled ? 433000u : 0u},
              {QStringLiteral("AccessPoints"), paths(wifiEnabled ? aps : QStringList())}}}};
        o[QDBusObjectPath(nm + QStringLiteral("/Devices/2"))] = {
            {QStringLiteral("org.freedesktop.NetworkManager.Device"),
             {{QStringLiteral("Interface"), QStringLiteral("eth0")}, {QStringLiteral("IpInterface"), QString()},
              {QStringLiteral("DeviceType"), 1u}, {QStringLiteral("State"), 20u}, {QStringLiteral("Managed"), true},
              {QStringLiteral("ActiveConnection"), path("/")}}},
            {QStringLiteral("org.freedesktop.NetworkManager.Device.Wired"), {{QStringLiteral("Speed"), 0u}}}};
        if (wifiEnabled)
            o[QDBusObjectPath(nm + QStringLiteral("/ActiveConnection/1"))] = {
                {QStringLiteral("org.freedesktop.NetworkManager.Connection.Active"),
                 {{QStringLiteral("Id"), QStringLiteral("Home connection")},
                  {QStringLiteral("Type"), QStringLiteral("802-11-wireless")}, {QStringLiteral("State"), 2u},
                  {QStringLiteral("Connection"), path("/org/freedesktop/NetworkManager/Settings/1")},
                  {QStringLiteral("Devices"), paths({nm + QStringLiteral("/Devices/1")})}}}};
        o[QDBusObjectPath(nm + QStringLiteral("/AccessPoint/7"))] = ap("Home", 72, 5180, 1, 0x188);
        o[QDBusObjectPath(nm + QStringLiteral("/AccessPoint/8"))] = ap("Cafe", 50, 2437, 0, 0);
        o[QDBusObjectPath(nm + QStringLiteral("/AccessPoint/9"))] = ap("Neighbour", 40, 2462, 1, 0x100);
        o[QDBusObjectPath(nm + QStringLiteral("/AccessPoint/10"))] = ap("Office", 60, 5500, 1, 0x200);
        o[QDBusObjectPath(nm + QStringLiteral("/AccessPoint/11"))] = ap("", 80, 2412, 1, 0x100);   // hidden
        o[QDBusObjectPath(nm + QStringLiteral("/AccessPoint/12"))] = ap("Home", 30, 2412, 1, 0x188);
        for (auto it = settings.cbegin(); it != settings.cend(); ++it)
            o[QDBusObjectPath(it.key())] = {{QStringLiteral("org.freedesktop.NetworkManager.Settings.Connection"),
                                             {{QStringLiteral("Flags"), 0u}}}};
        return o;
    }
    BluezObjects iwd() const
    {
        BluezObjects o;
        o[QDBusObjectPath(QStringLiteral("/net/connman/iwd/0"))] = {
            {QStringLiteral("net.connman.iwd.Adapter"), {{QStringLiteral("Powered"), true}, {QStringLiteral("Name"), QStringLiteral("phy0")}}}};
        o[QDBusObjectPath(QStringLiteral("/net/connman/iwd/0/4"))] = {
            {QStringLiteral("net.connman.iwd.Device"),
             {{QStringLiteral("Name"), QStringLiteral("wlan0")}, {QStringLiteral("Powered"), true},
              {QStringLiteral("Adapter"), path("/net/connman/iwd/0")}, {QStringLiteral("Mode"), QStringLiteral("station")}}},
            {QStringLiteral("net.connman.iwd.Station"),
             {{QStringLiteral("State"), QStringLiteral("connected")},
              {QStringLiteral("ConnectedNetwork"), QVariant::fromValue(QDBusObjectPath(iwdNet("Home", "psk")))},
              {QStringLiteral("Scanning"), false}}},
            {QStringLiteral("net.connman.iwd.StationDiagnostic"), {}}};
        const auto network = [](const char *ssid, const char *type, bool connected, const QString &known) {
            QVariantMap n{{QStringLiteral("Name"), QLatin1String(ssid)}, {QStringLiteral("Connected"), connected},
                          {QStringLiteral("Device"), path("/net/connman/iwd/0/4")}, {QStringLiteral("Type"), QLatin1String(type)}};
            if (!known.isEmpty())
                n.insert(QStringLiteral("KnownNetwork"), QVariant::fromValue(QDBusObjectPath(known)));
            return QMap<QString, QVariantMap>{{QStringLiteral("net.connman.iwd.Network"), n}};
        };
        o[QDBusObjectPath(iwdNet("Home", "psk"))] =
            network("Home", "psk", true, iwdHomeKnown ? QStringLiteral("/net/connman/iwd/486f6d65_psk") : QString());
        o[QDBusObjectPath(iwdNet("Cafe", "open"))] = network("Cafe", "open", false, QString());
        o[QDBusObjectPath(iwdNet("Neighbour", "psk"))] = network("Neighbour", "psk", false, QString());
        if (iwdHomeKnown)
            o[QDBusObjectPath(QStringLiteral("/net/connman/iwd/486f6d65_psk"))] = {
                {QStringLiteral("net.connman.iwd.KnownNetwork"), {{QStringLiteral("Name"), QStringLiteral("Home")}}}};
        return o;
    }
};

class TestKiosk : public QObject {
    Q_OBJECT

    template <typename T>
    static T *find(QQuickWindow *w, const char *name)
    {
        return w->findChild<T *>(QLatin1String(name));
    }

private Q_SLOTS:
    void initTestCase()
    {
        // Two playable games, one whose folder is gone.
        QVERIFY(writeFile(game("zulu/start.sh"), "#!/bin/sh\nsleep 0.3\nexit 0\n", true));
        QVERIFY(writeFile(game("alpha/start.sh"), "#!/bin/sh\nexit 0\n", true));
        QVERIFY(writeFile(game("gone/start.sh"), "#!/bin/sh\nexit 0\n", true));
        QImage cover(8, 12, QImage::Format_RGB32);
        cover.fill(Qt::blue);
        QDir().mkpath(game("alpha/Cover"));
        QVERIFY(cover.save(game("alpha/Cover/front.png"), "PNG"));
        QCOMPARE(trebucket({QStringLiteral("new"), game("zulu"), QStringLiteral("--title"), QStringLiteral("Zulu Dawn")}), 0);
        QCOMPARE(trebucket({QStringLiteral("new"), game("alpha"), QStringLiteral("--title"), QStringLiteral("alpha Centauri")}), 0);
        QCOMPARE(trebucket({QStringLiteral("new"), game("gone"), QStringLiteral("--title"), QStringLiteral("Gone")}), 0);
        QVERIFY(QDir(game("gone")).removeRecursively());
    }

    void model()
    {
        GameList list;
        QStringList skipped;
        QString err;
        QVERIFY2(list.reload(&skipped, &err), qPrintable(err));
        QCOMPARE(list.rowCount(), 2);
        QCOMPARE(skipped.size(), 1);
        QVERIFY(skipped.first().contains(QLatin1String("gone")));
        // Natural, case-insensitive order by title.
        QCOMPARE(list.data(list.index(0), GameList::TitleRole).toString(), QStringLiteral("alpha Centauri"));
        QCOMPARE(list.data(list.index(1), GameList::TitleRole).toString(), QStringLiteral("Zulu Dawn"));
        QVERIFY(list.data(list.index(0), GameList::CoverRole).toString().endsWith(QLatin1String("/Cover/front.png")));
        QVERIFY(list.data(list.index(1), GameList::CoverRole).toString().isEmpty());
        const QVariantList vs = list.data(list.index(0), GameList::VersionsRole).toList();
        QCOMPARE(vs.size(), 1);
        QCOMPARE(vs.first().toMap().value(QStringLiteral("id")).toString(), QStringLiteral("main"));
        QCOMPARE(vs.first().toMap().value(QStringLiteral("problem")).toString(), QString());
        QCOMPARE(list.data(list.index(0), GameList::DefaultVersionRole).toInt(), 0);
        QCOMPARE(list.indexOf(game("zulu")), 1);
        QCOMPARE(list.titleOf(game("nope")), QString());
    }

    void keysAndLaunch()
    {
        Kiosk kiosk;
        QString err, listenErr;
        QVERIFY2(kiosk.init(&err, &listenErr), qPrintable(err));
        QVERIFY2(listenErr.isEmpty(), qPrintable(listenErr));
        QQmlApplicationEngine engine;
        QList<QQmlError> warnings;
        connect(&engine, &QQmlApplicationEngine::warnings, this,
                [&warnings](const QList<QQmlError> &w) { warnings << w; });
        QVERIFY2(kiosk.show(&engine, true, &err), qPrintable(err));
        QQuickWindow *w = kiosk.window();
        QVERIFY(w);
        QVERIFY(QTest::qWaitForWindowExposed(w));
        w->requestActivate();
        QVERIFY(QTest::qWaitForWindowActive(w));

        QQuickItem *grid = find<QQuickItem>(w, "grid");
        QVERIFY(grid);
        QCOMPARE(w->property("page").toString(), QStringLiteral("grid"));
        QCOMPARE(grid->property("currentIndex").toInt(), 0);
        QTest::keyClick(w, Qt::Key_Right);
        QCOMPARE(grid->property("currentIndex").toInt(), 1);
        QTest::keyClick(w, Qt::Key_Home);
        QCOMPARE(grid->property("currentIndex").toInt(), 0);

        // Enter opens the details, Esc goes back, ←→ walk the games there.
        QTest::keyClick(w, Qt::Key_Return);
        QCOMPARE(w->property("page").toString(), QStringLiteral("details"));
        QTest::keyClick(w, Qt::Key_Right);
        QCOMPARE(grid->property("currentIndex").toInt(), 1);
        QTest::keyClick(w, Qt::Key_Escape);
        QCOMPARE(w->property("page").toString(), QStringLiteral("grid"));

        // Play Zulu Dawn: it starts, runs and ends, and the stats move.
        QSignalSpy ended(&kiosk, &Kiosk::gameEnded);
        QSignalSpy notes(&kiosk, &Kiosk::notify);
        StartedSpy started(kiosk);
        QTest::keyClick(w, Qt::Key_Return);
        QTest::keyClick(w, Qt::Key_Return);
        QCOMPARE(started.take(), QStringList{game("zulu")});
        QVERIFY(ended.wait(20000));
        QCOMPARE(ended.first().at(0).toString(), game("zulu"));
        QVERIFY2(ended.first().at(1).toBool(), qPrintable(notes.isEmpty() ? QString() : notes.last().at(0).toString()));
        QCOMPARE(kiosk.startingFolder(), QString());
        QVERIFY(!notes.isEmpty());
        QVERIFY(notes.last().at(0).toString().startsWith(QLatin1String("Zulu Dawn ended")));
        QVERIFY(!notes.last().at(1).toBool());
        auto *games = qobject_cast<GameList *>(kiosk.games());
        QVERIFY(!games->data(games->index(1), GameList::LastPlayedRole).toString().isEmpty());
        QObject *toast = find<QObject>(w, "toast");
        QVERIFY(toast);
        QCOMPARE(toast->property("text").toString(), notes.last().at(0).toString());
        QTRY_VERIFY(toast->property("visible").toBool());

        // S on a game that is not running says so instead of asking.
        QTest::keyClick(w, Qt::Key_S);
        QCOMPARE(find<QObject>(w, "choice")->property("visible").toBool(), false);

        // F5 keeps the selection.
        QTest::keyClick(w, Qt::Key_F5);
        QCOMPARE(grid->property("currentIndex").toInt(), 1);
        QCOMPARE(w->property("page").toString(), QStringLiteral("details"));

        // A launch from the command line is handed to the kiosk, which
        // supervises it and shows it like its own.
        ended.clear();
        QProcess cli;
        cli.start(QStringLiteral(TREBUCKET_BIN),
                  {QStringLiteral("launch"), QStringLiteral("zulu-dawn"), QStringLiteral("--wait"), QStringLiteral("--json")});
        QVERIFY(cli.waitForStarted());
        QVERIFY(ended.wait(20000));
        QCOMPARE(ended.first().at(0).toString(), game("zulu"));
        QVERIFY(cli.waitForFinished(10000));
        QCOMPARE(cli.exitCode(), 0);
        QVERIFY(notes.last().at(0).toString().startsWith(QLatin1String("Zulu Dawn ended")));

        // A remote game's server has an update: ←→ pick, Esc cancels,
        // Enter takes the choice ("Play this one" here).
        QObject *updateBox = find<QObject>(w, "updateBox");
        QVERIFY(updateBox);
        started.take();   // the command line's, if it showed as starting
        Q_EMIT kiosk.updateAvailable(game("zulu"), QStringLiteral("main"), QStringLiteral("Zulu Dawn"),
                                     QStringLiteral("1 file to download, 3 KB."));
        QVERIFY(updateBox->property("visible").toBool());
        QCOMPARE(updateBox->property("choice").toInt(), 0);
        QTest::keyClick(w, Qt::Key_Escape);
        QVERIFY(!updateBox->property("visible").toBool());
        QVERIFY(started.take().isEmpty());
        QCOMPARE(w->property("page").toString(), QStringLiteral("details"));   // Esc closed only the box
        Q_EMIT kiosk.updateAvailable(game("zulu"), QStringLiteral("main"), QStringLiteral("Zulu Dawn"), QString());
        QTest::keyClick(w, Qt::Key_Right);
        QCOMPARE(updateBox->property("choice").toInt(), 1);
        ended.clear();
        QTest::keyClick(w, Qt::Key_Return);
        QVERIFY(!updateBox->property("visible").toBool());
        QCOMPARE(started.take(), QStringList{game("zulu")});
        QVERIFY(ended.wait(20000));
        QVERIFY(ended.first().at(1).toBool());

        QVERIFY2(warnings.isEmpty(), qPrintable(warnings.isEmpty() ? QString() : warnings.first().toString()));
    }

    // A gamepad (fed straight into PadInput, as SdlPad does) works the
    // same page; holding PS asks to stop the running game.
    void gamepad()
    {
        Kiosk kiosk;
        QString err;
        QVERIFY2(kiosk.init(&err), qPrintable(err));
        QQmlApplicationEngine engine;
        QList<QQmlError> warnings;
        connect(&engine, &QQmlApplicationEngine::warnings, this,
                [&warnings](const QList<QQmlError> &w) { warnings << w; });
        QVERIFY2(kiosk.show(&engine, true, &err), qPrintable(err));
        QQuickWindow *w = kiosk.window();
        QVERIFY(QTest::qWaitForWindowExposed(w));
        w->requestActivate();
        QVERIFY(QTest::qWaitForWindowActive(w));
        PadInput *pad = kiosk.pad();
        QVERIFY(pad);
        QVERIFY(kiosk.padLabels().isEmpty());   // no SDL here: the hints name keys
        QQuickItem *grid = find<QQuickItem>(w, "grid");
        const auto press = [pad](PadInput::Button b) {
            pad->button(b, true);
            pad->button(b, false);
        };

        // ✕ opens, R1/L1 walk the games, ○ goes back; a second press of a
        // held button is not a new press.
        QCOMPARE(grid->property("currentIndex").toInt(), 0);
        press(PadInput::South);
        QCOMPARE(w->property("page").toString(), QStringLiteral("details"));
        press(PadInput::RightShoulder);
        QCOMPARE(grid->property("currentIndex").toInt(), 1);
        QCOMPARE(w->property("page").toString(), QStringLiteral("details"));
        press(PadInput::LeftShoulder);
        QCOMPARE(grid->property("currentIndex").toInt(), 0);
        pad->button(PadInput::East, true);
        pad->button(PadInput::East, true);
        pad->button(PadInput::East, false);
        QCOMPARE(w->property("page").toString(), QStringLiteral("grid"));
        // On the grid R1/L1 walk the sections.
        auto *filter = qobject_cast<GameFilter *>(kiosk.filter());
        QCOMPARE(filter->section(), QStringLiteral("all"));
        press(PadInput::RightShoulder);
        QCOMPARE(filter->section(), QStringLiteral("recent"));
        press(PadInput::LeftShoulder);
        QCOMPARE(filter->section(), QStringLiteral("all"));
        QCOMPARE(grid->property("currentIndex").toInt(), 0);
        press(PadInput::DpadRight);

        // The d-pad and the stick are arrows; the stick lets go only once
        // well back toward the middle.
        press(PadInput::DpadRight);
        QCOMPARE(grid->property("currentIndex").toInt(), 1);
        press(PadInput::DpadLeft);
        QCOMPARE(grid->property("currentIndex").toInt(), 0);
        pad->stick(0.9, 0.1);
        QCOMPARE(grid->property("currentIndex").toInt(), 1);
        pad->stick(0.4, 0.0);    // still pushed: nothing new
        pad->stick(-0.2, 0.0);   // released
        pad->stick(-0.9, 0.0);
        QCOMPARE(grid->property("currentIndex").toInt(), 0);
        pad->stick(0, 0);

        // Held, an arrow repeats after a pause (Up on the details page walks
        // the one version, so count the key events instead).
        int arrows = 0;
        struct Counter : QObject {
            int *n;
            explicit Counter(int *c) : n(c) {}
            bool eventFilter(QObject *, QEvent *e) override
            {
                if (e->type() == QEvent::KeyPress && static_cast<QKeyEvent *>(e)->key() == Qt::Key_Down)
                    ++*n;
                return false;
            }
        } counter(&arrows);
        w->installEventFilter(&counter);
        pad->button(PadInput::DpadDown, true);
        QCOMPARE(arrows, 1);
        QTest::qWait(PadInput::kRepeatDelayMs / 2);
        QCOMPARE(arrows, 1);
        QTRY_VERIFY_WITH_TIMEOUT(arrows >= 3, PadInput::kRepeatDelayMs + 4 * PadInput::kRepeatMs);
        pad->button(PadInput::DpadDown, false);
        const int afterRelease = arrows;
        QTest::qWait(2 * PadInput::kRepeatMs);
        QCOMPARE(arrows, afterRelease);
        w->removeEventFilter(&counter);

        // PS counts when let go (held, it is the volume's modifier); with
        // nothing running the toast says so.
        QSignalSpy home(pad, &PadInput::homePressed);
        QSignalSpy notes(&kiosk, &Kiosk::notify);
        QSignalSpy vol(pad, &PadInput::volumeAsked);
        pad->button(PadInput::Guide, true);
        QCOMPARE(home.size(), 0);
        pad->button(PadInput::Guide, false);
        QCOMPARE(home.size(), 1);
        QVERIFY(vol.isEmpty());
        QVERIFY(!notes.isEmpty());
        QCOMPARE(notes.last().at(0).toString(), QStringLiteral("No game is running"));

        // What PS over a running game shows: the game menu (back to
        // the game, stop it, stay), ○ goes back to the game.
        QObject *choice = find<QObject>(w, "choice");
        Q_EMIT kiosk.gameMenuAsked(game("zulu"), QStringLiteral("Zulu Dawn"), true);
        QVERIFY(choice->property("visible").toBool());
        QCOMPARE(choice->property("purpose").toString(), QStringLiteral("game"));
        QCOMPARE(choice->property("options").toList().size(), 3);
        QCOMPARE(choice->property("index").toInt(), 0);   // on "Back to the game"
        press(PadInput::East);
        QVERIFY(!choice->property("visible").toBool());
        QCOMPARE(w->visibility() == QWindow::Minimized, false);   // nothing was running to go back to
        // PS again takes the menu away.
        Q_EMIT kiosk.gameMenuAsked(game("zulu"), QStringLiteral("Zulu Dawn"), true);
        QVERIFY(choice->property("visible").toBool());
        Q_EMIT kiosk.gameMenuAsked(game("zulu"), QStringLiteral("Zulu Dawn"), true);
        QVERIFY(!choice->property("visible").toBool());
        // ↓↓ "Stay in the kiosk", ✕: closed, nothing stopped.
        Q_EMIT kiosk.gameMenuAsked(game("zulu"), QStringLiteral("Zulu Dawn"), false);
        press(PadInput::DpadDown);
        press(PadInput::DpadDown);
        QCOMPARE(choice->property("index").toInt(), 2);
        press(PadInput::South);
        QVERIFY(!choice->property("visible").toBool());

        // △ makes a favourite, and again takes it off.
        auto *games = qobject_cast<GameList *>(kiosk.games());
        const int at = grid->property("currentIndex").toInt();
        QVERIFY(!games->data(games->index(at), GameList::FavoriteRole).toBool());
        press(PadInput::North);
        QVERIFY(games->data(games->index(at), GameList::FavoriteRole).toBool());
        press(PadInput::North);
        QVERIFY(!games->data(games->index(at), GameList::FavoriteRole).toBool());

        // Keys are for the kiosk only while it is in front.
        pad->reset();
        QQuickWindow other;
        other.resize(100, 100);
        other.show();
        other.requestActivate();
        if (QTest::qWaitForWindowActive(&other) && !w->isActive()) {
            const int before = grid->property("currentIndex").toInt();
            press(PadInput::DpadRight);
            QCOMPARE(grid->property("currentIndex").toInt(), before);
        }

        QVERIFY2(warnings.isEmpty(), qPrintable(warnings.isEmpty() ? QString() : warnings.first().toString()));
    }

    // The sound outputs: picked, kept to while forced (unless unplugged),
    // and the choice kept on this machine. pactl reports changes through
    // `subscribe`; pw-dump and wpctl are read and set when asked.
    void audioOutputs()
    {
        QTemporaryDir dir;
        const QString d = dir.path();
        const auto put = [&d](const char *name, const QByteArray &data) {
            return writeFile(d + QLatin1Char('/') + QLatin1String(name), data);
        };
        const auto get = [&d](const char *name) {
            QFile f(d + QLatin1Char('/') + QLatin1String(name));
            return f.open(QIODevice::ReadOnly) ? QString::fromUtf8(f.readAll()).trimmed() : QString();
        };
        const auto event = [&d](const char *line) {
            QFile f(d + QStringLiteral("/events"));
            return f.open(QIODevice::Append) && f.write(QByteArray(line) + '\n') > 0;
        };
        QVERIFY(writeFile(d + QStringLiteral("/pactl"),
                          "#!/bin/sh\n"
                          "d=$(dirname \"$0\")\n"
                          "echo \"$*\" >>\"$d/log\"\n"
                          "case \"$*\" in\n"
                          "\"-f json list sinks\") cat \"$d/sinks.json\" ;;\n"
                          "get-default-sink) cat \"$d/default\" ;;\n"
                          "\"set-default-sink \"*) echo \"$2\" >\"$d/default\"; printf \"Event \\047change\\047 on server #-1\\n\" >>\"$d/events\" ;;\n"
                          "subscribe) exec tail -n0 -F \"$d/events\" ;;\n"
                          "*) exit 1 ;;\n"
                          "esac\n",
                          true));
        QVERIFY(put("events", ""));
        const auto sinks = [](bool hdmiPlugged, bool withHdmi = true, bool withBt = false) {
            QByteArray j = "[{\"index\": 40, \"name\": \"alsa_output.usb\", \"description\": \"USB Audio\", \"ports\": []}";
            if (withHdmi)
                j += QByteArray(", {\"index\": 41, \"name\": \"alsa_output.hdmi\", \"description\": \"HDMI TV\", \"ports\": [")
                    + "{\"name\": \"hdmi-output-0\", \"availability\": \"" + (hdmiPlugged ? "available" : "not available")
                    + "\"}, {\"name\": \"hdmi-output-1\", \"availability\": \"not available\"}]}";
            if (withBt)
                j += ", {\"index\": 42, \"name\": \"bluez_output.headset\", \"description\": \"Headset\", \"ports\": [{\"availability\": \"availability unknown\"}]}";
            return j + "]";
        };
        QVERIFY(put("sinks.json", sinks(true)));
        QVERIFY(put("default", "alsa_output.usb"));

        {
            AudioOutputs a;
            a.setTool(AudioOutputs::Pactl, d + QStringLiteral("/pactl"));
            QSignalSpy forced(&a, &AudioOutputs::forced);
            QVERIFY(a.chosen().isEmpty());
            QVERIFY(!a.force());
            a.start();
            QTRY_COMPARE(a.sinks().size(), 2);
            QTRY_VERIFY(a.idle());
            QCOMPARE(a.current(), QStringLiteral("alsa_output.usb"));
            QCOMPARE(a.currentLabel(), QStringLiteral("USB Audio"));
            QVERIFY(a.sinks().at(1).available);
            // Wait for the listener before anything is written to the events.
            QTRY_VERIFY(get("log").contains(QLatin1String("subscribe")));
            QTest::qWait(200);

            // Picked: the default, and remembered.
            QVERIFY(!a.choose(QStringLiteral("nope")));
            QVERIFY(a.choose(QStringLiteral("alsa_output.hdmi")));
            QCOMPARE(a.current(), QStringLiteral("alsa_output.hdmi"));
            QTRY_COMPARE(get("default"), QStringLiteral("alsa_output.hdmi"));
            QTRY_VERIFY(a.idle());
            QCOMPARE(a.chosen(), QStringLiteral("alsa_output.hdmi"));
            QCOMPARE(a.chosenLabel(), QStringLiteral("HDMI TV"));
            QCOMPARE(forced.size(), 0);   // not forced: picked

            // Unforced, another default stays.
            QVERIFY(put("default", "alsa_output.usb"));
            QVERIFY(event("Event 'change' on server #-1"));
            QTRY_COMPARE(a.current(), QStringLiteral("alsa_output.usb"));
            QTRY_VERIFY(a.idle());
            QCOMPARE(get("default"), QStringLiteral("alsa_output.usb"));

            // Forced: made the default again at once...
            a.setForce(true);
            QTRY_COMPARE(get("default"), QStringLiteral("alsa_output.hdmi"));
            QTRY_VERIFY(a.idle());
            QCOMPARE(forced.size(), 1);
            QCOMPARE(forced.first().first().toString(), QStringLiteral("HDMI TV"));
            // ...and when something else takes it.
            QVERIFY(put("default", "alsa_output.usb"));
            QVERIFY(event("Event 'change' on server #-1"));
            QTRY_COMPARE(forced.size(), 2);
            QTRY_COMPARE(get("default"), QStringLiteral("alsa_output.hdmi"));
            QTRY_VERIFY(a.idle());
            QCOMPARE(a.current(), QStringLiteral("alsa_output.hdmi"));
            // A sink's own changes (its volume) are not read.
            const int reads = get("log").count(QLatin1String("list sinks"));
            QVERIFY(event("Event 'change' on sink #41"));
            QTest::qWait(600);
            QCOMPARE(get("log").count(QLatin1String("list sinks")), reads);

            // The TV off: the server's choice stays, the choice is kept.
            QVERIFY(put("sinks.json", sinks(false)));
            QVERIFY(put("default", "alsa_output.usb"));
            QVERIFY(event("Event 'change' on card #3"));
            QTRY_COMPARE(a.current(), QStringLiteral("alsa_output.usb"));
            QTRY_VERIFY(a.idle());
            QVERIFY(!a.sinks().at(1).available);
            QCOMPARE(get("default"), QStringLiteral("alsa_output.usb"));
            QCOMPARE(a.chosen(), QStringLiteral("alsa_output.hdmi"));
            QCOMPARE(forced.size(), 2);
            // Gone altogether, a headset in its place: kept to the choice.
            QVERIFY(put("sinks.json", sinks(false, false, true)));
            QVERIFY(put("default", "bluez_output.headset"));
            QVERIFY(event("Event 'new' on sink #42"));
            QTRY_COMPARE(a.current(), QStringLiteral("bluez_output.headset"));
            QTRY_VERIFY(a.idle());
            QCOMPARE(a.chosenLabel(), QStringLiteral("HDMI TV"));   // as it was called
            // The TV back on: the default again.
            QVERIFY(put("sinks.json", sinks(true, true, true)));
            QVERIFY(event("Event 'change' on card #3"));
            QTRY_COMPARE(get("default"), QStringLiteral("alsa_output.hdmi"));
            QTRY_VERIFY(a.idle());
            QCOMPARE(forced.size(), 3);
        }
        // This machine's: in the local settings file.
        QSettings local(localSettingsFile(), QSettings::IniFormat);
        QCOMPARE(local.value(QStringLiteral("audio/sink")).toString(), QStringLiteral("alsa_output.hdmi"));
        QCOMPARE(local.value(QStringLiteral("audio/forceSink")).toBool(), true);
        {
            AudioOutputs again;
            QCOMPARE(again.chosen(), QStringLiteral("alsa_output.hdmi"));
            QVERIFY(again.force());
            again.setForce(false);
        }
        QVERIFY(!QSettings(localSettingsFile(), QSettings::IniFormat).contains(QStringLiteral("audio/forceSink")));

        // In the kiosk: Settings shows the output in use, the picker sets
        // another, and the forced choice says when it is missing.
        {
            QVERIFY(put("sinks.json", sinks(true)));
            QVERIFY(put("default", "alsa_output.usb"));
            Kiosk kiosk;
            AudioOutputs *a = kiosk.audioOutputs();
            a->setTool(AudioOutputs::Pactl, d + QStringLiteral("/pactl"));
            QString err;
            QVERIFY2(kiosk.init(&err), qPrintable(err));
            QQmlApplicationEngine engine;
            QList<QQmlError> warnings;
            connect(&engine, &QQmlApplicationEngine::warnings, this,
                    [&warnings](const QList<QQmlError> &w) { warnings << w; });
            QVERIFY2(kiosk.show(&engine, true, &err), qPrintable(err));
            QQuickWindow *w = kiosk.window();
            QVERIFY(QTest::qWaitForWindowExposed(w));
            QObject *root = engine.rootObjects().first();
            auto *choice = find<QObject>(w, "choice");
            auto *settings = find<QObject>(w, "settings");
            QVERIFY(choice && settings);
            QTRY_COMPARE(a->sinks().size(), 2);
            QTRY_VERIFY(a->idle());
            const auto row = [settings](const QString &what) {
                for (const QVariant &v : settings->property("rows").toList()) {
                    const QVariantMap m = v.toMap();
                    if (m.value(QStringLiteral("act")).toString() == what || m.value(QStringLiteral("key")).toString() == what
                        || m.value(QStringLiteral("label")).toString().contains(what))
                        return m;
                }
                return QVariantMap();
            };
            QTRY_COMPARE(row(QStringLiteral("audioOutput")).value(QStringLiteral("detail")).toString(), QStringLiteral("USB Audio"));
            QCOMPARE(row(QStringLiteral("audioForce")).value(QStringLiteral("value")).toBool(), false);

            QVERIFY(QMetaObject::invokeMethod(root, "audioMenu"));
            QVERIFY(choice->property("visible").toBool());
            QCOMPARE(choice->property("purpose").toString(), QStringLiteral("audioOutput"));
            QCOMPARE(choice->property("options").toList().size(), 2);
            QCOMPARE(choice->property("index").toInt(), 0);
            QVERIFY(QMetaObject::invokeMethod(choice, "close", Q_ARG(QVariant, QStringLiteral("alsa_output.hdmi"))));
            QTRY_COMPARE(get("default"), QStringLiteral("alsa_output.hdmi"));
            QTRY_COMPARE(row(QStringLiteral("audioOutput")).value(QStringLiteral("detail")).toString(), QStringLiteral("HDMI TV"));

            // Forced, with the TV off: said so, and the sound stays where it is.
            a->setForce(true);
            QTRY_COMPARE(row(QStringLiteral("audioForce")).value(QStringLiteral("value")).toBool(), true);
            QVERIFY(put("sinks.json", sinks(false)));
            QVERIFY(put("default", "alsa_output.usb"));
            QTRY_VERIFY(get("log").contains(QLatin1String("subscribe")));
            QTest::qWait(200);
            QVERIFY(event("Event 'change' on card #3"));
            QTRY_VERIFY(row(QStringLiteral("is not connected")).value(QStringLiteral("label")).toString()
                            .startsWith(QLatin1String("HDMI TV is not connected")));
            QTRY_VERIFY(a->idle());
            QCOMPARE(get("default"), QStringLiteral("alsa_output.usb"));
            a->setForce(false);
            QVERIFY2(warnings.isEmpty(), qPrintable(warnings.isEmpty() ? QString() : warnings.first().toString()));
        }

        // pw-dump and wpctl: no events, set by object id.
        QVERIFY(writeFile(d + QStringLiteral("/pw-dump"), "#!/bin/sh\n" "cat \"$(dirname \"$0\")/dump.json\"\n", true));
        QVERIFY(writeFile(d + QStringLiteral("/wpctl"), "#!/bin/sh\n" "echo \"$*\" >\"$(dirname \"$0\")/wpctl.args\"\n", true));
        QVERIFY(put("dump.json", "[\n" " {\"id\": 0, \"type\": \"PipeWire:Interface:Metadata\", \"props\": {\"metadata.name\": \"default\"},\n" "  \"metadata\": [{\"subject\": 0, \"key\": \"default.audio.sink\", \"type\": \"Spa:String:JSON\", \"value\": {\"name\": \"alsa_output.usb\"}}]},\n" " {\"id\": 51, \"type\": \"PipeWire:Interface:Node\", \"info\": {\"props\": {\"media.class\": \"Audio/Sink\", \"node.name\": \"alsa_output.usb\", \"node.description\": \"USB Audio\"}}},\n" " {\"id\": 52, \"type\": \"PipeWire:Interface:Node\", \"info\": {\"props\": {\"media.class\": \"Audio/Source\", \"node.name\": \"alsa_input.usb\"}}},\n" " {\"id\": 53, \"type\": \"PipeWire:Interface:Node\", \"info\": {\"props\": {\"media.class\": \"Audio/Sink\", \"node.name\": \"alsa_output.hdmi\", \"node.description\": \"HDMI TV\"}}}\n" "]"));
        AudioOutputs pw;
        pw.setTool(AudioOutputs::PwDump, d + QStringLiteral("/pw-dump"), d + QStringLiteral("/wpctl"));
        pw.start();
        QTRY_COMPARE(pw.sinks().size(), 2);
        QTRY_VERIFY(pw.idle());
        QCOMPARE(pw.current(), QStringLiteral("alsa_output.usb"));
        QVERIFY(pw.choose(QStringLiteral("alsa_output.hdmi")));
        QTRY_COMPARE(get("wpctl.args"), QStringLiteral("set-default 53"));
        QTRY_VERIFY(pw.idle());

        // Nothing to do it with.
        AudioOutputs none;
        none.setTool(AudioOutputs::Pactl, QString());
        QVERIFY(!none.available());
        none.start();
        QVERIFY(none.idle());
    }

    // The volume: Ctrl+Alt+↑/↓/M and the media keys in the kiosk, PS + the
    // d-pad, `trebucket kiosk volume`; the bar shows the level and fades.
    // wpctl and pactl are the stand-ins main() puts first on PATH.
    void volume()
    {
        const QString bin = g_tmp->filePath(QStringLiteral("bin"));
        const auto state = [&bin](const char *tool) {
            QFile f(bin + QLatin1Char('/') + QLatin1String(tool) + QStringLiteral(".state"));
            return f.open(QIODevice::ReadOnly) ? QString::fromUtf8(f.readAll()).trimmed() : QString();
        };
        const auto setState = [&bin](const char *tool, const char *s) {
            return writeFile(bin + QLatin1Char('/') + QLatin1String(tool) + QStringLiteral(".state"), s);
        };
        const auto cli = [](const QStringList &args, QByteArray *out) {
            // Not trebucket(): the kiosk answers from this event loop.
            QProcess p;
            p.start(QStringLiteral(TREBUCKET_BIN), args);
            if (!QTest::qWaitFor([&p] { return p.state() == QProcess::NotRunning; }, 10000))
                return -1;
            *out = p.readAllStandardOutput();
            return p.exitStatus() == QProcess::NormalExit ? p.exitCode() : -1;
        };
        QVERIFY(setState("wpctl", "0.40 0"));
        QByteArray out;

        {
            Kiosk kiosk;
            QString err, listenErr;
            QVERIFY2(kiosk.init(&err, &listenErr), qPrintable(err));
            QVERIFY2(listenErr.isEmpty(), qPrintable(listenErr));
            Volume *v = kiosk.volumeControl();
            QCOMPARE(v->tool(), Volume::Wpctl);
            QTRY_COMPARE(v->level(), 40);
            QQmlApplicationEngine engine;
            QList<QQmlError> warnings;
            connect(&engine, &QQmlApplicationEngine::warnings, this,
                    [&warnings](const QList<QQmlError> &w) { warnings << w; });
            QVERIFY2(kiosk.show(&engine, true, &err), qPrintable(err));
            QQuickWindow *w = kiosk.window();
            QVERIFY(QTest::qWaitForWindowExposed(w));
            w->requestActivate();
            QVERIFY(QTest::qWaitForWindowActive(w));
            QQuickItem *grid = find<QQuickItem>(w, "grid");
            QQuickItem *bar = find<QQuickItem>(w, "volumeBar");
            QObject *label = find<QObject>(w, "volumeLabel");
            QVERIFY(bar && label);
            QVERIFY(!bar->isVisible());
            QCOMPARE(kiosk.volumeKeys(), QString());   // offscreen: no global keys

            // The level shows at once, the sound server follows; the grid
            // does not move.
            const Qt::KeyboardModifiers ca = Qt::ControlModifier | Qt::AltModifier;
            QTest::keyClick(w, Qt::Key_Up, ca);
            QCOMPARE(v->level(), 45);
            QVERIFY(bar->isVisible());
            QCOMPARE(label->property("text").toString(), QStringLiteral("45%"));
            QTRY_VERIFY(v->idle());
            QCOMPARE(state("wpctl"), QStringLiteral("0.45 0"));
            QTest::keyClick(w, Qt::Key_Down, ca);
            QTest::keyClick(w, Qt::Key_VolumeDown);
            QCOMPARE(v->level(), 35);
            QCOMPARE(grid->property("currentIndex").toInt(), 0);
            QTest::keyClick(w, Qt::Key_M, ca);
            QVERIFY(v->muted());
            QCOMPARE(label->property("text").toString(), QStringLiteral("Muted"));
            QTRY_VERIFY(v->idle());
            QCOMPARE(state("wpctl"), QStringLiteral("0.35 1"));
            QVERIFY(v->muted());
            // A step unmutes.
            QTest::keyClick(w, Qt::Key_Up, ca);
            QVERIFY(!v->muted());
            QTRY_VERIFY(v->idle());
            QCOMPARE(state("wpctl"), QStringLiteral("0.40 0"));
            QTRY_VERIFY_WITH_TIMEOUT(!bar->isVisible(), 3000);

            // PS + ↑ held repeats; PS is not a press of its own then, and
            // → with it moves nothing.
            PadInput *pad = kiosk.pad();
            QSignalSpy home(pad, &PadInput::homePressed);
            pad->button(PadInput::Guide, true);
            pad->button(PadInput::DpadUp, true);
            QCOMPARE(v->level(), 45);
            QVERIFY(bar->isVisible());
            QTRY_VERIFY_WITH_TIMEOUT(v->level() >= 55, PadInput::kRepeatDelayMs + 4 * PadInput::kVolumeRepeatMs + 2000);
            pad->button(PadInput::DpadUp, false);
            QTRY_VERIFY(v->idle());
            const int top = v->level();
            QTest::qWait(2 * PadInput::kVolumeRepeatMs);
            QTRY_VERIFY(v->idle());
            QCOMPARE(v->level(), top);
            pad->button(PadInput::DpadLeft, true);
            pad->button(PadInput::DpadLeft, false);
            QVERIFY(v->muted());
            pad->button(PadInput::DpadRight, true);
            pad->button(PadInput::DpadRight, false);
            QCOMPARE(grid->property("currentIndex").toInt(), 0);
            pad->button(PadInput::Guide, false);
            QVERIFY(home.isEmpty());
            QTRY_VERIFY(v->idle());
            QVERIFY(v->muted());
            // The d-pad without PS is the grid's again, PS alone the menu's.
            pad->button(PadInput::DpadRight, true);
            pad->button(PadInput::DpadRight, false);
            QCOMPARE(grid->property("currentIndex").toInt(), 1);
            pad->button(PadInput::Guide, true);
            pad->button(PadInput::Guide, false);
            QCOMPARE(home.size(), 1);

            // From the command line: a step unmutes; no step only reads.
            QCOMPARE(cli({QStringLiteral("kiosk"), QStringLiteral("volume"), QStringLiteral("down"), QStringLiteral("--json")}, &out), 0);
            const QJsonObject o = QJsonDocument::fromJson(out).object();
            QCOMPARE(o.value(QLatin1String("level")).toInt(), top - Volume::kStep);
            QCOMPARE(o.value(QLatin1String("muted")).toBool(), false);
            QTRY_VERIFY(v->idle());
            QCOMPARE(cli({QStringLiteral("kiosk"), QStringLiteral("volume")}, &out), 0);
            QCOMPARE(out.trimmed(), QByteArray::number(top - Volume::kStep) + '%');
            // Changed elsewhere: the answer is read, not remembered.
            QVERIFY(setState("wpctl", "0.20 1"));
            QCOMPARE(cli({QStringLiteral("kiosk"), QStringLiteral("volume")}, &out), 0);
            QCOMPARE(out.trimmed(), QByteArray("20% (muted)"));
            QCOMPARE(cli({QStringLiteral("kiosk"), QStringLiteral("volume"), QStringLiteral("louder")}, &out), 2);

            QVERIFY2(warnings.isEmpty(), qPrintable(warnings.isEmpty() ? QString() : warnings.first().toString()));
        }
        QCOMPARE(cli({QStringLiteral("kiosk"), QStringLiteral("volume"), QStringLiteral("up")}, &out), 1);

        // pactl: no limit of its own, so the step is worked out here; over
        // 100% (set by something else) stays where it is.
        QVERIFY(setState("pactl", "30 0"));
        Volume pa;
        pa.setTool(Volume::Pactl, bin + QStringLiteral("/pactl"));
        QSignalSpy shown(&pa, &Volume::shown);
        pa.refresh();
        QTRY_VERIFY(pa.idle());
        QCOMPARE(pa.level(), 30);
        QVERIFY(pa.up());
        QTRY_VERIFY(pa.idle());
        QCOMPARE(pa.level(), 35);
        QVERIFY(pa.toggleMute());
        QTRY_VERIFY(pa.idle());
        QVERIFY(pa.muted());
        QCOMPARE(state("pactl"), QStringLiteral("35 1"));
        QVERIFY(pa.down());
        QTRY_VERIFY(pa.idle());
        QCOMPARE(state("pactl"), QStringLiteral("30 0"));
        QVERIFY(!pa.muted());
        QCOMPARE(shown.size(), 3);
        QVERIFY(!pa.step(QStringLiteral("louder")));
        QVERIFY(setState("pactl", "98 0"));
        pa.refresh();
        QTRY_VERIFY(pa.idle());
        QVERIFY(pa.up());
        QTRY_VERIFY(pa.idle());
        QCOMPARE(state("pactl"), QStringLiteral("100 0"));
        QVERIFY(setState("pactl", "120 0"));
        pa.refresh();
        QTRY_VERIFY(pa.idle());
        QVERIFY(pa.up());
        QTRY_VERIFY(pa.idle());
        QCOMPARE(pa.level(), 120);
        // Nothing to do it with.
        Volume none;
        none.setTool(Volume::None, QString());
        QVERIFY(!none.available());
        QVERIFY(!none.up());

        // Ctrl+Alt read from the keyboards themselves: each keyboard holds
        // its own modifiers; ↑↓ repeat when held, M does not.
        VolumeKeys keys;
        QSignalSpy pressed(&keys, &VolumeKeys::pressed);
        keys.evdevKey(1, KEY_LEFTCTRL, 1);
        keys.evdevKey(2, KEY_RIGHTALT, 1);
        keys.evdevKey(1, KEY_UP, 1);
        QVERIFY(pressed.isEmpty());
        keys.evdevKey(1, KEY_LEFTALT, 1);
        keys.evdevKey(1, KEY_UP, 1);
        keys.evdevKey(1, KEY_UP, 2);
        keys.evdevKey(1, KEY_UP, 0);
        keys.evdevKey(1, KEY_M, 1);
        keys.evdevKey(1, KEY_M, 2);
        keys.evdevKey(1, KEY_LEFTCTRL, 0);
        keys.evdevKey(1, KEY_DOWN, 1);
        QCOMPARE(pressed.size(), 3);
        QCOMPARE(pressed.at(0).at(0).toString(), QStringLiteral("up"));
        QCOMPARE(pressed.at(1).at(0).toString(), QStringLiteral("up"));
        QCOMPARE(pressed.at(2).at(0).toString(), QStringLiteral("mute"));
    }

    // What `trebucket serve` asks the kiosk for Home Assistant, on the front
    // socket (frontbridge.h).
    void frontBridge()
    {
        QVERIFY(writeFile(g_tmp->filePath(QStringLiteral("bin/wpctl.state")), "0.40 0"));
        Kiosk kiosk;
        QString err, listenErr;
        QVERIFY2(kiosk.init(&err, &listenErr), qPrintable(err));
        QQmlApplicationEngine engine;
        QVERIFY2(kiosk.show(&engine, true, &err), qPrintable(err));
        QQuickWindow *w = kiosk.window();
        QVERIFY(QTest::qWaitForWindowExposed(w));
        QQuickItem *grid = find<QQuickItem>(w, "grid");
        QVERIFY(grid);

        FrontClient client;
        QList<QJsonObject> events;
        connect(&client, &FrontClient::event, this, [&events](const QJsonObject &e) { events << e; });
        client.start();
        QTRY_VERIFY(client.connected());
        QJsonObject st = client.state();
        QCOMPARE(st.value(QLatin1String("front")).toString(), QStringLiteral("kiosk"));
        QCOMPARE(st.value(QLatin1String("inFront")).toString(), QStringLiteral("frontend"));
        QVERIFY(st.value(QLatin1String("keys")).toArray().contains(QStringLiteral("up")));
        QVERIFY(st.value(QLatin1String("sessions")).toArray().isEmpty());
        QVERIFY(st.value(QLatin1String("starting")).isNull());
        QTRY_COMPARE(client.state().value(QLatin1String("volume")).toObject().value(QLatin1String("level")).toInt(), 40);

        const auto ask = [&client](const QJsonObject &req) {
            QJsonObject out;
            bool done = false;
            client.request(req, [&](const QJsonObject &a) {
                out = a;
                done = true;
            });
            QTest::qWaitFor([&done] { return done; }, 10000);
            return out;
        };
        const auto cmd = [](const char *c, QJsonObject o = {}) {
            o.insert(QStringLiteral("cmd"), QLatin1String(c));
            return o;
        };

        // Buttons go to the kiosk while it is in front.
        grid->setProperty("currentIndex", 0);
        QJsonObject a = ask(cmd("key", {{QStringLiteral("key"), QStringLiteral("right")}}));
        QVERIFY2(a.value(QLatin1String("ok")).toBool(), qPrintable(QJsonDocument(a).toJson()));
        QCOMPARE(a.value(QLatin1String("to")).toString(), QStringLiteral("frontend"));
        QTRY_COMPARE(grid->property("currentIndex").toInt(), 1);
        QCOMPARE(ask(cmd("key", {{QStringLiteral("key"), QStringLiteral("nope")}})).value(QLatin1String("error")).toString(),
                 QStringLiteral("usage"));
        QCOMPARE(ask(cmd("explode")).value(QLatin1String("error")).toString(), QStringLiteral("usage"));

        // The volume, set outright.
        a = ask(cmd("volume", {{QStringLiteral("level"), 55}}));
        QVERIFY2(a.value(QLatin1String("ok")).toBool(), qPrintable(QJsonDocument(a).toJson()));
        QCOMPARE(a.value(QLatin1String("volume")).toObject().value(QLatin1String("level")).toInt(), 55);

        // Who plays: only a profile there is.
        QCOMPARE(ask(cmd("profile", {{QStringLiteral("profile"), QStringLiteral("nobody")}})).value(QLatin1String("error")).toString(),
                 QStringLiteral("not_found"));
        QCOMPARE(ask(cmd("launch", {{QStringLiteral("folder"), game("zulu")}, {QStringLiteral("profile"), QStringLiteral("nobody")}}))
                     .value(QLatin1String("error")).toString(),
                 QStringLiteral("not_found"));

        // A launch; no power while it runs; the end comes as an event.
        QSignalSpy ended(&kiosk, &Kiosk::gameEnded);
        a = ask(cmd("launch", {{QStringLiteral("folder"), game("zulu")}}));
        QVERIFY2(a.value(QLatin1String("ok")).toBool(), qPrintable(QJsonDocument(a).toJson()));
        QCOMPARE(ask(cmd("launch", {{QStringLiteral("folder"), game("zulu")}})).value(QLatin1String("error")).toString(),
                 QStringLiteral("cannot_launch"));
        QCOMPARE(ask(cmd("power", {{QStringLiteral("action"), QStringLiteral("reboot")}})).value(QLatin1String("error")).toString(),
                 QStringLiteral("game_running"));
        QCOMPARE(ask(cmd("power", {{QStringLiteral("action"), QStringLiteral("explode")}})).value(QLatin1String("error")).toString(),
                 QStringLiteral("usage"));
        QVERIFY(ended.wait(20000));
        QTRY_VERIFY(std::any_of(events.begin(), events.end(), [this](const QJsonObject &e) {
            return e.value(QLatin1String("event")).toString() == QLatin1String("ended")
                   && e.value(QLatin1String("folder")).toString() == game("zulu");
        }));
        QTRY_VERIFY(client.state().value(QLatin1String("sessions")).toArray().isEmpty()
                    && client.state().value(QLatin1String("starting")).isNull());
        QCOMPARE(ask(cmd("stop")).value(QLatin1String("error")).toString(), QStringLiteral("not_running"));
        QCOMPARE(ask(cmd("pause")).value(QLatin1String("error")).toString(), QStringLiteral("not_running"));

        // Gamepad batteries, from the kernel's power_supply devices.
        const QString ps = g_tmp->filePath(QStringLiteral("power_supply"));
        QVERIFY(writeFile(ps + QStringLiteral("/BAT0/scope"), "System\n"));
        QVERIFY(writeFile(ps + QStringLiteral("/BAT0/capacity"), "90\n"));
        QVERIFY(writeFile(ps + QStringLiteral("/ps-controller-battery-aa/scope"), "Device\n"));
        QVERIFY(writeFile(ps + QStringLiteral("/ps-controller-battery-aa/capacity"), "65\n"));
        QVERIFY(writeFile(ps + QStringLiteral("/ps-controller-battery-aa/model_name"), "Wireless Controller\n"));
        QVERIFY(writeFile(ps + QStringLiteral("/ps-controller-battery-aa/status"), "Discharging\n"));
        QVERIFY(writeFile(ps + QStringLiteral("/hid-xpad/scope"), "Device\n"));
        QVERIFY(writeFile(ps + QStringLiteral("/hid-xpad/capacity_level"), "Low\n"));
        const QJsonArray pads = FrontBridge::readGamepads(ps);
        QCOMPARE(pads.size(), 2);
        QCOMPARE(pads[0].toObject().value(QLatin1String("name")).toString(), QStringLiteral("hid-xpad"));
        QCOMPARE(pads[0].toObject().value(QLatin1String("level")).toInt(), 20);
        QCOMPARE(pads[1].toObject().value(QLatin1String("name")).toString(), QStringLiteral("Wireless Controller"));
        QCOMPARE(pads[1].toObject().value(QLatin1String("level")).toInt(), 65);
        QCOMPARE(pads[1].toObject().value(QLatin1String("status")).toString(), QStringLiteral("Discharging"));
        QVERIFY(client.state().value(QLatin1String("gamepads")).isArray());

        // A second front end leaves the socket to the first.
        FrontControl other(QStringLiteral("window"));
        QVERIFY(!other.listen(&err));
        QVERIFY(err.contains(QLatin1String("another")));
    }

    // The library's sections (platforms split from "Windows / Linux"),
    // favourites, search with the on-screen keyboard, the settings and the
    // prefs they keep, the details page's notes in the viewer.
    void browse()
    {
        const auto set = [](const char *g, const char *field, const char *value) {
            return trebucket({QStringLiteral("set"), game(g), QLatin1String(field), QString::fromUtf8(value)});
        };
        QCOMPARE(set("zulu", "platform", "Windows / Linux"), 0);
        QCOMPARE(set("zulu", "year", "1999"), 0);
        QCOMPARE(set("alpha", "platform", "DOS"), 0);
        QCOMPARE(set("alpha", "year", "1995"), 0);
        QCOMPARE(set("alpha", "notes", "A *planet* far away."), 0);
        QCOMPARE(set("alpha", "links", R"([{"title":"Manual","url":"manual.pdf"}])"), 0);
        {
            QPdfWriter pdf(game("alpha/manual.pdf"));
            QPainter p(&pdf);
            p.setFont(QFont(QStringLiteral("sans"), 40));
            p.drawText(QRect(0, 0, pdf.width(), pdf.height() / 2), Qt::AlignCenter, QStringLiteral("Page one"));
            pdf.newPage();
            p.drawText(QRect(0, 0, pdf.width(), pdf.height() / 2), Qt::AlignCenter, QStringLiteral("Page two"));
        }
        {
            // Zulu Dawn played once (keysAndLaunch does, when it runs).
            GameList list;
            QString err;
            QVERIFY2(list.reload(nullptr, &err), qPrintable(err));
            const int zulu = list.indexOf(game("zulu"));
            QVERIFY(zulu >= 0);
            if (list.data(list.index(zulu), GameList::LastPlayedRole).toString().isEmpty())
                QCOMPARE(trebucket({QStringLiteral("launch"), QStringLiteral("zulu-dawn"), QStringLiteral("--wait")}), 0);
        }

        Kiosk kiosk;
        QString err;
        QVERIFY2(kiosk.init(&err), qPrintable(err));
        QQmlApplicationEngine engine;
        QList<QQmlError> warnings;
        connect(&engine, &QQmlApplicationEngine::warnings, this,
                [&warnings](const QList<QQmlError> &w) { warnings << w; });
        QVERIFY2(kiosk.show(&engine, true, &err), qPrintable(err));
        QQuickWindow *w = kiosk.window();
        QVERIFY(QTest::qWaitForWindowExposed(w));
        w->requestActivate();
        QVERIFY(QTest::qWaitForWindowActive(w));
        auto *games = qobject_cast<GameList *>(kiosk.games());
        auto *filter = qobject_cast<GameFilter *>(kiosk.filter());
        QQuickItem *grid = find<QQuickItem>(w, "grid");

        // Platforms, each game under every one it names.
        QStringList names;
        for (const QVariant &p : games->platforms())
            names << p.toMap().value(QStringLiteral("name")).toString();
        QCOMPARE(names, QStringList({QStringLiteral("DOS"), QStringLiteral("Linux"), QStringLiteral("Windows")}));
        filter->setSection(QStringLiteral("platform:Linux"));
        QCOMPARE(filter->count(), 1);
        QCOMPARE(filter->folderAt(0), game("zulu"));
        filter->setSection(QStringLiteral("platform:dos"));
        QCOMPARE(filter->count(), 1);
        QCOMPARE(filter->folderAt(0), game("alpha"));
        filter->setSection(QStringLiteral("recent"));   // only what was played
        QCOMPARE(filter->count(), 1);
        QCOMPARE(filter->folderAt(0), game("zulu"));
        filter->setSection(QStringLiteral("all"));
        filter->setSortBy(QStringLiteral("year"));
        QCOMPARE(filter->folderAt(0), game("alpha"));
        filter->setSortBy(QStringLiteral("recent"));
        QCOMPARE(filter->folderAt(0), game("zulu"));
        filter->setSortBy(QStringLiteral("title"));
        QCOMPARE(filter->folderAt(0), game("alpha"));

        // Esc opens the menu; ↓ shows each section as it passes, down to
        // the last platform; ↑ from the top one goes to the buttons (power,
        // settings, search), →← between them.
        QTest::keyClick(w, Qt::Key_Escape);
        QVERIFY(w->property("menuOpen").toBool());
        QTest::keyClick(w, Qt::Key_Down);
        QCOMPARE(filter->section(), QStringLiteral("recent"));
        QCOMPARE(grid->property("count").toInt(), 1);
        for (int i = 0; i < 10; ++i)
            QTest::keyClick(w, Qt::Key_Down);
        QCOMPARE(filter->section(), QStringLiteral("platform:Windows"));   // the last one
        for (int i = 0; i < 10 && !w->property("menuOnTop").toBool(); ++i)
            QTest::keyClick(w, Qt::Key_Up);
        QCOMPARE(filter->section(), QStringLiteral("all"));
        QCOMPARE(w->property("menuIndex").toInt(), 0);   // power
        QTest::keyClick(w, Qt::Key_Up);                   // nothing above
        QCOMPARE(w->property("menuIndex").toInt(), 0);
        QTest::keyClick(w, Qt::Key_Right);
        QCOMPARE(w->property("menuIndex").toInt(), 1);   // settings
        shot(w, "menu");
        QTest::keyClick(w, Qt::Key_Return);
        QVERIFY(!w->property("menuOpen").toBool());
        QCOMPARE(w->property("page").toString(), QStringLiteral("settings"));
        shot(w, "settings");

        // The settings: → changes the covers in a row, ↓ → the order; both
        // kept in kiosk.json.
        QObject *settings = find<QObject>(w, "settings");
        // (No profiles yet: it starts on "Add a profile…".)
        QCOMPARE(settings->property("row").toMap().value(QStringLiteral("act")).toString(), QStringLiteral("addProfile"));
        QTest::keyClick(w, Qt::Key_Down);
        QCOMPARE(settings->property("row").toMap().value(QStringLiteral("key")).toString(), QStringLiteral("columns"));
        QTest::keyClick(w, Qt::Key_Right);
        QCOMPARE(kiosk.prefs().value(QStringLiteral("columns")).toInt(), 7);
        QTest::keyClick(w, Qt::Key_Down);
        QTest::keyClick(w, Qt::Key_Return);   // Enter goes round the values too
        QCOMPARE(kiosk.prefs().value(QStringLiteral("sort")).toString(), QStringLiteral("recent"));
        QCOMPARE(filter->sortBy(), QStringLiteral("recent"));
        QTest::keyClick(w, Qt::Key_Left);
        QCOMPARE(filter->sortBy(), QStringLiteral("title"));
        QVERIFY(QFile::exists(g_tmp->filePath(QStringLiteral("XDG_CONFIG_HOME/trebucket/kiosk.json"))));
        // ← on an action opens the menu; Esc there goes back.
        QTest::keyClick(w, Qt::Key_End);
        for (int i = 0; i < 16; ++i)
            QTest::keyClick(w, Qt::Key_Down);
        // Forbidding code execution is the last row, and asks; it cannot be
        // taken back from here, so the answer here is no.
        QCOMPARE(settings->property("row").toMap().value(QStringLiteral("act")).toString(), QStringLiteral("forbidCode"));
        QTest::keyClick(w, Qt::Key_Return);
        QObject *choice = find<QObject>(w, "choice");
        QVERIFY(choice->property("visible").toBool());
        QCOMPARE(choice->property("purpose").toString(), QStringLiteral("forbidCode"));
        QTest::keyClick(w, Qt::Key_Escape);
        QVERIFY(!choice->property("visible").toBool());
        QVERIFY(kiosk.codeExecutionAllowed());
        // Up a few rows: the games' network, kept in the settings
        // (network/blockGames), not in kiosk.json.
        auto rowKey = [&] { return settings->property("row").toMap().value(QStringLiteral("key")).toString(); };
        for (int i = 0; i < 6 && rowKey() != QLatin1String("gameNetwork"); ++i)
            QTest::keyClick(w, Qt::Key_Up);
        QCOMPARE(rowKey(), QStringLiteral("gameNetwork"));
        QVERIFY(!kiosk.gamesNetworkBlocked());
        QTest::keyClick(w, Qt::Key_Right);
        QVERIFY(kiosk.gamesNetworkBlocked());
        QVERIFY(gamesNetworkBlocked());
        QVERIFY(!kiosk.prefs().contains(QStringLiteral("gameNetwork")));
        const auto offline = [games] {
            return games->data(games->index(0), GameList::VersionsRole).toList().value(0).toMap().value(QStringLiteral("offline")).toBool();
        };
        QVERIFY(offline());
        // Blocked, the next row lets a game's own config lift it.
        QTest::keyClick(w, Qt::Key_Down);
        QCOMPARE(rowKey(), QStringLiteral("gameNetworkOverride"));
        QTest::keyClick(w, Qt::Key_Right);
        QVERIFY(kiosk.gamesMayLiftNetworkBlock());
        QVERIFY(gamesMayLiftNetworkBlock());
        QVERIFY(offline());   // no "network": true here
        QTest::keyClick(w, Qt::Key_Left);
        QVERIFY(!gamesMayLiftNetworkBlock());
        QTest::keyClick(w, Qt::Key_Up);
        QCOMPARE(rowKey(), QStringLiteral("gameNetwork"));
        QTest::keyClick(w, Qt::Key_Left);
        QVERIFY(!gamesNetworkBlocked());
        QVERIFY(!offline());
        QTest::keyClick(w, Qt::Key_Down);
        QVERIFY(rowKey() != QLatin1String("gameNetworkOverride"));   // gone with the block
        QTest::keyClick(w, Qt::Key_Up);
        QTest::keyClick(w, Qt::Key_End);
        for (int i = 0; i < 16; ++i)
            QTest::keyClick(w, Qt::Key_Down);
        QCOMPARE(settings->property("row").toMap().value(QStringLiteral("act")).toString(), QStringLiteral("forbidCode"));
        QTest::keyClick(w, Qt::Key_Left);
        QVERIFY(w->property("menuOpen").toBool());
        QCOMPARE(w->property("menuIndex").toInt(), 1);   // on the settings button

        // The power button: sleep, restart, power off where the machine
        // allows them, and quit, the last; each asks again.
        QTest::keyClick(w, Qt::Key_Left);
        QCOMPARE(w->property("menuIndex").toInt(), 0);
        QTest::keyClick(w, Qt::Key_Return);
        QVERIFY(choice->property("visible").toBool());
        QCOMPARE(choice->property("purpose").toString(), QStringLiteral("power"));
        const QVariantList powerOptions = choice->property("options").toList();
        QCOMPARE(powerOptions.last().toMap().value(QStringLiteral("act")).toString(), QStringLiteral("quit"));
        int allowed = 0;
        for (const QVariant &v : kiosk.powerActions())
            allowed += v.toBool();
        QCOMPARE(powerOptions.size(), 1 + allowed);
        shot(w, "power");
        for (int i = 0; i < powerOptions.size(); ++i)
            QTest::keyClick(w, Qt::Key_Down);
        QTest::keyClick(w, Qt::Key_Return);   // asks first
        shot(w, "choice");
        QVERIFY(choice->property("visible").toBool());
        QCOMPARE(choice->property("purpose").toString(), QStringLiteral("quit"));
        QTest::keyClick(w, Qt::Key_Escape);
        QVERIFY(!choice->property("visible").toBool());
        QVERIFY(w->property("menuOpen").toBool());

        // The menu's "All games", then F makes a favourite: the star, the
        // Favourites section, kept per profile.
        QTest::keyClick(w, Qt::Key_Down);
        QTest::keyClick(w, Qt::Key_Return);
        QCOMPARE(filter->section(), QStringLiteral("all"));
        QCOMPARE(w->property("page").toString(), QStringLiteral("grid"));
        QCOMPARE(grid->property("columns").toInt(), 7);
        shot(w, "grid");
        QTest::keyClick(w, Qt::Key_End);
        QTest::keyClick(w, Qt::Key_F);
        QVERIFY(games->data(games->index(games->indexOf(game("zulu"))), GameList::FavoriteRole).toBool());
        QTest::keyClick(w, Qt::Key_Tab);   // Recently played
        QTest::keyClick(w, Qt::Key_Tab);   // Favourites
        QCOMPARE(filter->section(), QStringLiteral("favorites"));
        QCOMPARE(filter->count(), 1);
        // Taken off there, it leaves the section.
        QTest::keyClick(w, Qt::Key_F);
        QCOMPARE(filter->count(), 0);
        QVERIFY(find<QQuickItem>(w, "emptyText")->isVisible());
        QTest::keyClick(w, Qt::Key_F);   // nothing selected: nothing happens
        QCOMPARE(filter->count(), 0);
        QTest::keyClick(w, Qt::Key_Backtab);
        QTest::keyClick(w, Qt::Key_Backtab);
        QCOMPARE(filter->section(), QStringLiteral("all"));
        QTest::keyClick(w, Qt::Key_Home);
        QTest::keyClick(w, Qt::Key_F);   // alpha Centauri
        {
            QFile f(g_tmp->filePath(QStringLiteral("XDG_CONFIG_HOME/trebucket/kiosk.json")));
            QVERIFY(f.open(QIODevice::ReadOnly));
            QVERIFY(f.readAll().contains("alpha-centauri"));
        }

        // Search: typing filters at once, Enter keeps it; Esc on a second
        // search puts the first back.
        QObject *keyboard = find<QObject>(w, "keyboard");
        QTest::keyClick(w, Qt::Key_Slash);
        QVERIFY(keyboard->property("visible").toBool());
        QCOMPARE(filter->section(), QStringLiteral("search"));
        for (const char c : {'d', 'a', 'w', 'n'})
            QTest::keyClick(w, c);
        QCOMPARE(filter->search(), QStringLiteral("dawn"));
        QCOMPARE(filter->count(), 1);
        shot(w, "keyboard");
        QTest::keyClick(w, Qt::Key_Return);
        QVERIFY(!keyboard->property("visible").toBool());
        QCOMPARE(filter->count(), 1);
        QCOMPARE(grid->property("count").toInt(), 1);
        QTest::keyClick(w, Qt::Key_Slash);
        QTest::keyClick(w, Qt::Key_Backspace);
        QTest::keyClick(w, Qt::Key_Backspace);
        QCOMPARE(filter->search(), QStringLiteral("da"));
        QTest::keyClick(w, Qt::Key_Escape);
        QCOMPARE(filter->search(), QStringLiteral("dawn"));
        QCOMPARE(filter->section(), QStringLiteral("search"));
        // The pad's keyboard: arrows move over the keys, ✕ types one.
        PadInput *pad = kiosk.pad();
        const auto press = [pad](PadInput::Button b) {
            pad->button(b, true);
            pad->button(b, false);
        };
        press(PadInput::Back);   // Share/Select: search
        QVERIFY(keyboard->property("visible").toBool());
        press(PadInput::West);   // delete the lot
        press(PadInput::West);
        press(PadInput::West);
        press(PadInput::West);
        QCOMPARE(filter->search(), QString());
        QCOMPARE(filter->count(), 2);
        press(PadInput::DpadRight);   // q w
        press(PadInput::DpadRight);   // e
        press(PadInput::South);
        QCOMPARE(keyboard->property("text").toString(), QStringLiteral("e"));
        press(PadInput::Start);   // done
        QVERIFY(!keyboard->property("visible").toBool());
        QCOMPARE(filter->search(), QStringLiteral("e"));
        // The search stays in the menu as a section while there is one;
        // the search button types another.
        const auto menuHasSearch = [w] {
            for (const QVariant &v : w->property("menuItems").toList()) {
                const QVariantMap m = v.toMap();
                if (m.value(QStringLiteral("kind")) == QLatin1String("section")
                    && m.value(QStringLiteral("section")) == QLatin1String("search"))
                    return true;
            }
            return false;
        };
        QVERIFY(menuHasSearch());
        QTest::keyClick(w, Qt::Key_Escape);
        QVERIFY(w->property("menuOpen").toBool());
        QVERIFY(!w->property("menuOnTop").toBool());
        for (int i = 0; i < 10 && !w->property("menuOnTop").toBool(); ++i)
            QTest::keyClick(w, Qt::Key_Up);
        QTest::keyClick(w, Qt::Key_Right);
        QTest::keyClick(w, Qt::Key_Right);
        QTest::keyClick(w, Qt::Key_Right);   // nothing right of search
        QCOMPARE(w->property("menuIndex").toInt(), 2);
        QTest::keyClick(w, Qt::Key_Return);
        QVERIFY(!w->property("menuOpen").toBool());
        QVERIFY(keyboard->property("visible").toBool());
        QTest::keyClick(w, Qt::Key_Escape);
        QCOMPARE(filter->search(), QStringLiteral("e"));
        // Emptied and done: back to the section before, and out of the menu.
        QTest::keyClick(w, Qt::Key_Slash);
        QTest::keyClick(w, Qt::Key_Backspace);
        QTest::keyClick(w, Qt::Key_Return);
        QCOMPARE(filter->section(), QStringLiteral("all"));
        QVERIFY(!menuHasSearch());

        // Details: the facts, the notes behind "About the game" in the viewer.
        QTest::keyClick(w, Qt::Key_Home);
        QTest::keyClick(w, Qt::Key_Return);
        QCOMPARE(w->property("page").toString(), QStringLiteral("details"));
        shot(w, "details");
        const QVariantMap info = kiosk.details(game("alpha"));
        QCOMPARE(info.value(QStringLiteral("notes")).toString(), QStringLiteral("A *planet* far away."));
        bool hasYear = false;
        for (const QVariant &f : info.value(QStringLiteral("facts")).toList())
            hasYear |= f.toMap().value(QStringLiteral("value")).toString() == QLatin1String("1995");
        QVERIFY(hasYear);
        QObject *details = find<QObject>(w, "details");
        QStringList kinds;
        for (const QVariant &a : details->property("actions").toList())
            kinds << a.toMap().value(QStringLiteral("kind")).toString();
        QCOMPARE(kinds, QStringList({QStringLiteral("play"), QStringLiteral("favorite"), QStringLiteral("about"), QStringLiteral("link")}));
        QCOMPARE(details->property("current").toInt(), 0);
        QTest::keyClick(w, Qt::Key_Down);
        QTest::keyClick(w, Qt::Key_Down);
        QTest::keyClick(w, Qt::Key_Return);
        QCOMPARE(w->property("page").toString(), QStringLiteral("viewer"));
        QCOMPARE(find<QObject>(w, "viewer")->property("kind").toString(), QStringLiteral("text"));
        shot(w, "viewer");
        QTest::keyClick(w, Qt::Key_Escape);
        QCOMPARE(w->property("page").toString(), QStringLiteral("details"));
        // The manual: in the PDF viewer, → turns the page.
        QTest::keyClick(w, Qt::Key_Down);
        QTest::keyClick(w, Qt::Key_Return);
        if (kiosk.canShowPdf()) {
            QTRY_COMPARE(w->property("page").toString(), QStringLiteral("viewer"));
            QObject *viewer = find<QObject>(w, "viewer");
            QCOMPARE(viewer->property("kind").toString(), QStringLiteral("pdf"));
            QTRY_VERIFY(viewer->property("pdf").value<QObject *>());
            QObject *pdfPage = viewer->property("pdf").value<QObject *>();
            QTRY_COMPARE(pdfPage->property("pageCount").toInt(), 2);
            shot(w, "pdf");
            QTest::keyClick(w, Qt::Key_Right);
            QCOMPARE(pdfPage->property("page").toInt(), 1);
            QTest::keyClick(w, Qt::Key_Escape);
            QCOMPARE(w->property("page").toString(), QStringLiteral("details"));
        } else {
            QCOMPARE(w->property("page").toString(), QStringLiteral("details"));
        }

        QVERIFY2(warnings.isEmpty(), qPrintable(warnings.isEmpty() ? QString() : warnings.first().toString()));
    }

    // With two profiles the kiosk opens on "Who is playing?" and starts
    // nothing until someone is picked; the play time is the picked one's.
    void profiles()
    {
        QVERIFY(QFile::exists(game("zulu/stats.json")));
        QCOMPARE(trebucket({QStringLiteral("profile"), QStringLiteral("add"), QStringLiteral("Ada")}), 0);
        QVERIFY(QFile::exists(game("zulu/stats.ada.json")));   // the first profile gets the old play time
        // ... and the kiosk's prefs and favourites (browse() made them).
        QVERIFY(!QFile::exists(g_tmp->filePath(QStringLiteral("XDG_CONFIG_HOME/trebucket/kiosk.json"))));
        QVERIFY(QFile::exists(g_tmp->filePath(QStringLiteral("XDG_CONFIG_HOME/trebucket/kiosk.ada.json"))));
        QCOMPARE(trebucket({QStringLiteral("profile"), QStringLiteral("add"), QStringLiteral("Bo")}), 0);

        Kiosk kiosk;
        QString err;
        QVERIFY2(kiosk.init(&err), qPrintable(err));
        QVERIFY(kiosk.needsProfile());
        QCOMPARE(kiosk.profiles().size(), 2);
        QQmlApplicationEngine engine;
        QList<QQmlError> warnings;
        connect(&engine, &QQmlApplicationEngine::warnings, this,
                [&warnings](const QList<QQmlError> &w) { warnings << w; });
        QVERIFY2(kiosk.show(&engine, true, &err), qPrintable(err));
        QQuickWindow *w = kiosk.window();
        QVERIFY(QTest::qWaitForWindowExposed(w));
        w->requestActivate();
        QVERIFY(QTest::qWaitForWindowActive(w));
        QCOMPARE(w->property("page").toString(), QStringLiteral("profiles"));
        QCOMPARE(find<QObject>(w, "profileName")->property("text").toString(), QStringLiteral("Who is playing?"));

        // Esc goes to the games, but playing asks again.
        QTest::keyClick(w, Qt::Key_Escape);
        QCOMPARE(w->property("page").toString(), QStringLiteral("grid"));
        QTest::keyClick(w, Qt::Key_Return);
        QTest::keyClick(w, Qt::Key_Return);
        QCOMPARE(w->property("page").toString(), QStringLiteral("profiles"));
        QCOMPARE(kiosk.startingFolder(), QString());

        // → Bo, Enter: Bo plays here (stored on this machine).
        QTest::keyClick(w, Qt::Key_Right);
        QTest::keyClick(w, Qt::Key_Return);
        QCOMPARE(w->property("page").toString(), QStringLiteral("grid"));
        QCOMPARE(kiosk.profile(), QStringLiteral("bo"));
        QCOMPARE(currentProfile(), QStringLiteral("bo"));
        QCOMPARE(find<QObject>(w, "profileName")->property("text").toString(), QStringLiteral("Bo"));
        auto *games = qobject_cast<GameList *>(kiosk.games());
        const int zulu = games->indexOf(game("zulu"));
        QVERIFY(games->data(games->index(zulu), GameList::LastPlayedRole).toString().isEmpty());   // Bo never played

        QSignalSpy ended(&kiosk, &Kiosk::gameEnded);
        StartedSpy started(kiosk);
        find<QQuickItem>(w, "grid")->setProperty("currentIndex", zulu);
        QTest::keyClick(w, Qt::Key_Return);
        QTest::keyClick(w, Qt::Key_Return);
        QCOMPARE(started.take(), QStringList{game("zulu")});
        QVERIFY(ended.wait(20000));
        QVERIFY(ended.first().at(1).toBool());
        QVERIFY(QFile::exists(game("zulu/stats.bo.json")));
        QVERIFY(!games->data(games->index(zulu), GameList::LastPlayedRole).toString().isEmpty());

        // P from the grid opens the picker on the one playing.
        QTest::keyClick(w, Qt::Key_Escape);
        QTest::keyClick(w, Qt::Key_P);
        QCOMPARE(w->property("page").toString(), QStringLiteral("profiles"));
        QCOMPARE(find<QObject>(w, "profileList")->property("currentIndex").toInt(), 1);
        QTest::keyClick(w, Qt::Key_Left);
        QTest::keyClick(w, Qt::Key_Return);
        QCOMPARE(currentProfile(), QStringLiteral("ada"));

        QVERIFY2(warnings.isEmpty(), qPrintable(warnings.isEmpty() ? QString() : warnings.first().toString()));
    }

    // A split game asks who plays, one pad at a time. (Ada plays here, Bo is
    // the other profile: see profiles().)
    void whoPlays()
    {
        QCOMPARE(trebucket({QStringLiteral("set"), game("zulu"), QStringLiteral("maxPlayers"), QStringLiteral("2")}), 0);
        QCOMPARE(trebucket({QStringLiteral("set"), game("zulu"), QStringLiteral("isMultiplayer"), QStringLiteral("\"split\"")}), 0);
        const QString seen = g_tmp->filePath(QStringLiteral("players-seen"));
        const auto players = [&seen] {
            QFile f(seen);
            return f.open(QIODevice::ReadOnly) ? QString::fromUtf8(f.readAll()) : QString();
        };

        Kiosk kiosk;
        QString err;
        QVERIFY2(kiosk.init(&err), qPrintable(err));
        QQmlApplicationEngine engine;
        QList<QQmlError> warnings;
        connect(&engine, &QQmlApplicationEngine::warnings, this,
                [&warnings](const QList<QQmlError> &w) { warnings << w; });
        QVERIFY2(kiosk.show(&engine, true, &err), qPrintable(err));
        QQuickWindow *w = kiosk.window();
        QVERIFY(QTest::qWaitForWindowExposed(w));
        w->requestActivate();
        QVERIFY(QTest::qWaitForWindowActive(w));
        auto *games = qobject_cast<GameList *>(kiosk.games());
        QObject *who = find<QObject>(w, "whoPlays");
        QSignalSpy ended(&kiosk, &Kiosk::gameEnded);
        StartedSpy started(kiosk);
        const auto pad = [&kiosk](const char *key, const char *what) {
            Q_EMIT kiosk.padPressed(QLatin1String(key), QStringLiteral("Pad ") + QLatin1String(key), QLatin1String(what));
        };
        const auto seats = [who] { return who->property("seats").toList(); };
        const auto seat = [&seats](int i) { return seats().at(i).toMap().value(QStringLiteral("profile")).toString(); };
        const auto play = [&] {
            find<QQuickItem>(w, "grid")->setProperty("currentIndex", games->indexOf(game("zulu")));
            QTest::keyClick(w, Qt::Key_Return);
            QTest::keyClick(w, Qt::Key_Return);
        };

        // No pad to tell the players apart by: just play.
        kiosk.setPadsForTest({});
        play();
        QVERIFY(!who->property("visible").toBool());
        QCOMPARE(started.take(), QStringList{game("zulu")});
        QVERIFY(ended.wait(20000));
        QTest::keyClick(w, Qt::Key_Escape);

        kiosk.setPadsForTest({QVariantMap{{QStringLiteral("key"), QStringLiteral("a")}, {QStringLiteral("name"), QStringLiteral("Pad a")}},
                              QVariantMap{{QStringLiteral("key"), QStringLiteral("b")}, {QStringLiteral("name"), QStringLiteral("Pad b")}},
                              QVariantMap{{QStringLiteral("key"), QStringLiteral("c")}, {QStringLiteral("name"), QStringLiteral("Pad c")}}});
        play();
        QVERIFY(who->property("visible").toBool());
        QCOMPARE(kiosk.startingFolder(), QString());
        shot(w, "whoplays-empty");

        // The first pad is the profile in use, the next the free one; there
        // is room for two; a pad cannot start with nobody on it.
        pad("a", "start");
        QVERIFY(!who->property("note").toString().isEmpty());
        pad("a", "ok");
        QCOMPARE(seat(0), QStringLiteral("ada"));
        pad("a", "left");
        QCOMPARE(seat(0), QStringLiteral("+new"));
        pad("a", "right");
        QCOMPARE(seat(0), QStringLiteral("ada"));
        pad("b", "ok");
        QCOMPARE(seats().size(), 2);
        QCOMPARE(seat(1), QStringLiteral("bo"));
        pad("c", "ok");
        QCOMPARE(seats().size(), 2);
        QVERIFY(who->property("note").toString().contains(QLatin1Char('2')));
        shot(w, "whoplays");

        // Nobody may hold the same profile twice: Ada's is taken, so right
        // from Bo is a new one, a guest named on the keyboard.
        pad("b", "right");
        QCOMPARE(seat(1), QStringLiteral("+new"));
        pad("b", "start");   // no name yet
        QVERIFY(who->property("visible").toBool());
        pad("b", "ok");
        QObject *keyboard = find<QObject>(w, "keyboard");
        QVERIFY(keyboard->property("visible").toBool());
        pad("a", "back");    // the dialog is not listening behind the keyboard
        QCOMPARE(seats().size(), 2);
        for (const char c : {'s', 'a', 'm'})
            QTest::keyClick(w, c);
        QTest::keyClick(w, '\r');
        QVERIFY(!keyboard->property("visible").toBool());
        QCOMPARE(seat(1), QStringLiteral("sam"));
        Profiles all = Profiles::loadOrEmpty();
        QVERIFY(all.find(QStringLiteral("sam")));
        QVERIFY(all.find(QStringLiteral("sam"))->local);

        // A pad is lost to a flat battery while waiting.
        pad("b", "back");
        QCOMPARE(seats().size(), 1);
        pad("b", "ok");
        QCOMPARE(seat(1), QStringLiteral("bo"));
        kiosk.setPadsForTest({QVariantMap{{QStringLiteral("key"), QStringLiteral("a")}, {QStringLiteral("name"), QStringLiteral("Pad a")}},
                              QVariantMap{{QStringLiteral("key"), QStringLiteral("c")}, {QStringLiteral("name"), QStringLiteral("Pad c")}}});
        QCOMPARE(seats().size(), 1);
        pad("c", "ok");
        QCOMPARE(seat(1), QStringLiteral("bo"));

        pad("c", "start");
        QVERIFY(!who->property("visible").toBool());
        QCOMPARE(started.take(), QStringList{game("zulu")});
        QVERIFY(ended.wait(20000));
        QCOMPARE(players(), QStringLiteral("ada,bo"));
        // Whose the pads are lasts; saves stay with the profile in use.
        QCOMPARE(kiosk.padOwner(QStringLiteral("a")), QStringLiteral("ada"));
        QCOMPARE(kiosk.padOwner(QStringLiteral("c")), QStringLiteral("bo"));
        QCOMPARE(kiosk.padOwner(QStringLiteral("b")), QString());
        QCOMPARE(kiosk.profile(), QStringLiteral("ada"));
        QCOMPARE(kiosk.pads().at(1).toMap().value(QStringLiteral("ownerName")).toString(), QStringLiteral("Bo"));

        // Next time they sit where their pads are.
        QTest::keyClick(w, Qt::Key_Escape);
        play();
        pad("c", "ok");
        QCOMPARE(seat(0), QStringLiteral("bo"));
        pad("a", "ok");
        QCOMPARE(seat(1), QStringLiteral("ada"));
        // □: alone, as a game without players.
        QFile::remove(seen);
        pad("c", "alone");
        QVERIFY(!who->property("visible").toBool());
        QCOMPARE(started.take(), QStringList{game("zulu")});
        QVERIFY(ended.wait(20000));
        QCOMPARE(players(), QString());

        // ○ with nobody joined, then Esc, go back to the grid.
        QTest::keyClick(w, Qt::Key_Escape);
        play();
        pad("a", "back");
        QVERIFY(!who->property("visible").toBool());
        QCOMPARE(kiosk.startingFolder(), QString());
        play();
        QTest::keyClick(w, Qt::Key_Escape);
        QVERIFY(!who->property("visible").toBool());
        QCOMPARE(kiosk.startingFolder(), QString());

        // The keyboard has the buttons: → → Enter is Cancel, Enter is Start
        // and needs someone; → Enter is alone.
        QFile::remove(seen);
        play();
        QTest::keyClick(w, Qt::Key_Return);
        QVERIFY(who->property("visible").toBool());
        QTest::keyClick(w, Qt::Key_Right);
        QTest::keyClick(w, Qt::Key_Right);
        QTest::keyClick(w, Qt::Key_Return);
        QVERIFY(!who->property("visible").toBool());
        play();
        QTest::keyClick(w, Qt::Key_Right);
        QTest::keyClick(w, Qt::Key_Return);
        QCOMPARE(started.take(), QStringList{game("zulu")});
        QVERIFY(ended.wait(20000));
        QCOMPARE(players(), QString());

        // Nothing is running, so PS has no pad to move.
        QVERIFY(kiosk.padMoves(game("zulu")).isEmpty());
        QVERIFY2(warnings.isEmpty(), qPrintable(warnings.isEmpty() ? QString() : warnings.first().toString()));
    }

    // The same with pads the kernel believes in: each answers for itself,
    // and PS in the game moves a pad to another player.
    // Settings → Bluetooth against a fake BlueZ: what is there, connect,
    // power, a search, pairing with the agent's questions, the owner of a
    // new pad, forget, disconnect.
    void bluetooth()
    {
        QCOMPARE(Bluetooth::errorText(QStringLiteral("org.bluez.Error.AuthenticationTimeout"), QString()),
                 QStringLiteral("Pairing was refused or took too long"));
        QCOMPARE(Bluetooth::errorText(QStringLiteral("org.bluez.Error.Failed"), QStringLiteral("br-connection-page-timeout")),
                 QStringLiteral("The device did not answer: is it on and near?"));
        QCOMPARE(Bluetooth::errorText(QStringLiteral("org.bluez.Error.NotReady"), QStringLiteral("Resource Not Ready")),
                 QStringLiteral("Bluetooth is off"));
        QCOMPARE(Bluetooth::errorText(QStringLiteral("org.freedesktop.DBus.Error.ServiceUnknown"), QStringLiteral("x")),
                 QStringLiteral("Bluetooth is not running on this computer"));
        QCOMPARE(Bluetooth::errorText(QStringLiteral("org.bluez.Error.Failed"), QStringLiteral("Something else")),
                 QStringLiteral("Something else"));

        FakeBluez bluez;
        if (QStandardPaths::findExecutable(QStringLiteral("dbus-daemon")).isEmpty())
            QSKIP("no dbus-daemon");
        QVERIFY(bluez.start());

        // The pad-owner question needs a profile (run alone, there is none).
        if (!QFile::exists(Profiles::path()))
            trebucket({QStringLiteral("profile"), QStringLiteral("add"), QStringLiteral("Ada")});
        Kiosk kiosk;
        QString err;
        QVERIFY2(kiosk.init(&err), qPrintable(err));
        QVERIFY(!kiosk.profiles().isEmpty());
        kiosk.setBluetoothBusForTest(bluez.address);
        kiosk.setPadsForTest({QVariantMap{{QStringLiteral("key"), QStringLiteral("aa0000000001")},
                                          {QStringLiteral("name"), QStringLiteral("Pad One")}}});
        QQmlApplicationEngine engine;
        QList<QQmlError> warnings;
        connect(&engine, &QQmlApplicationEngine::warnings, this,
                [&warnings](const QList<QQmlError> &w) { warnings << w; });
        QVERIFY2(kiosk.show(&engine, true, &err), qPrintable(err));
        QQuickWindow *w = kiosk.window();
        QVERIFY(QTest::qWaitForWindowExposed(w));
        w->requestActivate();
        QVERIFY(QTest::qWaitForWindowActive(w));
        QObject *root = engine.rootObjects().first();
        auto *page = find<QObject>(w, "bluetooth");
        auto *choice = find<QObject>(w, "choice");
        auto *settings = find<QObject>(w, "settings");
        auto *toast = find<QObject>(w, "toast");
        QVERIFY(page && choice && settings && toast);
        QObject *bt = kiosk.bluetooth();
        const auto key = [w](int k) { QTest::keyClick(w, Qt::Key(k)); };
        const auto rows = [page] { return page->property("rows").toList(); };
        // Selects the row whose device (or act/key) is `what`.
        const auto select = [&rows, page](const QString &what) {
            const QVariantList r = rows();
            for (int i = 0; i < r.size(); ++i) {
                const QVariantMap m = r.at(i).toMap();
                if (m.value(QStringLiteral("device")).toMap().value(QStringLiteral("path")).toString() == what
                    || m.value(QStringLiteral("act")).toString() == what || m.value(QStringLiteral("key")).toString() == what) {
                    page->setProperty("current", i);
                    return true;
                }
            }
            return false;
        };
        const auto status = [&rows](const QString &path) {
            for (const QVariant &v : rows()) {
                const QVariantMap m = v.toMap();
                if (m.value(QStringLiteral("device")).toMap().value(QStringLiteral("path")).toString() == path)
                    return m.value(QStringLiteral("status")).toString();
            }
            return QStringLiteral("(not listed)");
        };
        const auto toastText = [toast] { return toast->property("text").toString(); };

        // The settings row, and nothing read before the page opens.
        bool listed = false;
        for (const QVariant &v : settings->property("rows").toList())
            listed = listed || v.toMap().value(QStringLiteral("act")).toString() == QLatin1String("bluetooth");
        QVERIFY(listed);
        QVERIFY(bluez.calls.isEmpty());
        QVERIFY(QMetaObject::invokeMethod(root, "openBluetooth"));
        QCOMPARE(root->property("page").toString(), QStringLiteral("bluetooth"));
        QTRY_VERIFY(bt->property("available").toBool());
        QTRY_COMPARE(bluez.agentPath, QStringLiteral("/org/trebucket/kiosk/agent"));
        QTRY_COMPARE(status(bluez.pad), QStringLiteral("Connected"));
        QCOMPARE(status(bluez.headset), QString());
        QCOMPARE(bt->property("devices").toList().size(), 2);   // not the nameless one
        QCOMPARE(bt->property("devices").toList().at(1).toMap().value(QStringLiteral("battery")).toInt(), 80);
        shot(w, "bluetooth");

        // Only BlueZ may ask the agent.
        QCOMPARE(bluez.askAsStranger(), QStringLiteral("org.bluez.Error.Rejected"));

        // Connect the headset.
        QVERIFY(select(bluez.headset));
        key(Qt::Key_Return);
        QTRY_VERIFY(choice->property("visible").toBool());
        QCOMPARE(choice->property("purpose").toString(), QStringLiteral("btDevice"));
        key(Qt::Key_Return);   // Connect
        QTRY_VERIFY(bluez.has(bluez.headset, "Connected"));
        QTRY_COMPARE(toastText(), QStringLiteral("H2 connected"));
        QTRY_COMPARE(status(bluez.headset), QStringLiteral("Connected"));

        // Off and on.
        QVERIFY(select(QStringLiteral("power")));
        key(Qt::Key_Right);
        QTRY_VERIFY(!bluez.powered());
        QTRY_VERIFY(!bt->property("powered").toBool());
        QCOMPARE(rows().size(), 1);
        key(Qt::Key_Left);
        QTRY_VERIFY(bt->property("powered").toBool());

        // Search: two new ones; the gamepad pairs after the code is
        // confirmed, gets trusted and connects, and SDL then sees it.
        QVERIFY(select(QStringLiteral("search")));
        key(Qt::Key_Return);
        QTRY_VERIFY(bt->property("discovering").toBool());
        QTRY_COMPARE(status(bluez.newPad), QStringLiteral("Pair"));
        QVERIFY(select(bluez.newPad));
        key(Qt::Key_Return);
        QTRY_VERIFY(choice->property("visible").toBool());
        QCOMPARE(choice->property("purpose").toString(), QStringLiteral("btAgent"));
        QVERIFY(choice->property("text").toString().contains(QLatin1String("123456")));
        QCOMPARE(status(bluez.newPad), QStringLiteral("Pairing…"));
        QVERIFY(bluez.calls.contains(QStringLiteral("StopDiscovery /org/bluez/hci0")));   // while pairing
        shot(w, "bluetooth-confirm");
        key(Qt::Key_Return);   // Yes, pair
        QTRY_VERIFY(bluez.has(bluez.newPad, "Connected"));
        QVERIFY(bluez.has(bluez.newPad, "Paired"));
        QVERIFY(bluez.has(bluez.newPad, "Trusted"));
        QTRY_COMPARE(toastText(), QStringLiteral("Wireless Controller connected"));
        kiosk.setPadsForTest({QVariantMap{{QStringLiteral("key"), QStringLiteral("aa0000000001")},
                                          {QStringLiteral("name"), QStringLiteral("Pad One")}},
                              QVariantMap{{QStringLiteral("key"), QStringLiteral("dc0c2d000001")},
                                          {QStringLiteral("name"), QStringLiteral("Wireless Controller")}}});
        QTRY_COMPARE(choice->property("purpose").toString(), QStringLiteral("padOwner"));
        QVERIFY(choice->property("visible").toBool());
        key(Qt::Key_Escape);

        // The speaker: refused on the question, so not paired.
        QVERIFY(select(bluez.speaker));
        key(Qt::Key_Return);
        QTRY_COMPARE(choice->property("purpose").toString(), QStringLiteral("btAgent"));
        QTRY_VERIFY(choice->property("visible").toBool());
        key(Qt::Key_Escape);
        QTRY_VERIFY(toastText().startsWith(QLatin1String("Speaker: Pairing was refused")));
        QVERIFY(!bluez.has(bluez.speaker, "Paired"));
        QTRY_COMPARE(status(bluez.speaker), QStringLiteral("Pair"));

        // Forget the headset: asked first.
        QVERIFY(select(bluez.headset));
        key(Qt::Key_Return);
        QTRY_VERIFY(choice->property("visible").toBool());
        key(Qt::Key_Down);
        key(Qt::Key_Return);   // Forget
        QTRY_COMPARE(choice->property("purpose").toString(), QStringLiteral("btForget"));
        QCOMPARE(choice->property("index").toInt(), 1);   // Cancel first
        key(Qt::Key_Up);
        key(Qt::Key_Return);
        QTRY_COMPARE(status(bluez.headset), QStringLiteral("(not listed)"));
        QTRY_COMPARE(toastText(), QStringLiteral("H2 forgotten"));

        // A gamepad is disconnected only when asked twice.
        QVERIFY(select(bluez.pad));
        key(Qt::Key_Return);
        QTRY_VERIFY(choice->property("visible").toBool());
        key(Qt::Key_Return);   // Disconnect
        QTRY_COMPARE(choice->property("purpose").toString(), QStringLiteral("btDisconnect"));
        QVERIFY(bluez.has(bluez.pad, "Connected"));
        key(Qt::Key_Up);
        key(Qt::Key_Return);
        QTRY_VERIFY(!bluez.has(bluez.pad, "Connected"));
        QTRY_COMPARE(status(bluez.pad), QString());

        // Leaving the page ends the search and the agent.
        key(Qt::Key_Escape);
        QCOMPARE(root->property("page").toString(), QStringLiteral("settings"));
        QTRY_VERIFY(bluez.agentOwner.isEmpty());
        QTRY_VERIFY(!bt->property("discovering").toBool());
        QVERIFY2(warnings.isEmpty(), qPrintable(warnings.isEmpty() ? QString() : warnings.first().toString()));
    }

    // Settings → Network: the kernel's files, then the page against a fake
    // NetworkManager, a fake iwd, an iwd that refuses and neither.
    void network()
    {
        // (The route file is in this little-endian machine's byte order.)
        const QByteArray route =
            "Iface\tDestination\tGateway \tFlags\tRefCnt\tUse\tMetric\tMask\t\tMTU\tWindow\tIRTT\n"
            "wlan0\t00000000\t0100A8C0\t0003\t0\t0\t600\t00000000\t0\t0\t0\n"
            "wg0\t0100400A\t00000000\t0005\t0\t0\t0\tFFFFFFFF\t0\t0\t0\n"
            "eth1\t00000000\t0101A8C0\t0003\t0\t0\t100\t00000000\t0\t0\t0\n";
        const QByteArray route6 =
            "00000000000000000000000000000000 00 00000000000000000000000000000000 00 fe800000000000000000000000000001 00000400 00000001 00000000 00450003    wlan0\n"
            "00000000000000000000000000000000 00 00000000000000000000000000000000 00 00000000000000000000000000000000 ffffffff 00000001 00000000 00200200       lo\n"
            "fd000000000000000000000000000000 40 00000000000000000000000000000000 00 00000000000000000000000000000000 00000100 00000001 00000000 00000001    wlan0\n";
        const QList<NetRoute> routes = parseDefaultRoutes(route, route6);
        QCOMPARE(routes.size(), 3);
        QCOMPARE(routes.at(0).iface, QStringLiteral("eth1"));
        QCOMPARE(routes.at(0).gateway, QStringLiteral("192.168.1.1"));
        QCOMPARE(routes.at(1).gateway, QStringLiteral("192.168.0.1"));
        QCOMPARE(routes.at(1).metric, 600u);
        QCOMPARE(routes.at(2).gateway, QStringLiteral("fe80::1%wlan0"));
        QCOMPARE(routes.at(2).metric, 1024u);
        QCOMPARE(parseResolvConf("# by Mullvad\nnameserver 10.64.0.1\noptions edns0\n nameserver  2a07:a8c0::8d:ceef \nnameservers x\n"),
                 QStringList({QStringLiteral("10.64.0.1"), QStringLiteral("2a07:a8c0::8d:ceef")}));
        QCOMPARE(signalPercent(-64), 72);
        QCOMPARE(signalPercent(-40), 100);
        QCOMPARE(signalPercent(-105), 0);
        QCOMPARE(apSecurity(0, 0, 0), QStringLiteral("open"));
        QCOMPARE(apSecurity(1, 0, 0), QStringLiteral("wep"));
        QCOMPARE(apSecurity(1, 0x188, 0x188), QStringLiteral("psk"));
        QCOMPARE(apSecurity(1, 0, 0x588), QStringLiteral("psk-sae"));
        QCOMPARE(apSecurity(1, 0, 0x400), QStringLiteral("sae"));
        QCOMPARE(apSecurity(0, 0, 0x800), QStringLiteral("owe"));
        QCOMPARE(apSecurity(1, 0x200, 0), QStringLiteral("eap"));
        QVERIFY(passphraseProblem(QStringLiteral("psk"), QStringLiteral("1234567")).contains(QLatin1String("8")));
        QVERIFY(passphraseProblem(QStringLiteral("psk"), QStringLiteral("12345678")).isEmpty());
        QVERIFY(passphraseProblem(QStringLiteral("psk"), QStringLiteral("p\u00e4ssword")).contains(QLatin1String("plain")));
        QVERIFY(!passphraseProblem(QStringLiteral("psk"), QString(64, QLatin1Char('x'))).isEmpty());
        QVERIFY(passphraseProblem(QStringLiteral("psk"), QString(64, QLatin1Char('a'))).isEmpty());   // a key, in hex
        QVERIFY(passphraseProblem(QStringLiteral("sae"), QStringLiteral("short")).isEmpty());
        QVERIFY(!passphraseProblem(QStringLiteral("sae"), QString()).isEmpty());
        QString nsError;
        QCOMPARE(parseNameServers(QStringLiteral(" 1.1.1.1, 2606:4700::1111;1.1.1.1 "), &nsError),
                 QStringList({QStringLiteral("1.1.1.1"), QStringLiteral("2606:4700::1111")}));
        QVERIFY(nsError.isEmpty());
        QVERIFY(parseNameServers(QString(), &nsError).isEmpty() && nsError.isEmpty());
        QVERIFY(parseNameServers(QStringLiteral("dns.example"), &nsError).isEmpty());
        QVERIFY(nsError.contains(QLatin1String("dns.example")));
        QVERIFY(parseNameServers(QStringLiteral("fe80::1%eth0"), &nsError).isEmpty() && !nsError.isEmpty());
        QVERIFY(parseNameServers(QStringLiteral("1.1.1.1 2.2.2.2 3.3.3.3 4.4.4.4"), &nsError).isEmpty());
        QVERIFY(nsError.contains(QLatin1String("Three")));
        QCOMPARE(Network::reasonText(9), QStringLiteral("No passphrase was given"));
        QVERIFY(Network::errorText(QStringLiteral("org.freedesktop.NetworkManager.PermissionDenied"), QStringLiteral("x"))
                    .contains(QLatin1String("polkit")));
        QCOMPARE(Network::errorText(QStringLiteral("org.example.Odd"), QStringLiteral("As it says")), QStringLiteral("As it says"));

        // A /sys/class/net of five and loopback.
        QTemporaryDir d;
        const auto link = [&d](const char *name, const QMap<QString, QByteArray> &files, bool device) {
            const QString dir = d.filePath(QStringLiteral("sys/class/net/") + QLatin1String(name));
            QDir().mkpath(device ? dir + QStringLiteral("/device") : dir);
            for (auto it = files.cbegin(); it != files.cend(); ++it)
                QVERIFY(writeFile(dir + QLatin1Char('/') + it.key(), it.value() + '\n'));
        };
        link("lo", {{QStringLiteral("type"), "772"}, {QStringLiteral("flags"), "0x9"}, {QStringLiteral("carrier"), "1"}}, false);
        link("eth0", {{QStringLiteral("type"), "1"}, {QStringLiteral("flags"), "0x1003"}, {QStringLiteral("carrier"), "0"},
                      {QStringLiteral("address"), "52:54:00:00:00:01"}}, true);
        link("eth1", {{QStringLiteral("type"), "1"}, {QStringLiteral("flags"), "0x1003"}, {QStringLiteral("carrier"), "1"},
                      {QStringLiteral("speed"), "1000"}}, true);
        link("wlan0", {{QStringLiteral("type"), "1"}, {QStringLiteral("flags"), "0x1003"}, {QStringLiteral("carrier"), "1"},
                       {QStringLiteral("uevent"), "DEVTYPE=wlan\nINTERFACE=wlan0"}, {QStringLiteral("address"), "52:54:00:00:00:02"}}, true);
        link("wwan0", {{QStringLiteral("type"), "1"}, {QStringLiteral("flags"), "0x1002"},
                       {QStringLiteral("uevent"), "DEVTYPE=wwan\nINTERFACE=wwan0"}}, true);
        link("br0", {{QStringLiteral("type"), "1"}, {QStringLiteral("flags"), "0x1003"}, {QStringLiteral("carrier"), "1"},
                     {QStringLiteral("uevent"), "DEVTYPE=bridge"}, {QStringLiteral("address"), "00:00:00:00:00:00"}}, false);
        QVERIFY(writeFile(d.filePath(QStringLiteral("proc/net/route")), route));
        QVERIFY(writeFile(d.filePath(QStringLiteral("proc/net/ipv6_route")), route6));
        QVERIFY(writeFile(d.filePath(QStringLiteral("etc/resolv.conf")), "nameserver 192.168.0.10\n"));
        const KernelNet k = readKernelNet(d.path());
        QStringList names, kinds;
        for (const NetLink &l : k.links) {
            names << l.name;
            kinds << l.kind;
        }
        QCOMPARE(names, QStringList({QStringLiteral("br0"), QStringLiteral("eth0"), QStringLiteral("eth1"),
                                     QStringLiteral("wlan0"), QStringLiteral("wwan0")}));
        QCOMPARE(kinds, QStringList({QStringLiteral("other"), QStringLiteral("ethernet"), QStringLiteral("ethernet"),
                                     QStringLiteral("wifi"), QStringLiteral("modem")}));
        QVERIFY(!k.links.at(0).physical && k.links.at(1).physical);
        QVERIFY(k.links.at(0).mac.isEmpty());
        QCOMPARE(k.links.at(1).mac, QStringLiteral("52:54:00:00:00:01"));
        QVERIFY(k.links.at(1).up && !k.links.at(1).carrier);
        QCOMPARE(k.links.at(1).speed, 0);
        QCOMPARE(k.links.at(2).speed, 1000);
        QVERIFY(!k.links.at(4).up);
        QCOMPARE(k.routes.size(), 3);
        QCOMPARE(k.dns, QStringList({QStringLiteral("192.168.0.10")}));
        // This machine: never loopback.
        for (const NetLink &l : readKernelNet().links)
            QVERIFY(l.name != QLatin1String("lo"));

        FakeNet fake;
        if (QStandardPaths::findExecutable(QStringLiteral("dbus-daemon")).isEmpty())
            QSKIP("no dbus-daemon");
        QVERIFY(fake.start());
        QVERIFY(fake.own(QStringLiteral("org.freedesktop.NetworkManager"), true));
        // wlan0 with addresses and the default route, eth0 without a cable,
        // a VPN tun0 the route does not go through (not listed).
        const auto kernel = [] {
            KernelNet k;
            NetLink eth{QStringLiteral("eth0"), QStringLiteral("ethernet"), true, true, false, 0,
                        QStringLiteral("52:54:00:00:00:01"), {}};
            NetLink wifi{QStringLiteral("wlan0"), QStringLiteral("wifi"), true, true, true, 0,
                         QStringLiteral("52:54:00:00:00:02"), {QStringLiteral("192.168.1.20/24"), QStringLiteral("fd00::62/64")}};
            NetLink tun{QStringLiteral("tun0"), QStringLiteral("other"), false, true, true, 0, QString(),
                        {QStringLiteral("10.8.0.2/24")}};
            k.links = {eth, tun, wifi};
            k.routes = {{QStringLiteral("wlan0"), QStringLiteral("192.168.0.1"), 600},
                        {QStringLiteral("wlan0"), QStringLiteral("fe80::1%wlan0"), 1024}};
            k.dns = {QStringLiteral("192.168.0.10")};
            return k;
        };

        Kiosk kiosk;
        QString err;
        QVERIFY2(kiosk.init(&err), qPrintable(err));
        kiosk.setNetworkForTest(fake.address, kernel);
        QQmlApplicationEngine engine;
        QList<QQmlError> warnings;
        connect(&engine, &QQmlApplicationEngine::warnings, this,
                [&warnings](const QList<QQmlError> &w) { warnings << w; });
        QVERIFY2(kiosk.show(&engine, true, &err), qPrintable(err));
        QQuickWindow *w = kiosk.window();
        QVERIFY(QTest::qWaitForWindowExposed(w));
        w->requestActivate();
        QVERIFY(QTest::qWaitForWindowActive(w));
        QObject *root = engine.rootObjects().first();
        auto *page = find<QObject>(w, "network");
        auto *settings = find<QObject>(w, "settings");
        QVERIFY(page && settings);
        auto *net = qobject_cast<Network *>(kiosk.network());
        QVERIFY(net);
        const auto linkOf = [net](const QString &name) {
            for (const QVariant &v : net->links())
                if (v.toMap().value(QStringLiteral("name")).toString() == name)
                    return v.toMap();
            return QVariantMap();
        };
        const auto rowOf = [page](const QString &id) {
            for (const QVariant &v : page->property("rows").toList())
                if (v.toMap().value(QStringLiteral("id")).toString() == id)
                    return v.toMap();
            return QVariantMap();
        };
        const auto hasInfo = [page](const QString &text) {
            for (const QVariant &v : page->property("rows").toList())
                if (v.toMap().value(QStringLiteral("kind")).toString() == QLatin1String("info")
                    && v.toMap().value(QStringLiteral("label")).toString().contains(text))
                    return true;
            return false;
        };

        // The settings row, and nothing asked before the page opens.
        bool listed = false;
        for (const QVariant &v : settings->property("rows").toList())
            listed = listed || v.toMap().value(QStringLiteral("act")).toString() == QLatin1String("network");
        QVERIFY(listed);
        QVERIFY(fake.calls.isEmpty());
        QVERIFY(QMetaObject::invokeMethod(root, "openNetwork"));
        QCOMPARE(root->property("page").toString(), QStringLiteral("network"));

        // NetworkManager.
        QTRY_COMPARE(net->backend(), QStringLiteral("networkmanager"));
        QCOMPARE(net->internet(), QStringLiteral("online"));
        QCOMPARE(net->links().size(), 2);   // not tun0
        QCOMPARE(net->links().first().toMap().value(QStringLiteral("name")).toString(), QStringLiteral("wlan0"));
        QVariantMap wl = linkOf(QStringLiteral("wlan0"));
        QCOMPARE(wl.value(QStringLiteral("state")).toString(), QStringLiteral("connected"));
        QCOMPARE(wl.value(QStringLiteral("connection")).toString(), QStringLiteral("Home"));   // the SSID
        QCOMPARE(wl.value(QStringLiteral("signal")).toInt(), 72);
        QCOMPARE(wl.value(QStringLiteral("frequency")).toInt(), 5180);
        QCOMPARE(wl.value(QStringLiteral("bitrate")).toInt(), 433);
        QVERIFY(wl.value(QStringLiteral("primary")).toBool());
        QCOMPARE(wl.value(QStringLiteral("gateways")).toStringList(),
                 QStringList({QStringLiteral("192.168.0.1"), QStringLiteral("fe80::1%wlan0")}));
        QCOMPARE(linkOf(QStringLiteral("eth0")).value(QStringLiteral("state")).toString(), QStringLiteral("unavailable"));
        QCOMPARE(net->dns(), QStringList({QStringLiteral("192.168.0.10")}));
        QCOMPARE(rowOf(QStringLiteral("link:wlan0")).value(QStringLiteral("label")).toString(), QStringLiteral("Home"));
        QCOMPARE(rowOf(QStringLiteral("link:wlan0")).value(QStringLiteral("detail")).toString(),
                 QStringLiteral("Signal 72% · 5 GHz · 433 Mb/s · The way to the internet"));
        QCOMPARE(rowOf(QStringLiteral("addresses:wlan0")).value(QStringLiteral("label")).toString(), QStringLiteral("192.168.1.20/24"));
        QCOMPARE(rowOf(QStringLiteral("addresses:wlan0")).value(QStringLiteral("detail")).toString(), QStringLiteral("fd00::62/64"));
        QCOMPARE(rowOf(QStringLiteral("link:eth0")).value(QStringLiteral("label")).toString(), QStringLiteral("No cable"));
        QVERIFY(!rowOf(QStringLiteral("dns:192.168.0.10")).isEmpty());
        QVERIFY(rowOf(QStringLiteral("link:tun0")).isEmpty());
        QCOMPARE(page->property("row").toMap().value(QStringLiteral("act")).toString(), QStringLiteral("internet"));
        QTest::keyClick(w, Qt::Key_Down);
        QCOMPARE(page->property("row").toMap().value(QStringLiteral("key")).toString(), QStringLiteral("wifiRadio"));

        // The networks in reach: connected, then saved, then by signal; a
        // name once (its strongest access point), not the hidden one.
        const auto wifiOf = [net](const QString &ssid) {
            for (const QVariant &v : net->wifi())
                if (v.toMap().value(QStringLiteral("ssid")).toString() == ssid)
                    return v.toMap();
            return QVariantMap();
        };
        const auto ssids = [net] {
            QStringList out;
            for (const QVariant &v : net->wifi())
                out << v.toMap().value(QStringLiteral("ssid")).toString();
            return out;
        };
        const auto nmId = [](const char *ssid) { return QStringLiteral("wlan0/") + QString::fromLatin1(QByteArray(ssid).toHex()); };
        const auto rowKey = [page](const QString &key) {
            for (const QVariant &v : page->property("rows").toList())
                if (v.toMap().value(QStringLiteral("key")).toString() == key)
                    return v.toMap();
            return QVariantMap();
        };
        QTRY_VERIFY(wifiOf(QStringLiteral("Home")).value(QStringLiteral("known")).toBool());   // its settings read
        QCOMPARE(ssids(), QStringList({QStringLiteral("Home"), QStringLiteral("Office"), QStringLiteral("Cafe"),
                                       QStringLiteral("Neighbour")}));
        QVariantMap h = wifiOf(QStringLiteral("Home"));
        QVERIFY(h.value(QStringLiteral("connected")).toBool());
        QCOMPARE(h.value(QStringLiteral("id")).toString(), nmId("Home"));
        QCOMPARE(h.value(QStringLiteral("security")).toString(), QStringLiteral("psk"));
        QCOMPARE(h.value(QStringLiteral("signal")).toInt(), 72);
        QCOMPARE(wifiOf(QStringLiteral("Office")).value(QStringLiteral("security")).toString(), QStringLiteral("eap"));
        QCOMPARE(wifiOf(QStringLiteral("Cafe")).value(QStringLiteral("security")).toString(), QStringLiteral("open"));
        QVERIFY(!wifiOf(QStringLiteral("Neighbour")).value(QStringLiteral("known")).toBool());
        QCOMPARE(rowOf(QStringLiteral("wifi:") + nmId("Home")).value(QStringLiteral("detail")).toString(),
                 QStringLiteral("Saved \u00b7 WPA2 \u00b7 5 GHz"));
        QCOMPARE(rowOf(QStringLiteral("wifi:") + nmId("Home")).value(QStringLiteral("status")).toString(), QStringLiteral("Connected"));
        QCOMPARE(rowOf(QStringLiteral("wifi:") + nmId("Cafe")).value(QStringLiteral("status")).toString(), QStringLiteral("Signal 50%"));
        QVERIFY(rowKey(QStringLiteral("wifiRadio")).value(QStringLiteral("value")).toBool());
        // The page's agent, for passphrases.
        QTRY_VERIFY(!fake.agent.isEmpty());
        QVERIFY(fake.calls.contains(QStringLiteral("Register /org/freedesktop/NetworkManager/AgentManager")));
        QTest::keyClick(w, Qt::Key_Down);
        QCOMPARE(page->property("row").toMap().value(QStringLiteral("id")).toString(), QStringLiteral("wifi:") + nmId("Home"));
        shot(w, "network");
        // Enter on the connected one: disconnect or forget.
        auto *choice = find<QObject>(w, "choice");
        auto *keyboard = find<QObject>(w, "keyboard");
        QVERIFY(choice && keyboard);
        QTest::keyClick(w, Qt::Key_Return);
        QVERIFY(choice->property("visible").toBool());
        QCOMPARE(choice->property("options").toList().first().toMap().value(QStringLiteral("act")).toString(),
                 QStringLiteral("disconnect"));
        QTest::keyClick(w, Qt::Key_Escape);
        QVERIFY(!choice->property("visible").toBool());

        // A new network: its passphrase typed first (too short, then wrong,
        // then right) and handed to NetworkManager in the connection.
        QSignalSpy finished(net, &Network::finished);
        QSignalSpy requests(net, &Network::request);
        const auto act = [root, &rowOf](const QString &id) {
            return QMetaObject::invokeMethod(root, "networkAction", Q_ARG(QVariant, QVariant(rowOf(id))));
        };
        const auto last = [&finished] {
            const QList<QVariant> l = finished.last();
            return QStringList({l.at(0).toString(), l.at(1).toString(), l.at(2).toString()});
        };
        const auto enter = [w](const QString &text) {
            typeText(w, text);
            QTest::keyClick(w, Qt::Key_Return);
        };
        const auto optionActs = [choice] {
            QStringList out;
            for (const QVariant &v : choice->property("options").toList())
                out << v.toMap().value(QStringLiteral("act")).toString();
            return out;
        };
        const QString kSecurity = QStringLiteral("802-11-wireless-security");
        QVERIFY(act(QStringLiteral("wifi:") + nmId("Neighbour")));
        QVERIFY(keyboard->property("visible").toBool());
        QCOMPARE(keyboard->property("purpose").toString(), QStringLiteral("wifiPass"));
        keyboard->setProperty("symbols", true);   // the other layer draws
        QCoreApplication::processEvents();
        keyboard->setProperty("symbols", false);
        QVERIFY(keyboard->property("title").toString().contains(QLatin1String("Neighbour")));
        QCOMPARE(net->busy(), QString());   // nothing until it is typed
        enter(QStringLiteral("short"));
        QVERIFY(keyboard->property("visible").toBool());
        QVERIFY(keyboard->property("title").toString().contains(QLatin1String("8 characters")));
        QCOMPARE(keyboard->property("text").toString(), QStringLiteral("short"));
        keyboard->setProperty("text", QString());
        enter(QStringLiteral("wrong passphrase"));
        QVERIFY(!keyboard->property("visible").toBool());
        QCOMPARE(net->busy(), QStringLiteral("connect"));
        QCOMPARE(rowOf(QStringLiteral("wifi:") + nmId("Neighbour")).value(QStringLiteral("status")).toString(),
                 QStringLiteral("Connecting…"));
        QCOMPARE(fake.added.value(QStringLiteral("802-11-wireless")).value(QStringLiteral("ssid")).toByteArray(), QByteArray("Neighbour"));
        QCOMPARE(fake.added.value(kSecurity).value(QStringLiteral("psk")).toString(), QStringLiteral("wrong passphrase"));
        QCOMPARE(fake.added.value(kSecurity).value(QStringLiteral("key-mgmt")).toString(), QStringLiteral("wpa-psk"));
        QCOMPARE(fake.added.value(kSecurity).value(QStringLiteral("psk-flags")).toUInt(), 0u);
        QTRY_COMPARE(finished.size(), 1);
        QCOMPARE(last(), QStringList({QStringLiteral("connect"), QStringLiteral("Neighbour"),
                                      QStringLiteral("The passphrase was not accepted")}));
        // NetworkManager's REQUEST_NEW refused at once (no desktop agent
        // asked behind the kiosk); the kiosk asks again, the text kept.
        QCOMPARE(fake.secretErrors, QStringList({QStringLiteral("org.freedesktop.NetworkManager.SecretAgent.UserCanceled")}));
        QTRY_VERIFY(fake.deleted.contains(FakeNet::kSettings + QStringLiteral("2")));   // nothing left behind
        QCOMPARE(requests.size(), 1);
        QVERIFY(requests.last().at(2).toBool());   // again
        QVERIFY(keyboard->property("visible").toBool());
        QVERIFY(keyboard->property("title").toString().contains(QLatin1String("not it")));
        QCOMPARE(keyboard->property("text").toString(), QStringLiteral("wrong passphrase"));
        keyboard->setProperty("text", QString());
        enter(QStringLiteral("correct horse"));
        QTRY_COMPARE(finished.size(), 2);
        QCOMPARE(last(), QStringList({QStringLiteral("connect"), QStringLiteral("Neighbour"), QString()}));
        QCOMPARE(fake.secrets.value(FakeNet::kSettings + QStringLiteral("3")), QStringLiteral("correct horse"));
        QVERIFY(!keyboard->property("visible").toBool());
        QCOMPARE(net->busy(), QString());
        QTRY_VERIFY(wifiOf(QStringLiteral("Neighbour")).value(QStringLiteral("known")).toBool());
        // Someone else asking the agent gets nothing.
        {
            QDBusConnection intruder = QDBusConnection::connectToBus(fake.address, QStringLiteral("intruder"));
            QDBusMessage q = QDBusMessage::createMethodCall(fake.agent, QStringLiteral("/org/freedesktop/NetworkManager/SecretAgent"),
                                                            QStringLiteral("org.freedesktop.NetworkManager.SecretAgent"),
                                                            QStringLiteral("GetSecrets"));
            q << QVariant::fromValue(fake.settings.value(FakeNet::kSettings + QStringLiteral("3")))
              << QVariant::fromValue(QDBusObjectPath(QStringLiteral("/x"))) << kSecurity << QStringList() << 1u;
            QDBusPendingCall pc = intruder.asyncCall(q, 5000);
            QTRY_VERIFY(pc.isFinished());
            QCOMPARE(pc.error().name(), QStringLiteral("org.freedesktop.NetworkManager.SecretAgent.NoSecrets"));
            QDBusConnection::disconnectFromBus(QStringLiteral("intruder"));
        }
        net->forgetWifi(nmId("Neighbour"));
        QTRY_COMPARE(finished.size(), 3);
        QCOMPARE(last(), QStringList({QStringLiteral("forget"), QStringLiteral("Neighbour"), QString()}));
        QVERIFY(fake.deleted.contains(FakeNet::kSettings + QStringLiteral("3")));
        QTRY_VERIFY(!wifiOf(QStringLiteral("Neighbour")).value(QStringLiteral("known")).toBool());

        // Enterprise: not set up here. Open: straight away.
        net->connectWifi(nmId("Office"));
        QCOMPARE(finished.size(), 4);
        QVERIFY(finished.last().at(2).toString().contains(QLatin1String("nmcli")));
        QVERIFY(act(QStringLiteral("wifi:") + nmId("Cafe")));
        QVERIFY(!keyboard->property("visible").toBool());
        QTRY_COMPARE(finished.size(), 5);
        QCOMPARE(last(), QStringList({QStringLiteral("connect"), QStringLiteral("Cafe"), QString()}));
        QCOMPARE(requests.size(), 1);

        // Any network disconnects, also one the kiosk did not connect.
        net->disconnectWifi(nmId("Home"));
        QTRY_COMPARE(finished.size(), 6);
        QCOMPARE(last(), QStringList({QStringLiteral("disconnect"), QStringLiteral("Home"), QString()}));
        QVERIFY(fake.calls.contains(QStringLiteral("Disconnect /org/freedesktop/NetworkManager/Devices/1")));

        // The router got a new passphrase: the saved one fails, it is asked
        // for and saved in its place.
        fake.pass = QStringLiteral("new horse 2026");
        QVERIFY(act(QStringLiteral("wifi:") + nmId("Home")));
        QVERIFY(choice->property("visible").toBool());
        QCOMPARE(optionActs(), QStringList({QStringLiteral("disconnect"), QStringLiteral("passphrase"),
                                            QStringLiteral("forget"), QStringLiteral("cancel")}));
        QTest::keyClick(w, Qt::Key_Escape);
        QVERIFY(QMetaObject::invokeMethod(root, "wifiConnect", Q_ARG(QVariant, wifiOf(QStringLiteral("Home")))));
        QTRY_COMPARE(finished.size(), 7);
        QCOMPARE(last(), QStringList({QStringLiteral("connect"), QStringLiteral("Home"),
                                      QStringLiteral("The saved passphrase was not accepted")}));
        QCOMPARE(requests.size(), 2);
        QVERIFY(!requests.last().at(2).toBool());
        QVERIFY(keyboard->property("visible").toBool());
        QVERIFY(keyboard->property("title").toString().contains(QLatin1String("saved passphrase did not work")));
        QCOMPARE(keyboard->property("text").toString(), QString());
        enter(QStringLiteral("new horse 2026"));
        QTRY_COMPARE(finished.size(), 8);
        QCOMPARE(last(), QStringList({QStringLiteral("connect"), QStringLiteral("Home"), QString()}));
        QCOMPARE(fake.secrets.value(FakeNet::kSettings + QStringLiteral("1")), QStringLiteral("new horse 2026"));
        QCOMPARE(fake.updated.value(kSecurity).value(QStringLiteral("psk-flags")).toUInt(), 0u);
        QCOMPARE(fake.updated.value(QStringLiteral("ipv4")).value(QStringLiteral("addresses")).value<QList<QList<uint>>>(),
                 FakeNet::kAddresses);   // the rest as it was
        // A new passphrase by choice, wrong: the saved one is put back.
        QVERIFY(act(QStringLiteral("wifi:") + nmId("Home")));
        QTest::keyClick(w, Qt::Key_Down);
        QTest::keyClick(w, Qt::Key_Return);
        QVERIFY(!choice->property("visible").toBool());
        QVERIFY(keyboard->property("visible").toBool());
        QVERIFY(keyboard->property("title").toString().contains(QLatin1String("New passphrase of Home")));
        enter(QStringLiteral("not the one"));
        QTRY_COMPARE(finished.size(), 9);
        QCOMPARE(last(), QStringList({QStringLiteral("connect"), QStringLiteral("Home"),
                                      QStringLiteral("The passphrase was not accepted")}));
        QTRY_COMPARE(fake.secrets.value(FakeNet::kSettings + QStringLiteral("1")), QStringLiteral("new horse 2026"));
        QCOMPARE(requests.size(), 3);
        QVERIFY(keyboard->property("visible").toBool());
        QCOMPARE(keyboard->property("text").toString(), QStringLiteral("not the one"));
        QTest::keyClick(w, Qt::Key_Escape);   // left as it is
        QVERIFY(!keyboard->property("visible").toBool());
        QCOMPARE(net->busy(), QString());
        // Connected with what is saved (its state comes before
        // ActivateConnection's answer).
        fake.activated.clear();
        QCOMPARE(finished.size(), 9);
        QCOMPARE(net->connectWifi(nmId("Home")), QString());
        QTRY_COMPARE(finished.size(), 10);
        QCOMPARE(last(), QStringList({QStringLiteral("connect"), QStringLiteral("Home"), QString()}));
        QCOMPARE(fake.activated, QStringList({FakeNet::kSettings + QStringLiteral("1"),
                                              QStringLiteral("/org/freedesktop/NetworkManager/Devices/1"),
                                              QStringLiteral("/org/freedesktop/NetworkManager/AccessPoint/7")}));
        QCOMPARE(requests.size(), 3);

        // Name servers of one's own, for the connection the internet goes
        // through: the whole connection back with Update, then Reapply.
        finished.clear();
        QVariantMap ns = net->nameServers();
        QVERIFY(ns.value(QStringLiteral("editable")).toBool());
        QCOMPARE(ns.value(QStringLiteral("connection")).toString(), QStringLiteral("Home connection"));
        QVERIFY(ns.value(QStringLiteral("servers")).toStringList().isEmpty());
        QCOMPARE(rowOf(QStringLiteral("dnsEdit")).value(QStringLiteral("label")).toString(), QStringLiteral("The network's own"));
        QVERIFY(net->setNameServers(QStringLiteral("1.1.1.1 nope")).contains(QLatin1String("nope")));
        QCOMPARE(finished.size(), 0);
        QCOMPARE(net->setNameServers(QStringLiteral("1.1.1.1, 2606:4700:4700::1111")), QString());
        QTRY_COMPARE(finished.size(), 1);
        QCOMPARE(last(), QStringList({QStringLiteral("nameServers"), QStringLiteral("Home connection"), QString()}));
        QCOMPARE(fake.signatures.value(QStringLiteral("ipv4.dns")), QStringLiteral("au"));
        QCOMPARE(fake.signatures.value(QStringLiteral("ipv6.dns")), QStringLiteral("aay"));
        QCOMPARE(fake.signatures.value(QStringLiteral("ipv4.addresses")), QStringLiteral("aau"));   // as it came
        QVariantMap v4 = fake.updated.value(QStringLiteral("ipv4")), v6 = fake.updated.value(QStringLiteral("ipv6"));
        QCOMPARE(v4.value(QStringLiteral("dns")).value<QList<uint>>(), QList<uint>({qToBigEndian(0x01010101u)}));
        QCOMPARE(v4.value(QStringLiteral("addresses")).value<QList<QList<uint>>>(), FakeNet::kAddresses);
        QVERIFY(v4.value(QStringLiteral("ignore-auto-dns")).toBool() && v6.value(QStringLiteral("ignore-auto-dns")).toBool());
        QCOMPARE(v4.value(QStringLiteral("method")).toString(), QStringLiteral("auto"));
        const Q_IPV6ADDR six = QHostAddress(QStringLiteral("2606:4700:4700::1111")).toIPv6Address();
        QCOMPARE(v6.value(QStringLiteral("dns")).value<QList<QByteArray>>(),
                 QList<QByteArray>({QByteArray(reinterpret_cast<const char *>(six.c), 16)}));
        QCOMPARE(fake.updated.value(QStringLiteral("connection")).value(QStringLiteral("id")).toString(), QStringLiteral("Home connection"));
        QVERIFY(fake.calls.contains(QStringLiteral("Reapply /org/freedesktop/NetworkManager/Devices/1")));
        QTRY_COMPARE(net->nameServers().value(QStringLiteral("servers")).toStringList(),
                     QStringList({QStringLiteral("1.1.1.1"), QStringLiteral("2606:4700:4700::1111")}));
        QCOMPARE(rowOf(QStringLiteral("dnsEdit")).value(QStringLiteral("detail")).toString(),
                 QStringLiteral("Set by hand for Home connection"));
        // The network's own again.
        QCOMPARE(net->setNameServers(QString()), QString());
        QTRY_COMPARE(finished.size(), 2);
        QCOMPARE(finished.last().at(2).toString(), QString());
        v4 = fake.updated.value(QStringLiteral("ipv4"));
        QVERIFY(!v4.contains(QStringLiteral("dns")) && !v4.value(QStringLiteral("ignore-auto-dns")).toBool());
        QTRY_VERIFY(net->nameServers().value(QStringLiteral("servers")).toStringList().isEmpty());
        // Not where NetworkManager does not write resolv.conf.
        fake.dnsMode = QStringLiteral("none");
        net->refresh();
        QTRY_VERIFY(!net->nameServers().value(QStringLiteral("editable")).toBool());
        QVERIFY(hasInfo(QStringLiteral("dns=none")));
        QVERIFY(rowOf(QStringLiteral("dnsEdit")).isEmpty());
        QVERIFY(!net->setNameServers(QStringLiteral("1.1.1.1")).isEmpty());

        // Wi-Fi switched off, from the page.
        QVERIFY(QMetaObject::invokeMethod(page, "choose", Q_ARG(QVariant, QVariant(rowKey(QStringLiteral("wifiRadio")))),
                                          Q_ARG(QVariant, QVariant(false))));
        QTRY_VERIFY(net->wifiOff());
        QVERIFY(!fake.wifiEnabled);
        QVERIFY(fake.calls.contains(QStringLiteral("Set /org/freedesktop/NetworkManager")));
        QCOMPARE(linkOf(QStringLiteral("wlan0")).value(QStringLiteral("state")).toString(), QStringLiteral("off"));
        QCOMPARE(rowOf(QStringLiteral("link:wlan0")).value(QStringLiteral("label")).toString(), QStringLiteral("Switched off"));
        QVERIFY(!rowKey(QStringLiteral("wifiRadio")).value(QStringLiteral("value")).toBool());
        QVERIFY(net->wifi().isEmpty());
        QVERIFY(rowOf(QStringLiteral("wifi:") + nmId("Home")).isEmpty());

        // iwd: the SSID, and the signal from its diagnostics; the cable as
        // the kernel sees it.
        QVERIFY(fake.own(QStringLiteral("org.freedesktop.NetworkManager"), false));
        QVERIFY(fake.own(QStringLiteral("net.connman.iwd"), true));
        net->refresh();
        QTRY_COMPARE(net->backend(), QStringLiteral("iwd"));
        QVERIFY(!net->wifiOff());
        wl = linkOf(QStringLiteral("wlan0"));
        QCOMPARE(wl.value(QStringLiteral("connection")).toString(), QStringLiteral("Home"));
        QCOMPARE(wl.value(QStringLiteral("signal")).toInt(), 80);
        QCOMPARE(wl.value(QStringLiteral("frequency")).toInt(), 2412);
        QCOMPARE(wl.value(QStringLiteral("bitrate")).toInt(), 144);
        QCOMPARE(net->internet(), QStringLiteral("online"));   // a default route
        QVERIFY(fake.calls.contains(QStringLiteral("GetDiagnostics /net/connman/iwd/0/4")));
        QCOMPARE(rowOf(QStringLiteral("link:wlan0")).value(QStringLiteral("detail")).toString(),
                 QStringLiteral("Signal 80% · 2.4 GHz · 144 Mb/s · The way to the internet"));
        QCOMPARE(rowOf(QStringLiteral("link:eth0")).value(QStringLiteral("label")).toString(),
                 QStringLiteral("Not connected: is the cable in?"));
        QTRY_COMPARE(ssids(), QStringList({QStringLiteral("Home"), QStringLiteral("Cafe"), QStringLiteral("Neighbour")}));
        QVERIFY(wifiOf(QStringLiteral("Home")).value(QStringLiteral("known")).toBool());
        QCOMPARE(wifiOf(QStringLiteral("Home")).value(QStringLiteral("security")).toString(), QStringLiteral("wpa"));
        QCOMPARE(wifiOf(QStringLiteral("Cafe")).value(QStringLiteral("signal")).toInt(), 60);
        QCOMPARE(wifiOf(QStringLiteral("Neighbour")).value(QStringLiteral("signal")).toInt(), 40);
        QVERIFY(!net->nameServers().value(QStringLiteral("editable")).toBool());
        QVERIFY(hasInfo(QStringLiteral("only NetworkManager's")));
        QTRY_VERIFY(fake.calls.contains(QStringLiteral("RegisterAgent /net/connman/iwd")));
        QCOMPARE(fake.agentPath, QStringLiteral("/org/trebucket/kiosk/iwdagent"));
        shot(w, "network-iwd");
        // iwd: the passphrase typed first, handed to its agent when it
        // asks; wrong, then mended.
        finished.clear();
        requests.clear();
        fake.pass = QStringLiteral("correct horse");
        const QString neighbour = FakeNet::iwdNet("Neighbour", "psk"), home = FakeNet::iwdNet("Home", "psk");
        QVERIFY(act(QStringLiteral("wifi:") + neighbour));
        QVERIFY(keyboard->property("visible").toBool());
        enter(QStringLiteral("wrong passphrase"));
        QTRY_COMPARE(finished.size(), 1);
        QCOMPARE(last(), QStringList({QStringLiteral("connect"), QStringLiteral("Neighbour"),
                                      QStringLiteral("The passphrase was not accepted")}));
        QCOMPARE(requests.size(), 1);
        QVERIFY(keyboard->property("visible").toBool());
        QCOMPARE(keyboard->property("text").toString(), QStringLiteral("wrong passphrase"));
        keyboard->setProperty("text", QString());
        enter(QStringLiteral("correct horse"));
        QTRY_COMPARE(finished.size(), 2);
        QCOMPARE(last(), QStringList({QStringLiteral("connect"), QStringLiteral("Neighbour"), QString()}));
        // A new passphrase for a saved one: iwd cannot be told one, so it
        // forgets the network and asks again.
        QVERIFY(net->connectWifi(home, QStringLiteral("short")).contains(QLatin1String("8 characters")));
        QCOMPARE(net->connectWifi(home, QStringLiteral("correct horse")), QString());
        QTRY_COMPARE(finished.size(), 3);
        QCOMPARE(last(), QStringList({QStringLiteral("connect"), QStringLiteral("Home"), QString()}));
        QVERIFY(fake.calls.contains(QStringLiteral("Forget /net/connman/iwd/486f6d65_psk")));
        QVERIFY(fake.iwdHomeKnown);
        QTRY_VERIFY(wifiOf(QStringLiteral("Home")).value(QStringLiteral("known")).toBool());
        net->forgetWifi(home);
        QTRY_COMPARE(finished.size(), 4);
        QCOMPARE(last(), QStringList({QStringLiteral("forget"), QStringLiteral("Home"), QString()}));
        QVERIFY(!fake.iwdHomeKnown);

        // An iwd that does not let this user in, then none: the kernel.
        fake.iwdDenied = true;
        net->refresh();
        QTRY_COMPARE(net->backend(), QStringLiteral("kernel"));
        QVERIFY(net->notice().contains(QLatin1String("netdev")));
        QVERIFY(hasInfo(QStringLiteral("netdev")));
        QCOMPARE(linkOf(QStringLiteral("wlan0")).value(QStringLiteral("state")).toString(), QStringLiteral("connected"));
        QCOMPARE(rowOf(QStringLiteral("link:wlan0")).value(QStringLiteral("label")).toString(), QStringLiteral("Connected"));
        QVERIFY(fake.own(QStringLiteral("net.connman.iwd"), false));
        net->refresh();
        QTRY_VERIFY(net->notice().isEmpty());
        QCOMPARE(net->backend(), QStringLiteral("kernel"));

        // Leaving the page stops the reading.
        QTest::keyClick(w, Qt::Key_Escape);
        QCOMPARE(root->property("page").toString(), QStringLiteral("settings"));
        const qsizetype asked = fake.calls.size();
        QTest::qWait(2500);
        QCOMPARE(fake.calls.size(), asked);
        QVERIFY2(warnings.isEmpty(), qPrintable(warnings.isEmpty() ? QString() : warnings.first().toString()));
    }

    // A projectile on the TV, with nothing but keys.
    void projectile()
    {
        QTemporaryDir d;
        const QString src = d.filePath(QStringLiteral("src"));
        const QString script = QStringLiteral(
            "projectile(1, \"k\", \"1\");\nworkdir(\"built\");\necho(\"<b>hi</b>\");\n"
            "if (ask(\"Patch it?\")) { fput(\"yes\", \"yes.txt\"); }\n"
            "f = fask(\"Which file?\");\nif (f !== false) { echo(\"got \" . f); }\n");
        QVERIFY(writeFile(src + QStringLiteral("/projectile.txt"), script.toUtf8()));
        QVERIFY(writeFile(d.filePath(QStringLiteral("pick/given.bin")), "data"));
        PackJob pack;
        pack.sourceFolder = src;
        pack.output = d.filePath(QStringLiteral("pack/t.zip"));
        QDir().mkpath(d.filePath(QStringLiteral("pack")));
        const ConvertResult packed = packFolder(pack);
        QVERIFY2(packed.ok, qPrintable(packed.error));

        Kiosk kiosk;
        QString err;
        QVERIFY2(kiosk.init(&err), qPrintable(err));
        kiosk.setProjectileProgram(QStringLiteral(TREBUCKET_BIN));
        kiosk.setGamesFolder(d.filePath(QStringLiteral("games")));
        QQmlApplicationEngine engine;
        QVERIFY2(kiosk.show(&engine, true, &err), qPrintable(err));
        QQuickWindow *w = kiosk.window();
        QVERIFY(QTest::qWaitForWindowExposed(w));
        w->requestActivate();
        QVERIFY(QTest::qWaitForWindowActive(w));
        auto *terminal = w->findChild<QObject *>(QStringLiteral("terminal"));
        auto *picker = w->findChild<QObject *>(QStringLiteral("filePicker"));
        auto *choice = w->findChild<QObject *>(QStringLiteral("choice"));
        QVERIFY(terminal && picker && choice);
        const auto log = [&] {
            QStringList out;
            auto *view = w->findChild<QObject *>(QStringLiteral("terminalLog"));
            const QAbstractItemModel *m = view->property("model").value<QAbstractItemModel *>();
            for (int i = 0; i < m->rowCount(); ++i)
                out << m->data(m->index(i, 0), m->roleNames().key("line")).toString();
            return out.join(QLatin1Char('\n'));
        };

        const auto key = [w](int k) { QTest::keyClick(w, Qt::Key(k)); };
        const auto call = [](QObject *o, const char *m, const QVariant &a) {
            return QMetaObject::invokeMethod(o, m, Q_ARG(QVariant, a));
        };

        // Only packages and folders, folders first.
        const QVariantList listed = kiosk.browse(d.filePath(QStringLiteral("pack")), QStringLiteral("projectile"))
                                        .value(QStringLiteral("entries")).toList();
        QCOMPARE(listed.size(), 1);
        QCOMPARE(listed.at(0).toMap().value(QStringLiteral("name")).toString(), QStringLiteral("t.zip"));
        QVERIFY(kiosk.browse(d.path(), QStringLiteral("folder")).value(QStringLiteral("entries")).toList().size() >= 3);

        // Pick it: ".." is the first row.
        QVERIFY(call(terminal, "begin", d.filePath(QStringLiteral("pack"))));
        QTRY_VERIFY(picker->property("visible").toBool());
        key(Qt::Key_Down);
        key(Qt::Key_Return);
        QTRY_COMPARE(terminal->property("state_").toString(), QStringLiteral("preview"));
        QVERIFY(terminal->property("visible").toBool());
        QVERIFY2(log().contains(QLatin1String("Patch it?")), qPrintable(log()));
        QVERIFY(log().contains(QLatin1String("fask(")));

        // Apply; the question comes up, No is where it starts, Yes is one up.
        key(Qt::Key_Return);
        QTRY_VERIFY(choice->property("visible").toBool());
        QCOMPARE(choice->property("index").toInt(), 1);
        key(Qt::Key_Up);
        key(Qt::Key_Return);
        // The file it asks for: down the tree from the home folder is a long
        // way, so the picker is pointed where the file is.
        QTRY_VERIFY(picker->property("visible").toBool());
        QVERIFY(QMetaObject::invokeMethod(picker, "load", Q_ARG(QVariant, d.filePath(QStringLiteral("pick"))), Q_ARG(QVariant, QString())));
        key(Qt::Key_Down);
        key(Qt::Key_Return);
        QTRY_COMPARE(terminal->property("state_").toString(), QStringLiteral("ended"));
        QVERIFY2(log().contains(QLatin1String("[projectile] <b>hi</b>")), qPrintable(log()));
        QVERIFY2(log().contains(QLatin1String("[projectile] got given.bin")), qPrintable(log()));
        QVERIFY2(log().contains(QLatin1String("Finished:")), qPrintable(log()));
        QVERIFY(QFileInfo::exists(d.filePath(QStringLiteral("games/built/yes.txt"))));
        QVERIFY(QFileInfo::exists(d.filePath(QStringLiteral("games/built/given.bin"))));
        key(Qt::Key_Return);
        QTRY_VERIFY(!terminal->property("visible").toBool());

        // Applying it again says it is done, in the box.
        QVERIFY(call(terminal, "begin", d.filePath(QStringLiteral("pack"))));
        QTRY_VERIFY(picker->property("visible").toBool());
        key(Qt::Key_Down);
        key(Qt::Key_Return);
        QTRY_COMPARE(terminal->property("state_").toString(), QStringLiteral("preview"));
        key(Qt::Key_Return);
        QTRY_COMPARE(terminal->property("state_").toString(), QStringLiteral("ended"));
        QVERIFY2(!log().contains(QLatin1String("Finished:")), qPrintable(log()));
        key(Qt::Key_Escape);
        QTRY_VERIFY(!terminal->property("visible").toBool());
        kiosk.setGamesFolder(QString());
    }

    void projectileAddsAGame()
    {
        QTemporaryDir d;
        const QString src = d.filePath(QStringLiteral("src"));
        QVERIFY(writeFile(src + QStringLiteral("/projectile.txt"),
                          "projectile(1, \"k\", \"1\");\nworkdir(\"entry\");\nfput(\"x\", \"run.sh\");\n"
                          "json['id'] = \"kiosk-game\";\njson['title'] = \"Kiosk Game\";\n"
                          "json['versions'][1]['id'] = \"a\";\njson['versions'][1]['executable'] = \"./run.sh\";\n"
                          "build_config();\n"));
        PackJob pack;
        pack.sourceFolder = src;
        pack.output = d.filePath(QStringLiteral("pack/t.zip"));
        QDir().mkpath(d.filePath(QStringLiteral("pack")));
        QVERIFY(packFolder(pack).ok);

        Kiosk kiosk;
        QString err;
        QVERIFY2(kiosk.init(&err), qPrintable(err));
        kiosk.setProjectileProgram(QStringLiteral(TREBUCKET_BIN));
        kiosk.setGamesFolder(d.filePath(QStringLiteral("games")));
        QQmlApplicationEngine engine;
        QVERIFY2(kiosk.show(&engine, true, &err), qPrintable(err));
        QQuickWindow *w = kiosk.window();
        QVERIFY(QTest::qWaitForWindowExposed(w));
        w->requestActivate();
        QVERIFY(QTest::qWaitForWindowActive(w));
        auto *terminal = w->findChild<QObject *>(QStringLiteral("terminal"));
        auto *picker = w->findChild<QObject *>(QStringLiteral("filePicker"));
        auto *choice = w->findChild<QObject *>(QStringLiteral("choice"));
        const auto key = [w](int k) { QTest::keyClick(w, Qt::Key(k)); };
        auto *games = qobject_cast<GameList *>(kiosk.games());
        const int before = games->rowCount();

        QVERIFY(QMetaObject::invokeMethod(terminal, "begin", Q_ARG(QVariant, d.filePath(QStringLiteral("pack")))));
        QTRY_VERIFY(picker->property("visible").toBool());
        key(Qt::Key_Down);
        key(Qt::Key_Return);
        QTRY_COMPARE(terminal->property("state_").toString(), QStringLiteral("preview"));
        key(Qt::Key_Return);
        QTRY_VERIFY(choice->property("visible").toBool());
        QCOMPARE(choice->property("title").toString(), QStringLiteral("Add this game?"));
        QCOMPARE(choice->property("index").toInt(), 1);
        key(Qt::Key_Up);
        key(Qt::Key_Return);
        QTRY_COMPARE(terminal->property("state_").toString(), QStringLiteral("ended"));
        QTRY_COMPARE(games->rowCount(), before + 1);
        key(Qt::Key_Return);
        QTRY_VERIFY(!terminal->property("visible").toBool());
        kiosk.setGamesFolder(QString());
        QVERIFY(Library::modify(
            [&](QStringList &f) {
                f.removeIf([](const QString &x) { return x.endsWith(QLatin1String("/entry")); });
                return true;
            },
            &err));
    }

    void realPads()
    {
#ifndef TREBUCKET_HAVE_SDL
        QSKIP("built without SDL");
#else
        FakePad one, two;
        if (!one.ok() || !two.ok())
            QSKIP("needs /dev/uinput");
        QVERIFY(writeFile(game("zulu/start.sh"), "#!/bin/sh\nsleep 5\nexit 0\n", true));
        QCOMPARE(trebucket({QStringLiteral("set"), game("zulu"), QStringLiteral("player1Mapping"),
                            QStringLiteral("{\"buttons\":{\"south\":\"a\"}}")}), 0);
        const auto restore = qScopeGuard([] {
            writeFile(game("zulu/start.sh"), "#!/bin/sh\nsleep 0.3\nexit 0\n", true);
        });

        Kiosk kiosk;
        QString err;
        QVERIFY2(kiosk.init(&err), qPrintable(err));
        QQmlApplicationEngine engine;
        QList<QQmlError> warnings;
        connect(&engine, &QQmlApplicationEngine::warnings, this,
                [&warnings](const QList<QQmlError> &w) { warnings << w; });
        QVERIFY2(kiosk.show(&engine, true, &err), qPrintable(err));
        QVERIFY2(kiosk.startGamepads(&err), qPrintable(err));
        QQuickWindow *w = kiosk.window();
        QVERIFY(QTest::qWaitForWindowExposed(w));
        w->requestActivate();
        QVERIFY(QTest::qWaitForWindowActive(w));

        // Which is which: ours, in the order they came, whatever else is here.
        const auto fakes = [&kiosk] {
            QStringList keys;
            for (const QVariant &p : kiosk.pads())
                if (p.toMap().value(QStringLiteral("key")).toString().startsWith(QLatin1String("045e:02ea:")))
                    keys << p.toMap().value(QStringLiteral("key")).toString();
            keys.sort();
            return keys;
        };
        QTRY_COMPARE(fakes().size(), 2);
        // The older uinput device has the lower event number... as text.
        QStringList keys = fakes();
        const auto number = [](const QString &k) { return k.section(QStringLiteral("event"), 1).toInt(); };
        if (number(keys[0]) > number(keys[1]))
            keys.swapItemsAt(0, 1);

        auto *games = qobject_cast<GameList *>(kiosk.games());
        find<QQuickItem>(w, "grid")->setProperty("currentIndex", games->indexOf(game("zulu")));
        QTest::keyClick(w, Qt::Key_Return);
        QTest::keyClick(w, Qt::Key_Return);
        QObject *who = find<QObject>(w, "whoPlays");
        QVERIFY(who->property("visible").toBool());
        const auto seats = [who] { return who->property("seats").toList(); };
        const auto seat = [&seats](int i) { return seats().at(i).toMap().value(QStringLiteral("profile")).toString(); };

        one.press(BTN_SOUTH);
        QTRY_COMPARE(seats().size(), 1);
        QCOMPARE(seats().at(0).toMap().value(QStringLiteral("pads")).toList().at(0).toMap().value(QStringLiteral("key")).toString(), keys[0]);
        two.press(BTN_SOUTH);
        QTRY_COMPARE(seats().size(), 2);
        // The stick and the d-pad both change a player's profile, one step at
        // a time, and only that player's.
        const QString was = seat(1);
        two.send(EV_ABS, ABS_X, 32767);
        QTRY_VERIFY(seat(1) != was);
        const QString moved = seat(1);
        QTest::qWait(100);
        QCOMPARE(seat(1), moved);        // held: one step
        two.send(EV_ABS, ABS_X, 0);
        QTest::qWait(100);
        two.send(EV_ABS, ABS_X, -32767);
        QTRY_COMPARE(seat(1), was);
        two.send(EV_ABS, ABS_X, 0);
        QTest::qWait(100);
        two.send(EV_ABS, ABS_HAT0X, 1);
        QTRY_VERIFY(seat(1) != was);
        two.send(EV_ABS, ABS_HAT0X, 0);
        QTest::qWait(60);
        two.send(EV_ABS, ABS_HAT0X, -1);
        QTRY_COMPARE(seat(1), was);
        two.send(EV_ABS, ABS_HAT0X, 0);
        const QString first = seat(0), second = seat(1);

        one.press(BTN_START);
        QTRY_VERIFY(!who->property("visible").toBool());
        QCOMPARE(kiosk.padOwner(keys[0]), first);
        QCOMPARE(kiosk.padOwner(keys[1]), second);
        QTRY_COMPARE_WITH_TIMEOUT(kiosk.startingFolder(), QString(), 4000);

        // The pad of the second player presses PS and takes the first
        // player's place: its keys now do what the first player's did.
        two.tapGuide();
        QObject *choice = find<QObject>(w, "choice");
        QTRY_VERIFY(choice->property("visible").toBool());
        const QVariantList moves = kiosk.padMoves(game("zulu"));
        QCOMPARE(moves.size(), 1);
        QCOMPARE(moves[0].toMap().value(QStringLiteral("player")).toInt(), 1);
        QCOMPARE(moves[0].toMap().value(QStringLiteral("profile")).toString(), first);
        shot(w, "padmenu");
        // PS closes the menu ...
        two.tapGuide();
        QTRY_VERIFY(!choice->property("visible").toBool());
        // ... and opens it again; the row after "Back to the game".
        two.tapGuide();
        QTRY_VERIFY(choice->property("visible").toBool());
        QTRY_COMPARE(choice->property("index").toInt(), 0);
        QVERIFY(choice->property("options").toList().at(1).toMap().value(QStringLiteral("act")).toString().startsWith(QLatin1String("pad:")));
        two.send(EV_ABS, ABS_HAT0Y, 1);
        QTest::qWait(60);
        two.send(EV_ABS, ABS_HAT0Y, 0);
        QTRY_COMPARE(choice->property("index").toInt(), 1);
        two.press(BTN_SOUTH);
        QTRY_COMPARE(kiosk.padOwner(keys[1]), first);

        QSignalSpy ended(&kiosk, &Kiosk::gameEnded);
        QVERIFY(ended.wait(20000));

        // Forget them: their keys are dead with them.
        QVERIFY(kiosk.assignPad(keys[0], QString()).isEmpty());
        QVERIFY(kiosk.assignPad(keys[1], QString()).isEmpty());
        QCOMPARE(trebucket({QStringLiteral("set"), game("zulu"), QStringLiteral("player1Mapping"), QStringLiteral("--delete")}), 0);
        QVERIFY2(warnings.isEmpty(), qPrintable(warnings.isEmpty() ? QString() : warnings.first().toString()));
#endif
    }

    // Save states and pause from the PS menu (core/savestates.h): what is
    // typed into the game, and the slots as the game's files show them.
    void saveStates()
    {
        // How a slot's time reads.
        const QDateTime now(QDate(2026, 11, 22), QTime(20, 0));
        QCOMPARE(GameKeys::whenText(QDateTime(QDate(2026, 11, 22), QTime(14, 5)), now), QStringLiteral("Today 14:05"));
        QCOMPARE(GameKeys::whenText(QDateTime(QDate(2026, 11, 21), QTime(9, 12)), now), QStringLiteral("Yesterday 09:12"));
        QVERIFY(GameKeys::whenText(QDateTime(QDate(2026, 3, 3), QTime(9, 0)), now).contains(QLatin1String("3")));
        QVERIFY(GameKeys::whenText(QDateTime(QDate(2025, 3, 3), QTime(9, 0)), now).endsWith(QLatin1String("2025")));

        const QString json = game("zulu/trebucket.json");
        QFile in(json);
        QVERIFY(in.open(QIODevice::ReadOnly));
        const QByteArray was = in.readAll();
        in.close();
        QJsonObject doc = QJsonDocument::fromJson(was).object();
        QJsonArray versions = doc.value(QLatin1String("versions")).toArray();
        QJsonObject v = versions.at(0).toObject();
        v.insert(QStringLiteral("saveStates"),
                 QJsonObject{{QStringLiteral("slots"), 3},
                             {QStringLiteral("save"), QJsonArray{QStringLiteral("ctrl+f{n}")}},
                             {QStringLiteral("load"), QJsonArray{QStringLiteral("f{n}")}},
                             {QStringLiteral("files"), QStringLiteral("sstates/*.{n:02}.st")},
                             {QStringLiteral("thumbnail"), QStringLiteral("sidecar:.png")}});
        v.insert(QStringLiteral("pauseKeys"), QJsonArray{QStringLiteral("pause")});
        versions[0] = v;
        doc.insert(QStringLiteral("versions"), versions);
        QVERIFY(writeFile(json, QJsonDocument(doc).toJson()));
        QVERIFY(writeFile(game("zulu/start.sh"), "#!/bin/sh\nsleep 30\nexit 0\n", true));
        // Slot 1 was saved before, with its picture.
        QVERIFY(writeFile(game("zulu/sstates/ZULU.01.st"), "state"));
        QImage pic(16, 9, QImage::Format_RGB32);
        pic.fill(Qt::green);
        QVERIFY(pic.save(game("zulu/sstates/ZULU.01.png"), "PNG"));
        const auto restore = qScopeGuard([&] {
            writeFile(json, was);
            writeFile(game("zulu/start.sh"), "#!/bin/sh\nsleep 0.3\nexit 0\n", true);
            QDir(game("zulu/sstates")).removeRecursively();
        });

        Kiosk kiosk;
        QString err;
        QVERIFY2(kiosk.init(&err), qPrintable(err));
        // The "emulator": saving writes the slot's file.
        QList<QStringList> typed;
        kiosk.gameKeys()->setTypistForTest([&typed](const QStringList &keys) {
            typed << keys;
            if (keys.first().startsWith(QLatin1String("ctrl+f")))
                writeFile(game("zulu/sstates/ZULU.0") + keys.first().mid(6) + QStringLiteral(".st"), "new state");
        });
        QQmlApplicationEngine engine;
        QList<QQmlError> warnings;
        connect(&engine, &QQmlApplicationEngine::warnings, this,
                [&warnings](const QList<QQmlError> &w) { warnings << w; });
        QVERIFY2(kiosk.show(&engine, true, &err), qPrintable(err));
        QQuickWindow *w = kiosk.window();
        QVERIFY(QTest::qWaitForWindowExposed(w));
        w->requestActivate();
        QVERIFY(QTest::qWaitForWindowActive(w));

        QSignalSpy ended(&kiosk, &Kiosk::gameEnded);
        kiosk.launch(game("zulu"), QString());
        QTRY_COMPARE_WITH_TIMEOUT(kiosk.sessions()->sessions().size(), 1, 10000);
        QTRY_COMPARE_WITH_TIMEOUT(kiosk.startingFolder(), QString(), 10000);
        QVERIFY(kiosk.hasSaveStates(game("zulu")));
        QVERIFY(!kiosk.hasSaveStates(game("alpha")));

        // The slots: 1 used, with its picture; 2 and 3 empty.
        const QVariantMap slots = kiosk.stateSlots(game("zulu"));
        QVERIFY(slots.value(QStringLiteral("known")).toBool());
        const QVariantList rows = slots.value(QStringLiteral("slots")).toList();
        QCOMPARE(rows.size(), 3);
        QVERIFY(rows[0].toMap().value(QStringLiteral("used")).toBool());
        QVERIFY(rows[0].toMap().value(QStringLiteral("when")).toString().startsWith(QLatin1String("Today ")));
        QCOMPARE(rows[0].toMap().value(QStringLiteral("image")).toString(),
                 QUrl::fromLocalFile(game("zulu/sstates/ZULU.01.png")).toString());
        QVERIFY(!rows[1].toMap().value(QStringLiteral("used")).toBool());

        // Another window in front plays the game's: PS pauses it first.
        QWindow other;
        other.resize(100, 100);
        other.show();
        other.requestActivate();
        QVERIFY(QTest::qWaitForWindowActive(&other));
        QObject *choice = find<QObject>(w, "choice");
        Q_EMIT kiosk.pad()->homePressed();
        QCOMPARE(typed, QList<QStringList>{{QStringLiteral("pause")}});
        QVERIFY(choice->property("visible").toBool());
        QStringList acts;
        for (const QVariant &o : choice->property("options").toList())
            acts << o.toMap().value(QStringLiteral("act")).toString();
        QCOMPARE(acts, (QStringList{QStringLiteral("resume"), QStringLiteral("save"), QStringLiteral("load"),
                                    QStringLiteral("stop"), QStringLiteral("stay")}));

        // Loading: the empty slots cannot be picked, slot 1 is.
        QVERIFY(QMetaObject::invokeMethod(choice, "close", Q_ARG(QVariant, QStringLiteral("load"))));
        QCOMPARE(choice->property("purpose").toString(), QStringLiteral("loadState"));
        QVariantList opts = choice->property("options").toList();
        QCOMPARE(opts.size(), 3);
        QVERIFY(!opts[0].toMap().value(QStringLiteral("disabled")).toBool());
        QVERIFY(opts[1].toMap().value(QStringLiteral("disabled")).toBool());
        QCOMPARE(opts[2].toMap().value(QStringLiteral("detail")).toString(), QStringLiteral("empty"));
        QCOMPARE(choice->property("index").toInt(), 0);
        QTest::keyClick(w, Qt::Key_Down);   // nothing to go to
        QCOMPARE(choice->property("index").toInt(), 0);
        shot(w, "loadstate");
        // Esc: back to the game's menu.
        QTest::keyClick(w, Qt::Key_Escape);
        QCOMPARE(choice->property("purpose").toString(), QStringLiteral("game"));

        // Saving goes to the first empty slot: unpaused, the keys, and the
        // file seen.
        QSignalSpy said(kiosk.gameKeys(), &GameKeys::said);
        QVERIFY(QMetaObject::invokeMethod(choice, "close", Q_ARG(QVariant, QStringLiteral("save"))));
        QCOMPARE(choice->property("purpose").toString(), QStringLiteral("saveState"));
        QCOMPARE(choice->property("index").toInt(), 1);
        other.requestActivate();   // the kiosk "minimised"
        QVERIFY(QMetaObject::invokeMethod(choice, "close", Q_ARG(QVariant, QStringLiteral("2"))));
        QVERIFY(!choice->property("visible").toBool());
        QTRY_COMPARE_WITH_TIMEOUT(typed.size(), 3, 5000);
        QCOMPARE(typed[1], QStringList{QStringLiteral("pause")});
        QCOMPARE(typed[2], QStringList{QStringLiteral("ctrl+f2")});
        QTRY_COMPARE_WITH_TIMEOUT(said.size(), 1, 5000);
        QCOMPARE(said[0][0].toString(), QStringLiteral("Saved to slot 2"));
        QCOMPARE(said[0][1].toBool(), false);

        // Saving over slot 1 asks first; it does not change, which is said.
        QVERIFY(QTest::qWaitForWindowActive(&other));
        Q_EMIT kiosk.pad()->homePressed();
        QCOMPARE(typed.size(), 4);   // paused again
        QVERIFY(QMetaObject::invokeMethod(choice, "close", Q_ARG(QVariant, QStringLiteral("save"))));
        QCOMPARE(choice->property("index").toInt(), 2);   // slot 3, the empty one
        QVERIFY(QMetaObject::invokeMethod(choice, "close", Q_ARG(QVariant, QStringLiteral("1"))));
        QCOMPARE(choice->property("purpose").toString(), QStringLiteral("overwriteState"));
        QVERIFY(choice->property("text").toString().startsWith(QLatin1String("Overwrite slot 1 (Today ")));
        QVERIFY(QMetaObject::invokeMethod(choice, "close", Q_ARG(QVariant, QStringLiteral("no"))));
        QCOMPARE(choice->property("purpose").toString(), QStringLiteral("saveState"));
        // PS there: back to the game, unpaused.
        other.requestActivate();
        Q_EMIT kiosk.pad()->homePressed();
        QVERIFY(!choice->property("visible").toBool());
        QTRY_COMPARE_WITH_TIMEOUT(typed.size(), 5, 5000);
        QCOMPARE(typed[4], QStringList{QStringLiteral("pause")});

        // From the kiosk nothing is paused, and nothing unpaused.
        w->requestActivate();
        QVERIFY(QTest::qWaitForWindowActive(w));
        Q_EMIT kiosk.pad()->homePressed();
        QVERIFY(QMetaObject::invokeMethod(choice, "close", Q_ARG(QVariant, QStringLiteral("resume"))));
        QTest::qWait(800);
        QCOMPARE(typed.size(), 5);

        kiosk.stop(game("zulu"));
        QVERIFY(ended.wait(20000));
        QVERIFY2(warnings.isEmpty(), qPrintable(warnings.isEmpty() ? QString() : warnings.first().toString()));
    }
};

int main(int argc, char **argv)
{
    // Launches re-run this binary as the session supervisor, which starts
    // the gamepad helper the same way.
#ifdef TREBUCKET_HAVE_SDL
    if (argc >= 2 && std::strcmp(argv[1], "__padmap") == 0)
        return tb::pad::runPadHelper(argc, argv);
#endif
    if (argc >= 3 && std::strcmp(argv[1], "__supervise") == 0) {
        tb::prepareSupervisorProcess();
        const QString folder = QString::fromLocal8Bit(argv[2]);
        const QString version = argc >= 4 ? QString::fromLocal8Bit(argv[3]) : QString();
        bool buildOnly = false;
        QStringList players;
        for (int i = 4; i < argc; ++i) {
            buildOnly = buildOnly || std::strcmp(argv[i], "--build-only") == 0;
            if (std::strncmp(argv[i], "--players=", 10) == 0) {
                players = QString::fromLocal8Bit(argv[i] + 10).split(QLatin1Char(','), Qt::SkipEmptyParts);
                // whoPlays() wants to know.
                QFile f(QFile::decodeName(qgetenv("XDG_CONFIG_HOME")) + QStringLiteral("/../players-seen"));
                if (f.open(QIODevice::WriteOnly))
                    f.write(argv[i] + 10);
            }
        }
        return tb::runSupervisor(folder, version, 1, buildOnly, false, players);
    }
    QTemporaryDir tmp;
    if (!tmp.isValid())
        return 1;
    g_tmp = &tmp;
    qunsetenv("TREBUCKET_CONFIG_DIR");
    for (const char *v : {"XDG_CONFIG_HOME", "XDG_DATA_HOME", "XDG_CACHE_HOME", "XDG_RUNTIME_DIR"}) {
        QDir().mkpath(tmp.filePath(QLatin1String(v)));
        QFile::setPermissions(tmp.filePath(QLatin1String(v)), QFile::ReadOwner | QFile::WriteOwner | QFile::ExeOwner);
        qputenv(v, QFile::encodeName(tmp.filePath(QLatin1String(v))));
    }
    qputenv("QT_QPA_PLATFORM", "offscreen");
    // Stand-ins for wpctl and pactl, first on PATH: no test touches the
    // real sound. Each keeps "level muted" in a file of its own and logs
    // what it was asked.
    const QString bin = tmp.filePath(QStringLiteral("bin"));
    if (!writeFile(bin + QStringLiteral("/wpctl"), R"(#!/bin/sh
s="$(dirname "$0")/wpctl.state"
[ -f "$s" ] || echo "0.40 0" >"$s"
echo "$*" >>"$s.log"
read v m <"$s"
case "$1" in
get-volume) if [ "$m" = 1 ]; then echo "Volume: $v [MUTED]"; else echo "Volume: $v"; fi ;;
set-volume) n=${5%%%*}; d=${5#*%}
    v=$(awk -v v="$v" -v n="$n" -v d="$d" -v l="$3" 'BEGIN { if (d == "") v = n / 100; else v += (d == "+" ? n : -n) / 100; if (v > l) v = l; if (v < 0) v = 0; printf "%.2f", v }')
    echo "$v $m" >"$s" ;;
set-mute) if [ "$3" = toggle ]; then m=$((1 - m)); else m=$3; fi; echo "$v $m" >"$s" ;;
*) exit 1 ;;
esac
)",
                   true)
        || !writeFile(bin + QStringLiteral("/pactl"), R"(#!/bin/sh
s="$(dirname "$0")/pactl.state"
[ -f "$s" ] || echo "30 0" >"$s"
echo "$*" >>"$s.log"
read v m <"$s"
case "$1" in
get-sink-volume) echo "Volume: front-left: 0 /  $v% / 0 dB,   front-right: 0 /  $v% / 0 dB" ;;
get-sink-mute) if [ "$m" = 1 ]; then echo "Mute: yes"; else echo "Mute: no"; fi ;;
set-sink-volume) echo "${3%\%} $m" >"$s" ;;
set-sink-mute) if [ "$3" = toggle ]; then m=$((1 - m)); else m=$3; fi; echo "$v $m" >"$s" ;;
*) exit 1 ;;
esac
)",
                      true))
        return 1;
    qputenv("PATH", QFile::encodeName(bin) + ':' + qgetenv("PATH"));
    QGuiApplication app(argc, argv);
    TestKiosk t;
    return QTest::qExec(&t, argc, argv);
}

#include "test_kiosk.moc"
