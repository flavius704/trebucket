// SPDX-License-Identifier: EUPL-1.2
#include "serve/http.h"

#include <QDateTime>
#include <QDir>
#include <QElapsedTimer>
#include <QFile>
#include <QFileInfo>
#include <QTemporaryFile>
#include <algorithm>
#include <memory>
#include <QJsonDocument>
#include <QPointer>
#include <QTcpServer>
#include <QTcpSocket>
#include <QTimer>
#include <QUrl>

#include <cstring>

namespace tb {

namespace {
constexpr qsizetype kMaxHeader = 16 * 1024;
constexpr int kMaxConns = 256;          // at once, in all
constexpr int kMaxConnsPerPeer = 32;    // from one address (a trusted proxy: no limit but kMaxConns)
constexpr int kMaxTrackedClients = 10000;

// Whom a failure or a connection is held against: an IPv6 client usually has
// a whole /64 to pick addresses from.
QString clientKey(const QHostAddress &a)
{
    if (a.protocol() != QAbstractSocket::IPv6Protocol)
        return a.toString();
    QIPv6Address b = a.toIPv6Address();
    std::memset(&b[8], 0, 8);
    return QHostAddress(b).toString();
}

// For the log: what a client sent, on one line and without terminal escapes.
QString forLog(const QByteArray &raw)
{
    QByteArray s = raw.left(200);
    for (char &c : s)
        if (uchar(c) < 0x20 || uchar(c) >= 0x7f)
            c = '?';
    return QString::fromLatin1(s);
}

const char *reason(int code)
{
    switch (code) {
    case 200: return "OK";
    case 202: return "Accepted";
    case 201: return "Created";
    case 204: return "No Content";
    case 206: return "Partial Content";
    case 304: return "Not Modified";
    case 400: return "Bad Request";
    case 401: return "Unauthorized";
    case 403: return "Forbidden";
    case 404: return "Not Found";
    case 405: return "Method Not Allowed";
    case 409: return "Conflict";
    case 411: return "Length Required";
    case 412: return "Precondition Failed";
    case 413: return "Content Too Large";
    case 416: return "Range Not Satisfiable";
    case 429: return "Too Many Requests";
    case 431: return "Request Header Fields Too Large";
    case 500: return "Internal Server Error";
    case 501: return "Not Implemented";
    case 503: return "Service Unavailable";
    default: return "Error";
    }
}
} // namespace

HttpResponse HttpResponse::json(const QJsonObject &o, int status)
{
    HttpResponse r;
    r.status = status;
    r.contentType = "application/json";
    r.body = QJsonDocument(o).toJson(QJsonDocument::Compact);
    return r;
}

HttpResponse HttpResponse::error(int status, const QString &code, const QString &message)
{
    return json(QJsonObject{{QStringLiteral("error"), QJsonObject{{QStringLiteral("code"), code},
                                                                  {QStringLiteral("message"), message}}}},
                status);
}

QHostAddress plainAddress(const QHostAddress &a)
{
    bool ok = false;
    const quint32 v4 = a.protocol() == QAbstractSocket::IPv6Protocol ? a.toIPv4Address(&ok) : 0;
    return ok ? QHostAddress(v4) : a;
}

bool sameSecret(const QByteArray &a, const QByteArray &b)
{
    if (a.size() != b.size() || a.isEmpty())
        return false;
    unsigned char diff = 0;
    for (qsizetype i = 0; i < a.size(); ++i)
        diff |= static_cast<unsigned char>(a[i] ^ b[i]);
    return diff == 0;
}

bool parseListen(const QString &listen, QHostAddress *addr, quint16 *port, QString *err)
{
    QString host = QStringLiteral("127.0.0.1"), p = listen.trimmed();
    if (p.startsWith(QLatin1Char('['))) {
        const int close = p.indexOf(QLatin1String("]:"));
        if (close < 0) {
            *err = QStringLiteral("bad listen address '%1' (use [V6]:PORT)").arg(listen);
            return false;
        }
        host = p.mid(1, close - 1);
        p = p.mid(close + 2);
    } else if (const int colon = p.lastIndexOf(QLatin1Char(':')); colon >= 0) {
        host = p.left(colon);
        p = p.mid(colon + 1);
    }
    bool ok = false;
    const uint n = p.toUInt(&ok);
    if (!ok || n > 65535) {
        *err = QStringLiteral("bad port in listen address '%1'").arg(listen);
        return false;
    }
    *port = quint16(n);
    if (host == QLatin1String("localhost"))
        *addr = QHostAddress(QHostAddress::LocalHost);
    else if (host == QLatin1String("*") || host.isEmpty())
        *addr = QHostAddress(QHostAddress::Any);
    else if (!addr->setAddress(host)) {
        *err = QStringLiteral("bad host in listen address '%1' (an IP address, localhost or *)").arg(listen);
        return false;
    }
    return true;
}

HttpServer::HttpServer(Handler handler, QObject *parent) : QObject(parent), m_handler(std::move(handler)) {}
HttpServer::~HttpServer()
{
    qDeleteAll(m_conns);
    m_conns.clear();
}

bool HttpServer::listen(const QString &listen, QString *err)
{
    close();
    QHostAddress addr;
    quint16 port = 0;
    if (!parseListen(listen, &addr, &port, err))
        return false;
    m_server = new QTcpServer(this);
    if (!m_server->listen(addr, port)) {
        *err = QStringLiteral("cannot listen on %1: %2").arg(listen, m_server->errorString());
        delete m_server;
        m_server = nullptr;
        return false;
    }
    QObject::connect(m_server, &QTcpServer::newConnection, this, [this] { onConnection(); });
    return true;
}

void HttpServer::close()
{
    if (m_server) {
        m_server->close();
        m_server->deleteLater();
        m_server = nullptr;
    }
}

bool HttpServer::isListening() const { return m_server && m_server->isListening(); }

QString HttpServer::listenAddress() const
{
    if (!isListening())
        return QString();
    const QHostAddress a = m_server->serverAddress();
    const QString host = a.protocol() == QAbstractSocket::IPv6Protocol && a != QHostAddress::AnyIPv6
                             ? QStringLiteral("[%1]").arg(a.toString())
                         : a == QHostAddress::Any || a == QHostAddress::AnyIPv6 ? QStringLiteral("*")
                                                                                : a.toString();
    return QStringLiteral("%1:%2").arg(host).arg(m_server->serverPort());
}

bool parseTrustedProxies(const QStringList &proxies, QList<QPair<QHostAddress, int>> *out, QString *err)
{
    QList<QPair<QHostAddress, int>> parsed;
    for (const QString &raw : proxies) {
        const QString p = raw.trimmed();
        if (p.isEmpty())
            continue;
        QPair<QHostAddress, int> net;
        if (p.contains(QLatin1Char('/'))) {
            net = QHostAddress::parseSubnet(p);
        } else {
            QHostAddress a;
            if (a.setAddress(p))
                net = {a, a.protocol() == QAbstractSocket::IPv4Protocol ? 32 : 128};
        }
        if (net.first.isNull()) {
            *err = QStringLiteral("bad trusted proxy '%1' (an address or a CIDR such as 10.0.0.0/8)").arg(p);
            return false;
        }
        parsed.append(net);
    }
    if (out)
        *out = parsed;
    return true;
}

bool HttpServer::setTrustedProxies(const QStringList &proxies, QString *err)
{
    QList<QPair<QHostAddress, int>> parsed;
    if (!parseTrustedProxies(proxies, &parsed, err))
        return false;
    m_proxies = parsed;
    return true;
}

bool HttpServer::trusted(const QHostAddress &a) const
{
    for (const auto &net : m_proxies)
        if (a.isInSubnet(net))
            return true;
    return false;
}

QHostAddress HttpServer::clientOf(const QHostAddress &peer, const QByteArray &xff) const
{
    QHostAddress client = plainAddress(peer);
    if (xff.isEmpty() || !trusted(client))
        return client;
    const QList<QByteArray> hops = xff.split(',');
    for (qsizetype i = hops.size() - 1; i >= 0 && trusted(client); --i) {
        QHostAddress next;
        QByteArray h = hops[i].trimmed();
        if (h.startsWith('[') && h.contains(']'))
            h = h.mid(1, h.indexOf(']') - 1);
        if (!next.setAddress(QString::fromLatin1(h)))
            break;   // garbage from somewhere: the last good hop is the client
        client = plainAddress(next);
    }
    return client;
}

bool HttpServer::throttled(const QHostAddress &client) const
{
    auto it = m_failures.find(clientKey(client));
    if (it == m_failures.end())
        return false;
    const qint64 cut = QDateTime::currentMSecsSinceEpoch() - qint64(kWindowSecs) * 1000;
    it->erase(std::remove_if(it->begin(), it->end(), [cut](qint64 t) { return t < cut; }), it->end());
    if (it->isEmpty()) {
        m_failures.erase(it);
        return false;
    }
    return it->size() >= kMaxFailures;
}

void HttpServer::authFailed(const QHostAddress &client)
{
    const qint64 now = QDateTime::currentMSecsSinceEpoch();
    if (m_failures.size() >= kMaxTrackedClients) {
        // A flood of addresses. The ones that failed longest ago go, not
        // everybody: that would hand an attacker a fresh count for the price
        // of a few thousand requests.
        QList<QPair<qint64, QString>> byAge;
        byAge.reserve(m_failures.size());
        for (auto it = m_failures.cbegin(); it != m_failures.cend(); ++it)
            byAge.append({it->isEmpty() ? 0 : it->last(), it.key()});
        std::sort(byAge.begin(), byAge.end());
        for (qsizetype i = 0; i < byAge.size() / 2; ++i)
            m_failures.remove(byAge[i].second);
    }
    m_failures[clientKey(client)].append(now);
}

struct HttpServer::Conn {
    QByteArray buf;
    bool haveHeaders = false;
    HttpRequest req;
    qint64 len = 0;                         // body length
    std::shared_ptr<QTemporaryFile> spool;  // a body over kMemBody
    qint64 spooled = 0;                     // written to it so far
    bool busy = false;                      // with the handler
    bool done = false;                      // answered
    std::unique_ptr<QFile> out;             // a file being sent
    qint64 remaining = 0;
    QTimer *idle = nullptr;
    QString peerKey;                        // clientKey() of the TCP peer
    QElapsedTimer age;
};

namespace {
constexpr qint64 kMemBody = 1 << 20;
constexpr qint64 kChunk = 64 * 1024;
constexpr int kIdleMs = 30000;
// Headers and a body kept in memory must arrive within this, however steadily
// they drip in. (A spooled body comes from a signed-in client and may well
// take longer; the idle timer and the connection limits watch those.)
constexpr qint64 kRequestMs = 120000;
} // namespace

void HttpServer::setSpoolDir(const QString &dir) { m_spoolDir = dir; }

void HttpServer::onConnection()
{
    while (QTcpSocket *s = m_server->nextPendingConnection()) {
        const QHostAddress peer = plainAddress(s->peerAddress());
        const QString key = clientKey(peer);
        int same = 0;
        for (const Conn *o : std::as_const(m_conns))
            same += o->peerKey == key;
        QObject::connect(s, &QTcpSocket::disconnected, s, &QObject::deleteLater);
        if (m_conns.size() >= kMaxConns || (same >= kMaxConnsPerPeer && !trusted(peer))) {
            s->write("HTTP/1.1 503 Service Unavailable\r\nContent-Length: 0\r\nConnection: close\r\nRetry-After: 5\r\n\r\n");
            s->disconnectFromHost();
            // Not read from or tracked: it must not outlive a stalled client.
            QTimer::singleShot(5000, s, [s] { s->abort(); });
            continue;
        }
        auto *c = new Conn;
        c->peerKey = key;
        c->age.start();
        m_conns.insert(s, c);
        // A client that sends nothing (or takes nothing) for a while is
        // dropped; a request being answered (a long verify) is not.
        c->idle = new QTimer(s);
        c->idle->setSingleShot(true);
        c->idle->setInterval(kIdleMs);
        QObject::connect(c->idle, &QTimer::timeout, s, [this, s] {
            Conn *c = m_conns.value(s);
            if (c && !c->busy)
                s->abort();
        });
        c->idle->start();
        QObject::connect(s, &QObject::destroyed, this, [this, s] { delete m_conns.take(s); });
        QObject::connect(s, &QTcpSocket::readyRead, this, [this, s] { onData(s); });
        QObject::connect(s, &QTcpSocket::bytesWritten, this, [this, s] { pump(s); });
    }
}

void HttpServer::send(QTcpSocket *s, const HttpRequest *req, const HttpResponse &r)
{
    Conn *c = m_conns.value(s);
    if (!c || c->done)
        return;
    c->done = true;
    c->busy = false;
    c->idle->start();   // from here on a client that takes nothing is dropped
    const bool head = req && req->method == "HEAD";
    std::unique_ptr<QFile> file;
    qint64 length = r.body.size();
    HttpResponse resp = r;
    if (!r.file.isEmpty()) {
        file = std::make_unique<QFile>(r.file);
        if (!file->open(QIODevice::ReadOnly) || (r.fileOffset > 0 && !file->seek(r.fileOffset))) {
            file.reset();
            resp = HttpResponse::error(500, QStringLiteral("read_error"), QStringLiteral("cannot read the file"));
            length = resp.body.size();
        } else {
            length = r.fileLength;
        }
    }
    QByteArray out = "HTTP/1.1 " + QByteArray::number(resp.status) + ' ' + reason(resp.status) + "\r\n";
    if (!resp.contentType.isEmpty())
        out += "Content-Type: " + resp.contentType + "\r\n";
    if (resp.status != 304)
        out += "Content-Length: " + QByteArray::number(length) + "\r\n";
    // Clients are not browsers, but a browser may be pointed at this: an SVG
    // cover must not get to run as a page of this origin.
    out += "Connection: close\r\nX-Content-Type-Options: nosniff\r\n"
           "Content-Security-Policy: default-src 'none'; style-src 'unsafe-inline'; sandbox\r\n";
    bool cache = false;
    for (const auto &h : resp.headers) {
        out += h.first + ": " + h.second + "\r\n";
        cache = cache || h.first.compare("Cache-Control", Qt::CaseInsensitive) == 0;
    }
    if (!cache)
        out += "Cache-Control: no-store\r\n";
    out += "\r\n";
    if (!head && !file)
        out += resp.body;
    s->write(out);
    if (file && !head && length > 0) {
        c->out = std::move(file);
        c->remaining = length;
        pump(s);
    } else {
        s->disconnectFromHost();
    }
    c->spool.reset();
    if (m_log) {
        const QString who = req ? req->client.toString() : plainAddress(s->peerAddress()).toString();
        m_log(QStringLiteral("%1 \"%2 %3\" %4 %5")
                  .arg(who, req ? forLog(req->method) : QStringLiteral("-"), req ? forLog(req->target) : QStringLiteral("-"))
                  .arg(resp.status)
                  .arg(head ? 0 : length));
    }
}

void HttpServer::pump(QTcpSocket *s)
{
    Conn *c = m_conns.value(s);
    if (!c || !c->out)
        return;
    c->idle->start();
    while (c->remaining > 0 && s->bytesToWrite() < 4 * kChunk) {
        const QByteArray chunk = c->out->read(std::min(kChunk, c->remaining));
        if (chunk.isEmpty()) {   // the file shrank or cannot be read: the length was a lie
            c->out.reset();
            s->abort();
            return;
        }
        c->remaining -= chunk.size();
        s->write(chunk);
    }
    if (c->remaining == 0) {
        c->out.reset();
        s->disconnectFromHost();
    }
}

void HttpServer::onData(QTcpSocket *s)
{
    Conn *c = m_conns.value(s);
    if (!c)
        return;
    if (c->busy || c->done) {
        s->readAll();
        return;
    }
    if (!c->spool && c->age.hasExpired(kRequestMs)) {
        s->abort();
        return;
    }
    c->idle->start();
    const QByteArray data = s->readAll();
    if (c->haveHeaders) {
        if (c->spool) {
            const QByteArray part = data.left(c->len - c->spooled);
            c->spooled += part.size();
            if (c->spool->write(part) != part.size()) {
                send(s, &c->req, HttpResponse::error(500, QStringLiteral("spool_error"), QStringLiteral("cannot store the request body")));
                return;
            }
        } else {
            c->buf += data;
        }
        dispatch(s);
        return;
    }
    c->buf += data;
    const QByteArray &buf = c->buf;
    const qsizetype headerEnd = buf.indexOf("\r\n\r\n");
    if (headerEnd < 0) {
        if (buf.size() > kMaxHeader)
            send(s, nullptr, HttpResponse::error(431, QStringLiteral("headers_too_large"), QStringLiteral("headers too large")));
        return;
    }
    if (headerEnd > kMaxHeader) {
        send(s, nullptr, HttpResponse::error(431, QStringLiteral("headers_too_large"), QStringLiteral("headers too large")));
        return;
    }
    HttpRequest &req = c->req;
    const QList<QByteArray> lines = buf.left(headerEnd).split('\n');
    const QList<QByteArray> line = lines.value(0).trimmed().split(' ');
    req.method = line.value(0);
    req.target = line.value(1);
    for (int i = 1; i < lines.size(); ++i) {
        const qsizetype colon = lines[i].indexOf(':');
        if (colon <= 0)
            continue;
        const QByteArray name = lines[i].left(colon).trimmed().toLower(), value = lines[i].mid(colon + 1).trimmed();
        auto it = req.headers.find(name);
        if (it == req.headers.end())
            req.headers.insert(name, value);
        else
            *it += ", " + value;
    }
    req.peer = plainAddress(s->peerAddress());
    req.client = clientOf(req.peer, req.header("x-forwarded-for"));
    if (line.size() != 3 || !line[2].startsWith("HTTP/1.") || !req.target.startsWith('/')) {
        send(s, &req, HttpResponse::error(400, QStringLiteral("bad_request"), QStringLiteral("bad request line")));
        return;
    }
    const qsizetype q = req.target.indexOf('?');
    req.path = QUrl::fromPercentEncoding(q < 0 ? req.target : req.target.left(q));
    if (q >= 0)
        req.query.setQuery(QString::fromUtf8(req.target.mid(q + 1)));
    if (req.headers.contains("transfer-encoding")) {
        send(s, &req, HttpResponse::error(411, QStringLiteral("length_required"), QStringLiteral("send a Content-Length")));
        return;
    }
    if (req.headers.contains("content-length")) {
        bool ok = false;
        c->len = req.header("content-length").toLongLong(&ok);
        if (!ok || c->len < 0) {
            send(s, &req, HttpResponse::error(400, QStringLiteral("bad_request"), QStringLiteral("bad Content-Length")));
            return;
        }
        const qint64 limit = m_bodyLimit ? m_bodyLimit(req) : m_maxBody;
        if (c->len > std::max(limit, qint64(0))) {
            send(s, &req, HttpResponse::error(413, QStringLiteral("too_large"), QStringLiteral("request body too large")));
            return;
        }
    }
    c->haveHeaders = true;
    QByteArray rest = buf.mid(headerEnd + 4);
    if (c->len > kMemBody) {
        const QString dir = m_spoolDir.isEmpty() ? QDir::tempPath() : m_spoolDir;
        QDir().mkpath(dir);
        c->spool = std::make_shared<QTemporaryFile>(dir + QStringLiteral("/upload-XXXXXX"));
        const QByteArray part = rest.left(c->len);
        c->spooled = part.size();
        if (!c->spool->open() || c->spool->write(part) != part.size()) {
            send(s, &req, HttpResponse::error(500, QStringLiteral("spool_error"), QStringLiteral("cannot store the request body")));
            return;
        }
        c->buf.clear();
    } else {
        c->buf = rest;
    }
    dispatch(s);
}

void HttpServer::dispatch(QTcpSocket *s)
{
    Conn *c = m_conns.value(s);
    const qint64 have = c->spool ? c->spooled : c->buf.size();
    if (have < c->len)
        return;
    if (c->spool) {
        // A full disk may show only now, when the rest is written out.
        if (!c->spool->flush() || c->spool->size() != c->len) {
            send(s, &c->req, HttpResponse::error(500, QStringLiteral("spool_error"), QStringLiteral("cannot store the request body")));
            return;
        }
        c->req.bodyFile = c->spool->fileName();
    } else {
        c->req.body = c->buf.left(c->len);
    }
    c->req.bodySize = c->len;
    c->buf.clear();
    c->busy = true;
    QPointer<QTcpSocket> ps(s);
    QPointer<HttpServer> self(this);
    auto shared = std::make_shared<HttpRequest>(c->req);
    auto spool = c->spool;   // kept until the response
    m_handler(*shared, [ps, self, shared, spool](const HttpResponse &r) {
        if (ps && self)
            self->send(ps, shared.get(), r);
    });
}

HttpResponse HttpResponse::fromFile(const HttpRequest &req, const QString &path, const QByteArray &contentType,
                                    const QByteArray &etag)
{
    const QFileInfo fi(path);
    if (!fi.isFile())
        return error(404, QStringLiteral("not_found"), QStringLiteral("no such file"));
    HttpResponse r;
    r.contentType = contentType.isEmpty() ? QByteArray("application/octet-stream") : contentType;
    r.header("Accept-Ranges", "bytes");
    r.header("Cache-Control", "private, no-cache");
    if (!etag.isEmpty())
        r.header("ETag", etag);
    if (!etag.isEmpty() && req.header("if-none-match") == etag) {
        r.status = 304;
        r.contentType.clear();
        return r;
    }
    const qint64 size = fi.size();
    r.file = path;
    r.fileLength = size;
    const QByteArray range = req.header("range").trimmed();
    const QByteArray ifRange = req.header("if-range");
    if (range.isEmpty() || (!ifRange.isEmpty() && ifRange != etag) || !range.startsWith("bytes="))
        return r;
    const QByteArray spec = range.mid(6).trimmed();
    if (spec.contains(','))   // several ranges: the whole file is a valid answer
        return r;
    const qsizetype dash = spec.indexOf('-');
    bool okA = true, okB = true;
    const QByteArray a = spec.left(dash).trimmed(), b = dash < 0 ? QByteArray() : spec.mid(dash + 1).trimmed();
    qint64 from = 0, to = size - 1;
    if (dash < 0 || (a.isEmpty() && b.isEmpty()))
        return r;
    if (a.isEmpty()) {
        const qint64 n = b.toLongLong(&okB);
        if (!okB || n < 0)
            return r;
        from = n >= size ? 0 : size - n;
    } else {
        from = a.toLongLong(&okA);
        if (!b.isEmpty())
            to = std::min(b.toLongLong(&okB), size - 1);
    }
    if (!okA || !okB)
        return r;
    if (from >= size || from > to || size == 0) {
        HttpResponse e = error(416, QStringLiteral("bad_range"), QStringLiteral("range not satisfiable"));
        e.header("Content-Range", "bytes */" + QByteArray::number(size));
        return e;
    }
    r.status = 206;
    r.fileOffset = from;
    r.fileLength = to - from + 1;
    r.header("Content-Range", "bytes " + QByteArray::number(from) + '-' + QByteArray::number(to) + '/' + QByteArray::number(size));
    return r;
}

} // namespace tb
