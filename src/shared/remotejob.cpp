// SPDX-License-Identifier: EUPL-1.2
#include "shared/remotejob.h"

#include "core/process.h"

#include <QJsonArray>
#include <QJsonDocument>
#include <QJsonObject>
#include <QPointer>
#include <QProcess>
#include <QTimer>

#include <memory>

namespace tb {

void runRemoteJob(QObject *ctx, const QStringList &args, const QByteArray &input, int timeoutMs,
                  const std::function<void(const RemoteJobResult &)> &done)
{
    // Not ctx's child: a widget deletes its children while their signals
    // still reach it, and ~QProcess waits for the child and emits finished.
    auto *p = new QProcess;
    QObject::connect(ctx, &QObject::destroyed, p, [p] {
        p->disconnect();
        p->kill();
        p->deleteLater();
    });
    p->setProgram(selfExecutable());
    p->setArguments(QStringList{QStringLiteral("remote")} + args + QStringList{QStringLiteral("--json")});
    auto timedOut = std::make_shared<bool>(false);
    auto finished = std::make_shared<bool>(false);
    const auto finish = [p, done, timedOut, finished](const RemoteJobResult &r) {
        if (*finished)
            return;
        *finished = true;
        p->deleteLater();
        if (done)
            done(r);
    };
    QObject::connect(p, &QProcess::finished, ctx, [p, finish, timedOut](int code, QProcess::ExitStatus st) {
        RemoteJobResult r;
        r.exitCode = st == QProcess::NormalExit ? code : -1;
        const QByteArray out = p->readAllStandardOutput();
        const QByteArray err = p->readAllStandardError();
        if (*timedOut) {
            r.code = QStringLiteral("timeout");
            r.message = QObject::tr("The server did not answer in time.");
        } else if (r.exitCode == 0) {
            r.ok = true;
            const QJsonDocument d = QJsonDocument::fromJson(out);
            r.out = d.isArray() ? QJsonValue(d.array()) : QJsonValue(d.object());
        } else {
            const QJsonObject e = QJsonDocument::fromJson(err).object();
            r.code = e.value(QLatin1String("error")).toString();
            r.message = e.value(QLatin1String("message")).toString();
            if (r.message.isEmpty())
                r.message = QString::fromUtf8(err).trimmed();
            if (r.message.isEmpty())
                r.message = QObject::tr("trebucket remote %1 failed (exit %2).").arg(p->arguments().value(1)).arg(code);
            // `remote sync` reports on stdout as well.
            const QJsonDocument d = QJsonDocument::fromJson(out);
            if (d.isObject())
                r.out = d.object();
        }
        finish(r);
    });
    QObject::connect(p, &QProcess::errorOccurred, ctx, [p, finish](QProcess::ProcessError e) {
        if (e != QProcess::FailedToStart)
            return;
        RemoteJobResult r;
        r.code = QStringLiteral("start");
        r.message = p->errorString();
        finish(r);
    });
    if (timeoutMs > 0)
        QTimer::singleShot(timeoutMs, p, [p, timedOut] {
            if (p->state() != QProcess::NotRunning) {
                *timedOut = true;
                p->kill();
            }
        });
    p->start();
    if (!input.isEmpty())
        p->write(input);
    p->closeWriteChannel();
}

} // namespace tb
