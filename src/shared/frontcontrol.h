// SPDX-License-Identifier: EUPL-1.2
#pragma once

#include <QHash>
#include <QJsonObject>
#include <QList>
#include <QObject>
#include <QPointer>
#include <QString>

#include <functional>

class QLocalServer;
class QLocalSocket;
class QTimer;

namespace tb {

// runtimeDir()/front.sock: the front end in use (the kiosk or the window)
// takes requests there from `trebucket serve`, which is how Home Assistant
// launches, pauses, presses keys, sets the volume and so on. One front end
// holds it; another started later leaves it be.
QString frontSocketPath();

// The front end's side. A request is one JSON line ({"cmd": ...}); the
// answer is one line ({"ok": true, ...} or {"error", "message"}) and the
// connection closes. Two requests are built in:
//   state      {"ok": true, "state": {...}}
//   subscribe  the state as {"event": "state", "state": {...}}, then every
//              event (publish(), and the state again when it changes) as a
//              line of its own, for as long as the asker stays connected.
// The state is {"front": kind, "pid", ...what the state source gives}.
class FrontControl : public QObject {
    Q_OBJECT
public:
    using Reply = std::function<void(const QJsonObject &)>;
    using Handler = std::function<void(const QJsonObject &req, const Reply &reply)>;

    // `kind`: "kiosk" or "window". `path`: frontSocketPath() unless given.
    explicit FrontControl(const QString &kind, QObject *parent = nullptr, const QString &path = QString());
    ~FrontControl() override;

    bool listen(QString *err);
    bool isListening() const { return m_server != nullptr; }
    QString kind() const { return m_kind; }

    void on(const QString &cmd, Handler handler) { m_handlers.insert(cmd, std::move(handler)); }
    void setStateSource(std::function<QJsonObject()> source) { m_source = std::move(source); }
    QJsonObject state() const;
    // Something in the state changed: subscribers get it shortly (changes
    // close together are sent once).
    void stateChanged();
    // An event for the subscribers as it is.
    void publish(const QJsonObject &event);
    int subscribers() const { return int(m_subscribers.size()); }

private:
    void onConnection();
    void handle(QLocalSocket *sock, const QJsonObject &req);

    QString m_kind, m_path;
    QLocalServer *m_server = nullptr;
    QHash<QString, Handler> m_handlers;
    std::function<QJsonObject()> m_source;
    QList<QPointer<QLocalSocket>> m_subscribers;
    QTimer *m_coalesce = nullptr;
    QJsonObject m_sent;   // the state last sent
};

// `trebucket serve`'s side: requests to the front end, and a subscription
// kept open (tried again every few seconds while there is none) that
// relays its events.
class FrontClient : public QObject {
    Q_OBJECT
public:
    explicit FrontClient(QObject *parent = nullptr, const QString &path = QString());
    ~FrontClient() override;

    // Starts subscribing.
    void start();
    // A front end is there (subscribed), and its last state.
    bool connected() const { return !m_state.isEmpty(); }
    QJsonObject state() const { return m_state; }
    // One request; `done` gets the answer, or {"error": "no_frontend"}
    // when none takes it, or {"error": "timeout"}.
    void request(const QJsonObject &req, std::function<void(const QJsonObject &)> done, int timeoutMs = 15000);

Q_SIGNALS:
    // The front end's events; its state as {"event": "state", "state"}, and
    // {"event": "front", "front": null} when it went away.
    void event(const QJsonObject &event);

private:
    void subscribe();
    void lost();

    QString m_path;
    QLocalSocket *m_sub = nullptr;
    QByteArray m_buf;
    QJsonObject m_state;
    QTimer *m_retry = nullptr;
};

} // namespace tb
