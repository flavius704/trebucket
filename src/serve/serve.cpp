// SPDX-License-Identifier: EUPL-1.2
#include "serve/serve.h"

#include "cli/cli.h"
#include "cli/mcp.h"
#include "core/game.h"
#include "core/library.h"
#include "core/lock.h"
#include "core/profiles.h"
#include "core/remote.h"
#include "core/supervisor.h"
#include "core/util.h"
#include "serve/http.h"
#include "shared/sessionmanager.h"
#include "shared/syncrunner.h"
#include "shared/quitsignals.h"

#include <algorithm>

#include <QCoreApplication>
#include <QCryptographicHash>
#include <QDir>
#include <QFile>
#include <QFileInfo>
#include <QFileSystemWatcher>
#include <QJsonArray>
#include <QJsonDocument>
#include <QProcess>
#include <QStandardPaths>
#include <QSysInfo>
#include <QTimer>

#include <cerrno>
#include <csignal>
#include <cstdio>
#include <utility>

#include <sys/prctl.h>

namespace tb {

namespace {

QString lockPath() { return runtimeDir() + QStringLiteral("/serve.lock"); }
QString statusPath() { return runtimeDir() + QStringLiteral("/serve.json"); }
QString logPath() { return runtimeDir() + QStringLiteral("/serve.log"); }

constexpr int kAuthCacheMs = 5 * 60 * 1000;
// A refused credential is not looked at again for this long.
constexpr qint64 kAuthDeniedMs = 10 * 1000;
// Password checks are slow on purpose and run on the event loop, so they are
// limited in all, whoever asks: with this, a crowd of addresses can slow
// sign-ins down but not the server. (A client that is signed in has a token or
// a cached sign-in and never gets here.)
constexpr int kMaxPasswordChecks = 20;
constexpr qint64 kPasswordChecksMs = 10 * 1000;
// Children at once.
constexpr int kMaxCli = 16;
constexpr int kMaxMcp = 8;
constexpr qint64 kMaxServeLog = 8 << 20;

QByteArray etagOf(const QByteArray &body)
{
    return '"' + QCryptographicHash::hash(body, QCryptographicHash::Sha256).toHex().left(32) + '"';
}

// Answers 304 when the client has this body already.
HttpResponse withEtag(const HttpRequest &req, HttpResponse r)
{
    const QByteArray tag = etagOf(r.body);
    r.header("ETag", tag);
    r.header("Cache-Control", "private, no-cache");
    if (req.header("if-none-match") == tag) {
        r.status = 304;
        r.body.clear();
        r.contentType.clear();
    }
    return r;
}

QByteArray imageType(const QString &file)
{
    const QString ext = QFileInfo(file).suffix().toLower();
    if (ext == QLatin1String("png")) return "image/png";
    if (ext == QLatin1String("jpg") || ext == QLatin1String("jpeg")) return "image/jpeg";
    if (ext == QLatin1String("webp")) return "image/webp";
    if (ext == QLatin1String("gif")) return "image/gif";
    if (ext == QLatin1String("bmp")) return "image/bmp";
    if (ext == QLatin1String("svg")) return "image/svg+xml";
    return QByteArray();
}

bool pidAlive(qint64 pid)
{
    return pid > 0 && (::kill(pid_t(pid), 0) == 0 || errno == EPERM);
}

QString desktopQuote(const QString &s)
{
    QString out;
    for (const QChar c : s) {
        if (c == QLatin1Char('"') || c == QLatin1Char('`') || c == QLatin1Char('$') || c == QLatin1Char('\\'))
            out += QLatin1Char('\\');
        if (c == QLatin1Char('%'))   // a field code in an Exec line otherwise
            out += QLatin1Char('%');
        out += c;
    }
    return QLatin1Char('"') + out + QLatin1Char('"');
}

} // namespace

// ---- the daemon ---------------------------------------------------------------

ServeDaemon::ServeDaemon(const Options &opt, QObject *parent) : QObject(parent), m_opt(opt) {}

ServeDaemon::~ServeDaemon()
{
    announce(0);   // avahi-publish-service withdraws it on SIGTERM
    if (m_lock) {
        QFile::remove(statusPath());
        log(QStringLiteral("stopped"));
    }
}

void ServeDaemon::announce(quint16 port)
{
    if (port == m_announced && (!port || m_announce))
        return;
    if (m_announce) {
        m_announce->disconnect(this);
        m_announce->terminate();
        m_announce->waitForFinished(2000);
        delete m_announce;
        m_announce = nullptr;
    }
    m_announced = port;
    if (!port)
        return;
    const QString program = QStandardPaths::findExecutable(QStringLiteral("avahi-publish-service"));
    if (program.isEmpty())
        return;
    m_announce = new QProcess(this);
    m_announce->setProcessChannelMode(QProcess::ForwardedErrorChannel);
    m_announce->setStandardOutputFile(QProcess::nullDevice());
    // It goes with serve, even when serve is killed.
    m_announce->setChildProcessModifier([] { prctl(PR_SET_PDEATHSIG, SIGTERM); });
    connect(m_announce, &QProcess::finished, this, [this](int code) {
        log(QStringLiteral("mDNS announcement ended (avahi-publish-service, code %1)").arg(code));
        m_announce->deleteLater();
        m_announce = nullptr;
    });
    m_announce->start(program, {QStringLiteral("trebucket on %1").arg(QSysInfo::machineHostName()),
                                QStringLiteral("_trebucket._tcp"), QString::number(port),
                                QStringLiteral("version=" TREBUCKET_VERSION), QStringLiteral("path=/api/v1")});
    log(QStringLiteral("announced on the LAN (mDNS _trebucket._tcp, port %1)").arg(port));
}

void ServeDaemon::log(const QString &line) const
{
    std::fprintf(stderr, "%s trebucket serve: %s\n", nowIso().toUtf8().constData(), line.toUtf8().constData());
    std::fflush(stderr);
}

bool ServeDaemon::start(QString *err)
{
    if (!mkpath(runtimeDir(), err))
        return false;
    QString lockErr;
    m_lock = FileLock::acquire(lockPath(), 0, &lockErr);
    if (!m_lock) {
        const ServeStatus st = serveStatus();
        *err = st.running ? QStringLiteral("trebucket serve is already running (pid %1)")
                                .arg(st.info.value(QLatin1String("pid")).toInteger())
                          : QStringLiteral("trebucket serve is already running (%1)").arg(lockErr);
        return false;
    }
    m_started = nowIso();
    m_mcp = new McpServer(this);
    m_http = new HttpServer([this](const HttpRequest &r, const HttpServer::Respond &respond) { handle(r, respond); },
                            this);
    m_http->setBodyLimit([this](const HttpRequest &r) { return bodyLimit(r); });
    m_http->setSpoolDir(xdgCacheHome() + QStringLiteral("/trebucket/upload"));
    if (!m_opt.quiet)
        m_http->setAccessLog([this](const QString &l) { log(l); });
    m_sessionRetry = new QTimer(this);
    m_sessionRetry->setInterval(5000);
    connect(m_sessionRetry, &QTimer::timeout, this, [this] { trySessions(); });

    m_watch = new QFileSystemWatcher(this);
    m_debounce = new QTimer(this);
    m_debounce->setSingleShot(true);
    m_debounce->setInterval(300);
    connect(m_debounce, &QTimer::timeout, this, [this] { applySettings(); });
    connect(m_watch, &QFileSystemWatcher::directoryChanged, m_debounce, qOverload<>(&QTimer::start));
    connect(m_watch, &QFileSystemWatcher::fileChanged, m_debounce, qOverload<>(&QTimer::start));
    // A config folder on a share does not tell this machine about changes
    // made from another; and a port in use may come free.
    auto *recheck = new QTimer(this);
    recheck->setInterval(30000);
    connect(recheck, &QTimer::timeout, this, [this] { applySettings(); });
    recheck->start();

    m_sync = new SyncRunner(this);
    connect(m_sync, &SyncRunner::finished, this, [this](const SyncReport &r) {
        if (!r.errors.isEmpty())
            log(QStringLiteral("sync: %1").arg(r.errors.first()));
        for (const SyncConflict &c : r.conflicts)
            log(QStringLiteral("sync conflict: %1 (this machine's copy: %2)").arg(c.file, c.copy));
        applySettings();   // the config folder may have come back
    });
    applySettings();
    startControl();
    m_sync->start();
    log(QStringLiteral("started (pid %1, config %2)").arg(QCoreApplication::applicationPid()).arg(configDir()));
    return true;
}

void ServeDaemon::rewatch()
{
    QStringList want{defaultConfigDir()};
    if (configDir() != defaultConfigDir() && QFileInfo(configDir()).isDir())
        want << configDir();
    const QStringList have = m_watch->directories();
    for (const QString &d : have)
        if (!want.contains(d))
            m_watch->removePath(d);
    for (const QString &d : want)
        if (!have.contains(d) && QFileInfo(d).isDir())
            m_watch->addPath(d);
}

void ServeDaemon::applySettings()
{
    rewatch();
    const ServeSettings s = serveSettings();
    const bool first = !m_applied;
    if (first || s.trustedProxies != m_settings.trustedProxies) {
        QString e;
        if (m_http->setTrustedProxies(s.trustedProxies, &e)) {
            m_proxyError.clear();
        } else {
            m_proxyError = e;
            m_http->setTrustedProxies(QStringList(), &e);
            log(m_proxyError + QStringLiteral("; no proxy is trusted"));
        }
    }
    const bool wantHttp = !m_opt.noHttp && (!m_opt.listen.isEmpty() || s.http);
    const QString listen = m_opt.listen.isEmpty() ? s.listen : m_opt.listen;
    const bool wasHttp = !first && !m_opt.noHttp && (!m_opt.listen.isEmpty() || m_settings.http);
    const QString wasListen = m_opt.listen.isEmpty() ? m_settings.listen : m_opt.listen;
    if (first || wantHttp != wasHttp || listen != wasListen || (wantHttp && !m_http->isListening())) {
        const bool retry = !first && wantHttp == wasHttp && listen == wasListen;
        m_http->close();
        QString e;
        if (wantHttp) {
            if (m_http->listen(listen, &e)) {
                log(QStringLiteral("HTTP on http://%1 (API at /api/v1%2)")
                        .arg(m_http->listenAddress(), mcpBuiltIn() ? QStringLiteral(", MCP at /mcp") : QString()));
                if (s.key.isEmpty())
                    log(QStringLiteral("no serve key: only profiles with a password can sign in "
                                       "(trebucket serve key --new)"));
                QHostAddress bound;
                quint16 port = 0;
                QString ignored;
                if (parseListen(listen, &bound, &port, &ignored) && !bound.isLoopback())
                    log(QStringLiteral("listening beyond this machine, over plain HTTP: keep it on the LAN, and "
                                       "do not open it to the internet"));
            } else if (!retry || e != m_httpError) {
                log(e);
            }
        } else if (!first) {
            log(QStringLiteral("HTTP off"));
        }
        m_httpError = e;
    }
    {
        QHostAddress bound;
        quint16 port = 0;
        QString ignored;
        const bool beyond = m_http->isListening() && parseListen(m_http->listenAddress(), &bound, &port, &ignored)
                            && !bound.isLoopback();
        announce(beyond ? port : 0);
    }
    if (s.key != m_settings.key || s.haKey != m_settings.haKey || s.trustedProxies != m_settings.trustedProxies || s.tokenDays != m_settings.tokenDays) {
        m_authCache.clear();
        m_authDenied.clear();
    }

    const bool forbidden = !codeExecutionAllowed();
    if (forbidden != m_codeForbidden)
        log(forbidden ? QStringLiteral("code execution forbidden: nothing is launched, MCP is read-only")
                      : QStringLiteral("code execution allowed"));
    m_codeForbidden = forbidden;
    const bool wantSessions = !m_opt.noSessions && s.sessions && !forbidden;
    if (wantSessions && !m_sessions) {
        m_sessions = new SessionManager(this);
        connect(m_sessions, &SessionManager::sessionEnded, this, [this](const QString &folder, const QJsonObject &report) {
            log(QStringLiteral("session ended: %1").arg(folder));
            controlEvent({{QStringLiteral("event"), QStringLiteral("ended")},
                          {QStringLiteral("folder"), folder},
                          {QStringLiteral("report"), report},
                          {QStringLiteral("by"), QStringLiteral("serve")}});
        });
        // Games serve itself runs (from the CLI, or launched over HTTP).
        connect(m_sessions, &SessionManager::sessionsChanged, this, [this] {
            controlEvent({{QStringLiteral("event"), QStringLiteral("sessions")}});
        });
        trySessions();
    } else if (!wantSessions && m_sessions) {
        m_sessionRetry->stop();
        delete m_sessions;
        m_sessions = nullptr;
        m_sessionsError.clear();
        log(QStringLiteral("sessions off"));
    }
    m_settings = s;
    m_applied = true;
    writeStatus();
}

void ServeDaemon::trySessions()
{
    if (!m_sessions)
        return;
    QString e;
    if (m_sessions->listen(&e)) {
        if (!m_sessionsError.isEmpty() || !m_sessionRetry->isActive())
            log(QStringLiteral("taking the CLI's launches on %1").arg(guiSocketPath()));
        m_sessionsError.clear();
        m_sessionRetry->stop();
    } else {
        if (e != m_sessionsError)
            log(QStringLiteral("sessions: %1; trying again every few seconds").arg(e));
        m_sessionsError = e;
        m_sessionRetry->start();
    }
    writeStatus();
}

QJsonObject ServeDaemon::status() const
{
    const bool wantHttp = !m_opt.noHttp && (!m_opt.listen.isEmpty() || m_settings.http);
    QJsonObject http{{QStringLiteral("enabled"), wantHttp},
                     {QStringLiteral("listen"), m_http && m_http->isListening()
                                                    ? m_http->listenAddress()
                                                    : (m_opt.listen.isEmpty() ? m_settings.listen : m_opt.listen)},
                     {QStringLiteral("listening"), m_http && m_http->isListening()},
                     {QStringLiteral("hasKey"), !m_settings.key.isEmpty()},
                     {QStringLiteral("hasHaKey"), !m_settings.haKey.isEmpty()},
                     {QStringLiteral("announced"), m_announce != nullptr},
                     {QStringLiteral("trustedProxies"), QJsonArray::fromStringList(m_settings.trustedProxies)}};
    if (!m_httpError.isEmpty())
        http.insert(QStringLiteral("error"), m_httpError);
    if (!m_proxyError.isEmpty())
        http.insert(QStringLiteral("proxyError"), m_proxyError);
    QJsonObject sessions{{QStringLiteral("enabled"), m_sessions != nullptr},
                         {QStringLiteral("listening"), m_sessions && m_sessions->isListening()}};
    if (!m_sessionsError.isEmpty())
        sessions.insert(QStringLiteral("error"), m_sessionsError);
    return QJsonObject{{QStringLiteral("pid"), QCoreApplication::applicationPid()},
                       {QStringLiteral("started"), m_started},
                       {QStringLiteral("version"), QStringLiteral(TREBUCKET_VERSION)},
                       {QStringLiteral("configDir"), configDir()},
                       {QStringLiteral("mcp"), mcpBuiltIn()},
                       {QStringLiteral("codeExecution"), codeExecutionSetting()},
                       {QStringLiteral("http"), http},
                       {QStringLiteral("sessions"), sessions},
                       {QStringLiteral("localCopy"), localCopyEnabled()}};
}

void ServeDaemon::writeStatus()
{
    const QByteArray data = toJson(QJsonValue(status()));
    QFile f(statusPath());
    if (f.open(QIODevice::ReadOnly) && f.readAll() == data)
        return;
    f.close();
    QString e;
    if (!atomicWrite(statusPath(), data, &e))
        log(e);
}

// ---- requests -----------------------------------------------------------------

void ServeDaemon::runCli(const QStringList &args, const std::function<void(int, const QByteArray &, const QByteArray &)> &done)
{
    if (m_cliRunning >= kMaxCli) {
        done(kCliBusy, QByteArray(), "the server is busy; try again in a moment");
        return;
    }
    ++m_cliRunning;
    auto *p = new QProcess(this);
    p->setProgram(QCoreApplication::applicationFilePath());
    p->setArguments(args);
    p->setStandardInputFile(QProcess::nullDevice());
    auto *timer = new QTimer(p);
    timer->setSingleShot(true);
    auto over = std::make_shared<bool>(false);
    const auto finish = [this, p, done, over](int code, const QByteArray &out, const QByteArray &err) {
        if (*over)
            return;
        *over = true;
        --m_cliRunning;
        done(code, out, err);
        p->deleteLater();
    };
    connect(timer, &QTimer::timeout, p, [p, finish] {
        p->kill();
        finish(-1, QByteArray(), "timed out");
    });
    connect(p, &QProcess::errorOccurred, p, [p, finish](QProcess::ProcessError e) {
        if (e == QProcess::FailedToStart)
            finish(-1, QByteArray(), p->errorString().toUtf8());
    });
    connect(p, &QProcess::finished, p, [p, finish](int code, QProcess::ExitStatus st) {
        finish(st == QProcess::NormalExit ? code : -1, p->readAllStandardOutput(), p->readAllStandardError());
    });
    timer->start(120000);
    p->start(QIODevice::ReadOnly);
}

ServeDaemon::Principal ServeDaemon::authenticate(const HttpRequest &req, HttpResponse *refusal)
{
    const auto unauthorized = [&](const QString &why) {
        *refusal = HttpResponse::error(401, QStringLiteral("unauthorized"), why);
        refusal->header("WWW-Authenticate", "Basic realm=\"trebucket\", charset=\"UTF-8\"");
        refusal->header("WWW-Authenticate", "Bearer realm=\"trebucket\"");
        return Principal();
    };
    const QByteArray auth = req.header("authorization");
    const QByteArray cacheKey = QCryptographicHash::hash(auth, QCryptographicHash::Sha256);
    const QDateTime profilesTime = QFileInfo(Profiles::path()).lastModified();
    const qint64 now = QDateTime::currentMSecsSinceEpoch();
    // Before the throttle: a sign-in proven already stays good when others
    // behind the same proxy (or address) are guessing.
    if (auto it = m_authCache.find(cacheKey); !auth.isEmpty() && it != m_authCache.end()) {
        if (it->until > now && it->profilesTime == profilesTime)
            return it->who;
        m_authCache.erase(it);
    }
    if (m_http->throttled(req.client)) {
        *refusal = HttpResponse::error(429, QStringLiteral("throttled"),
                                       QStringLiteral("too many failed sign-ins; try again later"));
        refusal->header("Retry-After", QByteArray::number(HttpServer::kWindowSecs));
        return Principal();
    }
    if (auth.isEmpty())
        return unauthorized(QStringLiteral("sign in: the serve key (Bearer) or a profile and its password (Basic)"));
    // The same refused credential again (an upload is checked for its body
    // limit and then for itself): one failure, one password check.
    if (auto it = m_authDenied.find(cacheKey); it != m_authDenied.end()) {
        if (*it > now)
            return unauthorized(QStringLiteral("wrong key, profile or password"));
        m_authDenied.erase(it);
    }
    const auto denied = [&](const QString &why) {
        m_http->authFailed(req.client);
        if (m_authDenied.size() > 1024) {
            m_authDenied.removeIf([now](const auto &e) { return e.value() <= now; });
            if (m_authDenied.size() > 1024)
                m_authDenied.clear();
        }
        m_authDenied.insert(cacheKey, now + kAuthDeniedMs);
        return unauthorized(why);
    };
    Principal who;
    qint64 cacheEnds = 0;
    if (auth.startsWith("Bearer tbt_")) {
        bool expired = false;
        const std::optional<Profile> p = checkSignInToken(auth.mid(7).trimmed(), &expired, &cacheEnds);
        if (expired)
            return unauthorized(QStringLiteral("this sign-in has expired; sign in again"));
        if (!p)
            return denied(QStringLiteral("the sign-in is no longer valid (password changed or signed out); sign in again"));
        who = Principal{true, p->admin, false, p->id, p->displayName()};
        who.viaToken = true;
    } else if (auth.startsWith("Bearer tbh_")) {
        if (m_settings.haKey.isEmpty() || !sameSecret(auth.mid(7).trimmed(), m_settings.haKey.toUtf8()))
            return denied(QStringLiteral("wrong key"));
        who = Principal{true, false, true, QString(), QStringLiteral("Home Assistant")};
        who.ha = true;
    } else if (auth.startsWith("Bearer ")) {
        if (!sameSecret(auth.mid(7).trimmed(), m_settings.key.toUtf8()))
            return denied(QStringLiteral("wrong key"));
        who = Principal{true, true, true, QString(), QString()};
    } else if (auth.startsWith("Basic ")) {
        m_passwordChecks.removeIf([now](qint64 t) { return t + kPasswordChecksMs <= now; });
        if (m_passwordChecks.size() >= kMaxPasswordChecks) {
            *refusal = HttpResponse::error(429, QStringLiteral("busy"), QStringLiteral("too many sign-ins at once; try again shortly"));
            refusal->header("Retry-After", QByteArray::number(kPasswordChecksMs / 1000));
            return Principal();
        }
        m_passwordChecks.append(now);
        const QByteArray raw = QByteArray::fromBase64(auth.mid(6).trimmed());
        const qsizetype colon = raw.indexOf(':');
        const QString ref = QString::fromUtf8(raw.left(colon < 0 ? 0 : colon));
        const QString password = QString::fromUtf8(raw.mid(colon + 1));
        const Profiles ps = Profiles::loadOrEmpty();
        const Profile *p = colon > 0 ? ps.find(ref) : nullptr;
        // The same work whether or not the profile (or its password) exists.
        static const QString dummy = hashPassword(QStringLiteral("-"));
        const bool hasPassword = p && !p->password.isEmpty();
        const bool good = checkPassword(hasPassword ? p->password : dummy, password) && hasPassword;
        if (!good)
            return denied(QStringLiteral("wrong profile or password (a profile needs a password to sign in "
                                         "over the network: trebucket profile passwd)"));
        who = Principal{true, p->admin, false, p->id, p->displayName()};
    } else {
        return unauthorized(QStringLiteral("unsupported Authorization scheme"));
    }
    if (m_authCache.size() > 256)
        m_authCache.clear();
    const qint64 until = now + kAuthCacheMs;
    m_authCache.insert(cacheKey, Cached{who, cacheEnds > 0 ? std::min(until, cacheEnds) : until, profilesTime});
    return who;
}

void ServeDaemon::handle(const HttpRequest &req, const std::function<void(const HttpResponse &)> &respond)
{
    const QString path = req.path.endsWith(QLatin1Char('/')) && req.path.size() > 1 ? req.path.chopped(1) : req.path;
    const bool get = req.method == "GET" || req.method == "HEAD";
    const bool post = req.method == "POST";
    const auto notAllowed = [&](const char *allow) {
        HttpResponse r = HttpResponse::error(405, QStringLiteral("method_not_allowed"), QStringLiteral("method not allowed"));
        r.header("Allow", allow);
        respond(r);
    };

    // A browser adds Origin to what a page sends across sites, and a page must
    // not get to act through credentials the browser holds for this server
    // (the MCP specification demands the same for /mcp, against DNS
    // rebinding). No client of this API is a web page.
    if (!get && req.headers.contains("origin")) {
        respond(HttpResponse::error(403, QStringLiteral("forbidden_origin"), QStringLiteral("not from a web page")));
        return;
    }

    if (path == QLatin1String("/api/v1/status") || path == QLatin1String("/api/v1")) {
        if (!get)
            return notAllowed("GET, HEAD");
        int withPassword = 0;
        for (const Profile &p : Profiles::loadOrEmpty().list)
            withPassword += p.password.isEmpty() ? 0 : 1;
        respond(HttpResponse::json(QJsonObject{
            {QStringLiteral("app"), QStringLiteral("trebucket")},
            {QStringLiteral("version"), QStringLiteral(TREBUCKET_VERSION)},
            {QStringLiteral("api"), 1},
            {QStringLiteral("mcp"), mcpBuiltIn()},
            {QStringLiteral("sessions"), m_sessions != nullptr},
            {QStringLiteral("codeExecution"), codeExecutionSetting()},
            {QStringLiteral("control"), true},
            {QStringLiteral("signIn"), QJsonObject{{QStringLiteral("key"), !m_settings.key.isEmpty()},
                                                   {QStringLiteral("profiles"), withPassword > 0}}}}));
        return;
    }
    if (path != QLatin1String("/mcp") && !path.startsWith(QLatin1String("/api/v1/"))) {
        respond(HttpResponse::error(404, QStringLiteral("not_found"), QStringLiteral("no such path")));
        return;
    }

    HttpResponse refusal;
    const Principal who = authenticate(req, &refusal);
    if (!who.ok)
        return respond(refusal);
    const auto forbidden = [&](const QString &why) {
        respond(HttpResponse::error(403, QStringLiteral("forbidden"), why));
    };
    QStringList profileArg;
    if (!who.profile.isEmpty())
        profileArg << QStringLiteral("--profile=") + who.profile;

    if (path == QLatin1String("/mcp")) {
        if (!post)
            return notAllowed("POST");
        if (!who.admin)
            return forbidden(QStringLiteral("MCP is for the serve key or an admin profile"));
        if (!mcpBuiltIn()) {
            respond(HttpResponse::error(501, QStringLiteral("not_built"),
                                        QStringLiteral("this trebucket was built without MCP support")));
            return;
        }
        QJsonParseError pe;
        const QJsonDocument doc = QJsonDocument::fromJson(req.body, &pe);
        if (pe.error != QJsonParseError::NoError) {
            respond(HttpResponse::json(
                QJsonObject{{QStringLiteral("jsonrpc"), QStringLiteral("2.0")},
                            {QStringLiteral("id"), QJsonValue::Null},
                            {QStringLiteral("error"), QJsonObject{{QStringLiteral("code"), -32700},
                                                                  {QStringLiteral("message"),
                                                                   QStringLiteral("parse error: %1").arg(pe.errorString())}}}},
                400));
            return;
        }
        if (m_mcpRunning >= kMaxMcp) {
            respond(HttpResponse::error(503, QStringLiteral("busy"), QStringLiteral("the server is busy; try again in a moment"))
                        .header("Retry-After", "5"));
            return;
        }
        ++m_mcpRunning;
        auto running = std::make_shared<bool>(true);
        const bool request = m_mcp->handle(doc.isArray() ? QJsonValue(doc.array()) : QJsonValue(doc.object()),
                                           [this, respond, running](const QJsonObject &o) {
                                               if (std::exchange(*running, false))
                                                   --m_mcpRunning;
                                               respond(HttpResponse::json(o));
                                           },
                                           who.profile);
        if (!request) {
            if (std::exchange(*running, false))
                --m_mcpRunning;
            HttpResponse r;
            r.status = 202;
            respond(r);
        }
        return;
    }

    const QString rest = path.mid(QStringLiteral("/api/v1/").size());
    const QStringList parts = rest.split(QLatin1Char('/'));
    // The Home Assistant key reads the library and controls the front end;
    // it changes nothing else, and runs nothing but through the front end.
    if (who.ha) {
        const bool readGame = parts.size() >= 2 && parts.size() <= 3 && parts[0] == QLatin1String("games")
                              && (parts.size() == 2 || parts[2] == QLatin1String("cover"));
        if (path == QLatin1String("/mcp")
            || !(rest == QLatin1String("me") || rest == QLatin1String("sessions") || rest == QLatin1String("library")
                 || rest == QLatin1String("control") || rest.startsWith(QLatin1String("control/")) || readGame))
            return forbidden(QStringLiteral("the Home Assistant key reaches only the library, the sessions and /api/v1/control"));
    }

    if (rest == QLatin1String("me")) {
        if (!get)
            return notAllowed("GET, HEAD");
        respond(HttpResponse::json(QJsonObject{
            {QStringLiteral("profile"), who.profile.isEmpty() ? QJsonValue(QJsonValue::Null) : QJsonValue(who.profile)},
            {QStringLiteral("name"), who.name.isEmpty() ? QJsonValue(QJsonValue::Null) : QJsonValue(who.name)},
            {QStringLiteral("admin"), who.admin},
            {QStringLiteral("via"), who.ha ? QStringLiteral("ha") : who.viaKey ? QStringLiteral("key") : QStringLiteral("password")}}));
        return;
    }
    if (rest == QLatin1String("sessions")) {
        if (!get)
            return notAllowed("GET, HEAD");
        QJsonArray arr;
        for (const SessionInfo &s : runningSessions())
            arr.append(s.toJson());
        respond(HttpResponse::json(QJsonObject{{QStringLiteral("sessions"), arr}}));
        return;
    }

    // The CLI's JSON, as the CLI gives it; its errors as HTTP errors.
    const auto cliAnswer = [req, respond](int code, const QByteArray &out, const QByteArray &err,
                                          const std::function<QJsonObject(const QJsonDocument &)> &wrap) {
        if (code == 0) {
            const QJsonDocument d = QJsonDocument::fromJson(out);
            if (!d.isNull())
                return respond(withEtag(req, HttpResponse::json(wrap(d))));
        }
        const QJsonObject e = QJsonDocument::fromJson(err.trimmed()).object();
        const QString ecode = e.value(QLatin1String("error")).toString();
        const QString msg = e.value(QLatin1String("message")).toString();
        const int status = code == 3 ? 404 : code == 2 ? 400 : code == 4 ? 409 : code == kCliBusy ? 503 : 500;
        respond(HttpResponse::error(status, ecode.isEmpty() ? QStringLiteral("error") : ecode,
                                    msg.isEmpty() ? QString::fromUtf8(err.trimmed()) : msg));
    };

    if (handleControl(req, who, rest, respond))
        return;
    if (handleRemote(req, who, rest, respond))
        return;

    if (rest == QLatin1String("library")) {
        if (!get)
            return notAllowed("GET, HEAD");
        runCli(profileArg + QStringList{QStringLiteral("list"), QStringLiteral("--json")},
               [cliAnswer, mirrors = who.ha || req.query.queryItemValue(QStringLiteral("mirrors")) == QLatin1String("1")](
                   int code, const QByteArray &out, const QByteArray &err) {
                   cliAnswer(code, out, err, [mirrors](const QJsonDocument &d) {
                       // This machine's own remote games are not passed on
                       // to another trebucket; Home Assistant, which only
                       // launches them here, gets them, marked.
                       QJsonArray games;
                       for (const QJsonValue &g : d.array()) {
                           const bool mirror = isRemoteMirror(g.toObject().value(QLatin1String("folder")).toString());
                           if (!mirror) {
                               games.append(g);
                           } else if (mirrors) {
                               QJsonObject o = g.toObject();
                               o.insert(QStringLiteral("mirror"), true);
                               games.append(o);
                           }
                       }
                       return QJsonObject{{QStringLiteral("games"), games}};
                   });
               });
        return;
    }

    if (parts.size() >= 2 && parts.size() <= 3 && parts[0] == QLatin1String("games")) {
        const QString id = parts[1];
        const QString what = parts.value(2);
        if (!validGameRef(id)) {
            respond(HttpResponse::error(404, QStringLiteral("not_found"), QStringLiteral("no such game")));
            return;
        }
        if (what.isEmpty()) {
            if (!get)
                return notAllowed("GET, HEAD");
            runCli(profileArg + QStringList{QStringLiteral("show"), id, QStringLiteral("--json")},
                   [cliAnswer](int code, const QByteArray &out, const QByteArray &err) {
                       cliAnswer(code, out, err, [](const QJsonDocument &d) { return d.object(); });
                   });
            return;
        }
        QString err;
        bool libraryBroken = false;
        // Home Assistant sees this machine's remote games too, and their covers.
        const std::optional<Game> g = findGame(id, &err, &libraryBroken, who.ha && what == QLatin1String("cover"));
        if (libraryBroken) {
            respond(HttpResponse::error(500, QStringLiteral("library_error"), err));
            return;
        }
        if (!g) {
            respond(HttpResponse::error(404, QStringLiteral("not_found"), err));
            return;
        }
        if (what == QLatin1String("cover")) {
            if (!get)
                return notAllowed("GET, HEAD");
            QStringList files = QDir(g->coverDir()).entryList(QDir::Files | QDir::Readable, QDir::Name | QDir::IgnoreCase);
            files.erase(std::remove_if(files.begin(), files.end(), [](const QString &f) { return imageType(f).isEmpty(); }),
                        files.end());
            if (files.isEmpty()) {
                respond(HttpResponse::error(404, QStringLiteral("no_cover"), QStringLiteral("this game has no cover")));
                return;
            }
            const QFileInfo cover(g->coverDir() + QLatin1Char('/') + files.first());
            respond(HttpResponse::fromFile(req, cover.filePath(), imageType(cover.fileName()),
                                           etagOf(QStringLiteral("%1:%2:%3").arg(cover.fileName()).arg(cover.size())
                                                      .arg(cover.lastModified().toMSecsSinceEpoch()).toUtf8())));
            return;
        }
        if (what == QLatin1String("launch")) {
            if (!post)
                return notAllowed("POST");
            if (!codeExecutionAllowed()) {
                respond(HttpResponse::error(403, QStringLiteral("code_execution_forbidden"),
                                            QStringLiteral("this server does not run anything")));
                return;
            }
            if (!m_sessions) {
                respond(HttpResponse::error(503, QStringLiteral("sessions_off"),
                                            QStringLiteral("this server does not run games (serve/sessions)")));
                return;
            }
            const QJsonObject body = QJsonDocument::fromJson(req.body).object();
            const QString version = body.value(QLatin1String("version")).toString();
            if (const QString acting = who.profile.isEmpty() ? currentProfile() : who.profile; isLocalProfile(acting)) {
                respond(HttpResponse::error(403, QStringLiteral("local_profile"), localProfileRefusal(acting)));
                return;
            }
            if (!m_sessions->launch(g->folder, version, &err, nullptr, who.profile)) {
                respond(HttpResponse::error(409, QStringLiteral("cannot_launch"), err));
                return;
            }
            log(QStringLiteral("launch %1%2 for %3")
                    .arg(g->id(), version.isEmpty() ? QString() : QLatin1Char(':') + version,
                         who.profile.isEmpty() ? QStringLiteral("the key") : who.profile));
            respond(HttpResponse::json(QJsonObject{{QStringLiteral("game"), g->id()},
                                                   {QStringLiteral("folder"), g->folder},
                                                   {QStringLiteral("version"), version.isEmpty() ? g->defaultVersionId() : version},
                                                   {QStringLiteral("profile"), who.profile.isEmpty()
                                                                                   ? QJsonValue(QJsonValue::Null)
                                                                                   : QJsonValue(who.profile)}},
                                       202));
            return;
        }
        if (what == QLatin1String("stop")) {
            if (!post)
                return notAllowed("POST");
            for (const SessionInfo &s : runningSessions()) {
                if (s.gameFolder != g->folder)
                    continue;
                if (!who.admin && s.profile != who.profile)
                    return forbidden(QStringLiteral("this session is %1's").arg(s.profile.isEmpty() ? QStringLiteral("someone else") : s.profile));
                if (::kill(pid_t(s.pid), SIGTERM) != 0) {
                    respond(HttpResponse::error(500, QStringLiteral("stop_failed"),
                                                QStringLiteral("cannot stop pid %1: %2").arg(s.pid).arg(QString::fromUtf8(strerror(errno)))));
                    return;
                }
                log(QStringLiteral("stop %1 for %2").arg(g->id(), who.profile.isEmpty() ? QStringLiteral("the key") : who.profile));
                respond(HttpResponse::json(QJsonObject{{QStringLiteral("stopping"), s.toJson()}}, 202));
                return;
            }
            respond(HttpResponse::error(409, QStringLiteral("not_running"), QStringLiteral("the game is not running here")));
            return;
        }
    }
    respond(HttpResponse::error(404, QStringLiteral("not_found"), QStringLiteral("no such path")));
}

// ---- status, starting, autostart -----------------------------------------------

QString ServeStatus::httpUrl() const
{
    const QJsonObject h = info.value(QLatin1String("http")).toObject();
    if (!running || !h.value(QLatin1String("listening")).toBool())
        return QString();
    QString listen = h.value(QLatin1String("listen")).toString();
    if (listen.startsWith(QLatin1String("*:")))
        listen = QStringLiteral("127.0.0.1") + listen.mid(1);
    return QStringLiteral("http://") + listen;
}

ServeStatus serveStatus()
{
    ServeStatus st;
    const auto o = readJsonObject(statusPath());
    if (!o)
        return st;
    st.info = *o;
    st.running = pidAlive(o->value(QLatin1String("pid")).toInteger());
    return st;
}

bool startServeDetached(QString *err)
{
    if (!mkpath(runtimeDir(), err))
        return false;
    QProcess p;
    p.setProgram(QCoreApplication::applicationFilePath());
    p.setArguments({QStringLiteral("serve")});
    p.setStandardInputFile(QProcess::nullDevice());
    // Nothing else trims it, and the runtime dir is usually in memory.
    if (QFileInfo(logPath()).size() > kMaxServeLog) {
        QFile::remove(logPath() + QStringLiteral(".1"));
        QFile::rename(logPath(), logPath() + QStringLiteral(".1"));
    }
    p.setStandardOutputFile(logPath(), QIODevice::Append);
    p.setStandardErrorFile(logPath(), QIODevice::Append);
    if (!p.startDetached()) {
        *err = QStringLiteral("cannot start trebucket serve: %1").arg(p.errorString());
        return false;
    }
    return true;
}

QString serveAutostartFile()
{
    return QStandardPaths::writableLocation(QStandardPaths::GenericConfigLocation)
           + QStringLiteral("/autostart/trebucket-serve.desktop");
}

bool serveAutostart() { return QFileInfo::exists(serveAutostartFile()); }

bool setServeAutostart(bool on, QString *err)
{
    const QString file = serveAutostartFile();
    if (!on) {
        if (QFileInfo::exists(file) && !QFile::remove(file)) {
            *err = QStringLiteral("cannot remove %1").arg(file);
            return false;
        }
        return true;
    }
    if (!mkpath(QFileInfo(file).absolutePath(), err))
        return false;
    const QString text = QStringLiteral(
        "[Desktop Entry]\n"
        "Type=Application\n"
        "Name=trebucket serve\n"
        "Comment=trebucket in the background: launches from the CLI, HTTP and MCP, the local copy\n"
        "Exec=%1 serve\n"
        "Icon=trebucket\n"
        "Terminal=false\n"
        "NoDisplay=true\n"
        "X-GNOME-Autostart-enabled=true\n"
        "X-KDE-autostart-after=panel\n").arg(desktopQuote(QCoreApplication::applicationFilePath()));
    return atomicWrite(file, text.toUtf8(), err);
}

int runServe(const ServeDaemon::Options &opt)
{
    ServeDaemon d(opt);
    QString err;
    if (!d.start(&err)) {
        std::fprintf(stderr, "trebucket: %s\n", err.toUtf8().constData());
        return 1;
    }
    onQuitSignals(&d, [] { QCoreApplication::quit(); });
    return QCoreApplication::exec();
}

} // namespace tb
