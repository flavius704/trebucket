// SPDX-License-Identifier: EUPL-1.2
#pragma once

#include <QDBusConnection>
#include <QDBusMessage>
#include <QDBusObjectPath>
#include <QMap>
#include <QObject>
#include <QString>
#include <QVariantList>
#include <QVariantMap>

#include <functional>

class QDBusPendingCall;
class QDBusServiceWatcher;

namespace tb {

// org.freedesktop.DBus.ObjectManager.GetManagedObjects: a{oa{sa{sv}}}.
using BluezInterfaces = QMap<QString, QVariantMap>;
using BluezObjects = QMap<QDBusObjectPath, BluezInterfaces>;

class BluezAgent;

// The kiosk's Bluetooth page, as `kiosk.bluetooth`: BlueZ (org.bluez on
// the system bus) over D-Bus. One adapter, the first; its devices that
// have a name or are paired. Everything is asynchronous: an action's end
// comes as finished().
//
// Between start() and stop() (the page is open) it answers BlueZ's
// pairing questions for the pairings it starts itself (an agent on its
// own connection, never the default one: the desktop's agent keeps the
// rest), through request() and answer()/answerPin().
class Bluetooth : public QObject {
    Q_OBJECT
    // BlueZ runs and has an adapter.
    Q_PROPERTY(bool available READ available NOTIFY stateChanged)
    Q_PROPERTY(bool powered READ powered NOTIFY stateChanged)
    Q_PROPERTY(bool discovering READ discovering NOTIFY stateChanged)
    // [{path, address, name, icon, paired, connected, battery (-1: not
    // known), rssi (0: not seen), busy ("", "connect", "disconnect",
    // "pair", "forget")}], by name.
    Q_PROPERTY(QVariantList devices READ devices NOTIFY devicesChanged)
public:
    explicit Bluetooth(QObject *parent = nullptr);
    ~Bluetooth() override;

    // The bus BlueZ is on, if not the system bus (tests): a D-Bus address.
    // Before start().
    void setBusAddress(const QString &address);

    bool available() const { return m_available; }
    bool powered() const;
    bool discovering() const;
    QVariantList devices() const;

    // Reads what there is, follows its changes and takes the pairing
    // questions; stop() ends the search and the questions.
    Q_INVOKABLE void start();
    Q_INVOKABLE void stop();
    Q_INVOKABLE void setPowered(bool on);
    // Looks for devices nearby (BlueZ stops when this client goes).
    Q_INVOKABLE void setDiscovery(bool on);
    Q_INVOKABLE void connectDevice(const QString &path);
    Q_INVOKABLE void disconnectDevice(const QString &path);
    // Pairs, trusts (it may come back by itself) and connects.
    Q_INVOKABLE void pair(const QString &path);
    Q_INVOKABLE void cancelPairing(const QString &path);
    // Unpairs and drops it.
    Q_INVOKABLE void forget(const QString &path);
    // The answer to a "confirm" or "authorize" request.
    Q_INVOKABLE void answer(bool yes);
    // The answer to a "pin" or "passkey" request; empty: refused.
    Q_INVOKABLE void answerPin(const QString &pin);

    // A friendlier line for a BlueZ error (tests).
    static QString errorText(const QString &name, const QString &message);

Q_SIGNALS:
    void stateChanged();
    void devicesChanged();
    // BlueZ asks while pairing `name`:
    //   "confirm"   does the device show `value`? answer()
    //   "authorize" pair at all? answer()
    //   "display"   type `value` on the device (no answer; may come again
    //               as keys are typed there)
    //   "pin"       a PIN to type here, "passkey" the number the device
    //               shows: answerPin()
    //   "cancel"    BlueZ gave up waiting: close the question
    void request(const QString &kind, const QString &path, const QString &name, const QString &value);
    // An action ended: op "connect", "disconnect", "pair", "forget",
    // "power" or "discovery"; `error` is empty when it worked.
    void finished(const QString &op, const QString &path, const QString &name, const QString &error);
    // Pairing worked (before it connects): the pad-owner question needs
    // the address.
    void paired(const QString &path, const QString &address, const QString &icon);

private:
    friend class BluezAgent;

    QDBusConnection bus() const;
    void connectSignals();
    void refresh();
    void registerAgent();
    void unregisterAgent();
    // What a call's end gets: BlueZ's error name and errorText(), both
    // empty when it worked.
    using Done = std::function<void(const QString &errorName, const QString &error)>;
    // Calls `method` on `target`; without `done`, `device` stops being
    // busy and finished(op) says how it went.
    void call(const QString &op, const QString &device, const QString &target, const QString &iface,
              const QString &method, const QVariantList &args, int timeoutMs, Done done = {});
    void setBluezProperty(const QString &path, const QString &iface, const QString &name, const QVariant &value,
                          Done done);
    void discovery(bool on);
    void setBusy(const QString &path, const QString &busy);
    QString nameOf(const QString &path) const;
    void pickAdapter();
    // From the agent: BlueZ waits for an answer to `call`.
    void agentAsks(const QString &kind, const QDBusObjectPath &device, const QString &value,
                   const QDBusMessage &call);
    void agentShows(const QDBusObjectPath &device, const QString &value);
    void agentCancel();
    void agentReleased() { m_agentRegistered = false; }
    // The agent's calls come from BlueZ, or are refused.
    bool fromBluez(const QDBusMessage &msg) const { return !m_owner.isEmpty() && msg.service() == m_owner; }
    bool isPaired(const QString &path) const;
    void dropPending();

private Q_SLOTS:
    // D-Bus signals: the slot reads its arguments from the message.
    void onInterfacesAdded(const QDBusMessage &msg);
    void onInterfacesRemoved(const QDBusMessage &msg);
    void onPropertiesChanged(const QDBusMessage &msg);
    void onOwnerChanged(const QString &service, const QString &oldOwner, const QString &newOwner);

private:
    QString m_address;      // a test bus, or empty
    QString m_busName;
    bool m_signals = false;
    bool m_started = false;
    bool m_available = false;
    bool m_agentRegistered = false;
    bool m_wantDiscovery = false;
    QString m_adapter;      // its object path
    QString m_owner;        // BlueZ's unique bus name
    // path → interface → properties, as BlueZ has them.
    QMap<QString, BluezInterfaces> m_objects;
    QMap<QString, QString> m_busy;
    BluezAgent *m_agent = nullptr;
    QDBusServiceWatcher *m_watcher = nullptr;
    // The question BlueZ waits for an answer to.
    QDBusMessage m_pending;
    QString m_pendingKind;
    int m_generation = 0;   // refresh() replies that arrive late are dropped
};

} // namespace tb

Q_DECLARE_METATYPE(tb::BluezInterfaces)
Q_DECLARE_METATYPE(tb::BluezObjects)
