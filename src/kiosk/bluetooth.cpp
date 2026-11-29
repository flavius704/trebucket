// SPDX-License-Identifier: EUPL-1.2
#include "bluetooth.h"

#include <QCollator>
#include <QDBusConnectionInterface>
#include <QDBusContext>
#include <QDBusMetaType>
#include <QDBusPendingCallWatcher>
#include <QDBusPendingReply>
#include <QDBusServiceWatcher>
#include <QDBusVariant>

#include <algorithm>

namespace tb {

namespace {

const QString kBluez = QStringLiteral("org.bluez");
const QString kObjectManager = QStringLiteral("org.freedesktop.DBus.ObjectManager");
const QString kProperties = QStringLiteral("org.freedesktop.DBus.Properties");
const QString kAdapter = QStringLiteral("org.bluez.Adapter1");
const QString kDevice = QStringLiteral("org.bluez.Device1");
const QString kBattery = QStringLiteral("org.bluez.Battery1");
const QString kAgentManager = QStringLiteral("org.bluez.AgentManager1");
const QString kAgentPath = QStringLiteral("/org/trebucket/kiosk/agent");
const QString kRejected = QStringLiteral("org.bluez.Error.Rejected");
const QString kCanceled = QStringLiteral("org.bluez.Error.Canceled");

// Pairing waits for the person at the other device.
constexpr int kPairMs = 90000;
constexpr int kConnectMs = 30000;
constexpr int kShortMs = 15000;

void registerTypes()
{
    static const bool done = [] {
        qDBusRegisterMetaType<BluezInterfaces>();
        qDBusRegisterMetaType<BluezObjects>();
        return true;
    }();
    Q_UNUSED(done);
}

QString passkeyText(uint passkey)
{
    return QStringLiteral("%1").arg(passkey, 6, 10, QLatin1Char('0'));
}

} // namespace

// org.bluez.Agent1, on the kiosk's own connection: what BlueZ asks while
// a pairing this kiosk started goes on. The questions are answered later
// (setDelayedReply), from the page.
class BluezAgent : public QObject, protected QDBusContext {
    Q_OBJECT
    Q_CLASSINFO("D-Bus Interface", "org.bluez.Agent1")
public:
    explicit BluezAgent(Bluetooth *bt) : QObject(bt), m_bt(bt) {}

public Q_SLOTS:
    void Release()
    {
        if (m_bt->fromBluez(message()))
            m_bt->agentReleased();
    }
    QString RequestPinCode(const QDBusObjectPath &device)
    {
        ask(QStringLiteral("pin"), device, QString());
        return QString();
    }
    void DisplayPinCode(const QDBusObjectPath &device, const QString &pin)
    {
        if (m_bt->fromBluez(message()))
            m_bt->agentShows(device, pin);
        else
            sendErrorReply(kRejected, QStringLiteral("Not BlueZ"));
    }
    uint RequestPasskey(const QDBusObjectPath &device)
    {
        ask(QStringLiteral("passkey"), device, QString());
        return 0;
    }
    void DisplayPasskey(const QDBusObjectPath &device, uint passkey, ushort entered)
    {
        Q_UNUSED(entered);
        if (m_bt->fromBluez(message()))
            m_bt->agentShows(device, passkeyText(passkey));
    }
    void RequestConfirmation(const QDBusObjectPath &device, uint passkey)
    {
        ask(QStringLiteral("confirm"), device, passkeyText(passkey));
    }
    void RequestAuthorization(const QDBusObjectPath &device)
    {
        ask(QStringLiteral("authorize"), device, QString());
    }
    // A paired device's profile: yes; anything else is not ours to allow.
    void AuthorizeService(const QDBusObjectPath &device, const QString &uuid)
    {
        Q_UNUSED(uuid);
        if (!m_bt->fromBluez(message()) || !m_bt->isPaired(device.path()))
            sendErrorReply(kRejected, QStringLiteral("Not paired"));
    }
    void Cancel()
    {
        if (m_bt->fromBluez(message()))
            m_bt->agentCancel();
    }

private:
    void ask(const QString &kind, const QDBusObjectPath &device, const QString &value)
    {
        if (!m_bt->fromBluez(message())) {
            sendErrorReply(kRejected, QStringLiteral("Not BlueZ"));
            return;
        }
        setDelayedReply(true);
        m_bt->agentAsks(kind, device, value, message());
    }

