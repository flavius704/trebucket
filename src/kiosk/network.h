// SPDX-License-Identifier: EUPL-1.2
#pragma once

#include <QByteArray>
#include <QDBusConnection>
#include <QDBusMessage>
#include <QList>
#include <QMap>
#include <QObject>
#include <QSet>
#include <QString>
#include <QStringList>
#include <QVariantList>
#include <QVariantMap>

#include <functional>
#include <utility>

class QTimer;

namespace tb {

// What the kernel says about the network, whoever manages it: the
// interfaces (/sys/class/net, their addresses), the default routes
// (/proc/net/route, /proc/net/ipv6_route) and the name servers
// (/etc/resolv.conf).
struct NetLink {
    QString name;
    // "wifi", "ethernet", "modem" or "other" (a VPN, a bridge…).
    QString kind;
    // A real device (/sys/class/net/<name>/device), not a virtual one.
    bool physical = false;
    bool up = false;
    bool carrier = false;
    int speed = 0;           // Mb/s; 0: not known
    QString mac;
    QStringList addresses;   // "192.168.1.20/24", IPv4 first; no link-local IPv6
};
struct NetRoute {
    QString iface;
    QString gateway;
    uint metric = 0;
};
struct KernelNet {
    QList<NetLink> links;
    QList<NetRoute> routes;  // default routes with a gateway, by metric
    QStringList dns;
};

// Reads it, now. `root` instead of / (tests: only the files under it are
// read; the addresses come from the real interfaces either way).
KernelNet readKernelNet(const QString &root = QString());
// The default routes in /proc/net/route and /proc/net/ipv6_route.
QList<NetRoute> parseDefaultRoutes(const QByteArray &ipv4, const QByteArray &ipv6);
// The nameserver lines of a resolv.conf.
QStringList parseResolvConf(const QByteArray &text);
// iwd's and the kernel's dBm as a NetworkManager-like 0…100.
int signalPercent(int dbm);
// A NetworkManager access point's Flags, WpaFlags and RsnFlags as what it
// asks of who connects: "open", "owe" (open, but encrypted), "wep", "psk"
// (WPA2), "sae" (WPA3), "psk-sae" (either) or "eap" (enterprise).
QString apSecurity(uint flags, uint wpaFlags, uint rsnFlags);
// Why `pass` cannot be the passphrase of a `security` network ("psk",
// "sae"…), or "".
QString passphraseProblem(const QString &security, const QString &pass);
// Name servers as typed ("1.1.1.1, 2606:4700::1111"): the addresses, or
// why not in *error. Empty text: none (the network's own).
QStringList parseNameServers(const QString &text, QString *error);

class NmSecretAgent;
class IwdAgent;

// The kiosk's Network page, as `kiosk.network`. Who manages the network
// decides what it shows and what can be done: NetworkManager when it runs
// (also with iwd under it), else iwd, else the kernel alone (read only);
// the addresses, routes and name servers always come from the kernel.
// Read every two seconds between start() and stop() (the page is open).
//
// Wi-Fi: the networks in reach, connecting (the passphrase typed first and
// handed over: in the connection for NetworkManager, through an agent for
// iwd; request() when a saved one is wrong or missing), a new passphrase
// for a saved network, disconnecting any, forgetting, hidden networks and
// the radio. Name servers of one's own: NetworkManager only, for the
// connection the internet goes through. One action at a time; each ends
// with finished().
class Network : public QObject {
    Q_OBJECT
    // "networkmanager", "iwd" or "kernel"; "" before the first read.
    Q_PROPERTY(QString backend READ backend NOTIFY changed)
    // "online", "limited", "portal", "offline" or "unknown". NetworkManager
    // checks for itself; otherwise "online" means a default route.
    Q_PROPERTY(QString internet READ internet NOTIFY changed)
    // Something the page should say about the backend ("iwd runs, but
    // does not answer this user…"), or "".
    Q_PROPERTY(QString notice READ notice NOTIFY changed)
    // Wi-Fi switched off (NetworkManager's radio, iwd's adapter).
    Q_PROPERTY(bool wifiOff READ wifiOff NOTIFY changed)
    // [{name, kind ("wifi", "ethernet", "modem", "other"), state
    // ("connected", "connecting", "disconnected", "unavailable", "off",
    // "unmanaged"), connection (its name, the SSID on Wi-Fi), signal (0…100,
    // -1: not known), frequency (MHz, 0), bitrate (Mb/s, 0), speed (Mb/s on
    // a cable, 0), mac, addresses, gateways, primary (the default route
    // goes this way)}]: connected ones first, then by name.
    Q_PROPERTY(QVariantList links READ links NOTIFY changed)
    // The name servers in use (/etc/resolv.conf).
    Q_PROPERTY(QStringList dns READ dns NOTIFY changed)
    // There is Wi-Fi the backend works (the radio can be switched).
    Q_PROPERTY(bool wifiManaged READ wifiManaged NOTIFY changed)
    // The Wi-Fi networks in reach: [{id, device (the link's name), ssid,
    // security (apSecurity(); iwd: "open", "wep", "wpa", "eap"), signal
    // (0…100, -1), frequency (MHz, 0), known (saved), connected, busy
    // ("", "connect", "disconnect", "forget")}]: connected, then known
    // ones, then by signal.
    Q_PROPERTY(QVariantList wifi READ wifi NOTIFY changed)
    Q_PROPERTY(bool scanning READ scanning NOTIFY changed)
    // The action going on ("connect", "disconnect", "forget",
    // "nameServers"), or "".
    Q_PROPERTY(QString busy READ busy NOTIFY changed)
    // {editable, reason (why not, if not), connection (the name of the one
    // they are for), servers (one's own; [] the network's)}.
    Q_PROPERTY(QVariantMap nameServers READ nameServers NOTIFY changed)
public:
    explicit Network(QObject *parent = nullptr);
    ~Network() override;

