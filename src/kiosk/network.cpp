// SPDX-License-Identifier: EUPL-1.2
#include "network.h"

#include "bluetooth.h"   // BluezObjects: ObjectManager.GetManagedObjects

#include <QCollator>
#include <QDBusArgument>
#include <QDBusConnectionInterface>
#include <QDBusContext>
#include <QDBusMetaType>
#include <QDBusPendingCallWatcher>
#include <QDBusPendingReply>
#include <QDateTime>
#include <QDir>
#include <QFile>
#include <QFileInfo>
#include <QHostAddress>
#include <QNetworkInterface>
#include <QRegularExpression>
#include <QTimer>
#include <QtEndian>

#include <algorithm>
#include <memory>

namespace tb {

namespace {

const QString kNm = QStringLiteral("org.freedesktop.NetworkManager");
const QString kNmDevice = QStringLiteral("org.freedesktop.NetworkManager.Device");
const QString kNmWired = QStringLiteral("org.freedesktop.NetworkManager.Device.Wired");
const QString kNmWireless = QStringLiteral("org.freedesktop.NetworkManager.Device.Wireless");
const QString kNmAp = QStringLiteral("org.freedesktop.NetworkManager.AccessPoint");
const QString kNmActive = QStringLiteral("org.freedesktop.NetworkManager.Connection.Active");
const QString kNmConnection = QStringLiteral("org.freedesktop.NetworkManager.Settings.Connection");
const QString kNmDns = QStringLiteral("org.freedesktop.NetworkManager.DnsManager");
const QString kNmPath = QStringLiteral("/org/freedesktop/NetworkManager");
// NetworkManager calls its agents at this path.
const QString kNmAgentPath = QStringLiteral("/org/freedesktop/NetworkManager/SecretAgent");
const QString kNmNoSecrets = QStringLiteral("org.freedesktop.NetworkManager.SecretAgent.NoSecrets");
const QString kNmUserCanceled = QStringLiteral("org.freedesktop.NetworkManager.SecretAgent.UserCanceled");
const QString kWifiSecurity = QStringLiteral("802-11-wireless-security");
const QString kWireless = QStringLiteral("802-11-wireless");
const QString kIwd = QStringLiteral("net.connman.iwd");
const QString kIwdAdapter = QStringLiteral("net.connman.iwd.Adapter");
const QString kIwdDevice = QStringLiteral("net.connman.iwd.Device");
const QString kIwdStation = QStringLiteral("net.connman.iwd.Station");
const QString kIwdNetwork = QStringLiteral("net.connman.iwd.Network");
const QString kIwdDiagnostic = QStringLiteral("net.connman.iwd.StationDiagnostic");
const QString kIwdKnown = QStringLiteral("net.connman.iwd.KnownNetwork");
const QString kIwdAgentPath = QStringLiteral("/org/trebucket/kiosk/iwdagent");
const QString kIwdCanceled = QStringLiteral("net.connman.iwd.Agent.Error.Canceled");
const QString kObjectManager = QStringLiteral("org.freedesktop.DBus.ObjectManager");
const QString kProperties = QStringLiteral("org.freedesktop.DBus.Properties");

constexpr int kPollMs = 2000;
constexpr int kCallMs = 5000;
// Connecting, the passphrase typed with a pad included.
constexpr int kConnectMs = 180000;
constexpr int kScanShowMs = 6000;

QByteArray readFile(const QString &path)
{
    QFile f(path);
    return f.open(QIODevice::ReadOnly) ? f.readAll().trimmed() : QByteArray();
}

bool notThere(const QString &errorName)
{
    return errorName == QLatin1String("org.freedesktop.DBus.Error.ServiceUnknown")
        || errorName == QLatin1String("org.freedesktop.DBus.Error.NameHasNoOwner");
}

QString objectPath(const QVariant &v)
{
    return v.value<QDBusObjectPath>().path();
}

QVariant pathArg(const QString &p)
{
    return QVariant::fromValue(QDBusObjectPath(p.isEmpty() ? QStringLiteral("/") : p));
}

bool realPath(const QString &p)
{
    return p.size() > 1;
}

QStringList objectPaths(const QVariant &v)
{
    QStringList out;
    for (const QDBusObjectPath &p : qdbus_cast<QList<QDBusObjectPath>>(v))
        out << p.path();
    return out;
}

// ipv4.dns (au, network byte order) or ipv6.dns (aay), or dns-data (as).
QStringList serversOf(const QVariantMap &ip, bool v6)
{
    QStringList out;
    const QVariant data = ip.value(QStringLiteral("dns-data"));
    if (data.isValid()) {
        for (const QString &s : qdbus_cast<QStringList>(data))
            out << s;
        return out;
    }
    const QVariant dns = ip.value(QStringLiteral("dns"));
    if (!dns.isValid())
        return out;
    if (!v6) {
        for (uint a : qdbus_cast<QList<uint>>(dns))
            out << QHostAddress(qFromBigEndian(a)).toString();
    } else {
        for (const QByteArray &b : qdbus_cast<QList<QByteArray>>(dns))
            if (b.size() == 16) {
                Q_IPV6ADDR a;
                std::copy(b.cbegin(), b.cend(), a.c);
                out << QHostAddress(a).toString();
            }
    }
    return out;
}

} // namespace

QList<NetRoute> parseDefaultRoutes(const QByteArray &ipv4, const QByteArray &ipv6)
{
    QList<NetRoute> out;
    // Iface Destination Gateway Flags RefCnt Use Metric Mask …, the
    // addresses as the kernel's u32 in this machine's byte order.
    const QList<QByteArray> lines4 = ipv4.split('\n');
    for (qsizetype i = 1; i < lines4.size(); ++i) {
        const QList<QByteArray> f = lines4.at(i).simplified().split(' ');
        if (f.size() < 8 || f.at(1) != "00000000" || f.at(7) != "00000000")
            continue;
        bool ok = false;
        const uint flags = f.at(3).toUInt(&ok, 16);
        if (!ok || (flags & 0x3) != 0x3)   // RTF_UP | RTF_GATEWAY
            continue;
        const quint32 raw = f.at(2).toUInt(&ok, 16);
        if (!ok || raw == 0)
            continue;
        out << NetRoute{QString::fromUtf8(f.at(0)), QHostAddress(qFromBigEndian(raw)).toString(),
                        f.at(6).toUInt()};
    }
    // dest prefix src prefix next-hop metric refcnt use flags iface, in
    // hex, the addresses byte by byte.
    for (const QByteArray &line : ipv6.split('\n')) {
        const QList<QByteArray> f = line.simplified().split(' ');
        if (f.size() < 10 || f.at(0) != QByteArray(32, '0') || f.at(1) != "00")
            continue;
        bool ok = false;
        const uint flags = f.at(8).toUInt(&ok, 16);
        if (!ok || !(flags & 0x2) || (flags & 0x200))   // RTF_GATEWAY, not RTF_REJECT
            continue;
        const QByteArray hop = QByteArray::fromHex(f.at(4));
        if (hop.size() != 16 || hop == QByteArray(16, '\0'))
            continue;
        Q_IPV6ADDR a;
        std::copy(hop.cbegin(), hop.cend(), a.c);
        QHostAddress gw(a);
        QString text = gw.toString();
        if (gw.isLinkLocal())
            text += QLatin1Char('%') + QString::fromUtf8(f.at(9));
        out << NetRoute{QString::fromUtf8(f.at(9)), text, f.at(5).toUInt(nullptr, 16)};
    }
    std::stable_sort(out.begin(), out.end(), [](const NetRoute &a, const NetRoute &b) { return a.metric < b.metric; });
    return out;
}

QStringList parseResolvConf(const QByteArray &text)
{
    QStringList out;
    for (const QByteArray &line : text.split('\n')) {
        const QList<QByteArray> f = line.simplified().split(' ');
        if (f.size() >= 2 && f.at(0) == "nameserver")
            out << QString::fromUtf8(f.at(1));
    }
    return out;
}

int signalPercent(int dbm)
{
    return std::clamp(2 * (dbm + 100), 0, 100);
}

QString apSecurity(uint flags, uint wpaFlags, uint rsnFlags)
{
    const uint k = wpaFlags | rsnFlags;
    if (k & (0x200 | 0x2000))   // KEY_MGMT_802_1X, EAP_SUITE_B_192
        return QStringLiteral("eap");
    if ((k & 0x100) && (k & 0x400))   // KEY_MGMT_PSK, KEY_MGMT_SAE
        return QStringLiteral("psk-sae");
    if (k & 0x400)
        return QStringLiteral("sae");
    if (k & 0x100)
        return QStringLiteral("psk");
    if (k & (0x800 | 0x1000))   // KEY_MGMT_OWE, KEY_MGMT_OWE_TM
        return QStringLiteral("owe");
    if (flags & 0x1)   // PRIVACY
        return QStringLiteral("wep");
    return QStringLiteral("open");
}

QString passphraseProblem(const QString &security, const QString &pass)
{
    if (pass.isEmpty())
        return Network::tr("Type the passphrase");
    // WPA3 alone takes any length.
    if (security == QLatin1String("sae"))
        return QString();
    static const QRegularExpression hex(QStringLiteral("^[0-9A-Fa-f]{64}$"));
    if (hex.match(pass).hasMatch())
        return QString();
    for (const QChar c : pass)
        if (c.unicode() < 32 || c.unicode() > 126)
            return Network::tr("Only plain letters, digits, spaces and the signs on the keyboard");
    if (pass.size() < 8)
        return Network::tr("A passphrase has 8 characters at least");
    if (pass.size() > 63)
        return Network::tr("A passphrase has 63 characters at most");
    return QString();
}

QStringList parseNameServers(const QString &text, QString *error)
{
    QStringList out;
    static const QRegularExpression sep(QStringLiteral("[\\s,;]+"));
    for (const QString &t : text.split(sep, Qt::SkipEmptyParts)) {
        QHostAddress a;
        if (!a.setAddress(t) || !a.scopeId().isEmpty()
            || (a.protocol() != QAbstractSocket::IPv4Protocol && a.protocol() != QAbstractSocket::IPv6Protocol)) {
            if (error)
                *error = Network::tr("%1 is not an address").arg(t);
            return {};
        }
        if (!out.contains(a.toString()))
            out << a.toString();
    }
    // glibc asks the first three only.
    if (out.size() > 3) {
        if (error)
            *error = Network::tr("Three at most: no more are asked");
        return {};
    }
    if (error)
        error->clear();
    return out;
}

KernelNet readKernelNet(const QString &root)
{
    KernelNet k;
    const QDir sys(root + QStringLiteral("/sys/class/net"));
    const QStringList names = sys.entryList(QDir::Dirs | QDir::NoDotAndDotDot | QDir::System, QDir::Name);
    for (const QString &name : names) {
        const QString dir = sys.filePath(name);
        // ARPHRD_LOOPBACK
        if (readFile(dir + QStringLiteral("/type")) == "772")
            continue;
        NetLink l;
        l.name = name;
        l.physical = QFileInfo::exists(dir + QStringLiteral("/device"));
        QByteArray devtype;
        for (const QByteArray &line : readFile(dir + QStringLiteral("/uevent")).split('\n'))
            if (line.startsWith("DEVTYPE="))
                devtype = line.mid(8);
        if (devtype == "wlan" || QFileInfo::exists(dir + QStringLiteral("/phy80211")))
            l.kind = QStringLiteral("wifi");
        else if (devtype == "wwan")
            l.kind = QStringLiteral("modem");
        else if (devtype.isEmpty() && l.physical && readFile(dir + QStringLiteral("/type")) == "1")
            l.kind = QStringLiteral("ethernet");
        else
            l.kind = QStringLiteral("other");
        bool ok = false;
        const uint flags = readFile(dir + QStringLiteral("/flags")).toUInt(&ok, 16);
        l.up = ok && (flags & 0x1);   // IFF_UP
        l.carrier = readFile(dir + QStringLiteral("/carrier")) == "1";
        if (l.carrier)
            l.speed = std::max(0, readFile(dir + QStringLiteral("/speed")).toInt());
        l.mac = QString::fromUtf8(readFile(dir + QStringLiteral("/address")));
        if (l.mac == QLatin1String("00:00:00:00:00:00"))
            l.mac.clear();
        QStringList v4, v6;
        for (const QNetworkAddressEntry &e : QNetworkInterface::interfaceFromName(name).addressEntries()) {
            const QHostAddress ip = e.ip();
            if (ip.protocol() == QAbstractSocket::IPv6Protocol && ip.isLinkLocal())
                continue;
            QHostAddress plain = ip;
            plain.setScopeId(QString());
            const QString a = QStringLiteral("%1/%2").arg(plain.toString()).arg(e.prefixLength());
            (ip.protocol() == QAbstractSocket::IPv4Protocol ? v4 : v6) << a;
        }
        l.addresses = v4 + v6;
        k.links << l;
    }
    k.routes = parseDefaultRoutes(readFile(root + QStringLiteral("/proc/net/route")),
                                  readFile(root + QStringLiteral("/proc/net/ipv6_route")));
    k.dns = parseResolvConf(readFile(root + QStringLiteral("/etc/resolv.conf")));
    return k;
}

// org.freedesktop.NetworkManager.SecretAgent, while the page is open: the
// passphrase of a network this page is connecting to, asked of whoever
// holds the pad (answered later: setDelayedReply). Anything else: no
// secrets from here.
class NmSecretAgent : public QObject, protected QDBusContext {
    Q_OBJECT
    Q_CLASSINFO("D-Bus Interface", "org.freedesktop.NetworkManager.SecretAgent")
public:
    explicit NmSecretAgent(Network *net) : QObject(net), m_net(net) {}

public Q_SLOTS:
    BluezInterfaces GetSecrets(const BluezInterfaces &connection, const QDBusObjectPath &path, const QString &setting,
                               const QStringList &hints, uint flags)
    {
        Q_UNUSED(path);
        Q_UNUSED(hints);
        setDelayedReply(true);
        m_net->nmAsks(message(), connection, setting, flags);
        return {};
    }
    // Every request is answered at once: nothing to cancel.
    void CancelGetSecrets(const QDBusObjectPath &path, const QString &setting)
    {
        Q_UNUSED(path);
        Q_UNUSED(setting);
    }
    // Nothing is kept here: NetworkManager keeps what it is given.
    void SaveSecrets(const BluezInterfaces &connection, const QDBusObjectPath &path)
    {
        Q_UNUSED(connection);
        Q_UNUSED(path);
    }
    void DeleteSecrets(const BluezInterfaces &connection, const QDBusObjectPath &path)
    {
        Q_UNUSED(connection);
        Q_UNUSED(path);
    }

private:
    Network *m_net;
};

// net.connman.iwd.Agent, the same for iwd: passphrases only.
class IwdAgent : public QObject, protected QDBusContext {
    Q_OBJECT
    Q_CLASSINFO("D-Bus Interface", "net.connman.iwd.Agent")
public:
    explicit IwdAgent(Network *net) : QObject(net), m_net(net) {}

public Q_SLOTS:
    void Release() {}
    QString RequestPassphrase(const QDBusObjectPath &network)
    {
        setDelayedReply(true);
        m_net->iwdAsks(message(), network.path());
        return QString();
    }
    QString RequestPrivateKeyPassphrase(const QDBusObjectPath &network)
    {
        Q_UNUSED(network);
        sendErrorReply(kIwdCanceled, QStringLiteral("Not asked here"));
        return QString();
    }
    QString RequestUserNameAndPassword(const QDBusObjectPath &network, QString &password)
    {
        Q_UNUSED(network);
        Q_UNUSED(password);
        sendErrorReply(kIwdCanceled, QStringLiteral("Not asked here"));
        return QString();
    }
    QString RequestUserPassword(const QDBusObjectPath &network, const QString &user)
    {
        Q_UNUSED(network);
        Q_UNUSED(user);
        sendErrorReply(kIwdCanceled, QStringLiteral("Not asked here"));
        return QString();
    }
    void Cancel(const QString &reason) { Q_UNUSED(reason); }

private:
    Network *m_net;
};

Network::Network(QObject *parent) : QObject(parent)
{
    static const bool registered = [] {
        qDBusRegisterMetaType<BluezInterfaces>();
        qDBusRegisterMetaType<BluezObjects>();
        qDBusRegisterMetaType<QList<uint>>();
        qDBusRegisterMetaType<QList<QByteArray>>();
        return true;
    }();
    Q_UNUSED(registered);
    m_timer = new QTimer(this);
    m_timer->setInterval(kPollMs);
    connect(m_timer, &QTimer::timeout, this, &Network::refresh);
    m_opTimer = new QTimer(this);
    m_opTimer->setSingleShot(true);
    m_opTimer->setInterval(kConnectMs);
    connect(m_opTimer, &QTimer::timeout, this, [this] { endOp(m_op.serial, tr("No answer in time")); });
}

Network::~Network()
{
    if (m_agentsExported) {
        bus().unregisterObject(kNmAgentPath);
        bus().unregisterObject(kIwdAgentPath);
    }
    if (!m_busName.isEmpty())
        QDBusConnection::disconnectFromBus(m_busName);
}

void Network::setBusAddress(const QString &address)
{
    m_address = address;
    m_busName = QStringLiteral("trebucket-network-%1").arg(quintptr(this), 0, 16);
    QDBusConnection::connectToBus(address, m_busName);
}

void Network::setKernelSource(std::function<KernelNet()> source)
{
    m_kernelSource = std::move(source);
}

QDBusConnection Network::bus() const
{
    return m_busName.isEmpty() ? QDBusConnection::systemBus() : QDBusConnection(m_busName);
}

void Network::start()
{
    if (m_started)
        return;
    m_started = true;
    // The agents live on a connection of the kiosk's own.
    if (m_busName.isEmpty()) {
        m_busName = QStringLiteral("trebucket-network-%1").arg(quintptr(this), 0, 16);
        QDBusConnection::connectToBus(QDBusConnection::SystemBus, m_busName);
    }
    if (!m_signals)
        m_signals = bus().connect(kNm, QString(), kNmActive, QStringLiteral("StateChanged"), this,
                                  SLOT(onActiveState(QDBusMessage)));
    m_timer->start();
    refresh();
}

void Network::stop()
{
    if (!m_started)
        return;
    m_started = false;
    m_timer->stop();
    ++m_generation;   // replies still on their way are dropped
    unregisterAgent();
}

void Network::refresh()
{
    m_kernel = m_kernelSource ? m_kernelSource() : readKernelNet();
    askNetworkManager(++m_generation);
}

void Network::call(const QString &service, const QString &path, const QString &iface, const QString &method,
                   const QVariantList &args, int timeoutMs, Reply done)
{
    QDBusMessage m = QDBusMessage::createMethodCall(service, path, iface, method);
    m.setArguments(args);
    // Never start a daemon that is not running (D-Bus activation).
    m.setAutoStartService(false);
    auto *w = new QDBusPendingCallWatcher(bus().asyncCall(m, timeoutMs), this);
    connect(w, &QDBusPendingCallWatcher::finished, this, [done](QDBusPendingCallWatcher *w) {
        w->deleteLater();
        if (done)
            done(w->reply());
    });
}

namespace {

QString errorOf(const QDBusMessage &r)
{
    return r.type() == QDBusMessage::ErrorMessage ? Network::errorText(r.errorName(), r.errorMessage()) : QString();
}

// GetManagedObjects of `service` at `path`; `done` gets the objects or the
// error's name and text.
void managedObjects(QObject *ctx, const QDBusConnection &bus, const QString &service, const QString &path,
                    std::function<void(const QMap<QString, QMap<QString, QVariantMap>> &, const QString &,
                                       const QString &)> done)
{
    QDBusMessage m = QDBusMessage::createMethodCall(service, path, kObjectManager, QStringLiteral("GetManagedObjects"));
    m.setAutoStartService(false);
    auto *w = new QDBusPendingCallWatcher(bus.asyncCall(m, kCallMs), ctx);
    QObject::connect(w, &QDBusPendingCallWatcher::finished, ctx, [done](QDBusPendingCallWatcher *w) {
        w->deleteLater();
        const QDBusPendingReply<BluezObjects> r = *w;
        QMap<QString, QMap<QString, QVariantMap>> objs;
        if (r.isError()) {
            done(objs, r.error().name(), r.error().message());
            return;
        }
        const BluezObjects v = r.value();
        for (auto it = v.cbegin(); it != v.cend(); ++it)
            objs.insert(it.key().path(), it.value());
        done(objs, QString(), QString());
    });
}

} // namespace

QString Network::errorText(const QString &name, const QString &message)
{
    const QString n = name.section(QLatin1Char('.'), -1);
    if (name == QLatin1String("org.freedesktop.NetworkManager.PermissionDenied")
        || name == QLatin1String("org.freedesktop.DBus.Error.AccessDenied")
        || name == QLatin1String("net.connman.iwd.PermissionDenied") || n == QLatin1String("NotAuthorized"))
        return tr("This user is not allowed to (polkit or D-Bus policy)");
    if (name == QLatin1String("org.freedesktop.DBus.Error.NoReply")
        || name == QLatin1String("org.freedesktop.DBus.Error.Timeout") || name == QLatin1String("net.connman.iwd.Timeout"))
        return tr("No answer in time");
    if (notThere(name))
        return tr("It stopped running");
    if (name.startsWith(QLatin1String("net.connman.iwd."))) {
        if (n == QLatin1String("Failed"))
            return tr("It did not work: is the passphrase right?");
        if (n == QLatin1String("Aborted"))
            return tr("Stopped");
        if (n == QLatin1String("Busy"))
            return tr("Wi-Fi is busy: try again");
        if (n == QLatin1String("InProgress"))
            return tr("It is connecting already");
        if (n == QLatin1String("NotSupported"))
            return tr("iwd cannot do that with this network");
        if (n == QLatin1String("NoAgent"))
            return tr("iwd found no one to ask the passphrase of");
        if (n == QLatin1String("NotFound"))
            return tr("Not in reach");
    }
    return message.isEmpty() ? name : message;
}

QString Network::reasonText(uint reason)
{
    switch (reason) {
    case 2: return tr("Disconnected by someone else");
    case 3: return tr("The connection dropped: is the passphrase right?");
    case 5: return tr("The network gave no address");
    case 6: return tr("No answer in time");
    case 9: return tr("No passphrase was given");
    case 11: return tr("Its settings were removed");
    case 14: return tr("The Wi-Fi device went away");
    }
    return tr("It did not connect (NetworkManager's reason %1)").arg(reason);
}

void Network::askNetworkManager(int gen)
{
    managedObjects(this, bus(), kNm, QStringLiteral("/org/freedesktop"),
                   [this, gen](const Objects &objs, const QString &error, const QString &message) {
                       if (gen != m_generation)
                           return;
                       if (error.isEmpty())
                           fromNetworkManager(objs);
                       else if (notThere(error))
                           askIwd(gen);
                       else
                           fromKernel(tr("NetworkManager runs, but does not answer: %1").arg(message));
                   });
}

void Network::askIwd(int gen)
{
    managedObjects(this, bus(), kIwd, QStringLiteral("/"),
                   [this, gen](const Objects &objs, const QString &error, const QString &message) {
                       if (gen != m_generation)
                           return;
                       if (error.isEmpty())
                           iwdDetails(gen, objs);
                       else if (notThere(error))
                           fromKernel();
                       else if (error == QLatin1String("org.freedesktop.DBus.Error.AccessDenied"))
                           fromKernel(tr("iwd runs, but does not let this user ask it: its D-Bus policy wants "
                                         "the user in a group (netdev or wheel)"));
                       else
                           fromKernel(tr("iwd runs, but does not answer: %1").arg(message));
                   });
}

// The networks in reach of each station and the signal, frequency and
// speed of the connected ones, then the page.
void Network::iwdDetails(int gen, const Objects &objs)
{
    struct Pending {
        int left = 0;
        QMap<QString, QVariantMap> diag;
        QMap<QString, Ordered> ordered;
    };
    auto pending = std::make_shared<Pending>();
    QStringList stations, connected;
    for (auto it = objs.cbegin(); it != objs.cend(); ++it) {
        if (!it.value().contains(kIwdStation))
            continue;
        stations << it.key();
        if (it.value().value(kIwdStation).value(QStringLiteral("State")).toString() == QLatin1String("connected")
            && it.value().contains(kIwdDiagnostic))
            connected << it.key();
    }
    if (stations.isEmpty()) {
        fromIwd(objs, {}, {});
        return;
    }
    pending->left = int(stations.size() + connected.size());
    const auto oneDone = [this, gen, objs, pending] {
        if (--pending->left == 0 && gen == m_generation)
            fromIwd(objs, pending->diag, pending->ordered);
    };
    for (const QString &path : std::as_const(stations))
        call(kIwd, path, kIwdStation, QStringLiteral("GetOrderedNetworks"), {}, kCallMs,
             [path, pending, oneDone](const QDBusMessage &r) {
                 if (r.type() == QDBusMessage::ReplyMessage && !r.arguments().isEmpty()) {
                     // a(on)
                     const QDBusArgument arg = r.arguments().first().value<QDBusArgument>();
                     Ordered list;
                     arg.beginArray();
                     while (!arg.atEnd()) {
                         QDBusObjectPath p;
                         qint16 signal = 0;
                         arg.beginStructure();
                         arg >> p >> signal;
                         arg.endStructure();
                         list.append({p.path(), signal});
                     }
                     arg.endArray();
                     pending->ordered.insert(path, list);
                 }
                 oneDone();
             });
    for (const QString &path : std::as_const(connected))
        call(kIwd, path, kIwdDiagnostic, QStringLiteral("GetDiagnostics"), {}, kCallMs,
             [path, pending, oneDone](const QDBusMessage &r) {
                 if (r.type() == QDBusMessage::ReplyMessage && !r.arguments().isEmpty())
                     pending->diag.insert(path, qdbus_cast<QVariantMap>(r.arguments().first()));
                 oneDone();
             });
}

// A saved connection's settings, read (again: the old ones stay until
// the new come, so it does not look unsaved meanwhile).
void Network::readNmConn(const QString &path)
{
    m_nmFetching.insert(path);
    call(kNm, path, kNmConnection, QStringLiteral("GetSettings"), {}, kCallMs, [this, path](const QDBusMessage &r) {
        m_nmFetching.remove(path);
        NmConn c;
        if (r.type() == QDBusMessage::ReplyMessage && !r.arguments().isEmpty()) {
            const BluezInterfaces s = qdbus_cast<BluezInterfaces>(r.arguments().first());
            c.type = s.value(QStringLiteral("connection")).value(QStringLiteral("type")).toString();
            c.id = s.value(QStringLiteral("connection")).value(QStringLiteral("id")).toString();
            c.ssid = s.value(kWireless).value(QStringLiteral("ssid")).toByteArray();
            c.servers = serversOf(s.value(QStringLiteral("ipv4")), false)
                      + serversOf(s.value(QStringLiteral("ipv6")), true);
        }
        m_nmConns.insert(path, c);
        if (m_backend == QLatin1String("networkmanager") && !m_nmObjects.isEmpty())
            fromNetworkManager(m_nmObjects);
    });
}

void Network::fromNetworkManager(const Objects &objs)
{
    m_nmObjects = objs;
    const QVariantMap nm = objs.value(kNmPath).value(kNm);
    View v;
    v.backend = QStringLiteral("networkmanager");

    // The saved connections: their settings once, as they come.
    for (auto it = m_nmConns.begin(); it != m_nmConns.end();)
        it = objs.contains(it.key()) ? std::next(it) : m_nmConns.erase(it);
    for (auto it = objs.cbegin(); it != objs.cend(); ++it) {
        const QString path = it.key();
        if (!it.value().contains(kNmConnection) || m_nmConns.contains(path) || m_nmFetching.contains(path))
            continue;
        readNmConn(path);
    }

    bool anyWifi = false;
    m_wifiDevices.clear();
    QMap<QString, QString> wifiState;   // device path → state
    for (auto it = objs.cbegin(); it != objs.cend(); ++it) {
        const QVariantMap d = it.value().value(kNmDevice);
        if (d.isEmpty())
            continue;
        QString name = d.value(QStringLiteral("IpInterface")).toString();
        if (name.isEmpty())
            name = d.value(QStringLiteral("Interface")).toString();
        QString kind;
        switch (d.value(QStringLiteral("DeviceType")).toUInt()) {
        case 1: kind = QStringLiteral("ethernet"); break;
        case 2: kind = QStringLiteral("wifi"); anyWifi = true; break;
        case 8: kind = QStringLiteral("modem"); break;
        default: break;
        }
        const uint st = d.value(QStringLiteral("State")).toUInt();
        QString state;
        if (!d.value(QStringLiteral("Managed"), true).toBool() || st == 10)
            state = QStringLiteral("unmanaged");
        else if (st == 20)
            state = QStringLiteral("unavailable");
        else if (st >= 40 && st < 100)
            state = QStringLiteral("connecting");
        else if (st == 100)
            state = QStringLiteral("connected");
        else
            state = QStringLiteral("disconnected");
        QVariantMap m{{QStringLiteral("kind"), kind}, {QStringLiteral("state"), state}};
        const QString active = objectPath(d.value(QStringLiteral("ActiveConnection")));
        if (state == QLatin1String("connected") || state == QLatin1String("connecting"))
            m.insert(QStringLiteral("connection"), objs.value(active).value(kNmActive).value(QStringLiteral("Id")).toString());
        const QVariantMap wifi = it.value().value(kNmWireless);
        if (!wifi.isEmpty()) {
            const QVariantMap ap = objs.value(objectPath(wifi.value(QStringLiteral("ActiveAccessPoint")))).value(kNmAp);
            if (!ap.isEmpty()) {
                const QString ssid = QString::fromUtf8(ap.value(QStringLiteral("Ssid")).toByteArray());
                if (!ssid.isEmpty())
                    m.insert(QStringLiteral("connection"), ssid);
                m.insert(QStringLiteral("signal"), int(ap.value(QStringLiteral("Strength")).toUInt()));
                m.insert(QStringLiteral("frequency"), int(ap.value(QStringLiteral("Frequency")).toUInt()));
            }
            m.insert(QStringLiteral("bitrate"), int(wifi.value(QStringLiteral("Bitrate")).toUInt() / 1000));
        }
        const QVariantMap wired = it.value().value(kNmWired);
        if (!wired.isEmpty())
            m.insert(QStringLiteral("speed"), int(wired.value(QStringLiteral("Speed")).toUInt()));
        v.managed.insert(name, m);
        if (kind != QLatin1String("wifi") || state == QLatin1String("unmanaged"))
            continue;
        m_wifiDevices << it.key();
        wifiState.insert(it.key(), state);

        // The networks it sees: by name, the strongest access point of each.
        if (wifi.isEmpty() || state == QLatin1String("unavailable"))
            continue;
        const QByteArray activeSsid = state == QLatin1String("connected") || state == QLatin1String("connecting")
            ? objs.value(objectPath(wifi.value(QStringLiteral("ActiveAccessPoint")))).value(kNmAp).value(QStringLiteral("Ssid")).toByteArray()
            : QByteArray();
        QMap<QByteArray, WifiNet> bySsid;
        for (const QString &apPath : objectPaths(wifi.value(QStringLiteral("AccessPoints")))) {
            const QVariantMap ap = objs.value(apPath).value(kNmAp);
            const QByteArray ssid = ap.value(QStringLiteral("Ssid")).toByteArray();
            if (ssid.isEmpty() || ssid.count('\0') == ssid.size())
                continue;   // hidden
            const int strength = int(ap.value(QStringLiteral("Strength")).toUInt());
            WifiNet &n = bySsid[ssid];
            if (!n.id.isEmpty() && n.signal >= strength)
                continue;
            n.id = name + QLatin1Char('/') + QString::fromLatin1(ssid.toHex());
            n.device = name;
            n.devicePath = it.key();
            n.ssid = QString::fromUtf8(ssid);
            n.security = apSecurity(ap.value(QStringLiteral("Flags")).toUInt(), ap.value(QStringLiteral("WpaFlags")).toUInt(),
                                    ap.value(QStringLiteral("RsnFlags")).toUInt());
            n.apPath = apPath;
            n.signal = strength;
            n.frequency = int(ap.value(QStringLiteral("Frequency")).toUInt());
            n.connected = state == QLatin1String("connected") && ssid == activeSsid;
        }
        for (WifiNet &n : bySsid) {
            for (auto c = m_nmConns.cbegin(); c != m_nmConns.cend(); ++c)
                if (c.value().type == kWireless && c.value().ssid == n.ssid.toUtf8())
                    n.connPaths << c.key();
            n.known = !n.connPaths.isEmpty();
            v.nets << n;
        }
    }
    v.wifiManaged = !m_wifiDevices.isEmpty();
    v.wifiOff = anyWifi && (!nm.value(QStringLiteral("WirelessEnabled"), true).toBool()
                            || !nm.value(QStringLiteral("WirelessHardwareEnabled"), true).toBool());
    if (v.wifiOff) {
        for (QVariantMap &m : v.managed)
            if (m.value(QStringLiteral("kind")) == QLatin1String("wifi"))
                m.insert(QStringLiteral("state"), QStringLiteral("off"));
        v.nets.clear();
    }
    v.scanning = QDateTime::currentMSecsSinceEpoch() < m_scanUntil;
    switch (nm.value(QStringLiteral("Connectivity")).toUInt()) {
    case 4: v.internet = QStringLiteral("online"); break;
    case 3: v.internet = QStringLiteral("limited"); break;
    case 2: v.internet = QStringLiteral("portal"); break;
    case 1: v.internet = QStringLiteral("offline"); break;
    default: break;   // not checked: the routes say
    }

    // Name servers of one's own: for the connection the internet goes
    // through, if it is a cable or Wi-Fi one (not a VPN's), else the first
    // such connected one.
    const auto usable = [&objs](const QString &active) {
        const QVariantMap a = objs.value(active).value(kNmActive);
        const QString type = a.value(QStringLiteral("Type")).toString();
        return !a.isEmpty() && (type == kWireless || type == QLatin1String("802-3-ethernet"))
            && a.value(QStringLiteral("State")).toUInt() == 2;
    };
    QString target = objectPath(nm.value(QStringLiteral("PrimaryConnection")));
    if (!usable(target)) {
        target.clear();
        for (auto it = objs.cbegin(); it != objs.cend() && target.isEmpty(); ++it)
            if (usable(it.key()))
                target = it.key();
    }
    const QVariantMap targetActive = objs.value(target).value(kNmActive);
    m_dnsSettings = target.isEmpty() ? QString() : objectPath(targetActive.value(QStringLiteral("Connection")));
    const QStringList targetDevices = objectPaths(targetActive.value(QStringLiteral("Devices")));
    m_dnsDevice = targetDevices.value(0);
    const QVariantMap dns = objs.value(kNmPath + QStringLiteral("/DnsManager")).value(kNmDns);
    const uint connFlags = objs.value(m_dnsSettings).value(kNmConnection).value(QStringLiteral("Flags")).toUInt();
    QString reason;
    if (dns.value(QStringLiteral("Mode")).toString() == QLatin1String("none"))
        reason = tr("NetworkManager does not write /etc/resolv.conf here (dns=none), so they cannot be set from here");
    else if (dns.value(QStringLiteral("RcManager")).toString() == QLatin1String("unmanaged"))
        reason = tr("NetworkManager leaves /etc/resolv.conf alone here (rc-manager=unmanaged), so they cannot be set from here");
    else if (m_dnsSettings.isEmpty() || m_dnsDevice.isEmpty())
        reason = tr("Connect by cable or Wi-Fi first: they are set for a connection");
    else if (connFlags & (0x4 | 0x8))   // VOLATILE, EXTERNAL
        reason = tr("%1 is not NetworkManager's own").arg(targetActive.value(QStringLiteral("Id")).toString());
    const NmConn conn = m_nmConns.value(m_dnsSettings);
    v.nameServers = {{QStringLiteral("editable"), reason.isEmpty()},
                     {QStringLiteral("reason"), reason},
                     {QStringLiteral("connection"), targetActive.value(QStringLiteral("Id")).toString()},
                     {QStringLiteral("servers"), conn.servers}};
    if (!reason.isEmpty())
        m_dnsSettings.clear();
    publish(v);
}

void Network::fromIwd(const Objects &objs, const QMap<QString, QVariantMap> &diag, const QMap<QString, Ordered> &ordered)
{
    m_nmObjects.clear();
    View v;
    v.backend = QStringLiteral("iwd");
    m_wifiDevices.clear();
    for (auto it = objs.cbegin(); it != objs.cend(); ++it) {
        const QVariantMap d = it.value().value(kIwdDevice);
        if (d.isEmpty())
            continue;
        m_wifiDevices << it.key();
        const QString name = d.value(QStringLiteral("Name")).toString();
        const QVariantMap adapter = objs.value(objectPath(d.value(QStringLiteral("Adapter")))).value(kIwdAdapter);
        const bool powered = d.value(QStringLiteral("Powered")).toBool()
                          && adapter.value(QStringLiteral("Powered"), true).toBool();
        QVariantMap m{{QStringLiteral("kind"), QStringLiteral("wifi")}};
        const QVariantMap station = it.value().value(kIwdStation);
        if (!powered) {
            m.insert(QStringLiteral("state"), QStringLiteral("off"));
            v.wifiOff = true;
        } else if (station.isEmpty()) {
            // An access point or ad-hoc: not iwd's station mode.
            m.insert(QStringLiteral("state"), QStringLiteral("unmanaged"));
        } else {
            const QString st = station.value(QStringLiteral("State")).toString();
            m.insert(QStringLiteral("state"), st == QLatin1String("connected") || st == QLatin1String("roaming")
                                                  ? QStringLiteral("connected")
                                              : st == QLatin1String("connecting") ? QStringLiteral("connecting")
                                                                                  : QStringLiteral("disconnected"));
            const QString net = objectPath(station.value(QStringLiteral("ConnectedNetwork")));
            if (realPath(net))
                m.insert(QStringLiteral("connection"), objs.value(net).value(kIwdNetwork).value(QStringLiteral("Name")).toString());
            const QVariantMap g = diag.value(it.key());
            if (g.contains(QStringLiteral("RSSI")))
                m.insert(QStringLiteral("signal"), signalPercent(g.value(QStringLiteral("RSSI")).toInt()));
            if (g.contains(QStringLiteral("Frequency")))
                m.insert(QStringLiteral("frequency"), int(g.value(QStringLiteral("Frequency")).toUInt()));
            // In 100 kbit/s.
            if (g.contains(QStringLiteral("RxBitrate")))
                m.insert(QStringLiteral("bitrate"), int(g.value(QStringLiteral("RxBitrate")).toUInt() / 10));
            v.scanning = v.scanning || station.value(QStringLiteral("Scanning")).toBool();
            for (const auto &[path, signal] : ordered.value(it.key())) {
                const QVariantMap n = objs.value(path).value(kIwdNetwork);
                if (n.isEmpty())
                    continue;
                WifiNet w;
                w.id = path;
                w.device = name;
                w.devicePath = it.key();
                w.ssid = n.value(QStringLiteral("Name")).toString();
                const QString type = n.value(QStringLiteral("Type")).toString();
                w.security = type == QLatin1String("psk") ? QStringLiteral("wpa")
                           : type == QLatin1String("8021x") ? QStringLiteral("eap") : type;
                w.knownPath = objectPath(n.value(QStringLiteral("KnownNetwork")));
                w.known = realPath(w.knownPath);
                w.connected = n.value(QStringLiteral("Connected")).toBool();
                w.signal = signalPercent(signal / 100);
                if (w.connected)
                    w.frequency = m.value(QStringLiteral("frequency")).toInt();
                v.nets << w;
            }
        }
        v.managed.insert(name, m);
    }
    v.wifiManaged = !m_wifiDevices.isEmpty();
    m_dnsSettings.clear();
    v.nameServers = {{QStringLiteral("editable"), false},
                     {QStringLiteral("reason"), tr("Set by what writes /etc/resolv.conf: only NetworkManager's can be set from here")}};
    publish(v);
}

void Network::fromKernel(const QString &notice)
{
    m_nmObjects.clear();
    m_wifiDevices.clear();
    m_dnsSettings.clear();
    View v;
    v.backend = QStringLiteral("kernel");
    v.notice = notice;
    v.nameServers = {{QStringLiteral("editable"), false},
                     {QStringLiteral("reason"), tr("Set by what writes /etc/resolv.conf: only NetworkManager's can be set from here")}};
    publish(v);
}

void Network::publish(const View &v)
{
    m_view = v;
    QVariantList links;
    for (const NetLink &l : std::as_const(m_kernel.links)) {
        QStringList gateways;
        for (const NetRoute &r : std::as_const(m_kernel.routes))
            if (r.iface == l.name && !gateways.contains(r.gateway))
                gateways << r.gateway;
        const QVariantMap m = v.managed.value(l.name);
        const QString managedKind = m.value(QStringLiteral("kind")).toString();
        // The devices to plug in or connect, and whatever the default route
        // goes through (a VPN); not bridges, tunnels and the like.
        if (!l.physical && gateways.isEmpty() && managedKind.isEmpty())
            continue;
        QString state = m.value(QStringLiteral("state")).toString();
        if (state.isEmpty())
            state = !l.up ? QStringLiteral("off")
                  : l.carrier && !l.addresses.isEmpty() ? QStringLiteral("connected")
                                                        : QStringLiteral("disconnected");
        const auto num = [&m](const char *key, int none) {
            return m.contains(QLatin1String(key)) ? m.value(QLatin1String(key)).toInt() : none;
        };
        links << QVariantMap{
            {QStringLiteral("name"), l.name},
            {QStringLiteral("kind"), managedKind.isEmpty() ? l.kind : managedKind},
            {QStringLiteral("state"), state},
            {QStringLiteral("connection"), m.value(QStringLiteral("connection")).toString()},
            {QStringLiteral("signal"), num("signal", -1)},
            {QStringLiteral("frequency"), num("frequency", 0)},
            {QStringLiteral("bitrate"), num("bitrate", 0)},
            {QStringLiteral("speed"), l.speed > 0 ? l.speed : num("speed", 0)},
            {QStringLiteral("mac"), l.mac},
            {QStringLiteral("addresses"), l.addresses},
            {QStringLiteral("gateways"), gateways},
            {QStringLiteral("primary"), !m_kernel.routes.isEmpty() && m_kernel.routes.first().iface == l.name},
        };
    }
    QCollator c;
    c.setNumericMode(true);
    c.setCaseSensitivity(Qt::CaseInsensitive);
    std::stable_sort(links.begin(), links.end(), [&c](const QVariant &a, const QVariant &b) {
        const QVariantMap x = a.toMap(), y = b.toMap();
        const bool cx = x.value(QStringLiteral("state")) == QLatin1String("connected");
        const bool cy = y.value(QStringLiteral("state")) == QLatin1String("connected");
        if (cx != cy)
            return cx;
        const bool px = x.value(QStringLiteral("primary")).toBool(), py = y.value(QStringLiteral("primary")).toBool();
        if (px != py)
            return px;
        return c.compare(x.value(QStringLiteral("name")).toString(), y.value(QStringLiteral("name")).toString()) < 0;
    });

    QList<WifiNet> nets = v.nets;
    std::stable_sort(nets.begin(), nets.end(), [&c](const WifiNet &a, const WifiNet &b) {
        if (a.connected != b.connected)
            return a.connected;
        if (a.known != b.known)
            return a.known;
        if (a.signal != b.signal)
            return a.signal > b.signal;
        return c.compare(a.ssid, b.ssid) < 0;
    });
    QVariantList wifi;
    for (const WifiNet &n : std::as_const(nets))
        wifi << QVariantMap{
            {QStringLiteral("id"), n.id},
            {QStringLiteral("device"), n.device},
            {QStringLiteral("ssid"), n.ssid},
            {QStringLiteral("security"), n.security},
            {QStringLiteral("signal"), n.signal},
            {QStringLiteral("frequency"), n.frequency},
            {QStringLiteral("known"), n.known},
            {QStringLiteral("connected"), n.connected},
            {QStringLiteral("busy"), m_op.id == n.id && !n.id.isEmpty() ? m_op.kind : QString()},
        };

    syncAgent();
    const QString net = !v.internet.isEmpty() ? v.internet
                      : m_kernel.routes.isEmpty() ? QStringLiteral("offline") : QStringLiteral("online");
    if (v.backend == m_backend && net == m_internet && v.notice == m_notice && v.wifiOff == m_wifiOff && links == m_links
        && m_kernel.dns == m_dns && v.wifiManaged == m_wifiManaged && v.scanning == m_scanning && wifi == m_wifi
        && v.nameServers == m_nameServers)
        return;
    m_backend = v.backend;
    m_internet = net;
    m_notice = v.notice;
    m_wifiOff = v.wifiOff;
    m_wifiManaged = v.wifiManaged;
    m_scanning = v.scanning;
    m_links = links;
    m_wifi = wifi;
    m_dns = m_kernel.dns;
    m_nameServers = v.nameServers;
    Q_EMIT changed();
}

const Network::WifiNet *Network::findNet(const QString &id) const
{
    for (const WifiNet &n : m_view.nets)
        if (n.id == id)
            return &n;
    return nullptr;
}

// ---- actions -----------------------------------------------------------------

bool Network::beginOp(const QString &kind, const QString &id, const QString &ssid)
{
    if (!m_op.kind.isEmpty())
        return false;
    m_op = Op{};
    m_op.kind = kind;
    m_op.id = id;
    m_op.ssid = ssid;
    m_op.serial = ++m_serial;
    m_activeSeen.clear();
    m_opTimer->start();
    republish();
    Q_EMIT changed();   // busy
    return true;
}

void Network::endOp(int serial, const QString &error)
{
    if (m_op.kind.isEmpty() || serial != m_op.serial)
        return;
    const Op op = m_op;
    m_op = Op{};
    m_opTimer->stop();
    QString why = error;
    if (!why.isEmpty() && op.needPass)
        why = !op.typed.isEmpty() ? tr("The passphrase was not accepted")
            : op.known            ? tr("The saved passphrase was not accepted")
                                  : tr("It wants a passphrase");
    if (!why.isEmpty()) {
        // A wrong passphrase leaves no new network behind, and a saved one
        // as it was.
        if (!op.added.isEmpty())
            call(kNm, op.added, kNmConnection, QStringLiteral("Delete"), {}, kCallMs);
        if (!op.restorePath.isEmpty()) {
            call(kNm, op.restorePath, kNmConnection, QStringLiteral("Update"), {QVariant::fromValue(op.restore)}, kCallMs);
            readNmConn(op.restorePath);
        }
    }
    const QString kind = op.kind == QLatin1String("hidden") ? QStringLiteral("connect") : op.kind;
    Q_EMIT finished(kind, op.ssid, why);
    if (!why.isEmpty() && op.needPass)
        Q_EMIT request(QStringLiteral("passphrase"), op.ssid, !op.typed.isEmpty());
    republish();
    Q_EMIT changed();
    refresh();
}

void Network::setWifiEnabled(bool on)
{
    const Reply done = [this](const QDBusMessage &r) {
        const QString e = errorOf(r);
        if (!e.isEmpty())
            Q_EMIT finished(QStringLiteral("radio"), QString(), e);
        refresh();
    };
    if (m_backend == QLatin1String("networkmanager")) {
        call(kNm, kNmPath, kProperties, QStringLiteral("Set"),
             {kNm, QStringLiteral("WirelessEnabled"), QVariant::fromValue(QDBusVariant(on))}, kCallMs, done);
    } else if (m_backend == QLatin1String("iwd")) {
        for (const QString &d : std::as_const(m_wifiDevices))
            call(kIwd, d, kProperties, QStringLiteral("Set"),
                 {kIwdDevice, QStringLiteral("Powered"), QVariant::fromValue(QDBusVariant(on))}, kCallMs, done);
    }
}

void Network::scan()
{
    if (m_backend == QLatin1String("networkmanager")) {
        m_scanUntil = QDateTime::currentMSecsSinceEpoch() + kScanShowMs;
        for (const QString &d : std::as_const(m_wifiDevices))
            // Too soon after the last one: NetworkManager says no, and its
            // list is fresh anyway.
            call(kNm, d, kNmWireless, QStringLiteral("RequestScan"), {QVariant::fromValue(QVariantMap())}, kCallMs,
                 [this](const QDBusMessage &r) {
                     if (r.errorName() == QLatin1String("org.freedesktop.NetworkManager.PermissionDenied"))
                         Q_EMIT finished(QStringLiteral("scan"), QString(), errorOf(r));
                 });
        QTimer::singleShot(kScanShowMs + 100, this, [this] {
            if (m_started)
                refresh();
        });
        refresh();
    } else if (m_backend == QLatin1String("iwd")) {
        for (const QString &d : std::as_const(m_wifiDevices))
            call(kIwd, d, kIwdStation, QStringLiteral("Scan"), {}, kCallMs, [this](const QDBusMessage &r) {
                const QString n = r.errorName();
                if (r.type() == QDBusMessage::ErrorMessage && n != QLatin1String("net.connman.iwd.Busy")
                    && n != QLatin1String("net.connman.iwd.InProgress"))
                    Q_EMIT finished(QStringLiteral("scan"), QString(), errorOf(r));
                refresh();
            });
    }
}

namespace {
bool secured(const QString &security)
{
    return security == QLatin1String("psk") || security == QLatin1String("sae") || security == QLatin1String("psk-sae")
        || security == QLatin1String("wpa");
}
} // namespace

QString Network::connectWifi(const QString &id, const QString &pass)
{
    const WifiNet *found = findNet(id);
    if (!found)
        return QString();
    if (!m_op.kind.isEmpty())
        return tr("Something else is going on: wait for it to end");
    const WifiNet n = *found;
    if (!n.known && n.security == QLatin1String("eap")) {
        Q_EMIT finished(QStringLiteral("connect"), n.ssid,
                        tr("It wants a user name or a certificate: set it up once with nmcli or iwctl"));
        return QString();
    }
    if (!n.known && n.security == QLatin1String("wep")) {
        Q_EMIT finished(QStringLiteral("connect"), n.ssid, tr("WEP is not safe: it is not offered here"));
        return QString();
    }
    const QString typed = secured(n.security) ? pass : QString();
    if (!typed.isEmpty()) {
        const QString problem = passphraseProblem(n.security == QLatin1String("sae") ? n.security : QStringLiteral("psk"), typed);
        if (!problem.isEmpty())
            return problem;
    }
    beginOp(QStringLiteral("connect"), n.id, n.ssid);
    m_op.typed = typed;
    m_op.known = n.known;
    const int serial = m_op.serial;
    if (m_backend == QLatin1String("iwd")) {
        // iwd asks its agent for the passphrase: the one typed. A new one
        // for a saved network: iwd cannot be told, it is forgotten first.
        const auto go = [this, serial, id] {
            call(kIwd, id, kIwdNetwork, QStringLiteral("Connect"), {}, kConnectMs, [this, serial](const QDBusMessage &r) {
                if (serial == m_op.serial && r.errorName() == QLatin1String("net.connman.iwd.Failed") && m_op.typedGiven)
                    m_op.needPass = true;
                endOp(serial, errorOf(r));
            });
        };
        if (n.known && !typed.isEmpty())
            call(kIwd, n.knownPath, kIwdKnown, QStringLiteral("Forget"), {}, kCallMs, [this, serial, go](const QDBusMessage &r) {
                if (r.type() == QDBusMessage::ErrorMessage)
                    endOp(serial, errorOf(r));
                else
                    go();
            });
        else
            go();
        return QString();
    }
    if (n.known && typed.isEmpty()) {
        call(kNm, kNmPath, kNm, QStringLiteral("ActivateConnection"),
             {pathArg(n.connPaths.first()), pathArg(n.devicePath), pathArg(n.apPath)}, kCallMs,
             [this, serial](const QDBusMessage &r) { activating(serial, r, false); });
        return QString();
    }
    const QVariantMap security{
        {QStringLiteral("key-mgmt"), n.security == QLatin1String("sae") ? QStringLiteral("sae") : QStringLiteral("wpa-psk")},
        {QStringLiteral("psk"), typed},
        {QStringLiteral("psk-flags"), 0u}};   // kept by NetworkManager, not a desktop's wallet
    if (n.known) {
        changePassphrase(serial, n, security);
        return QString();
    }
    BluezInterfaces settings{
        {QStringLiteral("connection"), {{QStringLiteral("id"), n.ssid}, {QStringLiteral("type"), kWireless}}},
        {kWireless, {{QStringLiteral("ssid"), n.ssid.toUtf8()}}}};
    if (!typed.isEmpty())
        settings.insert(kWifiSecurity, security);
    call(kNm, kNmPath, kNm, QStringLiteral("AddAndActivateConnection"),
         {QVariant::fromValue(settings), pathArg(n.devicePath), pathArg(n.apPath)}, kCallMs,
         [this, serial](const QDBusMessage &r) { activating(serial, r, true); });
    return QString();
}

// A saved NetworkManager connection with a new passphrase: what it has now
// is kept to put back if the new one fails, the new one saved, and then
// it connects.
void Network::changePassphrase(int serial, const WifiNet &n, const QVariantMap &security)
{
    const QString conn = n.connPaths.first(), device = n.devicePath, ap = n.apPath;
    const auto failed = [this, serial](const QDBusMessage &r) {
        if (r.type() != QDBusMessage::ErrorMessage && !r.arguments().isEmpty())
            return false;
        endOp(serial, errorOf(r));
        return true;
    };
    call(kNm, conn, kNmConnection, QStringLiteral("GetSettings"), {}, kCallMs,
         [this, serial, conn, device, ap, security, failed](const QDBusMessage &r) {
        if (failed(r))
            return;
        const BluezInterfaces now = qdbus_cast<BluezInterfaces>(r.arguments().first());
        call(kNm, conn, kNmConnection, QStringLiteral("GetSecrets"), {kWifiSecurity}, kCallMs,
             [this, serial, conn, device, ap, security, now, failed](const QDBusMessage &r) {
            // Given up meanwhile: the saved passphrase stays as it is.
            if (serial != m_op.serial)
                return;
            BluezInterfaces restore = now;
            if (r.type() != QDBusMessage::ErrorMessage && !r.arguments().isEmpty()) {
                const QVariantMap old = qdbus_cast<BluezInterfaces>(r.arguments().first()).value(kWifiSecurity);
                QVariantMap sec = restore.value(kWifiSecurity);
                for (auto it = old.cbegin(); it != old.cend(); ++it)
                    sec.insert(it.key(), it.value());
                if (!sec.isEmpty())
                    restore.insert(kWifiSecurity, sec);
            }
            BluezInterfaces changed = now;
            QVariantMap sec = changed.value(kWifiSecurity);
            for (auto it = security.cbegin(); it != security.cend(); ++it)
                if (it.key() != QLatin1String("key-mgmt") || !sec.contains(it.key()))
                    sec.insert(it.key(), it.value());
            changed.insert(kWifiSecurity, sec);
            call(kNm, conn, kNmConnection, QStringLiteral("Update"), {QVariant::fromValue(changed)}, kCallMs,
                 [this, serial, conn, device, ap, restore](const QDBusMessage &r) {
                if (serial != m_op.serial)
                    return;
                if (r.type() == QDBusMessage::ErrorMessage) {
                    endOp(serial, errorOf(r));
                    return;
                }
                readNmConn(conn);
                m_op.restorePath = conn;
                m_op.restore = restore;
                call(kNm, kNmPath, kNm, QStringLiteral("ActivateConnection"), {pathArg(conn), pathArg(device), pathArg(ap)},
                     kCallMs, [this, serial](const QDBusMessage &r) { activating(serial, r, false); });
            });
        });
    });
}

QString Network::connectHidden(const QString &ssid, const QString &pass)
{
    const QByteArray raw = ssid.toUtf8();
    if (raw.isEmpty() || raw.size() > 32)
        return tr("A network's name has 1 to 32 bytes");
    if (!pass.isEmpty()) {
        const QString problem = passphraseProblem(QStringLiteral("psk"), pass);
        if (!problem.isEmpty())
            return problem;
    }
    if (m_wifiDevices.isEmpty())
        return tr("There is no Wi-Fi here");
    if (!beginOp(QStringLiteral("hidden"), QString(), ssid))
        return tr("Something else is going on: wait for it to end");
    m_op.hidden = true;
    m_op.typed = pass;
    const int serial = m_op.serial;
    if (m_backend == QLatin1String("iwd")) {
        call(kIwd, m_wifiDevices.first(), kIwdStation, QStringLiteral("ConnectHiddenNetwork"), {ssid}, kConnectMs,
             [this, serial](const QDBusMessage &r) {
                 QString e = errorOf(r);
                 if (serial == m_op.serial && r.errorName() == QLatin1String("net.connman.iwd.Failed") && m_op.typedGiven)
                     m_op.needPass = true;
                 else if (r.errorName() == QLatin1String("net.connman.iwd.NotFound"))
                     e = tr("No network of that name answers");
                 endOp(serial, e);
             });
        return QString();
    }
    BluezInterfaces settings{
        {QStringLiteral("connection"), {{QStringLiteral("id"), ssid}, {QStringLiteral("type"), kWireless}}},
        {kWireless, {{QStringLiteral("ssid"), raw}, {QStringLiteral("hidden"), true}}}};
    if (!pass.isEmpty())
        settings.insert(kWifiSecurity, {{QStringLiteral("key-mgmt"), QStringLiteral("wpa-psk")},
                                        {QStringLiteral("psk"), pass},
                                        {QStringLiteral("psk-flags"), 0u}});
    call(kNm, kNmPath, kNm, QStringLiteral("AddAndActivateConnection"),
         {QVariant::fromValue(settings), pathArg(m_wifiDevices.first()), pathArg(QString())}, kCallMs,
         [this, serial](const QDBusMessage &r) { activating(serial, r, true); });
    return QString();
}

// ActivateConnection or AddAndActivateConnection answered: then the active
// connection's state says how it went.
void Network::activating(int serial, const QDBusMessage &r, bool added)
{
    if (serial != m_op.serial)
        return;
    if (r.type() == QDBusMessage::ErrorMessage) {
        endOp(serial, errorOf(r));
        return;
    }
    const QVariantList a = r.arguments();
    if (added) {
        m_op.added = a.value(0).value<QDBusObjectPath>().path();
        m_op.active = a.value(1).value<QDBusObjectPath>().path();
    } else {
        m_op.active = a.value(0).value<QDBusObjectPath>().path();
    }
    // Its state may have come before the answer.
    if (m_activeSeen.contains(m_op.active)) {
        const auto [state, reason] = m_activeSeen.value(m_op.active);
        if (state == 2) {
            endOp(serial, QString());
        } else if (state == 4) {
            m_op.needPass = m_op.needPass || reason == 9;
            endOp(serial, reasonText(reason));
        }
    }
}

void Network::onActiveState(const QDBusMessage &msg)
{
    if (m_op.kind != QLatin1String("connect") && m_op.kind != QLatin1String("hidden"))
        return;
    const QVariantList a = msg.arguments();
    const uint state = a.value(0).toUInt(), reason = a.value(1).toUInt();
    if (m_op.active.isEmpty()) {
        m_activeSeen.insert(msg.path(), {state, reason});
        return;
    }
    if (msg.path() != m_op.active)
        return;
    if (state == 2) {   // ACTIVATED
        endOp(m_op.serial, QString());
    } else if (state == 4) {   // DEACTIVATED; 9: no secrets
        m_op.needPass = m_op.needPass || reason == 9;
        endOp(m_op.serial, reasonText(reason));
    }
}

void Network::disconnectWifi(const QString &id)
{
    const WifiNet *found = findNet(id);
    if (!found)
        return;
    const WifiNet n = *found;
    if (!beginOp(QStringLiteral("disconnect"), id, n.ssid))
        return;
    const int serial = m_op.serial;
    const Reply done = [this, serial](const QDBusMessage &r) { endOp(serial, errorOf(r)); };
    if (m_backend == QLatin1String("iwd"))
        call(kIwd, n.devicePath, kIwdStation, QStringLiteral("Disconnect"), {}, kCallMs, done);
    else
        call(kNm, n.devicePath, kNmDevice, QStringLiteral("Disconnect"), {}, kCallMs, done);
}

void Network::forgetWifi(const QString &id)
{
    const WifiNet *found = findNet(id);
    if (!found || !found->known)
        return;
    const WifiNet n = *found;
    if (!beginOp(QStringLiteral("forget"), id, n.ssid))
        return;
    const int serial = m_op.serial;
    if (m_backend == QLatin1String("iwd")) {
        call(kIwd, n.knownPath, kIwdKnown, QStringLiteral("Forget"), {}, kCallMs,
             [this, serial](const QDBusMessage &r) { endOp(serial, errorOf(r)); });
        return;
    }
    // Every saved connection to it.
    struct Pending {
        int left;
        QString error;
    };
    auto pending = std::make_shared<Pending>(Pending{int(n.connPaths.size()), {}});
    for (const QString &p : n.connPaths)
        call(kNm, p, kNmConnection, QStringLiteral("Delete"), {}, kCallMs, [this, serial, pending](const QDBusMessage &r) {
            if (pending->error.isEmpty())
                pending->error = errorOf(r);
            if (--pending->left == 0)
                endOp(serial, pending->error);
        });
}

QString Network::setNameServers(const QString &text)
{
    if (m_dnsSettings.isEmpty())
        return m_nameServers.value(QStringLiteral("reason")).toString();
    QString error;
    const QStringList servers = parseNameServers(text, &error);
    if (!error.isEmpty())
        return error;
    const QString name = m_nameServers.value(QStringLiteral("connection")).toString();
    if (!beginOp(QStringLiteral("nameServers"), QString(), name))
        return tr("Something else is going on: wait for it to end");
    const int serial = m_op.serial;
    const QString path = m_dnsSettings, device = m_dnsDevice;
    QList<uint> v4;
    QList<QByteArray> v6;
    for (const QString &s : servers) {
        const QHostAddress a(s);
        if (a.protocol() == QAbstractSocket::IPv4Protocol) {
            v4 << qToBigEndian(a.toIPv4Address());
        } else {
            const Q_IPV6ADDR x = a.toIPv6Address();
            v6 << QByteArray(reinterpret_cast<const char *>(x.c), 16);
        }
    }
    // The whole connection goes back with Update: its settings now (the
    // secrets stay as they are when none are sent), these changed.
    call(kNm, path, kNmConnection, QStringLiteral("GetSettings"), {}, kCallMs,
         [this, serial, path, device, servers, v4, v6](const QDBusMessage &r) {
             if (r.type() == QDBusMessage::ErrorMessage || r.arguments().isEmpty()) {
                 endOp(serial, errorOf(r));
                 return;
             }
             BluezInterfaces s = qdbus_cast<BluezInterfaces>(r.arguments().first());
             for (const bool six : {false, true}) {
                 const QString key = six ? QStringLiteral("ipv6") : QStringLiteral("ipv4");
                 QVariantMap ip = s.value(key);
                 ip.remove(QStringLiteral("dns-data"));   // it would win over dns
                 if (servers.isEmpty()) {
                     ip.remove(QStringLiteral("dns"));
                     ip.insert(QStringLiteral("ignore-auto-dns"), false);
                 } else {
                     ip.insert(QStringLiteral("dns"), six ? QVariant::fromValue(v6) : QVariant::fromValue(v4));
                     // These alone: not the network's as well.
                     ip.insert(QStringLiteral("ignore-auto-dns"), true);
                 }
                 s.insert(key, ip);
             }
             call(kNm, path, kNmConnection, QStringLiteral("Update"), {QVariant::fromValue(s)}, kCallMs,
                  [this, serial, path, device](const QDBusMessage &r) {
                      if (r.type() == QDBusMessage::ErrorMessage) {
                          endOp(serial, errorOf(r));
                          return;
                      }
                      readNmConn(path);
                      // Now, not at the next connect.
                      call(kNm, device, kNmDevice, QStringLiteral("Reapply"),
                           {QVariant::fromValue(BluezInterfaces()), QVariant::fromValue(qulonglong(0)), 0u}, kCallMs,
                           [this, serial](const QDBusMessage &r) {
                               const QString e = errorOf(r);
                               endOp(serial, e.isEmpty() ? QString()
                                                         : tr("Saved, but they apply at the next connect: %1").arg(e));
                           });
                  });
         });
    return QString();
}

// ---- the passphrase ------------------------------------------------------------

void Network::syncAgent()
{
    const QString want = !m_started ? QString()
                       : m_backend == QLatin1String("networkmanager") ? QStringLiteral("nm")
                       : m_backend == QLatin1String("iwd") ? QStringLiteral("iwd")
                                                           : QString();
    if (want == m_agentFor)
        return;
    unregisterAgent();
    if (want.isEmpty())
        return;
    if (!m_agentsExported) {
        m_nmAgent = new NmSecretAgent(this);
        m_iwdAgent = new IwdAgent(this);
        bus().registerObject(kNmAgentPath, m_nmAgent, QDBusConnection::ExportAllSlots);
        bus().registerObject(kIwdAgentPath, m_iwdAgent, QDBusConnection::ExportAllSlots);
        m_agentsExported = true;
    }
    m_agentFor = want;
    const Reply failed = [this](const QDBusMessage &r) {
        if (r.type() == QDBusMessage::ErrorMessage)
            m_agentFor.clear();   // tried again at the next read
    };
    if (want == QLatin1String("nm"))
        call(kNm, kNmPath + QStringLiteral("/AgentManager"), kNm + QStringLiteral(".AgentManager"),
             QStringLiteral("Register"), {QStringLiteral("org.trebucket.kiosk")}, kCallMs, failed);
    else
        call(kIwd, QStringLiteral("/net/connman/iwd"), QStringLiteral("net.connman.iwd.AgentManager"),
             QStringLiteral("RegisterAgent"), {pathArg(kIwdAgentPath)}, kCallMs, failed);
}

void Network::unregisterAgent()
{
    if (m_agentFor == QLatin1String("nm"))
        call(kNm, kNmPath + QStringLiteral("/AgentManager"), kNm + QStringLiteral(".AgentManager"),
             QStringLiteral("Unregister"), {}, kCallMs);
    else if (m_agentFor == QLatin1String("iwd"))
        call(kIwd, QStringLiteral("/net/connman/iwd"), QStringLiteral("net.connman.iwd.AgentManager"),
             QStringLiteral("UnregisterAgent"), {pathArg(kIwdAgentPath)}, kCallMs);
    m_agentFor.clear();
}

bool Network::fromDaemon(const QDBusMessage &msg, const QString &service) const
{
    const QString owner = bus().interface() ? bus().interface()->serviceOwner(service).value() : QString();
    return !owner.isEmpty() && msg.service() == owner;
}

// NetworkManager wants a passphrase: the one typed is in the connection
// already, so for the kiosk's own connect this means the saved one is
// wrong or missing (asked of whoever types it, on the kiosk's keyboard
// after this connect ends). UserCanceled, not NoSecrets: NetworkManager
// then does not go on to ask a desktop's agent behind the kiosk.
void Network::nmAsks(const QDBusMessage &call, const QMap<QString, QVariantMap> &connection, const QString &setting,
                     uint flags)
{
    const QString ssid = QString::fromUtf8(connection.value(kWireless).value(QStringLiteral("ssid")).toByteArray());
    const bool ours = (m_op.kind == QLatin1String("connect") || m_op.kind == QLatin1String("hidden")) && ssid == m_op.ssid;
    if (!fromDaemon(call, kNm) || !m_started || !ours || setting != kWifiSecurity) {
        bus().send(call.createErrorReply(kNmNoSecrets, QStringLiteral("Not from the kiosk")));
        return;
    }
    if (flags & 0x1)   // ALLOW_INTERACTION: an activation, not a mere read
        m_op.needPass = true;
    bus().send(call.createErrorReply(kNmUserCanceled, QStringLiteral("Typed on the kiosk first")));
}

// iwd asks its agent while it connects: the passphrase typed, once.
void Network::iwdAsks(const QDBusMessage &call, const QString &network)
{
    const bool ours = (m_op.kind == QLatin1String("connect") && m_op.id == network) || m_op.kind == QLatin1String("hidden");
    if (!fromDaemon(call, kIwd) || !m_started || !ours) {
        bus().send(call.createErrorReply(kIwdCanceled, QStringLiteral("Not from the kiosk")));
        return;
    }
    if (!m_op.typed.isEmpty() && !m_op.typedGiven) {
        m_op.typedGiven = true;
        bus().send(call.createReply(m_op.typed));
        return;
    }
    m_op.needPass = true;
    bus().send(call.createErrorReply(kIwdCanceled, QStringLiteral("Typed on the kiosk first")));
}

} // namespace tb

#include "network.moc"
