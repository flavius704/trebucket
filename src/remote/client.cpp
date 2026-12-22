// SPDX-License-Identifier: EUPL-1.2
#include "remote/client.h"

#include "core/util.h"

#include <QEventLoop>
#include <QFile>
#include <QFileInfo>
#include <QJsonDocument>
#include <QNetworkAccessManager>
#include <QNetworkReply>
#include <QNetworkRequest>
#include <QUrl>

#include <fcntl.h>
#include <sys/stat.h>
#include <unistd.h>

namespace tb {

RemoteClient::RemoteClient(const QString &baseUrl, const QByteArray &authorization)
    : m_base(baseUrl.endsWith(QLatin1Char('/')) ? baseUrl.chopped(1) : baseUrl), m_auth(authorization),
      m_nam(std::make_unique<QNetworkAccessManager>())
{
}

RemoteClient::~RemoteClient() = default;

QByteArray RemoteClient::bearer(const QString &token) { return "Bearer " + token.toUtf8(); }

QByteArray RemoteClient::basic(const QString &user, const QString &password)
{
    return "Basic " + (user.toUtf8() + ':' + password.toUtf8()).toBase64();
}

QJsonObject RemoteClient::Reply::json() const { return QJsonDocument::fromJson(body).object(); }

QString RemoteClient::Reply::message() const
{
    if (status == 0)
        return networkError.isEmpty() ? QStringLiteral("no answer") : networkError;
    const QString m = json().value(QLatin1String("error")).toObject().value(QLatin1String("message")).toString();
    return m.isEmpty() ? QStringLiteral("HTTP %1").arg(status) : m;
}

RemoteClient::Reply RemoteClient::request(const QByteArray &method, const QString &path, const QUrlQuery &query,
                                          const QByteArray &body, const Headers &headers)
{
    return run(method, path, query, body, QString(), headers, QString(), 0, {}, -1);
}

RemoteClient::Reply RemoteClient::upload(const QByteArray &method, const QString &path, const QUrlQuery &query,
                                         const QString &file, const Headers &headers)
{
    return run(method, path, query, QByteArray(), file, headers, QString(), 0, {}, -1);
}

namespace {

// Answers kept in memory are JSON and small files.
constexpr qint64 kMaxBodyInMemory = qint64(256) << 20;

void setMtime(int fd, qint64 ms)
{
    const struct timespec times[2] = {{0, UTIME_OMIT}, {time_t(ms / 1000), long((ms % 1000) * 1000000)}};
    ::futimens(fd, times);
}

} // namespace

RemoteClient::Reply RemoteClient::download(const QString &path, const QUrlQuery &query, const QString &dest, qint64 size,
                                           const std::function<void(qint64)> &progress)
{
    const QString part = dest + QStringLiteral(".part");
    const QString tagFile = part + QStringLiteral(".tag");
    qint64 have = QFileInfo(part).size();
    QByteArray tag;
    {
        QFile t(tagFile);
        if (have > 0 && t.open(QIODevice::ReadOnly))
            tag = t.readAll().trimmed();
    }
    if (tag.isEmpty())
        have = 0;
    Headers h;
    if (have > 0) {
        h.append({"Range", "bytes=" + QByteArray::number(have) + '-'});
        h.append({"If-Range", tag});
    }
    QString e;
    if (!mkpath(QFileInfo(dest).absolutePath(), &e)) {
        Reply r;
        r.status = -1;
        r.networkError = e;
        return r;
    }
    Reply r = run("GET", path, query, QByteArray(), QString(), h, part, have, progress, size);
    const auto failed = [&](const QString &why) {
        r.status = -1;
        r.networkError = why;
        return r;
    };
    if (r.status == 0) {
        // Kept for a resume.
        if (const QByteArray t = r.headers.value("etag"); !t.isEmpty())
            atomicWrite(tagFile, t);
        return r;
    }
    QFile::remove(tagFile);
    if (!r.ok()) {
        QFile::remove(part);
        return r;
    }
    const qint64 got = QFileInfo(part).size();
    if (size >= 0 && got != size) {
        QFile::remove(part);
        return failed(QStringLiteral("%1: got %2 bytes, expected %3").arg(QFileInfo(dest).fileName()).arg(got).arg(size));
    }
    const int fd = ::open(enc(part).constData(), O_RDONLY | O_CLOEXEC);
    if (fd >= 0) {
        bool ok = false;
        const qint64 mtime = r.headers.value("x-trebucket-mtime").toLongLong(&ok);
        if (ok && mtime > 0)
            setMtime(fd, mtime);
        if (!syncAndClose(fd)) {
            const int e = errno;
            QFile::remove(part);
            return failed(QStringLiteral("cannot write %1: %2").arg(dest, dec(strerror(e))));
        }
    }
    if (::rename(enc(part).constData(), enc(dest).constData()) != 0)
        return failed(QStringLiteral("cannot write %1: %2").arg(dest, dec(strerror(errno))));
    return r;
}

RemoteClient::Reply RemoteClient::run(const QByteArray &method, const QString &path, const QUrlQuery &query,
                                      const QByteArray &body, const QString &bodyFile, const Headers &headers,
                                      const QString &dest, qint64 resumeFrom, const std::function<void(qint64)> &progress,
                                      qint64 limit)
{
    Reply out;
    QUrl url(m_base + QStringLiteral("/api/v1/") + path);
    if (!url.isValid() || (url.scheme() != QLatin1String("http") && url.scheme() != QLatin1String("https"))) {
        out.networkError = QStringLiteral("not an http(s) URL: %1").arg(m_base);
        return out;
    }
    if (!query.isEmpty())
        url.setQuery(query);
    QNetworkRequest req(url);
    req.setTransferTimeout(m_timeoutMs);
    // The Authorization header goes along on a redirect: never to another place.
    req.setAttribute(QNetworkRequest::RedirectPolicyAttribute, QNetworkRequest::SameOriginRedirectPolicy);
    req.setHeader(QNetworkRequest::UserAgentHeader, QStringLiteral("trebucket/" TREBUCKET_VERSION));
    if (!m_auth.isEmpty())
        req.setRawHeader("Authorization", m_auth);
    for (const auto &h : headers)
        req.setRawHeader(h.first, h.second);

    std::unique_ptr<QFile> upload;
    if (!bodyFile.isEmpty()) {
        upload = std::make_unique<QFile>(bodyFile);
        if (!upload->open(QIODevice::ReadOnly)) {
            out.status = -1;
            out.networkError = QStringLiteral("cannot read %1").arg(bodyFile);
            return out;
        }
        req.setHeader(QNetworkRequest::ContentTypeHeader, QStringLiteral("application/octet-stream"));
        req.setHeader(QNetworkRequest::ContentLengthHeader, upload->size());
    } else if (!body.isEmpty() || method == "POST" || method == "PUT") {
        req.setHeader(QNetworkRequest::ContentTypeHeader,
                      body.startsWith('{') ? QStringLiteral("application/json") : QStringLiteral("application/octet-stream"));
    }

    QNetworkReply *reply = upload ? m_nam->sendCustomRequest(req, method, upload.get())
                                  : m_nam->sendCustomRequest(req, method, body);
    std::unique_ptr<QFile> sink;
    bool sinkError = false;
    bool tooMuch = false;
    qint64 written = 0;
    QEventLoop loop;
    // A body kept in memory, or a download past the size the server promised.
    QObject::connect(reply, &QNetworkReply::downloadProgress, &loop, [&](qint64 received, qint64) {
        if (!sink && received > kMaxBodyInMemory) {
            tooMuch = true;
            reply->abort();
        }
    });
    if (!dest.isEmpty()) {
        QObject::connect(reply, &QNetworkReply::readyRead, &loop, [&] {
            const int st = reply->attribute(QNetworkRequest::HttpStatusCodeAttribute).toInt();
            if (st != 200 && st != 206) {
                return;   // an error body: read at the end
            }
            if (!sink) {
                sink = std::make_unique<QFile>(dest);
                const bool append = st == 206 && resumeFrom > 0;
                if (!sink->open(append ? QIODevice::Append : (QIODevice::WriteOnly | QIODevice::Truncate))) {
                    sinkError = true;
                    reply->abort();
                    return;
                }
                written = append ? resumeFrom : 0;
            }
            const QByteArray chunk = reply->readAll();
            if (limit >= 0 && written + chunk.size() > limit) {
                tooMuch = true;
                reply->abort();
                return;
            }
            if (sink->write(chunk) != chunk.size()) {
                sinkError = true;
                reply->abort();
                return;
            }
            written += chunk.size();
            if (progress)
                progress(written);
        });
    }
    QObject::connect(reply, &QNetworkReply::finished, &loop, &QEventLoop::quit);
    loop.exec();

    out.status = reply->attribute(QNetworkRequest::HttpStatusCodeAttribute).toInt();
    for (const auto &h : reply->rawHeaderPairs())
        out.headers.insert(h.first.toLower(), h.second);
    if (sink) {
        if (!sinkError) {
            // Whatever is left (readyRead may not have drained it).
            const QByteArray rest = reply->readAll();
            if (limit >= 0 && written + rest.size() > limit)
                tooMuch = true;
            else
                sinkError = sink->write(rest) != rest.size() || !sink->flush();
        }
        sink->close();
    } else {
        out.body = reply->readAll();
    }
    if (reply->error() != QNetworkReply::NoError && out.status == 0)
        out.networkError = reply->errorString();
    if (tooMuch) {
        out.status = -1;
        out.body.clear();
        out.networkError = QStringLiteral("the server sent more than expected");
    } else if (sinkError) {
        out.status = -1;
        out.networkError = QStringLiteral("cannot write %1").arg(dest);
    } else if (!dest.isEmpty() && out.status != 0 && reply->error() != QNetworkReply::NoError && out.ok()) {
        // Cut off mid-way: resumable.
        out.status = 0;
        out.networkError = reply->errorString();
    }
    delete reply;   // finished, and back out of the loop that ran it
    return out;
}

} // namespace tb