    // Tests: NetworkManager and iwd on this D-Bus address, the kernel's
    // view from `source` instead of readKernelNet(). Before start().
    void setBusAddress(const QString &address);
    void setKernelSource(std::function<KernelNet()> source);

    QString backend() const { return m_backend; }
    QString internet() const { return m_internet; }
    QString notice() const { return m_notice; }
    bool wifiOff() const { return m_wifiOff; }
    QVariantList links() const { return m_links; }
    QStringList dns() const { return m_dns; }
    bool wifiManaged() const { return m_wifiManaged; }
    QVariantList wifi() const { return m_wifi; }
    bool scanning() const { return m_scanning; }
    QString busy() const { return m_op.kind; }
    QVariantMap nameServers() const { return m_nameServers; }

    Q_INVOKABLE void start();
    Q_INVOKABLE void stop();
    // Reads it again now (also while stopped: tests).
    Q_INVOKABLE void refresh();

    Q_INVOKABLE void setWifiEnabled(bool on);
    // Looks for networks again.
    Q_INVOKABLE void scan();
    // To a network of `wifi` (its id) with the passphrase `pass`; a known
    // one with what is saved when `pass` is empty, else `pass` is saved
    // in its place (NetworkManager puts the old one back if it fails; iwd
    // cannot be told one, so the network is forgotten first). Returns why
    // `pass` cannot be one, or "" and the rest comes as finished().
    Q_INVOKABLE QString connectWifi(const QString &id, const QString &pass = QString());
    // To one that does not show its name; `pass` empty: an open one.
    Q_INVOKABLE QString connectHidden(const QString &ssid, const QString &pass = QString());
    Q_INVOKABLE void disconnectWifi(const QString &id);
    // Drops what is saved for it.
    Q_INVOKABLE void forgetWifi(const QString &id);
    // One's own name servers (parseNameServers()) for the connection of
    // `nameServers`; empty: the network's again. Returns why not, or "" and
    // the rest comes as finished("nameServers").
    Q_INVOKABLE QString setNameServers(const QString &text);

    // A friendlier line for a NetworkManager or iwd error (tests).
    static QString errorText(const QString &name, const QString &message);
    // Why NetworkManager gave up activating (Connection.Active's reason).
    static QString reasonText(uint reason);

Q_SIGNALS:
    void changed();
    // "passphrase": a connect to `ssid` ended for want of a passphrase
    // (right after its finished()): `again`, the one typed was not
    // accepted; else the saved one was not, or none was saved. Type it and
    // connect again.
    void request(const QString &kind, const QString &ssid, bool again);
    // An action ended: op "connect", "disconnect", "forget", "radio",
    // "scan" or "nameServers"; `error` is empty when it worked.
    void finished(const QString &op, const QString &ssid, const QString &error);

private:
    friend class NmSecretAgent;
    friend class IwdAgent;

    // path → interface → properties (ObjectManager.GetManagedObjects).
    using Objects = QMap<QString, QMap<QString, QVariantMap>>;
    // iwd's networks in reach of a station: (path, signal in 100 dBm).
    using Ordered = QList<std::pair<QString, int>>;

