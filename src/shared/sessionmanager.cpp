// SPDX-License-Identifier: EUPL-1.2
#include "shared/sessionmanager.h"

#include "cli/cli.h"
#include "core/discs.h"
#include "core/game.h"
#include "core/lock.h"
#include "core/profiles.h"
#include "core/process.h"
#include "core/settings.h"
#include "core/util.h"
#include "serve/serve.h"

#include <QFile>
#include <QJsonDocument>
#include <QLocalServer>
#include <QLocalSocket>
#include <QPointer>
#include <QProcess>
#include <QProcessEnvironment>
#include <QThread>
#include <QTimer>

#include <csignal>
#include <memory>
#include <sys/un.h>
#include <unistd.h>

namespace tb {

SessionManager::SessionManager(QObject *parent) : QObject(parent)
{
    m_poll = new QTimer(this);
    m_poll->setInterval(5000);
    connect(m_poll, &QTimer::timeout, this, &SessionManager::refresh);
    m_poll->start();
    refresh();
}

SessionManager::~SessionManager()
{
    // Leave running supervisors alone: no kill, no wait.
    for (auto it = m_procs.begin(); it != m_procs.end(); ++it) {
        QProcess *p = it.key();
        p->disconnect();
        p->setParent(nullptr);
        (void)p;  // intentionally leaked
    }
    m_procs.clear();
    if (m_server)
        m_server->close();
}

bool SessionManager::listen(QString *err)
{
    const QString path = guiSocketPath();
    if (!mkpath(runtimeDir(), err))
        return false;
    if (enc(path).size() >= qsizetype(sizeof(sockaddr_un::sun_path))) {
        if (err)
            *err = QStringLiteral("the socket path %1 is longer than %2 bytes (shorten $XDG_RUNTIME_DIR)")
                       .arg(path)
                       .arg(sizeof(sockaddr_un::sun_path) - 1);
        return false;
    }
    // A live server means another window is open; a dead socket is stale.
    {
        QLocalSocket probe;
        probe.connectToServer(path);
        if (probe.waitForConnected(300)) {
            if (err)
                *err = serveStatus().running
                           ? QStringLiteral("trebucket serve takes the launches from the CLI")
                           : QStringLiteral("another trebucket window is already open; launches from the CLI go there");
            return false;
        }
    }
    QLocalServer::removeServer(path);
    m_server = new QLocalServer(this);
    m_server->setSocketOptions(QLocalServer::UserAccessOption);
    if (!m_server->listen(path)) {
        if (err)
            *err = m_server->errorString();
        delete m_server;
        m_server = nullptr;
        return false;
    }
    connect(m_server, &QLocalServer::newConnection, this, &SessionManager::onConnection);
    return true;
}

QSet<QString> SessionManager::busyFolders() const
{
    QSet<QString> s;
    for (const SessionInfo &i : m_sessions)
        s.insert(i.gameFolder);
    for (const Proc &p : m_procs)
        if (!p.ended)
            s.insert(p.folder);
    return s;
}

std::optional<SessionInfo> SessionManager::sessionFor(const QString &folder) const
{
    for (const SessionInfo &i : m_sessions)
        if (i.gameFolder == folder)
            return i;
    return std::nullopt;
}

void SessionManager::refresh()
{
    const QList<SessionInfo> now = runningSessions();
    bool same = now.size() == m_sessions.size();
    for (int i = 0; same && i < now.size(); ++i)
        same = now.at(i).pid == m_sessions.at(i).pid && now.at(i).state == m_sessions.at(i).state;
    m_sessions = now;
    if (!same)
        Q_EMIT sessionsChanged();
}

bool SessionManager::launch(const QString &folder, const QString &version, QString *err, QProcess **out,
                            const QString &profileIn, bool update, const QStringList &players,
                            std::optional<bool> network)
{
    if (!codeExecutionAllowed()) {
        if (err)
            *err = codeExecutionRefusal();
        return false;
    }
    QString profile = profileIn;
    if (profile.isEmpty()) {
        if (const QString problem = profileProblem(); !problem.isEmpty()) {
            if (err)
                *err = problem;
            return false;
        }
        profile = currentProfile();
    }
    for (const Proc &p : m_procs)
        if (p.folder == folder && !p.ended) {
            if (err)
                *err = QStringLiteral("this game is already being started");
            return false;
        }
    const Game g = Game::load(folder);
    const std::optional<Version> v = g.version(version.isEmpty() ? g.defaultVersionId() : version);
    if (const auto r = launchBlocker(folder, v && !v->isArchive() ? QString() : profile)) {
        if (err)
            *err = QStringLiteral("Version %1 is running%2%3")
                       .arg(r->version, r->profile.isEmpty() ? QString() : QStringLiteral(" for ") + r->profile, r->where());
        return false;
    }
    auto *p = new QProcess(this);
    if (!profile.isEmpty()) {
        QProcessEnvironment env = QProcessEnvironment::systemEnvironment();
        env.insert(QStringLiteral("TREBUCKET_PROFILE"), profile);
        p->setProcessEnvironment(env);
    }
    p->setProgram(selfExecutable());
    QStringList args{QStringLiteral("__supervise"), folder, version};
    if (update)
        args << QStringLiteral("--update");
    if (!players.isEmpty())
        args << QStringLiteral("--players=") + players.join(QLatin1Char(','));
    if (network)
        args << (*network ? QStringLiteral("--network=on") : QStringLiteral("--network=off"));
    p->setArguments(args);
    p->setStandardInputFile(QProcess::nullDevice());
    p->setProcessChannelMode(QProcess::SeparateChannels);
    p->setReadChannel(QProcess::StandardOutput);
    p->setStandardErrorFile(QProcess::nullDevice());
    p->setChildProcessModifier([] {
        ::setsid();
        sigset_t none;
        sigemptyset(&none);
        sigprocmask(SIG_SETMASK, &none, nullptr);
    });
    Proc rec;
    rec.proc = p;
    rec.folder = folder;
    rec.version = version;
    m_procs.insert(p, rec);
    connect(p, &QProcess::readyReadStandardOutput, this, [this, p] { onOutput(p); });
    connect(p, &QProcess::finished, this, [this, p] { onFinished(p); });
    connect(p, &QProcess::errorOccurred, this, [this, p](QProcess::ProcessError e) {
        if (e == QProcess::FailedToStart)
            onFinished(p);
    });
    p->start();
    if (out)
        *out = p;
    QTimer::singleShot(300, this, &SessionManager::refresh);
    Q_EMIT sessionsChanged();
    return true;
}

bool SessionManager::changeDisc(const QString &folder, const QString &drive, const QString &target, QString *err)
{
    refresh();
    const auto s = sessionFor(folder);
    if (!s) {
        if (err)
            *err = QStringLiteral("the game is not running");
        return false;
    }
    if (m_discChanges.contains(folder)) {
        if (err)
            *err = QStringLiteral("a disc is being changed already");
        return false;
    }
    m_discChanges.insert(folder);
    auto result = std::make_shared<std::pair<bool, QString>>();
    QThread *t = QThread::create([session = *s, drive, target, result] {
        QString done, why;
        result->first = tb::changeDisc(session, drive, target, tb::DiscChangeContext{}, &done, &why);
        result->second = result->first ? done : why;
    });
    connect(t, &QThread::finished, this, [this, t, folder, result] {
        m_discChanges.remove(folder);
        t->deleteLater();
        Q_EMIT discChanged(folder, result->first, result->second);
    });
    t->start();
    return true;
}

bool SessionManager::stop(const QString &folder, QString *err)
{
    qint64 pid = 0;
    if (const auto s = sessionFor(folder))
        pid = s->pid;
    if (pid <= 0)
        for (const Proc &p : m_procs)
            if (p.folder == folder && !p.ended && p.proc->processId() > 0)
                pid = p.proc->processId();
    if (pid <= 0) {
        if (err)
            *err = QStringLiteral("the game is not running");
        return false;
    }
    if (::kill(pid_t(pid), SIGTERM) != 0) {
        if (err)
            *err = QStringLiteral("cannot stop pid %1: %2").arg(pid).arg(QString::fromUtf8(strerror(errno)));
        return false;
    }
    return true;
}

void SessionManager::onOutput(QProcess *p)
{
    auto it = m_procs.find(p);
    if (it == m_procs.end())
        return;
    it->buf += p->readAllStandardOutput();
    int nl;
    while ((nl = it->buf.indexOf('\n')) >= 0) {
        const QJsonObject ev = QJsonDocument::fromJson(it->buf.left(nl)).object();
        it->buf.remove(0, nl + 1);
        if (ev.isEmpty())
            continue;
        const QString type = ev.value(QLatin1String("event")).toString();
        const QString folder = it->folder;
        if (type == QLatin1String("ended"))
            it->ended = true;
        Q_EMIT sessionEvent(folder, ev);
        if (type == QLatin1String("ended")) {
            Q_EMIT sessionEnded(folder, ev);
            refresh();
            Q_EMIT sessionsChanged();
        } else if (type == QLatin1String("running")) {
            refresh();
        }
        it = m_procs.find(p);
        if (it == m_procs.end())
            return;
    }
}

void SessionManager::onFinished(QProcess *p)
{
    auto it = m_procs.find(p);
    if (it == m_procs.end())
        return;
    onOutput(p);
    it = m_procs.find(p);
    if (it == m_procs.end())
        return;
    const Proc rec = *it;
    m_procs.erase(it);
    if (!rec.ended) {
        const QJsonObject ev{{QStringLiteral("event"), QStringLiteral("ended")},
                             {QStringLiteral("ok"), false},
                             {QStringLiteral("gameFolder"), rec.folder},
                             {QStringLiteral("version"), rec.version},
                             {QStringLiteral("error"), QStringLiteral("supervisor_failed")},
                             {QStringLiteral("message"), p->error() == QProcess::FailedToStart
                                                             ? QStringLiteral("cannot start the session supervisor: %1").arg(p->errorString())
                                                             : QStringLiteral("the session supervisor ended without a report")}};
        Q_EMIT sessionEvent(rec.folder, ev);
        Q_EMIT sessionEnded(rec.folder, ev);
    }
    p->deleteLater();
    refresh();
    Q_EMIT sessionsChanged();
}

// ---- CLI hand-off -------------------------------------------------------------

void SessionManager::onConnection()
{
    while (QLocalSocket *sock = m_server->nextPendingConnection()) {
        connect(sock, &QLocalSocket::disconnected, sock, &QObject::deleteLater);
        // Owned by the connection: it goes when that is cut below, or with
        // the socket.
        auto buf = std::make_shared<QByteArray>();
        connect(sock, &QLocalSocket::readyRead, this, [this, sock, buf] {
            *buf += sock->readAll();
            const int nl = buf->indexOf('\n');
            if (nl < 0) {
                if (buf->size() > 65536)
                    sock->abort();
                return;
            }
            const QJsonObject req = QJsonDocument::fromJson(buf->left(nl)).object();
            buf->clear();
            sock->disconnect(this);  // one request per connection
            handleRequest(sock, req);
        });
    }
}

static void sendLine(QLocalSocket *s, const QJsonObject &o)
{
    s->write(QJsonDocument(o).toJson(QJsonDocument::Compact) + '\n');
    s->flush();
}

void SessionManager::handleRequest(QLocalSocket *sock, const QJsonObject &req)
{
    if (req.value(QLatin1String("cmd")).toString() != QLatin1String("launch")) {
        const QPointer<QLocalSocket> s(sock);
        if (m_extra && m_extra(req, [s](const QJsonObject &reply) {
                if (!s)
                    return;   // the asker has gone
                sendLine(s, reply);
                s->disconnectFromServer();
            }))
            return;
        sendLine(sock, {{QStringLiteral("error"), QStringLiteral("usage")},
                        {QStringLiteral("message"), QStringLiteral("unknown request")},
                        {QStringLiteral("exit"), 2}});
        sock->disconnectFromServer();
        return;
    }
    const QString folder = req.value(QLatin1String("folder")).toString();
    const QString version = req.value(QLatin1String("version")).toString();
    const bool wait = req.value(QLatin1String("wait")).toBool();
    QString err;
    QProcess *p = nullptr;
    QStringList players;
    for (const QJsonValue &x : req.value(QLatin1String("players")).toArray())
        players << x.toString();
    std::optional<bool> network;
    if (const QJsonValue n = req.value(QLatin1String("network")); n.isBool())
        network = n.toBool();
    if (!launch(folder, version, &err, &p, req.value(QLatin1String("profile")).toString(),
                req.value(QLatin1String("update")).toBool(), players, network)) {
        const bool forbidden = !codeExecutionAllowed();
        sendLine(sock, {{QStringLiteral("error"), forbidden ? QStringLiteral("code_execution_forbidden") : QStringLiteral("running")},
                        {QStringLiteral("message"), err},
                        {QStringLiteral("exit"), forbidden ? 1 : 4}});
        sock->disconnectFromServer();
        return;
    }
    QPointer<QLocalSocket> s(sock);
    auto accept = [this, s, p, wait, folder] {
        if (!s)
            return;
        sendLine(s, {{QStringLiteral("event"), QStringLiteral("accepted")},
                     {QStringLiteral("supervisor"), double(p->processId())}});
        if (!wait) {
            s->disconnectFromServer();
            return;
        }
        // Forward this session's events until it ends.
        auto conn = std::make_shared<QMetaObject::Connection>();
        *conn = connect(this, &SessionManager::sessionEvent, s, [s, folder, conn](const QString &f, const QJsonObject &ev) {
            if (f != folder || !s)
                return;
            sendLine(s, ev);
            if (ev.value(QLatin1String("event")).toString() == QLatin1String("ended")) {
                QObject::disconnect(*conn);
                s->disconnectFromServer();
            }
        });
    };
    // The supervisor may not start (the binary was replaced): the client is
    // waiting for an answer.
    auto refuse = [s] {
        if (!s)
            return;
        sendLine(s, {{QStringLiteral("error"), QStringLiteral("start")},
                     {QStringLiteral("message"), QStringLiteral("cannot start the session")},
                     {QStringLiteral("exit"), 1}});
        s->disconnectFromServer();
    };
    if (p->state() == QProcess::Running) {
        accept();
    } else if (p->state() == QProcess::NotRunning) {
        refuse();
    } else {
        connect(p, &QProcess::started, this, accept, Qt::SingleShotConnection);
        connect(p, &QProcess::errorOccurred, this, [refuse](QProcess::ProcessError e) {
            if (e == QProcess::FailedToStart)
                refuse();
        });
    }
}

void SessionManager::pruneKeptBuilds()
{
    if (buildExpiryDays() <= 0)
        return;
    QProcess p;
    p.setProgram(selfExecutable());
    p.setArguments({QStringLiteral("build"), QStringLiteral("prune"), QStringLiteral("--json")});
    p.setStandardInputFile(QProcess::nullDevice());
    p.setStandardOutputFile(QProcess::nullDevice());
    p.setStandardErrorFile(QProcess::nullDevice());
    p.startDetached();
}

} // namespace tb
