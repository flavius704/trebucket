// SPDX-License-Identifier: EUPL-1.2
#pragma once

#include <QByteArray>
#include <QHash>
#include <QJsonObject>
#include <QList>
#include <QPair>
#include <QString>
#include <QUrlQuery>
#include <functional>
#include <memory>

class QNetworkAccessManager;

namespace tb {

// A blocking HTTP client for a `trebucket serve` (its /api/v1): each call
// spins an event loop until the answer is in. For the CLI, the `__remote`
// helper and background jobs; a window runs these in a child process.
class RemoteClient {
public:
    // `authorization`: a whole Authorization header value (bearer(), basic()).
    RemoteClient(const QString &baseUrl, const QByteArray &authorization);
    ~RemoteClient();
    static QByteArray bearer(const QString &token);
    static QByteArray basic(const QString &user, const QString &password);

    struct Reply {
        int status = 0;              // 0: no answer (network error)
        QByteArray body;
        QHash<QByteArray, QByteArray> headers;   // lower-case names
        QString networkError;
        bool ok() const { return status >= 200 && status < 300; }
        bool unreachable() const { return status == 0; }
        QJsonObject json() const;
        // The server's error message, or the network error.
        QString message() const;
    };
    using Headers = QList<QPair<QByteArray, QByteArray>>;

    // `path` is under /api/v1/.
    Reply request(const QByteArray &method, const QString &path, const QUrlQuery &query = {},
                  const QByteArray &body = {}, const Headers &headers = {});
    // The body read from a file (PUT of a save).
    Reply upload(const QByteArray &method, const QString &path, const QUrlQuery &query, const QString &file,
                 const Headers &headers = {});
    // GET into `dest` through dest.part, resumed with Range when the server
    // still has the same file; `progress` gets the bytes of this file so
    // far. The mtime is set from X-Trebucket-Mtime. `size` (if >= 0) must
    // match.
    Reply download(const QString &path, const QUrlQuery &query, const QString &dest, qint64 size,
                   const std::function<void(qint64)> &progress = {});

    // Inactivity timeout of one request.
    void setTimeout(int ms) { m_timeoutMs = ms; }

private:
    Reply run(const QByteArray &method, const QString &path, const QUrlQuery &query, const QByteArray &body,
              const QString &bodyFile, const Headers &headers, const QString &dest, qint64 resumeFrom,
              const std::function<void(qint64)> &progress, qint64 limit);

    QString m_base;
    QByteArray m_auth;
    int m_timeoutMs = 60000;
    std::unique_ptr<QNetworkAccessManager> m_nam;
};

} // namespace tb