    struct WifiNet {
        QString id;
        QString device;       // the link's name
        QString devicePath;   // its object path
        QString ssid;
        QString security;
        QString apPath;       // NetworkManager: the strongest access point
        QStringList connPaths;   // NetworkManager: its saved connections
        QString knownPath;    // iwd: its KnownNetwork
        int signal = -1;
        int frequency = 0;
        bool known = false;
        bool connected = false;
    };
    // What a read found.
    struct View {
        QString backend;
        QString internet;
        QString notice;
        bool wifiOff = false;
        bool wifiManaged = false;
        bool scanning = false;
        QMap<QString, QVariantMap> managed;   // by link name
        QList<WifiNet> nets;
        QVariantMap nameServers;
    };
    // A saved NetworkManager connection, as far as the page needs it.
    struct NmConn {
        QString type;
        QString id;
        QByteArray ssid;
        QStringList servers;
    };
    // The action going on.
    struct Op {
        QString kind;
        QString id;
        QString ssid;
        int serial = 0;
        bool hidden = false;
        bool known = false;       // saved before
        QString typed;            // the passphrase typed for it
        bool typedGiven = false;  // handed to iwd's agent
        bool needPass = false;    // it failed for want of the right passphrase
        QString added;            // a connection NetworkManager added for it
        QString active;           // its active connection
        QString restorePath;      // a saved connection changed for it,
        QMap<QString, QVariantMap> restore;   // and what to put back
    };

    QDBusConnection bus() const;
    using Reply = std::function<void(const QDBusMessage &reply)>;
    void call(const QString &service, const QString &path, const QString &iface, const QString &method,
              const QVariantList &args, int timeoutMs, Reply done = {});
    void askNetworkManager(int gen);
    void askIwd(int gen);
    void iwdDetails(int gen, const Objects &objs);
    void fromNetworkManager(const Objects &objs);
    void fromIwd(const Objects &objs, const QMap<QString, QVariantMap> &diag, const QMap<QString, Ordered> &ordered);
    void fromKernel(const QString &notice = QString());
    // The kernel's links, with what the view says about each.
    void publish(const View &v);
    void republish() { publish(m_view); }
    const WifiNet *findNet(const QString &id) const;

    bool beginOp(const QString &kind, const QString &id, const QString &ssid);
    void endOp(int serial, const QString &error);
    void activating(int serial, const QDBusMessage &reply, bool added);
    void readNmConn(const QString &path);
    void changePassphrase(int serial, const WifiNet &n, const QVariantMap &security);
    void syncAgent();
    void unregisterAgent();
    bool fromDaemon(const QDBusMessage &msg, const QString &service) const;
    void nmAsks(const QDBusMessage &call, const QMap<QString, QVariantMap> &connection, const QString &setting,
                uint flags);
    void iwdAsks(const QDBusMessage &call, const QString &network);

private Q_SLOTS:
    void onActiveState(const QDBusMessage &msg);

private:
    QString m_address;
    QString m_busName;
    std::function<KernelNet()> m_kernelSource;
    QTimer *m_timer = nullptr;
    QTimer *m_opTimer = nullptr;
    int m_generation = 0;
    int m_serial = 0;
    bool m_started = false;
    bool m_signals = false;
    KernelNet m_kernel;
    View m_view;
    Objects m_nmObjects;   // the last read, for when a connection's settings come
    QMap<QString, NmConn> m_nmConns;   // settings path →
    QSet<QString> m_nmFetching;
    QMap<QString, std::pair<uint, uint>> m_activeSeen;   // before ActivateConnection answers
    QString m_dnsSettings;   // the connection one's own name servers go to
    QString m_dnsDevice;
    QStringList m_wifiDevices;   // object paths, for the radio and scans
    qint64 m_scanUntil = 0;
    QString m_agentFor;   // "nm", "iwd" or ""
    bool m_agentsExported = false;
    NmSecretAgent *m_nmAgent = nullptr;
    IwdAgent *m_iwdAgent = nullptr;
    Op m_op;

    QString m_backend;
    QString m_internet = QStringLiteral("unknown");
    QString m_notice;
    bool m_wifiOff = false;
    bool m_wifiManaged = false;
    bool m_scanning = false;
    QVariantList m_links;
    QVariantList m_wifi;
    QStringList m_dns;
    QVariantMap m_nameServers;
};

} // namespace tb
