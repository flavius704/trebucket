// SPDX-License-Identifier: EUPL-1.2
#include "shared/frontcontrol.h"

#include "core/util.h"

#include <QCoreApplication>
#include <QJsonDocument>
#include <QLocalServer>
#include <QLocalSocket>
#include <QTimer>

#include <memory>
#include <sys/un.h>

namespace tb {

namespace {

constexpr int kMaxLine = 65536;
constexpr int kMaxSubscribers = 16;
constexpr int kCoalesceMs = 150;
constexpr int kRetryMs = 3000;

void sendLine(QLocalSocket *s, const QJsonObject &o)
{
    s->write(QJsonDocument(o).toJson(QJsonDocument::Compact) + '\n');
    s->flush();
}

} // namespace

QString frontSocketPath() { return runtimeDir() + QStringLiteral("/front.sock"); }

// ---- the front end's side -----------------------------------------------------

FrontControl::FrontControl(const QString &kind, QObject *parent, const QString &path)
    : QObject(parent), m_kind(kind), m_path(path.isEmpty() ? frontSocketPath() : path)
{
    m_coalesce = new QTimer(this);
    m_coalesce->setSingleShot(true);
    m_coalesce->setInterval(kCoalesceMs);
    connect(m_coalesce, &QTimer::timeout, this, [this] {
        const QJsonObject st = state();
        if (st == m_sent)
            return;
        m_sent = st;
        publish({{QStringLiteral("event"), QStringLiteral("state")}, {QStringLiteral("state"), st}});
    });
}

FrontControl::~FrontControl()
{
    if (m_server)
        m_server->close();
}

bool FrontControl::listen(QString *err)
{
    if (!mkpath(runtimeDir(), err))
        return false;
    if (m_path.toLocal8Bit().size() >= qsizetype(sizeof(sockaddr_un::sun_path))) {
        if (err)
            *err = QStringLiteral("the socket path %1 is too long (shorten $XDG_RUNTIME_DIR)").arg(m_path);
        return false;
    }
    {
        QLocalSocket probe;
        probe.connectToServer(m_path);
        if (probe.waitForConnected(300)) {
            if (err)
                *err = QStringLiteral("another kiosk or window takes the requests from trebucket serve");
            return false;
        }
    }
    QLocalServer::removeServer(m_path);
    m_server = new QLocalServer(this);
    m_server->setSocketOptions(QLocalServer::UserAccessOption);
    if (!m_server->listen(m_path)) {
        if (err)
            *err = m_server->errorString();
        delete m_server;
        m_server = nullptr;
        return false;
    }
    connect(m_server, &QLocalServer::newConnection, this, &FrontControl::onConnection);
    m_sent = state();
    return true;
}

QJsonObject FrontControl::state() const
{
    QJsonObject st = m_source ? m_source() : QJsonObject();
    st.insert(QStringLiteral("front"), m_kind);
    st.insert(QStringLiteral("pid"), double(QCoreApplication::applicationPid()));
    return st;
}

void FrontControl::stateChanged()
{
    if (!m_subscribers.isEmpty() && !m_coalesce->isActive())
        m_coalesce->start();
}

void FrontControl::publish(const QJsonObject &event)
{
    m_subscribers.removeIf([](const QPointer<QLocalSocket> &s) { return !s; });
    for (const QPointer<QLocalSocket> &s : std::as_const(m_subscribers))
        sendLine(s, event);
}

void FrontControl::onConnection()
{
    while (QLocalSocket *sock = m_server->nextPendingConnection()) {
        connect(sock, &QLocalSocket::disconnected, sock, &QObject::deleteLater);
        auto buf = std::make_shared<QByteArray>();
        connect(sock, &QLocalSocket::readyRead, this, [this, sock, buf] {
            *buf += sock->readAll();
            const int nl = buf->indexOf('\n');
            if (nl < 0) {
                if (buf->size() > kMaxLine)
                    sock->abort();
                return;
            }
            const QJsonObject req = QJsonDocument::fromJson(buf->left(nl)).object();
            buf->clear();
            sock->disconnect(this);   // one request per connection
            handle(sock, req);
        });
    }
}

void FrontControl::handle(QLocalSocket *sock, const QJsonObject &req)
{
    const QString cmd = req.value(QLatin1String("cmd")).toString();
    if (cmd == QLatin1String("subscribe")) {
        m_subscribers.removeIf([](const QPointer<QLocalSocket> &s) { return !s; });
        if (m_subscribers.size() >= kMaxSubscribers) {
            sendLine(sock, {{QStringLiteral("error"), QStringLiteral("busy")},
                            {QStringLiteral("message"), QStringLiteral("too many subscribers")}});
            sock->disconnectFromServer();
            return;
        }
        m_sent = state();
        sendLine(sock, {{QStringLiteral("event"), QStringLiteral("state")}, {QStringLiteral("state"), m_sent}});
        m_subscribers.append(sock);
        // Whatever a subscriber sends later is not read; only its going.
        return;
    }
    const QPointer<QLocalSocket> s(sock);
    const Reply reply = [s](const QJsonObject &answer) {
        if (!s)
            return;   // the asker has gone
        sendLine(s, answer);
        s->disconnectFromServer();
    };
    if (cmd == QLatin1String("state")) {
        reply({{QStringLiteral("ok"), true}, {QStringLiteral("state"), state()}});
        return;
    }
    const auto it = m_handlers.constFind(cmd);
    if (it == m_handlers.constEnd()) {
        reply({{QStringLiteral("error"), QStringLiteral("usage")},
               {QStringLiteral("message"), QStringLiteral("unknown request '%1'").arg(cmd)}});
        return;
    }
    (*it)(req, reply);
    stateChanged();
}

// ---- serve's side ---------------------------------------------------------------

FrontClient::FrontClient(QObject *parent, const QString &path)
    : QObject(parent), m_path(path.isEmpty() ? frontSocketPath() : path)
{
    m_retry = new QTimer(this);
    m_retry->setSingleShot(true);
    m_retry->setInterval(kRetryMs);
    connect(m_retry, &QTimer::timeout, this, &FrontClient::subscribe);
}

FrontClient::~FrontClient()
{
    if (m_sub)
        m_sub->disconnect(this);
}

void FrontClient::start()
{
    if (!m_sub && !m_retry->isActive())
        subscribe();
}

void FrontClient::subscribe()
{
    m_sub = new QLocalSocket(this);
    m_buf.clear();
    connect(m_sub, &QLocalSocket::connected, this, [this] {
        sendLine(m_sub, {{QStringLiteral("cmd"), QStringLiteral("subscribe")}});
    });
    connect(m_sub, &QLocalSocket::readyRead, this, [this] {
        m_buf += m_sub->readAll();
        for (int nl; (nl = m_buf.indexOf('\n')) >= 0;) {
            const QJsonObject ev = QJsonDocument::fromJson(m_buf.left(nl)).object();
            m_buf.remove(0, nl + 1);
            if (ev.isEmpty())
                continue;
            if (ev.value(QLatin1String("event")).toString() == QLatin1String("state"))
                m_state = ev.value(QLatin1String("state")).toObject();
            Q_EMIT event(ev);
        }
        if (m_buf.size() > kMaxLine * 16)
            m_sub->abort();
    });
    connect(m_sub, &QLocalSocket::disconnected, this, &FrontClient::lost);
    // The error comes before the socket is unconnected: looked at after.
    connect(m_sub, &QLocalSocket::errorOccurred, this, [this, sub = m_sub](QLocalSocket::LocalSocketError) {
        QTimer::singleShot(0, this, [this, sub] {
            if (m_sub == sub && sub->state() == QLocalSocket::UnconnectedState)
                lost();
        });
    });
    m_sub->connectToServer(m_path);
}

void FrontClient::lost()
{
    if (!m_sub)
        return;
    QLocalSocket *old = std::exchange(m_sub, nullptr);
    old->disconnect(this);
    old->deleteLater();
    if (!m_state.isEmpty()) {
        m_state = QJsonObject();
        Q_EMIT event({{QStringLiteral("event"), QStringLiteral("front")}, {QStringLiteral("front"), QJsonValue::Null}});
    }
    m_retry->start();
}

void FrontClient::request(const QJsonObject &req, std::function<void(const QJsonObject &)> done, int timeoutMs)
{
    auto *sock = new QLocalSocket(this);
    auto finished = std::make_shared<bool>(false);
    auto buf = std::make_shared<QByteArray>();
    auto timer = new QTimer(sock);
    timer->setSingleShot(true);
    const auto finish = [sock, finished, done](const QJsonObject &answer) {
        if (std::exchange(*finished, true))
            return;
        sock->disconnect();
        sock->abort();
        sock->deleteLater();
        done(answer);
    };
    connect(timer, &QTimer::timeout, this, [finish] {
        finish({{QStringLiteral("error"), QStringLiteral("timeout")},
                {QStringLiteral("message"), QStringLiteral("the front end did not answer in time")}});
    });
    connect(sock, &QLocalSocket::connected, this, [sock, req] { sendLine(sock, req); });
    connect(sock, &QLocalSocket::readyRead, this, [sock, buf, finish] {
        *buf += sock->readAll();
        const int nl = buf->indexOf('\n');
        if (nl >= 0)
            finish(QJsonDocument::fromJson(buf->left(nl)).object());
        else if (buf->size() > kMaxLine)
            finish({{QStringLiteral("error"), QStringLiteral("bad_answer")},
                    {QStringLiteral("message"), QStringLiteral("the front end's answer is too long")}});
    });
    // The answer may come with the hang-up.
    const auto gone = [sock, buf, finish] {
        *buf += sock->readAll();
        if (const int nl = buf->indexOf('\n'); nl >= 0) {
            finish(QJsonDocument::fromJson(buf->left(nl)).object());
            return;
        }
        finish({{QStringLiteral("error"), QStringLiteral("no_frontend")},
                {QStringLiteral("message"), QStringLiteral("no kiosk or window is running here")}});
    };
    connect(sock, &QLocalSocket::disconnected, this, gone);
    connect(sock, &QLocalSocket::errorOccurred, this, [sock, gone](QLocalSocket::LocalSocketError) {
        QTimer::singleShot(0, sock, [sock, gone] {
            if (sock->state() == QLocalSocket::UnconnectedState)
                gone();
        });
    });
    timer->start(timeoutMs);
    sock->connectToServer(m_path);
}

} // namespace tb
