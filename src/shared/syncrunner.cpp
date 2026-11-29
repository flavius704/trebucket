// SPDX-License-Identifier: EUPL-1.2
#include "shared/syncrunner.h"

#include "core/process.h"
#include "core/remote.h"
#include "core/util.h"

#include <QJsonDocument>
#include <QJsonObject>
#include <QProcess>
#include <QThread>
#include <QTimer>

#include <memory>

namespace tb {

SyncRunner::SyncRunner(QObject *parent, int intervalMs) : QObject(parent), m_timer(new QTimer(this))
{
    m_timer->setInterval(intervalMs);
    connect(m_timer, &QTimer::timeout, this, &SyncRunner::run);
}

SyncRunner::~SyncRunner()
{
    if (m_remote) {
        // A sync of saves is safe to cut off: the server takes a file whole
        // or not at all, and what was not sent stays queued.
        m_remote->disconnect(this);
        m_remote->kill();
        m_remote->waitForFinished(2000);
    }
    if (m_thread && !m_thread->wait(10000))
        m_thread->setParent(nullptr);
}

void SyncRunner::start()
{
    m_timer->start();
    run();
}

void SyncRunner::pause() { m_timer->stop(); }

void SyncRunner::runRemote()
{
    if (m_remote || !remoteHasPending())
        return;
    auto *p = new QProcess(this);
    m_remote = p;
    p->setProgram(selfExecutable());
    p->setArguments({QStringLiteral("remote"), QStringLiteral("sync"), QStringLiteral("--json")});
    p->setProcessChannelMode(QProcess::SeparateChannels);
    p->setStandardInputFile(QProcess::nullDevice());
    connect(p, &QProcess::finished, this, [this, p] {
        const QJsonObject o = QJsonDocument::fromJson(p->readAllStandardOutput()).object();
        const bool pending = o.isEmpty() || o.value(QLatin1String("pending")).toBool();
        p->deleteLater();
        Q_EMIT remoteFinished(pending);
    });
    connect(p, &QProcess::errorOccurred, this, [p](QProcess::ProcessError e) {
        if (e == QProcess::FailedToStart)
            p->deleteLater();
    });
    p->start();
}

void SyncRunner::run()
{
    runRemote();
    if (!localCopyEnabled())
        return;
    if (m_thread) {
        m_again = true;
        return;
    }
    auto result = std::make_shared<SyncReport>();
    QThread *t = QThread::create([result] { *result = LocalCopy::sync(LocalCopy::Scope::Full); });
    m_thread = t;
    connect(t, &QThread::finished, this, [this, result] {
        m_thread = nullptr;
        Q_EMIT finished(*result);
        if (m_again) {
            m_again = false;
            run();
        }
    });
    connect(t, &QThread::finished, t, &QObject::deleteLater);
    t->start(QThread::LowPriority);
}

} // namespace tb
