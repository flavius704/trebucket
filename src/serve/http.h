// SPDX-License-Identifier: EUPL-1.2
#pragma once

#include <QByteArray>
#include <QHash>
#include <QHostAddress>
#include <QJsonObject>
#include <QList>
#include <QObject>
#include <QPair>
#include <QString>
#include <QStringList>
#include <QUrlQuery>
#include <functional>

class QTcpServer;
class QTcpSocket;

namespace tb {

// A small HTTP/1.1 server for `trebucket serve`: one request per
// connection (Connection: close), no TLS (a reverse proxy in front does
// HTTPS), at most 256 connections (32 from one address), headers up to
// 16 KiB, bodies up to maxBody (or what the body
// limit callback allows for the request; bodies over 1 MiB are spooled to
// a temp file, bodyFile, instead of body). Responses may stream a file
// (HttpResponse::fromFile, with Range).
struct HttpRequest {
    QByteArray method;
    QByteArray target;                      // as sent: path and query
    QString path;                           // percent-decoded
    QUrlQuery query;
    QHash<QByteArray, QByteArray> headers;  // lower-case names; repeated ones joined with ", "
    QByteArray body;
    QString bodyFile;                       // a spooled body (empty: in body); gone after the response
    qint64 bodySize = 0;
    QHostAddress peer;                      // the TCP peer
    QHostAddress client;                    // the peer, or the client a trusted proxy names
    QByteArray header(const char *name) const { return headers.value(QByteArray(name)); }
};

struct HttpResponse {
    int status = 200;
    QByteArray contentType;
    QByteArray body;
    QList<QPair<QByteArray, QByteArray>> headers;
    // Streamed from a file instead of body: fileLength bytes from fileOffset.
    QString file;
    qint64 fileOffset = 0;
    qint64 fileLength = 0;
    static HttpResponse json(const QJsonObject &o, int status = 200);
    // A file, answering Range (one range, 206/416), If-Range and
    // If-None-Match with `etag`; HEAD gets the headers only.
    static HttpResponse fromFile(const HttpRequest &req, const QString &path, const QByteArray &contentType,
                                 const QByteArray &etag);
    // {"error": {"code": code, "message": message}}
    static HttpResponse error(int status, const QString &code, const QString &message);
    HttpResponse &header(const QByteArray &name, const QByteArray &value)
    {
        headers.append({name, value});
        return *this;
    }
};

class HttpServer : public QObject {
public:
    using Respond = std::function<void(const HttpResponse &)>;
    // Called once per complete request; `respond` once, now or later.
    using Handler = std::function<void(const HttpRequest &, const Respond &)>;

    explicit HttpServer(Handler handler, QObject *parent = nullptr);
    ~HttpServer() override;

    // "HOST:PORT", "[V6]:PORT" or "PORT" (on 127.0.0.1); HOST an address,
    // localhost or * (every address). Port 0 picks a free one.
    bool listen(const QString &listen, QString *err);
    void close();
    bool isListening() const;
    QString listenAddress() const;          // as bound, HOST:PORT

    // Addresses or CIDRs ("10.0.0.0/8", "::1") whose X-Forwarded-For is
    // believed: it is read right to left while the hop is a trusted proxy.
    // Without any, the TCP peer is the client.
    bool setTrustedProxies(const QStringList &proxies, QString *err);
    void setMaxBody(qint64 bytes) { m_maxBody = bytes; }
    // Per request (its headers parsed, no body yet): the largest body taken.
    void setBodyLimit(std::function<qint64(const HttpRequest &)> limit) { m_bodyLimit = std::move(limit); }
    // Where spooled bodies go (default: the temp dir).
    void setSpoolDir(const QString &dir);

    // Failed logins: after kMaxFailures from one client (an IPv6 client: its
    // /64) in kWindowSecs, that client is refused (429) until they age out. A
    // sign-in that works does not wipe the count: anyone with an account of
    // their own could otherwise guess at another's without end.
    static constexpr int kMaxFailures = 10;
    static constexpr int kWindowSecs = 600;
    bool throttled(const QHostAddress &client) const;
    void authFailed(const QHostAddress &client);

    // One line per answered request: client, method, target, status, bytes.
    void setAccessLog(std::function<void(const QString &)> log) { m_log = std::move(log); }

private:
    struct Conn;
    void onConnection();
    void onData(QTcpSocket *s);
    void send(QTcpSocket *s, const HttpRequest *req, const HttpResponse &r);
    void pump(QTcpSocket *s);
    void dispatch(QTcpSocket *s);
    QHostAddress clientOf(const QHostAddress &peer, const QByteArray &xff) const;
    bool trusted(const QHostAddress &a) const;

    Handler m_handler;
    QTcpServer *m_server = nullptr;
    QList<QPair<QHostAddress, int>> m_proxies;
    qint64 m_maxBody = 1 << 20;
    std::function<qint64(const HttpRequest &)> m_bodyLimit;
    QHash<QTcpSocket *, Conn *> m_conns;
    QString m_spoolDir;
    mutable QHash<QString, QList<qint64>> m_failures;   // client -> times (ms)
    std::function<void(const QString &)> m_log;
};

bool parseListen(const QString &listen, QHostAddress *addr, quint16 *port, QString *err);
// Addresses or CIDRs; out may be null (only checking).
bool parseTrustedProxies(const QStringList &proxies, QList<QPair<QHostAddress, int>> *out, QString *err);

// ::ffff:a.b.c.d as a.b.c.d.
QHostAddress plainAddress(const QHostAddress &a);

// Constant time in the content; the length of a key is not a secret.
bool sameSecret(const QByteArray &a, const QByteArray &b);

} // namespace tb
