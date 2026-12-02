// SPDX-License-Identifier: EUPL-1.2
#include "projectilehost.h"

#include "core/util.h"

#include <QDateTime>
#include <QEventLoop>
#include <QFile>
#include <QJsonDocument>
#include <QNetworkAccessManager>
#include <QNetworkReply>
#include <QNetworkRequest>
#include <QObject>
#include <QUrl>

#include <cerrno>
#include <cstdio>
#include <cstring>
#include <unistd.h>

namespace tb::cli {

using projectile::Answer;
using projectile::Prompt;

namespace {

constexpr int kStallMs = 60000;

void put(FILE *f, const QByteArray &b)
{
    fwrite(b.constData(), 1, size_t(b.size()), f);
    fflush(f);
}

// A line from stdin, without its end; nullopt at the end of input.
std::optional<QByteArray> readLine()
{
    QByteArray line;
    for (;;) {
        const int c = fgetc(stdin);
        if (c == EOF) {
            if (line.isEmpty())
                return std::nullopt;
            break;
        }
        if (c == '\n')
            break;
        line.append(char(c));
    }
    if (line.endsWith('\r'))
        line.chop(1);
    return line;
}

int percent(qint64 done, qint64 total) { return total > 0 ? int(done * 100 / total) : -1; }

QString networkError(QNetworkReply *r, const QUrl &url)
{
    const QString host = url.host();
    const int status = r->attribute(QNetworkRequest::HttpStatusCodeAttribute).toInt();
    if (status >= 400) {
        // GitHub says "out of requests" with these two; a plain status would mislead.
        if ((status == 403 || status == 429) && r->rawHeader("x-ratelimit-remaining") == "0") {
            const qint64 reset = r->rawHeader("x-ratelimit-reset").toLongLong();
            return reset > 0 ? QStringLiteral("GitHub's rate limit is used up until %1")
                                   .arg(QDateTime::fromSecsSinceEpoch(reset).toString(Qt::TextDate))
                             : QStringLiteral("GitHub's rate limit is used up");
        }
        return QStringLiteral("HTTP %1 %2").arg(status)
            .arg(r->attribute(QNetworkRequest::HttpReasonPhraseAttribute).toString());
    }
    switch (r->error()) {
    case QNetworkReply::HostNotFoundError:
        return QStringLiteral("cannot find the host %1").arg(host);
    case QNetworkReply::ConnectionRefusedError:
        return QStringLiteral("%1 refused the connection").arg(host);
    case QNetworkReply::RemoteHostClosedError:
        return QStringLiteral("%1 closed the connection").arg(host);
    case QNetworkReply::TimeoutError:
    case QNetworkReply::OperationCanceledError:
        return QStringLiteral("%1 timed out").arg(host);
    case QNetworkReply::SslHandshakeFailedError:
        return QStringLiteral("no secure connection to %1: %2").arg(host, r->errorString());
    case QNetworkReply::TooManyRedirectsError:
        return QStringLiteral("too many redirects from %1").arg(host);
    case QNetworkReply::InsecureRedirectError:
        return QStringLiteral("%1 redirected from https to http").arg(host);
    default:
        return r->errorString();
    }
}

} // namespace

bool NetFetcher::get(const QString &url, const QString &dest, qint64 maxSize,
                     const std::function<void(qint64, qint64)> &progress, QString *why)
{
    QFile out(dest);
    if (!out.open(QIODevice::WriteOnly | QIODevice::Truncate)) {
        *why = QStringLiteral("cannot write %1: %2").arg(dest, out.errorString());
        return false;
    }
    const QUrl target(url);
    QNetworkRequest req(target);
    req.setHeader(QNetworkRequest::UserAgentHeader, QStringLiteral("trebucket/" TREBUCKET_VERSION));
    req.setTransferTimeout(kStallMs);
    req.setAttribute(QNetworkRequest::RedirectPolicyAttribute, QNetworkRequest::NoLessSafeRedirectPolicy);
    if (target.host() == QLatin1String("api.github.com"))
        req.setRawHeader("Accept", "application/vnd.github+json");

    QNetworkAccessManager net;
    QNetworkReply *reply = net.get(req);
    reply->setParent(nullptr);
    const std::unique_ptr<QNetworkReply> own(reply);
    QEventLoop loop;
    QString failure;
    qint64 received = 0, total = -1;
    const auto stop = [&](const QString &m) {
        if (failure.isEmpty())
            failure = m;
        reply->abort();
    };
    const auto tooBig = [&] { stop(QStringLiteral("larger than the %1 byte limit").arg(maxSize)); };
    QObject::connect(reply, &QNetworkReply::metaDataChanged, &loop, [&] {
        const qint64 size = reply->header(QNetworkRequest::ContentLengthHeader).toLongLong();
        total = size > 0 ? size : -1;
        if (size > maxSize)
            tooBig();
    });
    QObject::connect(reply, &QIODevice::readyRead, &loop, [&] {
        const int status = reply->attribute(QNetworkRequest::HttpStatusCodeAttribute).toInt();
        if (status >= 300) {
            reply->readAll();        // a redirect's or an error's body
            return;
        }
        const QByteArray chunk = reply->readAll();
        received += chunk.size();
        if (received > maxSize) {
            tooBig();
            return;
        }
        if (out.write(chunk) != chunk.size()) {
            stop(QStringLiteral("cannot write %1: %2").arg(dest, out.errorString()));
            return;
        }
        if (progress)
            progress(received, total);
    });
    QObject::connect(reply, &QNetworkReply::finished, &loop, &QEventLoop::quit);
    if (!reply->isFinished())
        loop.exec();
    if (failure.isEmpty() && reply->error() != QNetworkReply::NoError)
        failure = networkError(reply, target);
    if (failure.isEmpty() && !out.flush())
        failure = QStringLiteral("cannot write %1: %2").arg(dest, out.errorString());
    if (failure.isEmpty() && total > 0 && received != total)
        failure = QStringLiteral("the download ended early, at %1 of %2 bytes").arg(received).arg(total);
    out.close();
    if (failure.isEmpty())
        return true;
    *why = failure;
    return false;
}

TerminalHost::TerminalHost()
    : m_interactive(::isatty(STDIN_FILENO)), m_showProgress(::isatty(STDERR_FILENO))
{
}

void TerminalHost::endProgress()
{
    if (m_open)
        put(stderr, "\n");
    m_open = false;
    m_pct = -1;
    m_what.clear();
}

void TerminalHost::say(const QString &line, bool)
{
    endProgress();
    put(stdout, line.toUtf8() + '\n');
}

void TerminalHost::progress(const QString &what, qint64 done, qint64 total)
{
    const int pct = percent(done, total);
    if (!m_showProgress) {
        // Into a file or a pipe: a line every tenth of something that takes
        // a while (5 s on), for a log to show it moves.
        if (what != m_plainWhat) {
            m_plainWhat = what;
            m_plainStep = -1;
            m_plainSince.start();
        }
        if (pct < 0 || pct / 10 == m_plainStep || m_plainSince.elapsed() < 5000)
            return;
        m_plainStep = pct / 10;
        put(stdout, QStringLiteral("%1 ... %2%\n").arg(what).arg(m_plainStep * 10).toUtf8());
        return;
    }
    if (pct < 0 || (what == m_what && pct == m_pct))
        return;
    if (what != m_what)
        endProgress();
    m_what = what;
    m_pct = pct;
    m_open = true;
    put(stderr, QStringLiteral("\r%1 ... %2%").arg(what).arg(pct).toUtf8());
}

Answer TerminalHost::ask(const Prompt &p)
{
    endProgress();
    if (!m_interactive)
        return Answer::Nobody;
    const QByteArray text = p.text.toUtf8() + (p.kind == Prompt::Question ? QByteArray(" (Y/N) ") : QByteArray(" "));
    for (;;) {
        put(stderr, text);
        const auto line = readLine();
        if (!line)
            return Answer::Nobody;
        const QByteArray l = line->trimmed().toUpper();
        if (l == "Y")
            return Answer::Yes;
        if (l == "N")
            return Answer::No;
    }
}

std::optional<QString> TerminalHost::askFile(const QString &text)
{
    endProgress();
    if (!m_interactive)
        return std::nullopt;
    put(stderr, text.toUtf8() + "\nPath (empty to cancel): ");
    const auto line = readLine();
    if (!line)
        return std::nullopt;
    return QString::fromUtf8(*line).trimmed();
}

std::optional<QString> TerminalHost::askDisc(const QString &text, const QList<projectile::DriveChoice> &drives,
                                             const QString &media)
{
    endProgress();
    if (!m_interactive)
        return std::nullopt;
    const QString what = media == QLatin1String("floppy") ? QStringLiteral("floppy disk") : QStringLiteral("disc");
    const QString image = media == QLatin1String("floppy") ? QStringLiteral("floppy image") : QStringLiteral("disc image");
    QByteArray t = text.toUtf8() + '\n';
    for (int i = 0; i < drives.size(); ++i)
        t += QStringLiteral("  %1) rip the %2 in %3\n     %4\n")
                 .arg(i + 1)
                 .arg(what, drives.at(i).name, drives.at(i).note)
                 .toUtf8();
    t += (drives.isEmpty() ? QStringLiteral("Path to a %1 (empty to cancel): ").arg(image)
                           : QStringLiteral("A drive's number, or the path to a %1 (empty to cancel): ").arg(image))
             .toUtf8();
    put(stderr, t);
    const auto line = readLine();
    if (!line)
        return std::nullopt;
    const QString a = QString::fromUtf8(*line).trimmed();
    bool ok;
    const int n = a.toInt(&ok);
    if (ok && n >= 1 && n <= drives.size())
        return drives.at(n - 1).device;
    return a;
}

void CollectingHost::say(const QString &line, bool)
{
    output.append(line);
}

static void emitEvent(const QJsonObject &o)
{
    put(stdout, QJsonDocument(o).toJson(QJsonDocument::Compact) + '\n');
}

void EventHost::say(const QString &line, bool fromScript)
{
    emitEvent({{QStringLiteral("event"), QStringLiteral("line")},
               {QStringLiteral("text"), line},
               {QStringLiteral("script"), fromScript}});
}

void EventHost::progress(const QString &what, qint64 done, qint64 total)
{
    const int pct = percent(done, total);
    if (what == m_what && pct == m_pct)
        return;
    m_what = what;
    m_pct = pct;
    emitEvent({{QStringLiteral("event"), QStringLiteral("progress")},
               {QStringLiteral("what"), what},
               {QStringLiteral("done"), double(done)},
               {QStringLiteral("total"), double(total)}});
}

QJsonObject EventHost::readReply()
{
    for (;;) {
        const auto line = readLine();
        if (!line)
            return {};
        const QJsonObject o = QJsonDocument::fromJson(*line).object();
        if (!o.isEmpty())
            return o;
    }
}

Answer EventHost::ask(const Prompt &p)
{
    QJsonObject o{{QStringLiteral("event"), QStringLiteral("ask")},
                  {QStringLiteral("kind"), p.kind == Prompt::Question   ? QStringLiteral("question")
                                           : p.kind == Prompt::Mismatch ? QStringLiteral("mismatch")
                                           : p.kind == Prompt::NoHash   ? QStringLiteral("nohash")
                                           : p.kind == Prompt::Library  ? QStringLiteral("library")
                                                                        : QStringLiteral("config")},
                  {QStringLiteral("text"), p.text}};
    if (p.kind != Prompt::Question)
        o.insert(QStringLiteral("received"), p.received);
    if (p.kind == Prompt::Mismatch || p.kind == Prompt::NoHash) {
        o.insert(QStringLiteral("file"), p.file);
        o.insert(QStringLiteral("known"), QJsonArray::fromStringList(p.known));
    }
    emitEvent(o);
    const QJsonValue a = readReply().value(QLatin1String("answer"));
    if (!a.isBool())
        return Answer::Nobody;
    return a.toBool() ? Answer::Yes : Answer::No;
}

std::optional<QString> EventHost::askFile(const QString &text)
{
    emitEvent({{QStringLiteral("event"), QStringLiteral("file")}, {QStringLiteral("text"), text}});
    const QJsonValue p = readReply().value(QLatin1String("path"));
    if (!p.isString())
        return std::nullopt;
    return p.toString();
}

std::optional<QString> EventHost::askDisc(const QString &text, const QList<projectile::DriveChoice> &drives,
                                          const QString &media)
{
    QJsonArray list;
    for (const projectile::DriveChoice &d : drives)
        list.append(QJsonObject{{QStringLiteral("device"), d.device}, {QStringLiteral("name"), d.name},
                                {QStringLiteral("note"), d.note}});
    emitEvent({{QStringLiteral("event"), QStringLiteral("disc")}, {QStringLiteral("text"), text},
               {QStringLiteral("drives"), list}, {QStringLiteral("media"), media}});
    const QJsonValue p = readReply().value(QLatin1String("path"));
    if (!p.isString())
        return std::nullopt;
    return p.toString();
}

std::optional<QString> EventHost::askFolder(const QString &text)
{
    emitEvent({{QStringLiteral("event"), QStringLiteral("folder")}, {QStringLiteral("text"), text}});
    const QJsonValue p = readReply().value(QLatin1String("path"));
    if (!p.isString())
        return std::nullopt;
    return p.toString();
}

void EventHost::end(const QJsonObject &report)
{
    emitEvent({{QStringLiteral("event"), QStringLiteral("end")}, {QStringLiteral("report"), report}});
}

} // namespace tb::cli