    Bluetooth *m_bt;
};

Bluetooth::Bluetooth(QObject *parent) : QObject(parent)
{
    registerTypes();
}

Bluetooth::~Bluetooth()
{
    stop();
    if (m_agent)
        bus().unregisterObject(kAgentPath);
    if (!m_busName.isEmpty())
        QDBusConnection::disconnectFromBus(m_busName);
}

void Bluetooth::setBusAddress(const QString &address)
{
    m_address = address;
    m_busName = QStringLiteral("trebucket-bluetooth-%1").arg(quintptr(this), 0, 16);
    QDBusConnection::connectToBus(address, m_busName);
}

QDBusConnection Bluetooth::bus() const
{
    return m_busName.isEmpty() ? QDBusConnection::systemBus() : QDBusConnection(m_busName);
}

bool Bluetooth::powered() const
{
    return m_objects.value(m_adapter).value(kAdapter).value(QStringLiteral("Powered")).toBool();
}

bool Bluetooth::discovering() const
{
    return m_objects.value(m_adapter).value(kAdapter).value(QStringLiteral("Discovering")).toBool();
}

bool Bluetooth::isPaired(const QString &path) const
{
    return m_objects.value(path).value(kDevice).value(QStringLiteral("Paired")).toBool();
}

QString Bluetooth::nameOf(const QString &path) const
{
    const QVariantMap d = m_objects.value(path).value(kDevice);
    const QString name = d.value(QStringLiteral("Name")).toString();
    if (!name.isEmpty())
        return name;
    const QString alias = d.value(QStringLiteral("Alias")).toString();
    return !alias.isEmpty() ? alias : d.value(QStringLiteral("Address")).toString();
}

QVariantList Bluetooth::devices() const
{
    QVariantList out;
    if (m_adapter.isEmpty())
        return out;
    for (auto it = m_objects.cbegin(); it != m_objects.cend(); ++it) {
        const QVariantMap d = it.value().value(kDevice);
        if (d.isEmpty() || d.value(QStringLiteral("Adapter")).value<QDBusObjectPath>().path() != m_adapter)
            continue;
        const bool paired = d.value(QStringLiteral("Paired")).toBool();
        // Nameless ones nearby are beacons and the like, of no use here.
        QString name = d.value(QStringLiteral("Name")).toString();
        if (name.isEmpty() && paired)
            name = nameOf(it.key());
        if (name.isEmpty())
            continue;
        const QVariantMap bat = it.value().value(kBattery);
        out << QVariantMap{
            {QStringLiteral("path"), it.key()},
            {QStringLiteral("address"), d.value(QStringLiteral("Address")).toString()},
            {QStringLiteral("name"), name},
            {QStringLiteral("icon"), d.value(QStringLiteral("Icon")).toString()},
            {QStringLiteral("paired"), paired},
            {QStringLiteral("connected"), d.value(QStringLiteral("Connected")).toBool()},
            {QStringLiteral("battery"), bat.contains(QStringLiteral("Percentage"))
                                            ? bat.value(QStringLiteral("Percentage")).toInt() : -1},
            {QStringLiteral("rssi"), d.value(QStringLiteral("RSSI")).toInt()},
            {QStringLiteral("busy"), m_busy.value(it.key())},
        };
    }
    QCollator c;
    c.setNumericMode(true);
    c.setCaseSensitivity(Qt::CaseInsensitive);
    std::stable_sort(out.begin(), out.end(), [&c](const QVariant &a, const QVariant &b) {
        return c.compare(a.toMap().value(QStringLiteral("name")).toString(),
                         b.toMap().value(QStringLiteral("name")).toString()) < 0;
    });
    return out;
}

void Bluetooth::connectSignals()
{
    if (m_signals)
        return;
    m_signals = true;
    QDBusConnection b = bus();
    b.connect(kBluez, QStringLiteral("/"), kObjectManager, QStringLiteral("InterfacesAdded"), this,
              SLOT(onInterfacesAdded(QDBusMessage)));
    b.connect(kBluez, QStringLiteral("/"), kObjectManager, QStringLiteral("InterfacesRemoved"), this,
              SLOT(onInterfacesRemoved(QDBusMessage)));
    // Any path: the adapter and every device.
    b.connect(kBluez, QString(), kProperties, QStringLiteral("PropertiesChanged"), this,
              SLOT(onPropertiesChanged(QDBusMessage)));
    m_watcher = new QDBusServiceWatcher(kBluez, b, QDBusServiceWatcher::WatchForOwnerChange, this);
    connect(m_watcher, &QDBusServiceWatcher::serviceOwnerChanged, this, &Bluetooth::onOwnerChanged);
    if (b.interface()) {
        const QDBusReply<QString> owner = b.interface()->serviceOwner(kBluez);
        m_owner = owner.isValid() ? owner.value() : QString();
    }
}

void Bluetooth::start()
{
    m_started = true;
    connectSignals();
    refresh();
}

void Bluetooth::stop()
{
    if (!m_started)
        return;
    m_started = false;
    if (m_wantDiscovery) {
        m_wantDiscovery = false;
        discovery(false);
    }
    dropPending();
    unregisterAgent();
}

void Bluetooth::refresh()
{
    const int gen = ++m_generation;
    const QDBusMessage m = QDBusMessage::createMethodCall(kBluez, QStringLiteral("/"), kObjectManager,
                                                          QStringLiteral("GetManagedObjects"));
    auto *w = new QDBusPendingCallWatcher(bus().asyncCall(m, kShortMs), this);
    connect(w, &QDBusPendingCallWatcher::finished, this, [this, gen](QDBusPendingCallWatcher *w) {
        w->deleteLater();
        if (gen != m_generation)
            return;
        const QDBusPendingReply<BluezObjects> r = *w;
        m_objects.clear();
        if (!r.isError()) {
            const BluezObjects objs = r.value();
            for (auto it = objs.cbegin(); it != objs.cend(); ++it)
                m_objects.insert(it.key().path(), it.value());
        }
        pickAdapter();
        Q_EMIT devicesChanged();
        if (m_started && m_available) {
            registerAgent();
            if (m_wantDiscovery)
                discovery(true);
        }
    });
}

void Bluetooth::pickAdapter()
{
    QString first;
    for (auto it = m_objects.cbegin(); it != m_objects.cend(); ++it)
        if (it.value().contains(kAdapter)) {
            first = it.key();
            break;   // QMap: in path order, hci0 first
        }
    m_adapter = first;
    m_available = !first.isEmpty();
    Q_EMIT stateChanged();
}

void Bluetooth::registerAgent()
{
    if (m_agentRegistered)
        return;
    if (!m_agent) {
        m_agent = new BluezAgent(this);
        bus().registerObject(kAgentPath, m_agent, QDBusConnection::ExportAllSlots);
    }
    m_agentRegistered = true;
    call(QString(), QString(), QStringLiteral("/org/bluez"), kAgentManager, QStringLiteral("RegisterAgent"),
         {QVariant::fromValue(QDBusObjectPath(kAgentPath)), QStringLiteral("KeyboardDisplay")}, kShortMs,
         [this](const QString &name, const QString &) {
             if (!name.isEmpty() && name != QLatin1String("org.bluez.Error.AlreadyExists"))
                 m_agentRegistered = false;
         });
}

void Bluetooth::unregisterAgent()
{
    if (!m_agentRegistered)
        return;
    m_agentRegistered = false;
    call(QString(), QString(), QStringLiteral("/org/bluez"), kAgentManager, QStringLiteral("UnregisterAgent"),
         {QVariant::fromValue(QDBusObjectPath(kAgentPath))}, kShortMs, [](const QString &, const QString &) {});
}

void Bluetooth::call(const QString &op, const QString &device, const QString &target, const QString &iface,
                     const QString &method, const QVariantList &args, int timeoutMs, Done done)
{
    QDBusMessage m = QDBusMessage::createMethodCall(kBluez, target, iface, method);
    m.setArguments(args);
    // The name now: a forgotten device has none once its object is gone.
    const QString name = device.isEmpty() ? QString() : nameOf(device);
    auto *w = new QDBusPendingCallWatcher(bus().asyncCall(m, timeoutMs), this);
    connect(w, &QDBusPendingCallWatcher::finished, this,
            [this, op, device, name, done](QDBusPendingCallWatcher *w) {
                w->deleteLater();
                const QDBusPendingReply<> r = *w;
                const QString errName = r.isError() ? r.error().name() : QString();
                const QString err = r.isError() ? errorText(errName, r.error().message()) : QString();
                if (done) {
                    done(errName, err);
                    return;
                }
                setBusy(device, QString());
                Q_EMIT finished(op, device, name, err);
            });
}

void Bluetooth::setBluezProperty(const QString &path, const QString &iface, const QString &name,
                                 const QVariant &value, Done done)
{
    call(QString(), QString(), path, kProperties, QStringLiteral("Set"),
         {iface, name, QVariant::fromValue(QDBusVariant(value))}, kShortMs, std::move(done));
}

void Bluetooth::setBusy(const QString &path, const QString &busy)
{
    if (path.isEmpty() || m_busy.value(path) == busy)
        return;
    if (busy.isEmpty())
        m_busy.remove(path);
    else
        m_busy.insert(path, busy);
    Q_EMIT devicesChanged();
}

void Bluetooth::setPowered(bool on)
{
    if (!m_available)
        return;
    setBluezProperty(m_adapter, kAdapter, QStringLiteral("Powered"), on, [this](const QString &, const QString &err) {
        Q_EMIT finished(QStringLiteral("power"), QString(), QString(), err);
    });
}

void Bluetooth::setDiscovery(bool on)
{
    if (on == m_wantDiscovery)
        return;
    m_wantDiscovery = on;
    discovery(on);
}

void Bluetooth::discovery(bool on)
{
    if (!m_available || (on && !powered()))
        return;   // again when the adapter is there and on
    call(QString(), QString(), m_adapter, kAdapter, on ? QStringLiteral("StartDiscovery") : QStringLiteral("StopDiscovery"),
         {}, kShortMs, [this, on](const QString &name, const QString &err) {
             // Stopping what was not started, or starting twice: fine.
             if (!on || name.isEmpty() || name == QLatin1String("org.bluez.Error.InProgress"))
                 return;
             Q_EMIT finished(QStringLiteral("discovery"), QString(), QString(), err);
         });
}

void Bluetooth::connectDevice(const QString &path)
{
    if (!m_objects.contains(path) || !m_busy.value(path).isEmpty())
        return;
    setBusy(path, QStringLiteral("connect"));
    call(QString(), path, path, kDevice, QStringLiteral("Connect"), {}, kConnectMs,
         [this, path, name = nameOf(path)](const QString &errName, const QString &err) {
             setBusy(path, QString());
             const bool already = errName == QLatin1String("org.bluez.Error.AlreadyConnected");
             Q_EMIT finished(QStringLiteral("connect"), path, name, already ? QString() : err);
         });
}

void Bluetooth::disconnectDevice(const QString &path)
{
    if (!m_objects.contains(path) || !m_busy.value(path).isEmpty())
        return;
    setBusy(path, QStringLiteral("disconnect"));
    call(QStringLiteral("disconnect"), path, path, kDevice, QStringLiteral("Disconnect"), {}, kShortMs);
}

void Bluetooth::pair(const QString &path)
{
    if (!m_objects.contains(path) || !m_busy.value(path).isEmpty())
        return;
    setBusy(path, QStringLiteral("pair"));
    // Found by the search, so it stops: searching slows pairing down.
    if (m_wantDiscovery)
        discovery(false);
    call(QString(), path, path, kDevice, QStringLiteral("Pair"), {}, kPairMs,
         [this, path, name = nameOf(path)](const QString &errName, const QString &err) {
             if (m_wantDiscovery)
                 discovery(true);
             if (!errName.isEmpty() && errName != QLatin1String("org.bluez.Error.AlreadyExists")) {
                 setBusy(path, QString());
                 Q_EMIT finished(QStringLiteral("pair"), path, name, err);
                 return;
             }
             const QVariantMap d = m_objects.value(path).value(kDevice);
             Q_EMIT finished(QStringLiteral("pair"), path, name, QString());
             Q_EMIT paired(path, d.value(QStringLiteral("Address")).toString(), d.value(QStringLiteral("Icon")).toString());
             // Trusted: it may connect by itself from now on (a pad's PS
             // button). Then connect, which a pad may have done already.
             setBluezProperty(path, kDevice, QStringLiteral("Trusted"), true, [](const QString &, const QString &) {});
             m_busy.remove(path);
             connectDevice(path);
         });
}

void Bluetooth::cancelPairing(const QString &path)
{
    if (m_objects.contains(path))
        call(QString(), QString(), path, kDevice, QStringLiteral("CancelPairing"), {}, kShortMs,
             [](const QString &, const QString &) {});
}

void Bluetooth::forget(const QString &path)
{
    if (!m_available || !m_objects.contains(path) || !m_busy.value(path).isEmpty())
        return;
    setBusy(path, QStringLiteral("forget"));
    call(QStringLiteral("forget"), path, m_adapter, kAdapter, QStringLiteral("RemoveDevice"),
         {QVariant::fromValue(QDBusObjectPath(path))}, kShortMs);
}

void Bluetooth::agentAsks(const QString &kind, const QDBusObjectPath &device, const QString &value,
                          const QDBusMessage &call)
{
    dropPending();   // one question at a time
    if (!m_started) {
        bus().send(call.createErrorReply(kRejected, QStringLiteral("The kiosk's Bluetooth page is closed")));
        return;
    }
    m_pending = call;
    m_pendingKind = kind;
    Q_EMIT request(kind, device.path(), nameOf(device.path()), value);
}

void Bluetooth::agentShows(const QDBusObjectPath &device, const QString &value)
{
    if (m_started)
        Q_EMIT request(QStringLiteral("display"), device.path(), nameOf(device.path()), value);
}

void Bluetooth::agentCancel()
{
    m_pending = QDBusMessage();
    m_pendingKind.clear();
    Q_EMIT request(QStringLiteral("cancel"), QString(), QString(), QString());
}

void Bluetooth::dropPending()
{
    if (m_pending.type() != QDBusMessage::MethodCallMessage)
        return;
    bus().send(m_pending.createErrorReply(kCanceled, QStringLiteral("Canceled")));
    m_pending = QDBusMessage();
    m_pendingKind.clear();
}

void Bluetooth::answer(bool yes)
{
    if (m_pending.type() != QDBusMessage::MethodCallMessage
        || (m_pendingKind != QLatin1String("confirm") && m_pendingKind != QLatin1String("authorize")))
        return;
    bus().send(yes ? m_pending.createReply() : m_pending.createErrorReply(kRejected, QStringLiteral("Refused")));
    m_pending = QDBusMessage();
    m_pendingKind.clear();
}

void Bluetooth::answerPin(const QString &pin)
{
    if (m_pending.type() != QDBusMessage::MethodCallMessage)
        return;
    const QString p = pin.trimmed();
    QDBusMessage reply;
    if (m_pendingKind == QLatin1String("pin") && !p.isEmpty() && p.size() <= 16) {
        reply = m_pending.createReply(p);
    } else if (m_pendingKind == QLatin1String("passkey")) {
        bool ok = false;
        const uint n = p.toUInt(&ok);
        reply = ok && n <= 999999 ? m_pending.createReply(QVariant::fromValue(n))
                                  : m_pending.createErrorReply(kRejected, QStringLiteral("Refused"));
    } else if (m_pendingKind == QLatin1String("pin")) {
        reply = m_pending.createErrorReply(kRejected, QStringLiteral("Refused"));
    } else {
        return;
    }
    bus().send(reply);
    m_pending = QDBusMessage();
    m_pendingKind.clear();
}

void Bluetooth::onInterfacesAdded(const QDBusMessage &msg)
{
    const QVariantList a = msg.arguments();
    if (a.size() < 2)
        return;
    const QString path = qdbus_cast<QDBusObjectPath>(a.at(0)).path();
    const BluezInterfaces ifaces = qdbus_cast<BluezInterfaces>(a.at(1));
    BluezInterfaces &mine = m_objects[path];
    for (auto it = ifaces.cbegin(); it != ifaces.cend(); ++it)
        mine.insert(it.key(), it.value());
    if (ifaces.contains(kAdapter))
        pickAdapter();
    Q_EMIT devicesChanged();
}

void Bluetooth::onInterfacesRemoved(const QDBusMessage &msg)
{
    const QVariantList a = msg.arguments();
    if (a.size() < 2)
        return;
    const QString path = qdbus_cast<QDBusObjectPath>(a.at(0)).path();
    const QStringList gone = qdbus_cast<QStringList>(a.at(1));
    auto it = m_objects.find(path);
    if (it == m_objects.end())
        return;
    for (const QString &i : gone)
        it->remove(i);
    if (it->isEmpty() || !it->contains(kDevice))
        m_busy.remove(path);
    if (it->isEmpty())
        m_objects.erase(it);
    if (gone.contains(kAdapter))
        pickAdapter();
    Q_EMIT devicesChanged();
}

void Bluetooth::onPropertiesChanged(const QDBusMessage &msg)
{
    const QVariantList a = msg.arguments();
    if (a.size() < 2)
        return;
    const QString iface = a.at(0).toString();
    if (iface != kAdapter && iface != kDevice && iface != kBattery)
        return;
    auto it = m_objects.find(msg.path());
    if (it == m_objects.end())
        return;
    QVariantMap &props = (*it)[iface];
    const QVariantMap changed = qdbus_cast<QVariantMap>(a.at(1));
    for (auto c = changed.cbegin(); c != changed.cend(); ++c)
        props.insert(c.key(), c.value());
    if (a.size() > 2)
        for (const QString &k : qdbus_cast<QStringList>(a.at(2)))
            props.remove(k);
    if (iface == kAdapter && msg.path() == m_adapter) {
        // Switched on while the search is wanted: it starts now.
        if (changed.value(QStringLiteral("Powered")).toBool() && m_started && m_wantDiscovery)
            discovery(true);
        Q_EMIT stateChanged();
    } else {
        Q_EMIT devicesChanged();
    }
}

void Bluetooth::onOwnerChanged(const QString &, const QString &, const QString &newOwner)
{
    m_owner = newOwner;
    m_agentRegistered = false;   // gone with the old BlueZ
    if (m_pending.type() == QDBusMessage::MethodCallMessage) {
        m_pending = QDBusMessage();
        m_pendingKind.clear();
        Q_EMIT request(QStringLiteral("cancel"), QString(), QString(), QString());
    }
    m_busy.clear();
    if (newOwner.isEmpty()) {
        ++m_generation;
        m_objects.clear();
        pickAdapter();
        Q_EMIT devicesChanged();
    } else {
        refresh();
    }
}

QString Bluetooth::errorText(const QString &name, const QString &message)
{
    const QString n = name.section(QLatin1Char('.'), -1);
    if (name.startsWith(QLatin1String("org.bluez.Error.Authentication")))
        return tr("Pairing was refused or took too long");
    if (n == QLatin1String("NotReady") || message.contains(QLatin1String("Resource Not Ready")))
        return tr("Bluetooth is off");
    if (n == QLatin1String("Blocked") || message.contains(QLatin1String("rfkill"), Qt::CaseInsensitive)
        || message.contains(QLatin1String("Blocked through")))
        return tr("Bluetooth is switched off on this computer (a switch or rfkill)");
    if (n == QLatin1String("InProgress"))
        return tr("Already under way");
    if (n == QLatin1String("DoesNotExist"))
        return tr("The device is gone");
    if (n == QLatin1String("ConnectionAttemptFailed") || message.contains(QLatin1String("page-timeout"))
        || message.contains(QLatin1String("Host is down")) || message.contains(QLatin1String("Page Timeout")))
        return tr("The device did not answer: is it on and near?");
    if (name == QLatin1String("org.freedesktop.DBus.Error.ServiceUnknown"))
        return tr("Bluetooth is not running on this computer");
    if (name == QLatin1String("org.freedesktop.DBus.Error.NoReply")
        || name == QLatin1String("org.freedesktop.DBus.Error.Timeout"))
        return tr("No answer in time");
    if (name == QLatin1String("org.freedesktop.DBus.Error.AccessDenied"))
        return tr("This user may not change Bluetooth");
    return !message.isEmpty() ? message : name;
}

} // namespace tb

#include "bluetooth.moc"
