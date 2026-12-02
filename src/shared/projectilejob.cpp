// SPDX-License-Identifier: EUPL-1.2
#include "shared/projectilejob.h"

#include "core/process.h"

#include <QDir>
#include <QFileInfo>
#include <QJsonArray>
#include <QJsonDocument>
#include <QProcess>

namespace tb {

ProjectileJob::ProjectileJob(QObject *parent) : QObject(parent), m_program(selfExecutable()) {}

ProjectileJob::~ProjectileJob()
{
    if (!m_process)
        return;
    // ~QProcess waits for the child and emits finished; nobody is left to hear it.
    m_process->disconnect();
    m_process->kill();
    m_process->waitForFinished(2000);
    delete m_process;
}

bool ProjectileJob::running() const { return m_process && m_process->state() != QProcess::NotRunning; }

void ProjectileJob::inspect(const QString &file)
{
    auto *p = new QProcess(this);
    p->setProgram(m_program);
    p->setArguments({QStringLiteral("projectile"), QStringLiteral("inspect"), file, QStringLiteral("--json")});
    connect(p, &QProcess::finished, this, [this, p](int code, QProcess::ExitStatus st) {
        const QByteArray out = p->readAllStandardOutput();
        const QByteArray err = p->readAllStandardError();
        p->deleteLater();
        const QJsonObject o = QJsonDocument::fromJson(out).object();
        if (st == QProcess::NormalExit && code == 0 && !o.isEmpty()) {
            Q_EMIT inspected(o, QString());
            return;
        }
        QString why = QJsonDocument::fromJson(err).object().value(QLatin1String("message")).toString();
        if (why.isEmpty())
            why = QString::fromUtf8(err).trimmed();
        if (why.isEmpty())
            why = tr("The projectile could not be read.");
        Q_EMIT inspected({}, why);
    });
    connect(p, &QProcess::errorOccurred, this, [this, p](QProcess::ProcessError e) {
        if (e != QProcess::FailedToStart)
            return;
        p->deleteLater();
        Q_EMIT inspected({}, p->errorString());
    });
    p->start();
}

void ProjectileJob::start(const QString &file, const QString &collection, bool network)
{
    if (m_process)
        return;
    m_buffer.clear();
    m_report = {};
    m_cancelled = false;
    m_ended = false;
    m_process = new QProcess;
    m_process->setProgram(m_program);
    QStringList args{QStringLiteral("projectile"), QStringLiteral("apply"), file, QStringLiteral("--into"), collection,
                     QStringLiteral("--from"), QFileInfo(file).absolutePath(), QStringLiteral("--events")};
    if (network)
        args << QStringLiteral("--fetch");
    m_process->setArguments(args);
    // What the run prints outside the events (a usage error) comes out of
    // stderr; keep it to show.
    m_process->setProcessChannelMode(QProcess::SeparateChannels);
    connect(m_process, &QProcess::readyReadStandardOutput, this, &ProjectileJob::readEvents);
    connect(m_process, &QProcess::finished, this, [this](int code, QProcess::ExitStatus st) {
        finishRun(code, st != QProcess::NormalExit);
    });
    connect(m_process, &QProcess::errorOccurred, this, [this](QProcess::ProcessError e) {
        if (e == QProcess::FailedToStart)
            finishRun(-1, true);
    });
    m_process->start();
}

void ProjectileJob::reply(const QJsonObject &o)
{
    if (running())
        m_process->write(QJsonDocument(o).toJson(QJsonDocument::Compact) + '\n');
}

void ProjectileJob::answer(bool yes) { reply({{QStringLiteral("answer"), yes}}); }

void ProjectileJob::answerFile(const QString &path) { reply({{QStringLiteral("path"), path}}); }

void ProjectileJob::cancel()
{
    if (!running())
        return;
    m_cancelled = true;
    m_process->kill();
}

void ProjectileJob::readEvents()
{
    m_buffer += m_process->readAllStandardOutput();
    for (;;) {
        const qsizetype nl = m_buffer.indexOf('\n');
        if (nl < 0)
            return;
        const QByteArray l = m_buffer.left(nl);
        m_buffer.remove(0, nl + 1);
        const QJsonObject o = QJsonDocument::fromJson(l).object();
        if (!o.isEmpty())
            handle(o);
        // A slot may have cancelled, or a nested dialog's event loop may have
        // let the process end under us.
        if (!m_process)
            return;
    }
}

void ProjectileJob::handle(const QJsonObject &e)
{
    const QString ev = e.value(QLatin1String("event")).toString();
    if (ev == QLatin1String("line"))
        Q_EMIT line(e.value(QLatin1String("text")).toString(), e.value(QLatin1String("script")).toBool());
    else if (ev == QLatin1String("progress"))
        Q_EMIT progress(e.value(QLatin1String("what")).toString(), qint64(e.value(QLatin1String("done")).toDouble()),
                        qint64(e.value(QLatin1String("total")).toDouble()));
    else if (ev == QLatin1String("ask"))
        Q_EMIT asked(e.value(QLatin1String("kind")).toString(), e.value(QLatin1String("text")).toString(),
                     e.value(QLatin1String("file")).toString());
    else if (ev == QLatin1String("file"))
        Q_EMIT fileAsked(e.value(QLatin1String("text")).toString());
    else if (ev == QLatin1String("folder"))
        Q_EMIT folderAsked(e.value(QLatin1String("text")).toString());
    else if (ev == QLatin1String("disc"))
        Q_EMIT discAsked(e.value(QLatin1String("text")).toString(), e.value(QLatin1String("drives")).toArray(),
                         e.value(QLatin1String("media")).toString(QStringLiteral("disc")));
    else if (ev == QLatin1String("end"))
        m_report = e.value(QLatin1String("report")).toObject();
}

void ProjectileJob::finishRun(int code, bool crashed)
{
    if (m_ended || !m_process)
        return;
    m_ended = true;
    QProcess *p = m_process;
    readEvents();
    m_process = nullptr;
    const QString errText = QString::fromUtf8(p->readAllStandardError()).trimmed();
    const QString startError = p->error() == QProcess::FailedToStart ? p->errorString() : QString();
    p->disconnect(this);
    p->deleteLater();
    if (m_cancelled) {
        Q_EMIT finished(QStringLiteral("cancelled"), tr("Cancelled. Applying it again goes on from here."), m_report);
        return;
    }
    if (m_report.isEmpty()) {
        QString why = startError.isEmpty() ? errText : startError;
        // The CLI's errors are JSON only with --json; this one is plain text.
        if (why.isEmpty())
            why = crashed ? tr("The run ended unexpectedly.") : tr("The run ended with code %1.").arg(code);
        Q_EMIT finished(QStringLiteral("failed"), why, {});
        return;
    }
    Q_EMIT finished(m_report.value(QLatin1String("outcome")).toString(), m_report.value(QLatin1String("message")).toString(),
                    m_report);
}

QStringList projectileSummary(const QJsonObject &report)
{
    QStringList out;
    for (const QJsonValue &v : report.value(QLatin1String("softFailures")).toArray())
        out << ProjectileJob::tr("Not done: %1").arg(v.toString());
    const auto files = [&](const char *key, const QString &text) {
        for (const QJsonValue &v : report.value(QLatin1String(key)).toArray()) {
            const QJsonObject o = v.toObject();
            out << text.arg(o.value(QLatin1String("path")).toString(), o.value(QLatin1String("sha256")).toString());
        }
    };
    files("accepted", ProjectileJob::tr("Accepted at your own risk: %1 (%2)"));
    files("unverified", ProjectileJob::tr("Not verified: %1 (%2)"));
    return out;
}

QString projectileEnding(const QString &outcome, const QString &message, const QJsonObject &report)
{
    if (outcome != QLatin1String("done"))
        return message;
    const QString id = report.value(QLatin1String("game")).toObject().value(QLatin1String("id")).toString();
    return id.isEmpty() ? ProjectileJob::tr("It is not in the library.") : ProjectileJob::tr("Added to the library as %1.").arg(id);
}

QStringList projectileFacts(const QJsonObject &preview, const QString &collection)
{
    const auto str = [&](const char *k) { return preview.value(QLatin1String(k)).toString(); };
    QStringList out{QStringLiteral("%1 %2").arg(str("name"), str("version")),
                    ProjectileJob::tr("File: %1").arg(str("sha256"))};
    const QString work = str("workdir");
    out << (work.isEmpty() ? ProjectileJob::tr("Builds in: a scratch folder, removed afterwards")
                           : ProjectileJob::tr("Builds in: %1").arg(collection.isEmpty() ? work : QDir(collection).filePath(work)));
    const auto section = [&](const QString &title, const QStringList &l) {
        if (l.isEmpty())
            return;
        out << QString() << title;
        for (const QString &x : l)
            out << QStringLiteral("  ") + x;
    };
    QStringList gets;
    for (const QJsonValue &v : preview.value(QLatin1String("gets")).toArray()) {
        const QJsonObject g = v.toObject();
        const QString in = g.value(QLatin1String("inBundle")).toString();
        gets << (in.isEmpty() ? QStringLiteral("%1  (%2)").arg(g.value(QLatin1String("resource")).toString(),
                                                               g.value(QLatin1String("strategy")).toString())
                              : ProjectileJob::tr("%1  (%2; in the bundle: %3)")
                                    .arg(g.value(QLatin1String("resource")).toString(),
                                         g.value(QLatin1String("strategy")).toString(), in));
    }
    const auto list = [&](const char *k) {
        QStringList l;
        for (const QJsonValue &v : preview.value(QLatin1String(k)).toArray())
            l << v.toString();
        return l;
    };
    section(ProjectileJob::tr("Gets:"), gets);
    section(ProjectileJob::tr("Known hashes:"), list("hashes"));
    section(ProjectileJob::tr("Asks:"), list("questions"));
    section(ProjectileJob::tr("Asks for files:"), list("filePrompts"));
    section(ProjectileJob::tr("Asks for discs (an image, or a drive to rip):"), list("discs"));
    section(ProjectileJob::tr("Asks for floppy disks (an image, or a drive to read):"), list("floppies"));
    section(ProjectileJob::tr("Asks for folders to copy in, into:"), list("folders"));
    section(ProjectileJob::tr("Can run:"), list("runs"));
    section(ProjectileJob::tr("Installs libraries:"), list("libs"));
    section(ProjectileJob::tr("Bundled:"), list("bundled"));
    for (const QJsonValue &bv : preview.value(QLatin1String("bundles")).toArray()) {
        const QJsonObject bundle = bv.toObject();
        const QString name = bundle.value(QLatin1String("name")).toString();
        QStringList b;
        for (const QJsonValue &v : bundle.value(QLatin1String("pins")).toArray())
            b << ProjectileJob::tr("Pinned: %1").arg(v.toString());
        if (const QString note = bundle.value(QLatin1String("note")).toString(); !note.isEmpty())
            b << note;
        for (const QJsonValue &v : bundle.value(QLatin1String("files")).toArray())
            b << QStringLiteral("  ") + v.toString();
        section(name.isEmpty() ? ProjectileJob::tr("Bundle:") : ProjectileJob::tr("Bundle \"%1\":").arg(name), b);
        QStringList reads;
        for (const QJsonValue &v : bundle.value(QLatin1String("reads")).toArray())
            reads << v.toString();
        section(name.isEmpty() ? ProjectileJob::tr("Reads from the bundle:")
                               : ProjectileJob::tr("Reads from the bundle \"%1\":").arg(name),
                reads);
    }
    return out;
}

bool projectileWantsNetwork(const QJsonObject &preview)
{
    for (const QJsonValue &v : preview.value(QLatin1String("gets")).toArray())
        if (v.toObject().value(QLatin1String("strategy")).toString() != QLatin1String("local")
            && !v.toObject().contains(QLatin1String("inBundle")))
            return true;
    return false;
}

} // namespace tb
