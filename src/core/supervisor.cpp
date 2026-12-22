// SPDX-License-Identifier: EUPL-1.2
#include "supervisor.h"
#include "discs.h"
#include "archive.h"
#include "bps.h"
#include "rtpatch.h"
#include "build.h"
#include "datastore.h"
#include "display.h"
#include "hash.h"
#include "inotify.h"
#include "launchspec.h"
#include "localcopy.h"
#include "lock.h"
#include "manifest.h"
#include "patch.h"
#include "gamenetwork.h"
#include "players.h"
#include "process.h"
#include "quitkeys.h"
#include "savestates.h"
#include "profiles.h"
#include "remote.h"
#include "settings.h"
#include "util.h"
#include "wineprefix.h"

#include <QDateTime>
#include <QDir>
#include <QFileInfo>
#include <QJsonArray>
#include <QJsonDocument>
#include <QRegularExpression>
#include <QSet>
#include <QTemporaryFile>

#include <cerrno>
#include <csignal>
#include <cstring>
#include <ctime>
#include <fcntl.h>
#include <memory>
#include <poll.h>
#include <sys/prctl.h>
#include <sys/signalfd.h>
#include <sys/stat.h>
#include <sys/wait.h>
#include <unistd.h>

namespace tb {

// ---- session registry -----------------------------------------------------

QJsonObject SessionInfo::toJson() const
{
    QJsonObject o{{QStringLiteral("pid"), double(pid)},          {QStringLiteral("gameFolder"), gameFolder},
                  {QStringLiteral("game"), gameId},              {QStringLiteral("title"), title},
                  {QStringLiteral("version"), version},          {QStringLiteral("state"), state},
                  {QStringLiteral("started"), started},          {QStringLiteral("log"), log}};
    if (!profile.isEmpty())
        o.insert(QStringLiteral("profile"), profile);
    if (padHelper > 0)
        o.insert(QStringLiteral("padHelper"), double(padHelper));
    if (quitKeys)
        o.insert(QStringLiteral("quitKeys"), true);
    if (!playersFile.isEmpty())
        o.insert(QStringLiteral("playersFile"), playersFile);
    if (!discs.isEmpty())
        o.insert(QStringLiteral("discs"), discs);
    if (!controls.isEmpty())
        o.insert(QStringLiteral("controls"), controls);
    if (!root.isEmpty())
        o.insert(QStringLiteral("root"), root);
    return o;
}

SessionInfo SessionInfo::fromJson(const QJsonObject &o)
{
    SessionInfo s;
    s.pid = o.value(QLatin1String("pid")).toInteger();
    s.gameFolder = o.value(QLatin1String("gameFolder")).toString();
    s.gameId = o.value(QLatin1String("game")).toString();
    s.title = o.value(QLatin1String("title")).toString();
    s.version = o.value(QLatin1String("version")).toString();
    s.profile = o.value(QLatin1String("profile")).toString();
    s.state = o.value(QLatin1String("state")).toString();
    s.started = o.value(QLatin1String("started")).toString();
    s.log = o.value(QLatin1String("log")).toString();
    s.padHelper = o.value(QLatin1String("padHelper")).toInteger();
    s.quitKeys = o.value(QLatin1String("quitKeys")).toBool();
    s.playersFile = o.value(QLatin1String("playersFile")).toString();
    s.discs = o.value(QLatin1String("discs")).toObject();
    s.controls = o.value(QLatin1String("controls")).toObject();
    s.root = o.value(QLatin1String("root")).toString();
    return s;
}

QString sessionsDir() { return runtimeDir() + QStringLiteral("/sessions"); }

QList<SessionInfo> runningSessions()
{
    QList<SessionInfo> out;
    QDir d(sessionsDir());
    for (const QFileInfo &fi : d.entryInfoList({QStringLiteral("*.json")}, QDir::Files, QDir::Name)) {
        const auto o = readJsonObject(fi.filePath());
        if (!o)
            continue;
        const SessionInfo s = SessionInfo::fromJson(*o);
        bool alive = s.pid > 0 && ::kill(pid_t(s.pid), 0) == 0;
        if (alive) {
            // While it prepares, the supervisor may not hold the lock yet.
            alive = s.state == QLatin1String("preparing");
            for (const RunInfo &h : RunLock::probeAll(s.gameFolder))
                alive = alive || (!h.remote && h.pid == s.pid);
        }
        if (!alive) {
            QFile::remove(fi.filePath());
            continue;
        }
        out.append(s);
    }
    return out;
}

// ---- helpers --------------------------------------------------------------

static qint64 nowMs()
{
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return qint64(ts.tv_sec) * 1000 + ts.tv_nsec / 1000000;
}

static QString shellQuote(const QStringList &argv)
{
    static const QRegularExpression safe(QStringLiteral("^[A-Za-z0-9_@%+=:,./-]+$"));
    QStringList out;
    for (const QString &a : argv) {
        if (!a.isEmpty() && safe.match(a).hasMatch())
            out << a;
        else
            out << QLatin1Char('\'') + QString(a).replace(QLatin1Char('\''), QLatin1String("'\\''")) + QLatin1Char('\'');
    }
    return out.join(QLatin1Char(' '));
}

void prepareSupervisorProcess()
{
    sigset_t set;
    sigemptyset(&set);
    sigaddset(&set, SIGCHLD);
    sigaddset(&set, SIGTERM);
    sigaddset(&set, SIGINT);
    sigaddset(&set, SIGHUP);
    sigprocmask(SIG_BLOCK, &set, nullptr);
    signal(SIGPIPE, SIG_IGN);
}

QString workRootFor(const Game &g, const Version &v)
{
    if (!v.workRoot.isEmpty())
        return resolvePath(g.folder, expandTilde(v.workRoot));
    return globalWorkRoot();
}

QStringList workRootsFor(const Game &g)
{
    QStringList roots{defaultWorkRoot(), globalWorkRoot()};
    for (const Version &v : g.versions())
        roots << workRootFor(g, v);
    roots.removeDuplicates();
    return roots;
}

QStringList logFiles(const Game &g, const QString &versionId)
{
    static const QRegularExpression re(QStringLiteral("^(.+)-(\\d{8}-\\d{6})\\.log$"));
    QList<QPair<QString, QString>> found;  // (timestamp, path)
    QDir d(g.logsDir());
    for (const QFileInfo &fi : d.entryInfoList({QStringLiteral("*.log")}, QDir::Files)) {
        const auto m = re.match(fi.fileName());
        if (!m.hasMatch())
            continue;
        if (!versionId.isEmpty() && m.captured(1) != versionId)
            continue;
        found.append({m.captured(2), fi.filePath()});
    }
    std::sort(found.begin(), found.end(), [](const auto &a, const auto &b) { return a.first > b.first; });
    QStringList out;
    for (const auto &f : found)
        out << f.second;
    return out;
}

static IgnoreRules ignoreRulesFor(const Version &v)
{
    IgnoreRules r;
    r.exclude = v.exclude;
    for (const External &e : v.external)
        if (auto p = safeEntryPath(e.path, nullptr))
            r.external << *p;
    if (v.redirectsHome())
        for (const QString &h : v.homeLinks)
            if (auto p = safeEntryPath(QLatin1String(Version::kHomeDir) + QLatin1Char('/') + h, nullptr))
                r.external << *p;
    return r;
}

// Saves a work dir's changes and deletes it. `base` is the work dir path; the
// sidecars are <base>.session.json and <base>.manifest.
static bool saveAndRemoveWorkDir(const Game &g, const Version &v, const QString &profile, const QString &workRoot,
                                 const QString &base, DataStore::Report *report, QStringList *log, QString *err)
{
    const QString manifestPath = base + QStringLiteral(".manifest");
    // A kept build stays; one cut short while being built has nothing to
    // save (the game never ran in it) and is rebuilt on the next launch.
    auto kept = BuildRecord::load(base);
    if (kept && !kept->complete) {
        QFile::remove(base + QStringLiteral(".session.json"));
        return true;
    }
    if (QFileInfo(base).isDir() && QFileInfo::exists(manifestPath)) {
        auto m = Manifest::load(manifestPath, err);
        if (!m)
            return false;
        const DataStore store = DataStore::forVersion(g, v, profile);
        const DiffResult diff = diffTree(base, *m, ignoreRulesFor(v));
        const DataStore::Report r = store.save(base, diff, *m);
        if (report)
            *report = r;
        if (!diff.errors.isEmpty() || !r.ok()) {
            m->save(manifestPath);
            *err = (diff.errors + r.errors).join(QLatin1String("; "));
            return false;
        }
        if (log)
            log->append(QStringLiteral("saved: %1").arg(r.summary()));
        if (kept) {
            m->save(manifestPath);
            kept->storeStamp = store.stamp();
            kept->save();
        }
    }
    if (kept) {
        QFile::remove(base + QStringLiteral(".session.json"));
        return true;
    }
    if (QFileInfo::exists(base) && !removeTree(base, workRoot, err))
        return false;
    QFile::remove(base + QStringLiteral(".session.json"));
    QFile::remove(manifestPath);
    return true;
}

bool recoverWorkDirs(const Game &g, QStringList *log, QStringList *warnings, QString *err)
{
    for (const QString &root : workRootsFor(g)) {
        QDir d(root);
        for (const QFileInfo &fi : d.entryInfoList({QStringLiteral("*.session.json")}, QDir::Files)) {
            const auto o = readJsonObject(fi.filePath());
            if (!o || o->value(QLatin1String("gameFolder")).toString() != g.folder)
                continue;
            const QString base = fi.filePath().chopped(int(strlen(".session.json")));
            const QString vid = o->value(QLatin1String("version")).toString();
            const auto v = g.version(vid);
            if (!v) {
                warnings->append(QStringLiteral("work dir %1 belongs to version '%2', which no longer exists; "
                                                "it was left in place")
                                     .arg(base, vid));
                continue;
            }
            // Into the data dirs of the profile it ran for (sessions from
            // before profiles: of the one in use now).
            const QString profile = o->contains(QLatin1String("profile"))
                                        ? o->value(QLatin1String("profile")).toString()
                                        : currentProfile();
            if (profile != currentProfile()) {
                if (const auto h = RunLock::probe(g.folder, profile)) {
                    warnings->append(QStringLiteral("work dir %1 of %2 left in place: that profile plays the game%3")
                                         .arg(base, profile, h->where()));
                    continue;
                }
            }
            log->append(QStringLiteral("recovering work dir %1 of an earlier session (version %2%3)")
                            .arg(base, vid, profile.isEmpty() ? QString() : QStringLiteral(", profile ") + profile));
            QString e;
            if (!saveAndRemoveWorkDir(g, *v, profile, root, base, nullptr, log, &e)) {
                *err = QStringLiteral("unsaved changes of an earlier session in %1 could not be saved: %2. "
                                      "Fix the problem, or delete that dir (its changes are then lost).")
                           .arg(base, e);
                return false;
            }
        }
    }
    return true;
}

// ---- the session ----------------------------------------------------------

namespace {

class Session {
public:
    Session(int eventFd, bool buildOnly, bool update, const QStringList &players, std::optional<bool> network)
        : m_eventFd(eventFd), m_buildOnly(buildOnly), m_update(update), m_playerRefs(players), m_networkSwitch(network) {}
    ~Session();

    int run(const QString &folder, const QString &versionId);
    void emitEnded(int rc);

private:
    void emitEvent(const QJsonObject &o);
    void status(const QString &msg);
    void warn(const QString &msg);
    int fail(const QString &code, const QString &msg, int rc = 1);
    void log(const QString &line);
    void setState(const QString &state);
    bool openLog(QString *err);
    void pruneLogs();

    bool prepareArchive(QString *err);
    bool checkSources(QString *err);
    bool writeSessionSidecar(QString *err);
    bool buildTree(QMap<QString, QString> *origin, QString *err);
    std::optional<QString> runExtractor(const QStringList &command, const QString &file, QString *err);
    bool prepareKept(QString *err);
    bool reuseBuild(const BuildCheck &c, QString *err);
    bool rebuild(const QString &why, QString *err);
    bool restoreFromSources(const QStringList &paths, QString *why);
    bool linkExternals(QString *err);
    bool applyPatches(QMap<QString, QString> *origin, QString *err);
    // noNetwork: cut off the network (SpawnSpec::noNetwork), for the game.
    pid_t spawn(const QStringList &argv, const EnvList &extraEnv, QString *err, bool noNetwork = false);
    bool settleWineserver(QString *err);
    int runAndWait(const QStringList &argv, const EnvList &extraEnv, bool all, QString *err);
    // all: until no descendant is left. game: the game itself (processes
    // options apply, checkpoints from `w`).
    int waitFor(pid_t pid, bool all, TreeWatcher *w = nullptr, bool game = false);
    bool findOutside();
    void checkIgnored();
    void signalOutside(int sig);
    void handleSignals();
    void requestStop();
    void checkpoint();
    bool finishArchive(QString *err);
    bool setUpHome(QString *err);
    void cleanupUnstarted();
    void dropDiscsIfAsked();
    void recordStats();
    void syncLocalCopy(const QString &when);
    // A remote game (core/remote.h): `trebucket __remote STEP …`.
    bool runRemoteHelper(const QString &step, QString *err);
    // The gamepad mapping's helper (`trebucket __padmap`), for the game's
    // run only; the waits do not count it as part of the game.
    void startPad();
    void stopPad();
    void startQuitKeyboard();
    void typeQuitKeys();
    void terminateGame();
    bool onlyPadLeft() const;
    pid_t m_padPid = -1;

    int m_eventFd;
    bool m_buildOnly = false;
    bool m_update = false;    // a remote game: fetch what changed on the server first
    QStringList m_playerRefs; // who plays a split game, as asked
    QList<Player> m_players;  // and the same as checked (core/players.h)
    bool m_remote = false;
    int m_logFd = -1;
    int m_sfd = -1;
    Game m_game;
    Version m_v;
    LaunchSpec m_spec;
    std::unique_ptr<RunLock> m_lock;
    std::unique_ptr<FileLock> m_hereLock;   // lockGameHere
    QString m_profile;
    bool m_lockLostLogged = false;
    void checkLock();
    QString m_logPath;
    QString m_sessionFile;
    SessionInfo m_info;

    QString m_workRoot, m_workDir;
    Manifest m_manifest;
    DataStore m_store;
    IgnoreRules m_ignore;
    DataStore::Report m_total;
    int m_checkpoints = 0;
    RegistryCapture m_registry;

    // A kept build (build.h): the record as written at launch, the lock
    // held while the session uses the dir, the source stamps found now.
    bool m_kept = false;
    bool m_reloadGame = false;  // the local copy changed the game's files
    BuildRecord m_record;
    std::unique_ptr<FileLock> m_buildLock;
    QList<SourceStamp> m_sources;
    BackgroundHasher m_hasher;
    bool m_built = false;   // build-only: the build was made

    bool m_stopRequested = false;
    qint64 m_killDeadline = 0;
    // processes.quitKeys: typed at m_quitTypeAt (a moment after the stop
    // request, for the kiosk to hand the focus back), SIGTERM at
    // m_quitDeadline if the game is still there.
    QuitKeyboard m_quitKeyboard;
    QList<QList<int>> m_quitCombos;
    qint64 m_quitTypeAt = 0, m_quitDeadline = 0;
    // processes.waitFor: matching processes outside the tree, waited for once
    // the tree is gone; only those started since the game (start ticks).
    quint64 m_gameStartTicks = 0;
    QList<pid_t> m_outside;
    // processes.ignore: stopped when only they were left.
    QList<pid_t> m_ignoredStopped;
    qint64 m_ignoredKillDeadline = 0;
    bool m_started = false;
    bool m_noNetwork = false;   // the game starts cut off the network
    std::optional<bool> m_networkSwitch;  // launch --network=on|off
    bool m_discsPrepared = false;   // the disc cache was filled (or tried)
    qint64 m_startMs = 0, m_endMs = 0;
    int m_gameStatus = -1;
    QString m_error, m_errorCode;
    QStringList m_warnings;
};

Session::~Session()
{
    stopPad();
    if (m_sfd >= 0)
        ::close(m_sfd);
    if (m_logFd >= 0)
        ::close(m_logFd);
    if (!m_sessionFile.isEmpty())
        QFile::remove(m_sessionFile);
}

void Session::emitEvent(const QJsonObject &o)
{
    if (m_eventFd < 0)
        return;
    QByteArray line = toJson(QJsonValue(o), true);
    line += '\n';
    const char *p = line.constData();
    qsizetype left = line.size();
    while (left > 0) {
        const ssize_t w = ::write(m_eventFd, p, size_t(left));
        if (w < 0 && errno == EINTR)
            continue;
        if (w <= 0) {
            m_eventFd = -1;  // reader went away (GUI quit, CLI detached)
            return;
        }
        p += w;
        left -= w;
    }
}

void Session::log(const QString &line)
{
    if (m_logFd < 0)
        return;
    const QByteArray b = enc(QStringLiteral("[trebucket %1] %2\n")
                                 .arg(QDateTime::currentDateTime().toString(QStringLiteral("HH:mm:ss")), line));
    (void)!::write(m_logFd, b.constData(), size_t(b.size()));
}

void Session::status(const QString &msg)
{
    emitEvent({{QStringLiteral("event"), QStringLiteral("status")}, {QStringLiteral("message"), msg}});
}

void Session::warn(const QString &msg)
{
    m_warnings << msg;
    log(QStringLiteral("warning: ") + msg);
    emitEvent({{QStringLiteral("event"), QStringLiteral("warning")}, {QStringLiteral("message"), msg}});
}

int Session::fail(const QString &code, const QString &msg, int rc)
{
    m_error = msg;
    m_errorCode = code;
    log(QStringLiteral("error: ") + msg);
    emitEvent({{QStringLiteral("event"), QStringLiteral("error")},
               {QStringLiteral("code"), code},
               {QStringLiteral("message"), msg}});
    return rc;
}

void Session::setState(const QString &state)
{
    m_info.state = state;
    if (m_sessionFile.isEmpty())
        return;
    atomicWrite(m_sessionFile, toJson(m_info.toJson()));
}

bool Session::openLog(QString *err)
{
    if (!mkpath(m_game.logsDir(), err))
        return false;
    m_logPath = m_game.logsDir() + QLatin1Char('/') + m_v.id + QLatin1Char('-') + timestampForFile() + QStringLiteral(".log");
    m_logFd = ::open(enc(m_logPath).constData(), O_WRONLY | O_CREAT | O_APPEND | O_CLOEXEC, 0644);
    if (m_logFd < 0) {
        *err = QStringLiteral("cannot create log %1: %2").arg(m_logPath, dec(strerror(errno)));
        return false;
    }
    return true;
}

void Session::pruneLogs()
{
    const QStringList logs = logFiles(m_game, m_v.id);
    for (int i = logsToKeep(); i < logs.size(); ++i)
        QFile::remove(logs.at(i));
}

pid_t Session::spawn(const QStringList &argv, const EnvList &extraEnv, QString *err, bool noNetwork)
{
    SpawnSpec sp;
    sp.noNetwork = noNetwork;
    sp.argv = argv;
    sp.workingDir = m_spec.workingDir;
    EnvList env = m_spec.env;
    env += extraEnv;
    sp.env = mergedEnvironment(env);
    sp.stdoutFd = m_logFd;
    sp.stderrFd = m_logFd;
    sp.newSession = true;
    return spawnProcess(sp, err);
}

int Session::runAndWait(const QStringList &argv, const EnvList &extraEnv, bool all, QString *err)
{
    log(QStringLiteral("running: ") + shellQuote(argv));
    const pid_t pid = spawn(argv, extraEnv, err);
    if (pid < 0)
        return -1;
    const int st = waitFor(pid, all);
    log(QStringLiteral("%1: %2").arg(QFileInfo(argv.first()).fileName(), describeWaitStatus(st)));
    return st;
}

// Wine opens a program's sockets in its wineserver, so the game gets the
// network of the server it talks to. One already running for the prefix in
// another network namespace (left over from the prefix setup, which can run
// a few seconds longer, or started outside trebucket) is stopped before the
// game starts: it would connect a game that is cut off, or cut off one that
// is not.
bool Session::settleWineserver(QString *err)
{
    if (!m_v.isWine() || m_spec.winePrefix.isEmpty() || m_spec.wineserver.isEmpty())
        return true;
    pid_t ws = runningWineserver(m_spec.winePrefix);
    if (!ws || (!m_noNetwork && netNamespaceOf(ws) == netNamespaceOf(0)))
        return true;
    log(QStringLiteral("stopping the wineserver of %1 (pid %2): it runs %3")
            .arg(m_spec.winePrefix)
            .arg(ws)
            .arg(m_noNetwork ? QStringLiteral("with the network") : QStringLiteral("cut off the network")));
    QString e;
    runAndWait({m_spec.wineserver, QStringLiteral("-k")}, {}, false, &e);
    for (int i = 0; i < 50 && (ws = runningWineserver(m_spec.winePrefix)); ++i) {
        if (i == 30)
            ::kill(ws, SIGKILL);
        struct timespec ts{0, 100 * 1000 * 1000};
        nanosleep(&ts, nullptr);
    }
    if (!ws)
        return true;
    const QString msg = QStringLiteral("the wineserver of %1 (pid %2) does not stop").arg(m_spec.winePrefix).arg(ws);
    if (!m_noNetwork) {
        warn(msg + QStringLiteral(": the game may not reach the network"));
        return true;
    }
    *err = msg + QStringLiteral(": the game would reach the network through it");
    return false;
}

void Session::handleSignals()
{
    struct signalfd_siginfo si;
    while (::read(m_sfd, &si, sizeof(si)) == sizeof(si)) {
        if (si.ssi_signo == SIGTERM || si.ssi_signo == SIGINT)
            requestStop();
    }
}

void Session::requestStop()
{
    if (m_quitTypeAt || m_quitDeadline) {
        log(QStringLiteral("stop requested again: not waiting for the quit keys"));
        m_quitTypeAt = m_quitDeadline = 0;
        terminateGame();
        return;
    }
    if (m_stopRequested) {
        log(QStringLiteral("stop requested again: killing"));
        signalDescendants(SIGKILL);
        signalOutside(SIGKILL);
        return;
    }
    m_stopRequested = true;
    status(QStringLiteral("Stopping…"));
    if (m_started && m_quitKeyboard.isOpen()) {
        log(QStringLiteral("stop requested: typing %1 (processes.quitKeys), SIGTERM in %2 s")
                .arg(m_v.processes.quitKeys.join(QLatin1String(", ")))
                .arg(m_v.processes.quitSeconds));
        m_quitTypeAt = nowMs() + 300;
        return;
    }
    log(QStringLiteral("stop requested"));
    terminateGame();
}

void Session::typeQuitKeys()
{
    m_quitTypeAt = 0;
    m_quitKeyboard.type(m_quitCombos);
    m_quitDeadline = nowMs() + m_v.processes.quitSeconds * 1000LL;
}

void Session::terminateGame()
{
    signalDescendants(SIGTERM);
    signalOutside(SIGTERM);
    if (m_v.isWine() && !m_spec.wineserver.isEmpty()) {
        QString e;
        spawn({m_spec.wineserver, QStringLiteral("-k")}, {}, &e);
    }
    m_killDeadline = nowMs() + 5000;
}

void Session::signalOutside(int sig)
{
    for (pid_t p : std::as_const(m_outside))
        ::kill(p, sig);
}

// Processes of this user started since the game that match waitFor and are
// not ours (the tree is gone when this is asked). New ones are logged.
bool Session::findOutside()
{
    const uid_t me = getuid();
    QList<pid_t> found;
    for (const ProcInfo &p : listProcesses()) {
        if (p.uid != me || p.pid == getpid() || p.startTicks < m_gameStartTicks)
            continue;
        if (!processMatches(p.pid, m_v.processes.waitFor))
            continue;
        found << p.pid;
        if (!m_outside.contains(p.pid))
            log(QStringLiteral("waiting for %1, started outside the session (processes.waitFor)").arg(processLabel(p.pid, m_v.processes.waitFor)));
    }
    m_outside = found;
    return !found.isEmpty();
}

// Wine's own processes, which end with wineserver once the game's are gone.
static bool wineSystemProcess(pid_t pid)
{
    static const QStringList names{QStringLiteral("wineserver*"),   QStringLiteral("services.exe"),
                                   QStringLiteral("winedevice.exe"), QStringLiteral("plugplay.exe"),
                                   QStringLiteral("svchost.exe"),    QStringLiteral("rpcss.exe"),
                                   QStringLiteral("explorer.exe"),   QStringLiteral("conhost.exe")};
    return processMatches(pid, names);
}

// processes.ignore: when every process left in the tree (Wine's own aside)
// matches, stop them; they get SIGKILL 5 s later.
void Session::checkIgnored()
{
    if (!m_ignoredStopped.isEmpty())
        return;
    QList<pid_t> left;
    for (pid_t p : descendantsOf(getpid())) {
        if (p == m_padPid || (m_v.isWine() && wineSystemProcess(p)))
            continue;
        if (!processMatches(p, m_v.processes.ignore))
            return;
        left << p;
    }
    if (left.isEmpty())
        return;
    QStringList names;
    for (pid_t p : std::as_const(left))
        names << processLabel(p, m_v.processes.ignore);
    log(QStringLiteral("only ignored processes left (processes.ignore), stopping: ") + names.join(QLatin1String(", ")));
    for (pid_t p : std::as_const(left))
        ::kill(p, SIGTERM);
    m_ignoredStopped = left;
    m_ignoredKillDeadline = nowMs() + 5000;
}

int Session::waitFor(pid_t pid, bool all, TreeWatcher *w, bool game)
{
    int pidStatus = -1;
    bool pidDone = pid <= 0;
    qint64 due = 0, firstEvent = 0;
    qint64 periodic = (w && w->degraded()) ? nowMs() + 60000 : 0;
    qint64 lockCheck = m_lock ? nowMs() + RunLock::kBeatSeconds * 1000 : 0;
    const bool watching = w && !w->degraded();
    const bool ignoring = game && all && !m_v.processes.ignore.isEmpty();
    const bool outsideWanted = game && all && !m_v.processes.waitFor.isEmpty();
    qint64 ignoreCheck = ignoring ? nowMs() + 1000 : 0;
    qint64 outsideSince = 0, outsideCheck = 0;
    bool outsideSeen = false;
    for (;;) {
        bool none = false;
        for (;;) {
            int st;
            const pid_t r = waitpid(-1, &st, WNOHANG);
            if (r > 0) {
                if (r == pid) {
                    pidStatus = st;
                    pidDone = true;
                }
                if (r == m_padPid) {
                    m_padPid = -1;
                    log(QStringLiteral("the gamepad mapping stopped (%1)").arg(describeWaitStatus(st)));
                    if (!m_stopRequested)
                        warn(QStringLiteral("the gamepad mapping stopped (%1); see the log").arg(describeWaitStatus(st)));
                }
                continue;
            }
            if (r < 0 && errno == ECHILD)
                none = true;
            else if (r == 0 && all && m_padPid > 0 && onlyPadLeft())
                none = true;
            break;
        }
        if (!all && pidDone)
            break;
        if (none) {
            if (!outsideWanted)
                break;
            // The tree is gone; a launcher may have handed the game over.
            const qint64 t = nowMs();
            if (!outsideSince) {
                outsideSince = outsideCheck = t;
                ignoreCheck = 0;
                log(QStringLiteral("the launched processes have exited; looking for processes.waitFor (%1 s)")
                        .arg(m_v.processes.waitForSeconds));
            }
            if (t >= outsideCheck) {
                if (findOutside()) {
                    outsideSeen = true;
                    if (m_stopRequested)
                        signalOutside(SIGTERM);  // found after the stop
                } else if (outsideSeen || m_stopRequested
                           || t - outsideSince >= m_v.processes.waitForSeconds * 1000LL) {
                    log(outsideSeen ? QStringLiteral("the processes.waitFor processes have exited")
                                    : QStringLiteral("no process matching processes.waitFor appeared"));
                    break;
                }
                outsideCheck = t + 1000;
            }
        }
        qint64 now = nowMs();
        if (m_quitTypeAt && now >= m_quitTypeAt) {
            typeQuitKeys();
            now = nowMs();
        }
        if (m_quitDeadline && now >= m_quitDeadline) {
            log(QStringLiteral("still running %1 s after the quit keys: SIGTERM").arg(m_v.processes.quitSeconds));
            m_quitDeadline = 0;
            terminateGame();
        }
        if (m_killDeadline && now >= m_killDeadline) {
            log(QStringLiteral("processes did not exit after SIGTERM: killing"));
            signalDescendants(SIGKILL);
            signalOutside(SIGKILL);
            m_killDeadline = 0;
        }
        if (m_ignoredKillDeadline && now >= m_ignoredKillDeadline) {
            const QList<pid_t> still = descendantsOf(getpid());
            for (pid_t p : std::as_const(m_ignoredStopped))
                if (still.contains(p)) {
                    log(QStringLiteral("%1 did not exit after SIGTERM: killing").arg(processLabel(p)));
                    ::kill(p, SIGKILL);
                }
            m_ignoredKillDeadline = 0;
        }
        if (ignoreCheck && now >= ignoreCheck) {
            checkIgnored();
            ignoreCheck = nowMs() + 2000;
        }
        if (watching && w->degraded() && !periodic) {
            warn(w->degradedReason());
            periodic = now + 60000;
        }
        if (due && now >= due) {
            checkpoint();
            due = firstEvent = 0;
        }
        if (periodic && now >= periodic) {
            checkpoint();
            periodic = nowMs() + 60000;
        }
        if (lockCheck && now >= lockCheck) {
            checkLock();
            lockCheck = m_lockLostLogged ? 0 : nowMs() + RunLock::kBeatSeconds * 1000;
        }
        now = nowMs();
        qint64 timeout = -1;
        for (qint64 t : {m_killDeadline, m_quitTypeAt, m_quitDeadline, due, periodic, lockCheck, m_ignoredKillDeadline,
                         ignoreCheck, outsideCheck})
            if (t)
                timeout = timeout < 0 ? t - now : qMin(timeout, t - now);
        struct pollfd fds[2];
        fds[0] = {m_sfd, POLLIN, 0};
        fds[1] = {watching ? w->fd() : -1, POLLIN, 0};
        const int n = poll(fds, watching ? 2 : 1, timeout < 0 ? -1 : int(qMax<qint64>(0, timeout)));
        if (n < 0)
            continue;
        if (fds[0].revents)
            handleSignals();
        if (watching && fds[1].revents) {
            bool overflow = false;
            if (w->process(&overflow)) {
                now = nowMs();
                if (!firstEvent)
                    firstEvent = now;
                due = qMin(now + 3000, firstEvent + 30000);
            }
        }
    }
    return pidStatus;
}

// The heartbeat stopped long enough (a suspend, a lost share) for another
// machine to take the game over. This session keeps running; its saves are
// still kept, but both machines now write the same data dir.
void Session::checkLock()
{
    if (!m_lock || m_lockLostLogged || !m_lock->lost())
        return;
    m_lockLostLogged = true;
    const QString msg = QStringLiteral("warning: %1 took over this game's lock while this session was not answering "
                                       "(suspended?); quit one of the two to keep the saves apart")
                            .arg(m_lock->lostTo());
    log(msg);
    status(msg);
}

void Session::checkpoint()
{
    const DiffResult diff = diffTree(m_workDir, m_manifest, m_ignore);
    if (diff.changes.isEmpty() && diff.touched.isEmpty())
        return;
    const DataStore::Report r = m_store.save(m_workDir, diff, m_manifest);
    QString e;
    if (!m_manifest.save(m_workDir + QStringLiteral(".manifest"), &e))
        warn(e);
    for (const QString &x : diff.errors + r.errors)
        log(QStringLiteral("checkpoint: ") + x);
    if (diff.changes.isEmpty())
        return;
    ++m_checkpoints;
    m_total.changed += r.changed;
    m_total.added += r.added;
    m_total.deleted += r.deleted;
    m_total.reverted += r.reverted;
    log(QStringLiteral("checkpoint: %1").arg(r.summary()));
    emitEvent({{QStringLiteral("event"), QStringLiteral("checkpoint")},
               {QStringLiteral("changed"), r.changed},
               {QStringLiteral("new"), r.added},
               {QStringLiteral("deleted"), r.deleted}});
}

// The layers and patches are there; read-only archives made so; with
// verifyBeforeLaunch, archives checked against their sha256 (taking the
// hash of a kept build's check where it has one).
bool Session::checkSources(QString *err)
{
    for (int i = 0; i < m_v.layers.size(); ++i) {
        const Layer &l = m_v.layers[i];
        const QString path = m_game.layerPath(l);
        if (!l.isArchive()) {
            if (!QFileInfo(path).isDir()) {
                *err = QStringLiteral("layer folder not found: %1").arg(path);
                return false;
            }
            continue;
        }
        if (!QFileInfo(path).isFile()) {
            *err = QStringLiteral("archive not found: %1").arg(path);
            return false;
        }
        if (m_v.readOnlyArchive) {
            struct stat st;
            if (stat(enc(path).constData(), &st) == 0 && (st.st_mode & 0222))
                ::chmod(enc(path).constData(), st.st_mode & ~0222);
        }
        if (!m_v.verifyBeforeLaunch)
            continue;
        if (l.sha256.isEmpty()) {
            warn(QStringLiteral("verifyBeforeLaunch is set but %1 has no sha256; run `trebucket verify --store`")
                     .arg(l.path));
            continue;
        }
        QString h;
        if (i < m_sources.size() && m_sources[i].path == path && !m_sources[i].file.hash.isEmpty()) {
            h = m_sources[i].file.hash;
        } else {
            status(QStringLiteral("Verifying %1…").arg(QFileInfo(path).fileName()));
            QString e;
            h = QString::fromLatin1(sha256File(path, &e, [this](qint64 done, qint64 total) {
                emitEvent({{QStringLiteral("event"), QStringLiteral("progress")},
                           {QStringLiteral("phase"), QStringLiteral("verify")},
                           {QStringLiteral("done"), double(done)},
                           {QStringLiteral("total"), double(total)}});
            }));
            if (h.isEmpty()) {
                *err = e;
                return false;
            }
            if (i < m_sources.size() && m_sources[i].path == path)
                m_sources[i].file.hash = h;
        }
        if (h != l.sha256) {
            *err = QStringLiteral("archive checksum mismatch (bit rot or a changed file): %1").arg(path);
            return false;
        }
    }
    for (const PatchRef &p : m_v.patches) {
        const QString path = m_game.patchPath(p);
        if (!QFileInfo(path).isFile()) {
            *err = QStringLiteral("patch not found: %1").arg(path);
            return false;
        }
    }
    return true;
}

bool Session::writeSessionSidecar(QString *err)
{
    const QJsonObject side{{QStringLiteral("gameFolder"), m_game.folder},
                           {QStringLiteral("version"), m_v.id},
                           {QStringLiteral("profile"), m_profile},
                           {QStringLiteral("workDir"), m_workDir},
                           {QStringLiteral("pid"), double(getpid())},
                           {QStringLiteral("started"), nowIso()}};
    if (!atomicWrite(m_workDir + QStringLiteral(".session.json"), toJson(side), err))
        return false;
    m_spec = buildLaunchSpec(m_game, m_v, m_workDir, m_players);
    if (!m_spec.errors.isEmpty()) {
        *err = m_spec.errors.join(QLatin1String("; "));
        return false;
    }
    return true;
}

bool Session::prepareArchive(QString *err)
{
    if (m_v.layers.isEmpty()) {
        *err = QStringLiteral("source.layers is empty");
        return false;
    }
    m_workRoot = workRootFor(m_game, m_v);
    if (!QFileInfo(m_workRoot).isDir()) {
        if (!mkpath(m_workRoot, err))
            return false;
        ::chmod(enc(m_workRoot).constData(), 0700);
    }
    m_ignore = ignoreRulesFor(m_v);
    m_store = DataStore::forVersion(m_game, m_v, m_profile);
    if (m_v.keepBuild)
        return prepareKept(err);

    // A build kept while keepBuild was on is of no use now.
    const QString kept = keptBuildDir(m_game, m_v);
    if (QFileInfo::exists(buildRecordPath(kept))) {
        QString e;
        if (removeBuild(kept, m_workRoot, false, &e))
            log(QStringLiteral("removed the kept build %1 (keepBuild is off)").arg(kept));
        else
            warn(QStringLiteral("the kept build %1 was left in place: %2").arg(kept, e));
    }

    if (!checkSources(err))
        return false;
    QByteArray tmpl = enc(m_workRoot + QLatin1Char('/') + m_game.id() + QLatin1Char('-') + m_v.id + QStringLiteral("-XXXXXX"));
    if (!mkdtemp(tmpl.data())) {
        *err = QStringLiteral("cannot create a work dir in %1: %2").arg(m_workRoot, dec(strerror(errno)));
        return false;
    }
    m_workDir = QString::fromUtf8(tmpl);
    if (!writeSessionSidecar(err))
        return false;
    return buildTree(nullptr, err);
}

// Runs a layer's extractor (layerExtractor()) on `file`, into a new folder
// in the work root (so its files can be moved into the work dir). Returns
// the folder, or nullopt with `err` set (the folder is gone then).
std::optional<QString> Session::runExtractor(const QStringList &command, const QString &file, QString *err)
{
    QByteArray tmpl = enc(m_workRoot + QStringLiteral("/.tb-unpack-XXXXXX"));
    if (!mkdtemp(tmpl.data())) {
        *err = QStringLiteral("cannot create a folder in %1: %2").arg(m_workRoot, dec(strerror(errno)));
        return std::nullopt;
    }
    const QString out = QString::fromUtf8(tmpl);
    const auto fail = [&](const QString &why) {
        *err = why;
        QString e;
        removeTree(out, m_workRoot, &e);
        return std::nullopt;
    };
    SpawnSpec sp;
    sp.argv = extractorArgv(command, file, out, m_game.folder);
    if (const QString r = runner(sp.argv.value(0)); !r.isEmpty())
        sp.argv[0] = r;
    sp.workingDir = m_game.folder;
    sp.stdoutFd = m_logFd;
    sp.stderrFd = m_logFd;
    const QString program = QFileInfo(sp.argv.value(0)).fileName();
    status(QStringLiteral("Unpacking %1…").arg(QFileInfo(file).fileName()));
    log(QStringLiteral("running: ") + shellQuote(sp.argv));
    QString e;
    const pid_t pid = spawnProcess(sp, &e);
    if (pid < 0)
        return fail(QStringLiteral("extractor for %1: %2").arg(QFileInfo(file).fileName(), e));
    const int st = waitFor(pid, false);
    log(QStringLiteral("%1: %2").arg(program, describeWaitStatus(st)));
    if (st == -1 || !WIFEXITED(st) || WEXITSTATUS(st) != 0)
        return fail(QStringLiteral("%1 could not unpack %2 (%3); its output is in the log")
                        .arg(program, QFileInfo(file).fileName(), describeWaitStatus(st)));
    if (QDir(out).isEmpty(QDir::AllEntries | QDir::NoDotAndDotDot | QDir::Hidden | QDir::System))
        return fail(QStringLiteral("%1 put nothing in {out} for %2").arg(program, QFileInfo(file).fileName()));
    return out;
}

// The layers, the patches, the data dirs and the external links into
// m_workDir (empty), and its manifest saved. With `origin`, which layer
// ("0", "1", …) or patch ("p0", …) each path came from; the hashes of the
// tracked files of folder layers go into m_sources.
bool Session::buildTree(QMap<QString, QString> *origin, QString *err)
{
    m_manifest = Manifest{};
    const int n = int(m_v.layers.size());
    for (int i = 0; i < n; ++i) {
        const Layer &l = m_v.layers[i];
        const QString path = m_game.layerPath(l);
        status(n > 1 ? QStringLiteral("Extracting layer %1/%2…").arg(i + 1).arg(n) : QStringLiteral("Extracting…"));
        ExtractOptions opts;
        opts.encoding = l.encoding.isEmpty() ? m_v.encoding : l.encoding;
        if (m_v.maxSize > 0)
            opts.limits.maxSize = m_v.maxSize;
        if (m_v.maxFiles > 0)
            opts.limits.maxFiles = m_v.maxFiles;
        opts.skip = m_ignore.external;
        opts.map.strip = l.strip;
        opts.map.into = l.into;
        opts.map.include = l.include;
        opts.map.exclude = l.exclude;
        opts.overlay = i > 0;
        opts.progress = [this](qint64 done, qint64 total) {
            emitEvent({{QStringLiteral("event"), QStringLiteral("progress")},
                       {QStringLiteral("phase"), QStringLiteral("extract")},
                       {QStringLiteral("done"), double(done)},
                       {QStringLiteral("total"), double(total)}});
        };
        SourceStamp *stamp = origin && i < m_sources.size() && m_sources[i].kind == QLatin1String("folder")
                                 ? &m_sources[i]
                                 : nullptr;
        QHash<QString, QString> tracked;  // path in the folder -> in the work dir
        if (origin) {
            const QString tag = QString::number(i);
            opts.placed = [origin, tag, stamp, &tracked](const QString &from, const QString &rel) {
                origin->insert(rel, tag);
                if (stamp && stamp->files.contains(from))
                    tracked.insert(from, rel);
            };
        }
        const qint64 t0 = nowMs();
        const QStringList extractor = layerExtractor(l);
        ExtractResult ex;
        if (!extractor.isEmpty()) {
            // The program unpacks the file into a folder of its own, whose
            // files are then moved in like a folder layer's.
            const auto unpacked = runExtractor(extractor, path, &ex.error);
            if (unpacked) {
                opts.move = true;
                ex = copyFolder(*unpacked, m_workDir, opts, &m_manifest);
                QString e;
                if (!removeTree(*unpacked, m_workRoot, &e))
                    warn(e);
            }
        } else {
            ex = l.isArchive() ? extractArchive(path, m_workDir, opts, &m_manifest)
                               : copyFolder(path, m_workDir, opts, &m_manifest);
        }
        for (const QString &w : ex.warnings)
            warn(w);
        if (!ex.ok) {
            *err = n > 1 ? QStringLiteral("layer %1 (%2): %3").arg(i + 1).arg(l.path, ex.error) : ex.error;
            return false;
        }
        // The copy's hash, before a later layer replaces the file.
        for (auto it = tracked.cbegin(); it != tracked.cend(); ++it)
            stamp->files[it.key()].hash = m_manifest.original.value(it.value()).hash;
        log(QStringLiteral("%1 %2 files (%3 MB) in %4 s%5")
                .arg(!extractor.isEmpty() ? QStringLiteral("unpacked")
                     : l.isArchive()      ? QStringLiteral("extracted")
                                          : QStringLiteral("copied"))
                .arg(ex.files)
                .arg(ex.bytes >> 20)
                .arg(double(nowMs() - t0) / 1000.0, 0, 'f', 1)
                .arg(n > 1 ? QStringLiteral(" from layer %1/%2 %3").arg(i + 1).arg(n).arg(l.path) : QString()));
    }

    if (!applyPatches(origin, err))
        return false;

    QStringList applyWarnings;
    if (!m_store.apply(m_workDir, m_manifest, &applyWarnings, err))
        return false;
    for (const QString &w : applyWarnings)
        warn(w);
    if (!linkExternals(err))
        return false;
    if (!m_manifest.save(m_workDir + QStringLiteral(".manifest"), err))
        return false;
    return true;
}

static qint64 manifestBytes(const Manifest &m)
{
    qint64 n = 0;
    for (const Entry &e : m.current)
        if (e.type == EntryType::File)
            n += e.size;
    return n;
}

bool Session::prepareKept(QString *err)
{
    m_kept = true;
    const QString dir = keptBuildDir(m_game, m_v);
    m_buildLock = lockBuild(dir, 0);
    if (!m_buildLock) {
        status(QStringLiteral("Waiting for the kept build…"));
        m_buildLock = lockBuild(dir, 60000);
        if (!m_buildLock) {
            *err = QStringLiteral("the kept build %1 is in use (being removed?)").arg(dir);
            return false;
        }
    }
    status(QStringLiteral("Checking the build…"));
    QString hashing;
    const BuildCheck c = checkBuild(m_game, m_v, true, [this, &hashing](const QString &path, qint64 done, qint64 total) {
        if (path != hashing) {
            hashing = path;
            status(QStringLiteral("Checking %1…").arg(QFileInfo(path).fileName()));
        }
        emitEvent({{QStringLiteral("event"), QStringLiteral("progress")},
                   {QStringLiteral("phase"), QStringLiteral("verify")},
                   {QStringLiteral("done"), double(done)},
                   {QStringLiteral("total"), double(total)}});
    });
    m_sources = c.now;
    if (!m_buildOnly && c.usable() && !c.missing.isEmpty()) {
        // A remote game whose sources were deleted after building (keepSources off) or not fetched.
        const QString msg = QStringLiteral("source%1 not found, launching the kept build as it is: %2")
                                .arg(c.missing.size() == 1 ? QString() : QStringLiteral("s"), c.missing.join(QLatin1String(", ")));
        if (m_remote)
            log(msg);
        else
            warn(msg);
        for (const QString &ch : c.changes)
            log(QStringLiteral("not rebuilt for now: %1").arg(ch));
        m_sources = c.record->sources;  // as built: they may come back unchanged
        return reuseBuild(c, err);
    }
    if (!m_buildOnly && c.reusable())
        return reuseBuild(c, err);
    QString why = m_buildOnly                 ? QStringLiteral("asked for")
                  : !c.exists                 ? QStringLiteral("no kept build yet")
                                              : c.changes.join(QLatin1String("; "));
    return rebuild(why, err);
}

bool Session::reuseBuild(const BuildCheck &c, QString *err)
{
    m_record = *c.record;
    m_workDir = m_record.dir;
    log(QStringLiteral("using the kept build %1 (built %2)").arg(m_workDir, m_record.built));
    // Read-only archives, as on any launch.
    if (m_v.readOnlyArchive)
        for (const Layer &l : m_v.layers) {
            const QString path = m_game.layerPath(l);
            struct stat st;
            if (l.isArchive() && stat(enc(path).constData(), &st) == 0 && (st.st_mode & 0222))
                ::chmod(enc(path).constData(), st.st_mode & ~0222);
        }
    auto m = Manifest::load(m_workDir + QStringLiteral(".manifest"), err);
    if (!m) {
        if (!c.missing.isEmpty())
            return false;
        return rebuild(QStringLiteral("its manifest cannot be read"), err);
    }
    m_manifest = *m;
    if (!writeSessionSidecar(err))
        return false;

    // Saves made elsewhere (another machine, or a throwaway session before
    // keepBuild): copied in, unless the build holds changes the data dirs
    // no longer have, which only the sources can undo.
    const QString storeStamp = m_store.stamp();
    if (storeStamp != m_record.storeStamp) {
        QStringList uncovered;
        QString what;
        if (!storeCoversBuild(m_store, m_manifest, m_ignore, &uncovered)) {
            what = QStringLiteral("the data dirs no longer hold %1 change%2 in it (%3)")
                               .arg(uncovered.size())
                               .arg(uncovered.size() == 1 ? QString() : QStringLiteral("s"))
                               .arg(uncovered.mid(0, 3).join(QLatin1String(", ")));
            // Another profile's changes, or ones reset elsewhere: those
            // files come back from their layers; a rebuild if they cannot.
            QString why;
            status(QStringLiteral("Restoring files from the sources…"));
            if (c.missing.isEmpty() && restoreFromSources(uncovered, &why)) {
                log(QStringLiteral("restored %1 path%2 from the sources: %3")
                        .arg(uncovered.size())
                        .arg(uncovered.size() == 1 ? QString() : QStringLiteral("s"))
                        .arg(uncovered.mid(0, 5).join(QLatin1String(", "))));
                uncovered.clear();
            } else {
                what += QStringLiteral("; ") + why;
            }
        }
        if (!uncovered.isEmpty()) {
            if (c.missing.isEmpty()) {
                QFile::remove(m_workDir + QStringLiteral(".session.json"));
                return rebuild(what, err);
            }
            warn(QStringLiteral("the kept build may be out of date: %1; it cannot be rebuilt while sources are missing")
                     .arg(what));
        }
        status(QStringLiteral("Copying saved changes…"));
        QStringList applyWarnings;
        if (!m_store.apply(m_workDir, m_manifest, &applyWarnings, err, true))
            return false;
        for (const QString &w : applyWarnings)
            warn(w);
        log(QStringLiteral("copied the data dirs into the kept build"));
    }
    if (!linkExternals(err))
        return false;
    if (!m_manifest.save(m_workDir + QStringLiteral(".manifest"), err))
        return false;
    m_record.sources = m_sources;
    m_record.storeStamp = storeStamp;
    m_record.lastLaunch = nowIso();
    m_record.gameFolder = m_game.folder;
    m_record.title = m_game.title();
    return m_record.save(err);
}

// Puts `paths` of the kept build back as the sources have them: a path the
// sources do not have is deleted, one they have comes again from the layer
// that placed it. Paths a patch placed are not done here (false: rebuild).
bool Session::restoreFromSources(const QStringList &paths, QString *why)
{
    const auto origin = readOrigin(m_workDir);
    if (!origin) {
        *why = QStringLiteral("no record of where its files came from");
        return false;
    }
    QMap<int, QSet<QString>> byLayer;
    QStringList remove;
    for (const QString &p : paths) {
        const auto o = m_manifest.original.constFind(p);
        if (o == m_manifest.original.cend()) {
            remove << p;
            continue;
        }
        if (o->type == EntryType::Dir) {
            QString e;
            if (!mkpath(m_workDir + QLatin1Char('/') + p, &e)) {
                *why = e;
                return false;
            }
            m_manifest.current.insert(p, *o);
            continue;
        }
        const QString tag = origin->value(p);
        bool ok = false;
        const int layer = tag.toInt(&ok);
        if (!ok || layer < 0 || layer >= m_v.layers.size()) {
            *why = tag.startsWith(QLatin1Char('p')) ? QStringLiteral("%1 comes from a patch").arg(p)
                                                     : QStringLiteral("where %1 came from is not known").arg(p);
            return false;
        }
        byLayer[layer].insert(p);
    }
    // New paths first, deepest first, so a dir goes after its files.
    std::sort(remove.begin(), remove.end(), [](const QString &a, const QString &b) { return a.size() > b.size(); });
    for (const QString &p : remove) {
        const QString full = m_workDir + QLatin1Char('/') + p;
        struct stat st;
        if (lstat(enc(full).constData(), &st) == 0) {
            QString e;
            if (S_ISDIR(st.st_mode) ? !removeTree(full, m_workDir, &e) : ::unlink(enc(full).constData()) != 0) {
                *why = e.isEmpty() ? QStringLiteral("cannot delete %1: %2").arg(full, dec(strerror(errno))) : e;
                return false;
            }
        }
        m_manifest.current.remove(p);
        const QString prefix = p + QLatin1Char('/');
        for (auto it = m_manifest.current.lowerBound(prefix);
             it != m_manifest.current.end() && it.key().startsWith(prefix);)
            it = m_manifest.current.erase(it);
    }
    for (auto it = byLayer.cbegin(); it != byLayer.cend(); ++it) {
        const Layer &l = m_v.layers[it.key()];
        const QString path = m_game.layerPath(l);
        if (!layerExtractor(l).isEmpty()) {
            *why = QStringLiteral("layer %1 is unpacked by a program").arg(it.key() + 1);
            return false;
        }
        // The file is replaced, not written over: a hard link or an open
        // handle elsewhere keeps the old one.
        for (const QString &p : it.value())
            ::unlink(enc(m_workDir + QLatin1Char('/') + p).constData());
        ExtractOptions opts;
        opts.encoding = l.encoding.isEmpty() ? m_v.encoding : l.encoding;
        opts.skip = m_ignore.external;
        opts.map.strip = l.strip;
        opts.map.into = l.into;
        opts.map.include = l.include;
        opts.map.exclude = l.exclude;
        opts.overlay = true;
        opts.only = &it.value();
        const ExtractResult ex = l.isArchive() ? extractArchive(path, m_workDir, opts, &m_manifest)
                                               : copyFolder(path, m_workDir, opts, &m_manifest);
        if (!ex.ok) {
            *why = QStringLiteral("layer %1 (%2): %3").arg(it.key() + 1).arg(l.path, ex.error);
            return false;
        }
        for (const QString &p : it.value())
            if (!QFileInfo::exists(m_workDir + QLatin1Char('/') + p)) {
                *why = QStringLiteral("%1 is no longer in layer %2").arg(p).arg(it.key() + 1);
                return false;
            }
    }
    return true;
}

bool Session::rebuild(const QString &why, QString *err)
{
    const QString dir = keptBuildDir(m_game, m_v);
    log(QStringLiteral("building %1: %2").arg(dir, why));
    if (!checkSources(err))
        return false;
    QFile::remove(dir + QStringLiteral(".manifest"));
    QFile::remove(dir + QStringLiteral(".origin"));
    m_record = BuildRecord{};
    m_record.dir = dir;
    m_record.gameFolder = m_game.folder;
    m_record.gameId = m_game.id();
    m_record.title = m_game.title();
    m_record.version = m_v.id;
    m_record.built = nowIso();
    m_record.recipe = buildRecipe(m_game, m_v);
    m_record.sources = m_sources;
    if (!m_record.save(err))
        return false;
    if (QFileInfo::exists(dir) && !removeTree(dir, m_workRoot, err))
        return false;
    if (::mkdir(enc(dir).constData(), 0700) != 0) {
        *err = QStringLiteral("cannot create %1: %2").arg(dir, dec(strerror(errno)));
        return false;
    }
    m_workDir = dir;
    if (!writeSessionSidecar(err))
        return false;
    QMap<QString, QString> origin;
    if (!buildTree(&origin, err))
        return false;
    QString e;
    if (!writeOrigin(dir, origin, &e))
        warn(QStringLiteral("cannot write %1.origin: %2").arg(dir, e));
    m_record.sources = m_sources;
    m_record.storeStamp = m_store.stamp();
    m_record.bytes = manifestBytes(m_manifest);
    if (!m_buildOnly)
        m_record.lastLaunch = nowIso();
    m_record.complete = true;
    m_built = true;
    return m_record.save(err);
}

bool Session::applyPatches(QMap<QString, QString> *origin, QString *err)
{
    if (m_v.patches.isEmpty())
        return true;
    const int n = int(m_v.patches.size());
    for (int i = 0; i < n; ++i) {
        const PatchRef &p = m_v.patches[i];
        const QString path = m_game.patchPath(p);
        if (!QFileInfo(path).isFile()) {
            *err = QStringLiteral("patch not found: %1").arg(path);
            return false;
        }
        status(n > 1 ? QStringLiteral("Patching %1/%2…").arg(i + 1).arg(n) : QStringLiteral("Patching…"));
        if (isBpsPath(p.path)) {
            // Checked before and after; the file is replaced only if both pass.
            QString written, e;
            if (!bpsApplyFile(path, m_workDir, p.file, &written, &e)) {
                *err = QStringLiteral("patch %1 does not apply: %2").arg(p.path, e);
                return false;
            }
            log(QStringLiteral("applied %1 to %2").arg(p.path, written));
            if (origin)
                origin->insert(written, QStringLiteral("p%1").arg(i));
            continue;
        }
        if (isRtpPath(p.path)) {
            // Every result is checked before any file is replaced.
            QStringList changed, notes;
            QString e;
            if (!rtpApplyFile(path, m_workDir, &changed, &notes, &e, p.skip)) {
                *err = QStringLiteral("patch %1 does not apply: %2").arg(p.path, e);
                return false;
            }
            for (const QString &note : std::as_const(notes))
                log(QStringLiteral("%1: %2").arg(p.path, note));
            if (origin)
                for (const QString &c : std::as_const(changed))
                    origin->insert(c, QStringLiteral("p%1").arg(i));
            log(QStringLiteral("applied %1 to %2")
                    .arg(p.path, changed.isEmpty() ? QStringLiteral("no files") : changed.join(QLatin1String(", "))));
            continue;
        }
        // All or nothing: a patch that fails leaves the files as they were.
        QStringList changed;
        QString e;
        if (!applyPatch(path, p.strip, m_workDir, &changed, &e)) {
            *err = QStringLiteral("patch %1 does not apply: %2").arg(p.path, e);
            return false;
        }
        if (origin)
            for (const QString &c : changed)
                origin->insert(c, QStringLiteral("p%1").arg(i));
        log(QStringLiteral("applied %1 (%2 file%3)").arg(p.path).arg(changed.size()).arg(changed.size() == 1 ? QString() : QStringLiteral("s")));
    }
    // What the patches changed is part of the game as built, not a change to
    // save: it goes into both the current and the original state.
    const DiffResult d = diffTree(m_workDir, m_manifest, IgnoreRules{});
    if (!d.errors.isEmpty()) {
        *err = d.errors.join(QLatin1String("; "));
        return false;
    }
    for (const Change &c : d.changes)
        if (c.kind == Change::Deleted)
            m_manifest.original.remove(c.path);
    for (auto it = d.scanned.cbegin(); it != d.scanned.cend(); ++it)
        m_manifest.original.insert(it.key(), it.value());
    applyDiffToManifest(m_manifest, d);
    log(QStringLiteral("%1 patch%2 applied: %3 changed, %4 new, %5 deleted")
            .arg(n)
            .arg(n == 1 ? QString() : QStringLiteral("es"))
            .arg(d.count(Change::Changed))
            .arg(d.count(Change::New))
            .arg(d.count(Change::Deleted)));
    return true;
}

bool Session::linkExternals(QString *err)
{
    for (const External &x : m_v.external) {
        QString why;
        const auto rel = safeEntryPath(x.path, &why);
        if (!rel || rel->isEmpty()) {
            *err = QStringLiteral("external path '%1' is invalid (%2)").arg(x.path, why);
            return false;
        }
        const QString target = resolvePath(m_game.folder, expandPlaceholders(x.target, m_spec.ph));
        if (!QFileInfo::exists(target))
            warn(QStringLiteral("external target %1 does not exist").arg(target));
        const QString link = m_workDir + QLatin1Char('/') + *rel;
        if (!mkpath(QFileInfo(link).absolutePath(), err))
            return false;
        struct stat st;
        if (lstat(enc(link).constData(), &st) == 0 && !removeTree(link, m_workDir, err))
            return false;
        if (::symlink(enc(target).constData(), enc(link).constData()) != 0) {
            *err = QStringLiteral("cannot link %1 -> %2: %3").arg(*rel, target, dec(strerror(errno)));
            return false;
        }
    }
    return m_v.redirectsHome() ? setUpHome(err) : true;
}

// The game's home folder in the work dir (home xdg/full): the folders the
// XDG variables name are made and count as part of the build (so they are
// not saved as new), and homeLinks point back into the real HOME.
bool Session::setUpHome(QString *err)
{
    const QString base = QLatin1String(Version::kHomeDir);
    for (const QString &sub : {QString(), QStringLiteral("/.config"), QStringLiteral("/.local"),
                               QStringLiteral("/.local/share"), QStringLiteral("/.local/state")}) {
        const QString rel = base + sub;
        const QString full = m_workDir + QLatin1Char('/') + rel;
        if (!QFileInfo(full).isDir() && !mkpath(full, err))
            return false;
        if (m_manifest.original.contains(rel))
            continue;
        if (auto e = scanPath(full, false)) {
            m_manifest.original.insert(rel, *e);
            if (!m_manifest.current.contains(rel))
                m_manifest.current.insert(rel, *e);
        }
    }
    const QString realHome = QDir::homePath();
    for (const QString &h : m_v.homeLinks) {
        const auto rel = safeEntryPath(base + QLatin1Char('/') + h, nullptr);
        if (!rel)
            continue;  // validate reports it
        const QString target = realHome + QLatin1Char('/') + QDir::cleanPath(h);
        if (!QFileInfo::exists(target))
            warn(QStringLiteral("homeLinks: %1 does not exist").arg(target));
        const QString link = m_workDir + QLatin1Char('/') + *rel;
        if (!mkpath(QFileInfo(link).absolutePath(), err))
            return false;
        struct stat st;
        if (lstat(enc(link).constData(), &st) == 0 && !removeTree(link, m_workDir, err))
            return false;
        if (::symlink(enc(target).constData(), enc(link).constData()) != 0) {
            *err = QStringLiteral("cannot link %1 -> %2: %3").arg(*rel, target, dec(strerror(errno)));
            return false;
        }
    }
    return true;
}

bool Session::finishArchive(QString *err)
{
    setState(QStringLiteral("saving"));
    status(QStringLiteral("Saving changes…"));
    const DiffResult diff = diffTree(m_workDir, m_manifest, m_ignore);
    const DataStore::Report r = m_store.save(m_workDir, diff, m_manifest);
    m_total.changed += r.changed;
    m_total.added += r.added;
    m_total.deleted += r.deleted;
    m_total.reverted += r.reverted;
    QString e;
    m_manifest.save(m_workDir + QStringLiteral(".manifest"), &e);
    log(QStringLiteral("session report: %1 (%2 checkpoints)").arg(m_total.summary()).arg(m_checkpoints));
    if (!diff.errors.isEmpty() || !r.ok()) {
        *err = QStringLiteral("some changes could not be saved (%1); the work dir is kept at %2 and is saved on the "
                              "next launch")
                   .arg((diff.errors + r.errors).join(QLatin1String("; ")), m_workDir);
        return false;
    }
    if (m_kept) {
        m_record.sources = m_hasher.finish(m_record.sources);
        m_record.lastLaunch = nowIso();
        m_record.bytes = manifestBytes(m_manifest);
        m_record.storeStamp = m_store.stamp();
        if (!m_record.save(&e))
            warn(QStringLiteral("cannot update %1: %2").arg(buildRecordPath(m_workDir), e));
        QFile::remove(m_workDir + QStringLiteral(".session.json"));
        return true;
    }
    if (!removeTree(m_workDir, m_workRoot, &e)) {
        warn(QStringLiteral("cannot delete the work dir: %1").arg(e));
        return true;
    }
    QFile::remove(m_workDir + QStringLiteral(".session.json"));
    QFile::remove(m_workDir + QStringLiteral(".manifest"));
    return true;
}

// keepDataTrackCache false: the disc cache goes when the session does.
void Session::dropDiscsIfAsked()
{
    if (!m_discsPrepared || m_v.keepDataTrackCache)
        return;
    m_discsPrepared = false;
    QString e;
    if (dropDiscCache(m_game, m_v, &e))
        log(QStringLiteral("disc cache deleted (keepDataTrackCache is off)"));
    else
        warn(QStringLiteral("cannot delete the disc cache: %1").arg(e));
}

void Session::cleanupUnstarted()
{
    if (!m_started)
        dropDiscsIfAsked();
    if (m_workDir.isEmpty() || m_started)
        return;
    // A kept build stays if it was built to the end; the game never ran in
    // it, so there is nothing to save.
    if (m_kept && m_record.complete) {
        QFile::remove(m_workDir + QStringLiteral(".session.json"));
        return;
    }
    if (m_kept) {
        QString e;
        if (!removeBuild(m_workDir, m_workRoot, true, &e))
            warn(QStringLiteral("cannot delete the unfinished build: %1").arg(e));
        return;
    }
    QString e;
    if (QFileInfo::exists(m_workDir) && !removeTree(m_workDir, m_workRoot, &e)) {
        warn(QStringLiteral("cannot delete the work dir: %1").arg(e));
        return;
    }
    QFile::remove(m_workDir + QStringLiteral(".session.json"));
    QFile::remove(m_workDir + QStringLiteral(".manifest"));
}

void Session::recordStats()
{
    if (!m_started)
        return;
    const QString file = statsFile(m_game.folder, m_profile);
    auto lk = lockForWrite(file);
    Stats st = Stats::load(m_game.folder, m_profile);
    VersionStats &vs = st.versions[m_v.id];
    vs.playSeconds += (m_endMs - m_startMs) / 1000;
    vs.launches += 1;
    vs.lastPlayed = nowIso();
    QString e;
    if (!st.save(m_game.folder, m_profile, &e))
        warn(QStringLiteral("cannot save play stats: %1").arg(e));
}

int Session::run(const QString &folder, const QString &versionId)
{
    if (!codeExecutionAllowed())
        return fail(QStringLiteral("code_execution_forbidden"), codeExecutionRefusal());
    prctl(PR_SET_CHILD_SUBREAPER, 1);
    sigset_t set;
    sigemptyset(&set);
    sigaddset(&set, SIGCHLD);
    sigaddset(&set, SIGTERM);
    sigaddset(&set, SIGINT);
    sigaddset(&set, SIGHUP);
    m_sfd = signalfd(-1, &set, SFD_NONBLOCK | SFD_CLOEXEC);
    if (m_sfd < 0)
        return fail(QStringLiteral("error"), QStringLiteral("signalfd: %1").arg(dec(strerror(errno))));

    m_game = Game::load(folder);
    if (m_game.missing)
        return fail(QStringLiteral("not_found"), QStringLiteral("no trebucket.json in %1").arg(folder), 3);
    if (!m_game.loadError.isEmpty())
        return fail(QStringLiteral("error"), m_game.loadError);
    const QString vid = versionId.isEmpty() ? m_game.defaultVersionId() : versionId;
    const auto v = m_game.version(vid);
    if (!v)
        return fail(QStringLiteral("not_found"), QStringLiteral("%1 has no version '%2'").arg(m_game.id(), vid), 3);
    m_v = *v;
    if (!m_playerRefs.isEmpty()) {
        QString why;
        const auto players = playersFor(multiplayerOf(m_game.doc, m_v.id), m_playerRefs, &why);
        if (!players)
            return fail(QStringLiteral("error"), why);
        m_players = *players;
    }
    if (m_buildOnly && (!m_v.isArchive() || !m_v.keepBuild))
        return fail(QStringLiteral("error"),
                    QStringLiteral("version %1 does not keep its build (archive mode with keepBuild)").arg(m_v.id));
    // Offline (localcopy.h): only what is built here can run, its saves go
    // to the local copy.
    if (m_game.offline) {
        if (m_buildOnly)
            return fail(QStringLiteral("offline"),
                        QStringLiteral("%1 is offline (its folder cannot be reached): it cannot be built now").arg(m_game.title()));
        const auto rec = m_v.isArchive() && m_v.keepBuild ? BuildRecord::load(keptBuildDir(m_game, m_v)) : std::nullopt;
        if (!rec || !rec->complete)
            return fail(QStringLiteral("offline"),
                        QStringLiteral("%1 is offline (its folder cannot be reached) and version %2 has no kept build here")
                            .arg(m_game.title(), m_v.id));
    }

    // The profile is fixed for the whole session (and for what it starts).
    const ProfileState ps = profileState();
    if (!ps.error.isEmpty())
        return fail(QStringLiteral("no_profile"), ps.error);
    if (ps.needsPick())
        return fail(QStringLiteral("no_profile"), profileProblem());
    m_profile = ps.id;
    pinProfile(m_profile);
    if (m_profile.isEmpty())
        qunsetenv("TREBUCKET_PROFILE");
    else
        qputenv("TREBUCKET_PROFILE", m_profile.toUtf8());

    m_info.pid = getpid();
    m_info.profile = m_profile;
    m_info.gameFolder = m_game.folder;
    m_info.gameId = m_game.id();
    m_info.title = m_game.title();
    m_info.version = m_v.id;
    m_info.started = nowIso();

    QString err;
    // Folder mode: one folder, one lock for everyone.
    m_lock = RunLock::acquire(m_game.folder, m_v.id, &err, m_v.isArchive() ? m_profile : QString());
    if (!m_lock)
        return fail(QStringLiteral("locked"), err, 4);
    m_hereLock = lockGameHere(m_game.folder, &err);
    if (!m_hereLock) {
        for (const SessionInfo &o : runningSessions())
            if (o.gameFolder == m_game.folder && o.pid != getpid())
                err = QStringLiteral("Version %1 is running%2 (pid %3)")
                          .arg(o.version, o.profile.isEmpty() ? QString() : QStringLiteral(" for ") + o.profile)
                          .arg(o.pid);
        return fail(QStringLiteral("locked"), err, 4);
    }

    if (!mkpath(sessionsDir(), &err))
        return fail(QStringLiteral("error"), err);
    m_sessionFile = sessionsDir() + QStringLiteral("/%1.json").arg(getpid());
    if (!openLog(&err)) {
        m_sessionFile.clear();
        return fail(QStringLiteral("error"), err);
    }
    m_info.log = m_logPath;
    setState(QStringLiteral("preparing"));
    pruneLogs();
    // A detached `build rebuild` returns on this: the lock is held, the log open.
    if (m_buildOnly)
        emitEvent({{QStringLiteral("event"), QStringLiteral("building")}, {QStringLiteral("pid"), double(getpid())},
                   {QStringLiteral("log"), m_logPath}, {QStringLiteral("dir"), keptBuildDir(m_game, m_v)}});
    log(QStringLiteral("trebucket %1: %2 (%3), version %4%5")
            .arg(QStringLiteral(TREBUCKET_VERSION), m_game.title(), m_game.id(), m_v.id,
                 m_profile.isEmpty() ? QString() : QStringLiteral(", profile ") + m_profile));

    m_remote = isRemoteMirror(m_game.folder);
    if (m_remote) {
        // Its files from the server (the first time, or asked for), the saves synced.
        if (!runRemoteHelper(QStringLiteral("prepare"), &err))
            return fail(QStringLiteral("remote"), err);
        m_game = Game::load(folder);
        const auto again = m_game.version(m_v.id);
        if (m_game.missing || !m_game.loadError.isEmpty() || !again)
            return fail(QStringLiteral("error"), QStringLiteral("%1 changed while updating from the server").arg(folder));
        m_v = *again;
    } else if (m_game.offline) {
        warn(QStringLiteral("%1 is offline: playing the kept build here, saving to the local copy. Other machines are "
                            "not locked out; the saves are copied back by the next sync.")
                 .arg(m_game.folder));
    } else {
        // Saves made here while offline go back before this session's.
        syncLocalCopy(QStringLiteral("before"));
        if (m_reloadGame) {
            m_reloadGame = false;
            m_game = Game::load(folder);
            const auto again = m_game.version(m_v.id);
            if (m_game.missing || !m_game.loadError.isEmpty() || !again)
                return fail(QStringLiteral("error"), QStringLiteral("%1 changed while syncing the local copy").arg(folder));
            m_v = *again;
        }
    }

    // Recovery of earlier sessions first: their changes must land before the
    // overlay of this one is built.
    {
        QStringList lines, warns;
        const bool ok = recoverWorkDirs(m_game, &lines, &warns, &err);
        for (const QString &l : lines)
            log(l);
        for (const QString &w : warns)
            warn(w);
        if (!ok)
            return fail(QStringLiteral("recovery_failed"), err);
        if (!lines.isEmpty())
            status(QStringLiteral("Recovered changes of an earlier session"));
    }
    // Kept builds not launched for archive/buildExpiryDays; this one stays.
    if (const int days = buildExpiryDays(); days > 0) {
        const PruneResult pr = pruneBuilds(buildRoots({m_game}), days,
                                           m_v.isArchive() && m_v.keepBuild ? keptBuildDir(m_game, m_v) : QString());
        for (const QString &d : pr.removed)
            log(QStringLiteral("removed the kept build %1 (not launched for %2)").arg(d, describeExpiry(days)));
    }

    if (m_v.isArchive()) {
        if (!prepareArchive(&err)) {
            cleanupUnstarted();
            return fail(QStringLiteral("error"), err);
        }
        if (m_buildOnly) {
            log(QStringLiteral("built %1 (%2 MB)").arg(m_workDir).arg(m_record.bytes >> 20));
            status(QStringLiteral("Built"));
            cleanupUnstarted();
            return 0;
        }
    } else {
        const QString root = m_game.sourcePath(m_v);
        if (!QFileInfo(root).isDir())
            return fail(QStringLiteral("error"), QStringLiteral("source folder not found: %1").arg(root));
        m_spec = buildLaunchSpec(m_game, m_v, root, m_players);
        if (!m_spec.errors.isEmpty())
            return fail(QStringLiteral("error"), m_spec.errors.join(QLatin1String("; ")));
    }
    for (const QString &w : m_spec.warnings)
        warn(w);
    if (!QFileInfo(m_spec.workingDir).isDir()) {
        cleanupUnstarted();
        return fail(QStringLiteral("error"), QStringLiteral("working directory not found: %1").arg(m_spec.workingDir));
    }

    log(QStringLiteral("command: ") + shellQuote(m_spec.argv));
    log(QStringLiteral("working dir: ") + m_spec.workingDir);
    for (const auto &e : m_spec.env)
        log(QStringLiteral("env: %1=%2").arg(e.first, e.second));

    if (!m_v.discs.isEmpty()) {
        DiscPrepareContext dc;
        dc.files = m_v.isWine();
        dc.status = [this](const QString &m) { status(m); };
        dc.log = [this](const QString &m) { log(m); };
        QStringList warns;
        m_discsPrepared = true;
        const bool ok = prepareDiscs(m_game, m_v, dc, &warns, &err);
        for (const QString &w : warns)
            warn(w);
        if (!ok) {
            cleanupUnstarted();
            return fail(QStringLiteral("error"), err);
        }
    }

    if (m_v.isWine()) {
        WinePrepareContext ctx;
        ctx.game = &m_game;
        ctx.version = &m_v;
        ctx.spec = &m_spec;
        ctx.run = [this](const QStringList &argv, const EnvList &extra, QString *e) {
            return runAndWait(argv, extra, false, e);
        };
        ctx.status = [this](const QString &m) { status(m); };
        ctx.log = [this](const QString &m) { log(m); };
        QStringList warns;
        const bool ok = prepareWinePrefix(ctx, &warns, &err);
        for (const QString &w : warns)
            warn(w);
        if (!ok) {
            cleanupUnstarted();
            return fail(QStringLiteral("error"), err);
        }
    }
    // For changing discs (discs.h); in the registry from "running" on.
    m_info.discs = sessionDiscsInfo(m_game, m_v, m_v.isWine() ? &m_spec : nullptr);
    // For the kiosk's save states and pause (savestates.h).
    m_info.controls = stateControls(m_v);
    m_info.root = m_v.isArchive() ? m_workDir : m_game.sourcePath(m_v);
    if (!m_info.controls.isEmpty()) {
        Issues issues;
        parseStateControls(m_info.controls, &issues);
        for (const Issue &i : std::as_const(issues))
            warn(QStringLiteral("%1: %2").arg(i.path, i.message));
    }

    // Display settings of the version (display.h): applied before the pre
    // commands, restored after the post ones or on any early return.
    DisplayGuard display([this](const QString &m) { log(m); });
    if (!display.apply(m_game, m_v, &err)) {
        cleanupUnstarted();
        return fail(QStringLiteral("error"), err);
    }

    for (const QStringList &cmd : m_spec.pre) {
        if (m_stopRequested)
            break;
        status(QStringLiteral("Running %1…").arg(QFileInfo(cmd.value(0)).fileName()));
        const int st = runAndWait(cmd, {}, false, &err);
        if (st == -1 || !WIFEXITED(st) || WEXITSTATUS(st) != 0) {
            cleanupUnstarted();
            return fail(QStringLiteral("error"), QStringLiteral("pre command failed (%1): %2")
                                                     .arg(shellQuote(cmd), st == -1 ? err : describeWaitStatus(st)));
        }
    }
    if (m_stopRequested) {
        cleanupUnstarted();
        return fail(QStringLiteral("stopped"), QStringLiteral("stopped before the game started"));
    }

    // ---- the game -------------------------------------------------------
    std::unique_ptr<TreeWatcher> watcher;
    if (m_v.isArchive() && m_v.checkpoints) {
        IgnoreRules ign = m_ignore;
        watcher = std::make_unique<TreeWatcher>([ign](const QString &rel) { return ign.ignored(rel); },
                                                m_v.checkpointWatch);
        if (!watcher->start(m_workDir))
            warn(watcher->degradedReason());
        else
            log(QStringLiteral("checkpoints: watching %1 folders%2")
                    .arg(watcher->watchCount())
                    .arg(m_v.checkpointWatch.isEmpty() ? QString() : QStringLiteral(" (checkpointWatch)")));
    }
    const GameNetwork net = gameNetwork(m_game.doc, m_v.id, m_networkSwitch);
    m_noNetwork = net.blocked;
    if (m_noNetwork)
        log(QStringLiteral("network: none for the game (%1)").arg(net.why));
    else if (net.why != QLatin1String("network/blockGames"))
        log(QStringLiteral("network: the game reaches it (%1)").arg(net.why));
    if (!settleWineserver(&err)) {
        cleanupUnstarted();
        return fail(QStringLiteral("error"), err);
    }
    startPad();
    startQuitKeyboard();
    const pid_t gamePid = spawn(m_spec.argv, {}, &err, m_noNetwork);
    if (gamePid < 0) {
        stopPad();
        cleanupUnstarted();
        if (m_noNetwork && !net.howToAllow.isEmpty() && err.startsWith(QLatin1String("cannot cut the game off the network")))
            err += QStringLiteral(". It is cut off by %1; to start it with the network: %2").arg(net.why, net.howToAllow);
        return fail(QStringLiteral("error"), err);
    }
    m_started = true;
    m_startMs = nowMs();
    m_gameStartTicks = processStartTicks(gamePid);
    if (!m_gameStartTicks)
        m_gameStartTicks = processStartTicks(getpid());
    if (m_kept)
        m_hasher.start(m_record.sources);
    setState(QStringLiteral("running"));
    log(QStringLiteral("started, pid %1").arg(gamePid));
    emitEvent({{QStringLiteral("event"), QStringLiteral("running")},
               {QStringLiteral("pid"), double(gamePid)},
               {QStringLiteral("supervisor"), double(getpid())},
               {QStringLiteral("log"), m_logPath},
               {QStringLiteral("root"), m_spec.ph.root},
               {QStringLiteral("network"), !m_noNetwork}});

    // Until no descendant is left (§4): Wine and scripts exit early.
    m_gameStatus = waitFor(gamePid, true, watcher.get(), true);
    m_quitTypeAt = m_quitDeadline = 0;
    m_quitKeyboard.close();
    m_info.quitKeys = false;
    stopPad();
    watcher.reset();
    if (m_v.isWine() && m_v.wine.waitWineserver) {
        QString e;
        runAndWait({m_spec.wineserver, QStringLiteral("-w")}, {}, true, &e);
    }
    // The game is gone: a stop's SIGKILL must not reach what runs after it
    // (the post commands, the upload of the saves).
    m_killDeadline = m_ignoredKillDeadline = 0;
    m_endMs = nowMs();
    if (m_v.isWine()) {
        m_registry = finishRegistryCapture(m_spec.winePrefix);
        if (m_registry.ran && !m_registry.error.isEmpty()) {
            warn(QStringLiteral("the registry changes could not be saved (%1); they are saved on the next launch")
                     .arg(m_registry.error));
        } else if (m_registry.ran) {
            log(QStringLiteral("registry capture: %1 keys, %2 values in %3")
                    .arg(m_registry.keys.size())
                    .arg(m_registry.values)
                    .arg(m_registry.keys.isEmpty() ? QStringLiteral("nothing (deleted)") : m_registry.file));
            for (const QString &k : m_registry.keys)
                log(QStringLiteral("  ") + k);
        }
    }
    log(QStringLiteral("game ended after %1 (%2)")
            .arg(formatDuration((m_endMs - m_startMs) / 1000),
                 m_gameStatus == -1 ? QStringLiteral("status unknown") : describeWaitStatus(m_gameStatus)));

    for (const QStringList &cmd : m_spec.post) {
        status(QStringLiteral("Running %1…").arg(QFileInfo(cmd.value(0)).fileName()));
        const int st = runAndWait(cmd, {}, true, &err);
        if (st == -1)
            warn(QStringLiteral("post command failed: %1").arg(err));
    }
    display.restore();

    recordStats();
    dropDiscsIfAsked();
    if (m_v.isArchive() && !finishArchive(&err))
        return fail(QStringLiteral("save_failed"), err);
    if (m_remote) {
        if (!runRemoteHelper(QStringLiteral("finish"), &err))
            warn(err);
    } else if (!m_game.offline) {
        syncLocalCopy(QStringLiteral("after"));
    }
    return 0;
}

void Session::startQuitKeyboard()
{
    if (m_v.processes.quitKeys.isEmpty())
        return;
    QString e;
    m_quitCombos = parseQuitKeys(m_v.processes.quitKeys, &e);
    if (m_quitCombos.isEmpty()) {
        warn(QStringLiteral("processes.quitKeys: %1; the game is stopped with SIGTERM").arg(e));
        return;
    }
    if (!m_quitKeyboard.open(&e)) {
        warn(QStringLiteral("processes.quitKeys: %1 (install the udev rule: share/trebucket/udev/install-gamepad-rules.sh); "
                            "the game is stopped with SIGTERM")
                 .arg(e));
        return;
    }
    m_info.quitKeys = true;
    log(QStringLiteral("quit keys: %1").arg(m_v.processes.quitKeys.join(QLatin1String(", "))));
}

void Session::startPad()
{
    if (!m_spec.gamepad)
        return;
#ifndef TREBUCKET_HAVE_PAD_HELPER
    warn(QStringLiteral("this version has a gamepad mapping, but trebucket was built without SDL "
                        "(TREBUCKET_SDL): the pad is not mapped"));
#else
    if (::access("/dev/uinput", W_OK) != 0) {
        warn(::access("/dev/uinput", F_OK) != 0
                 ? QStringLiteral("gamepad mapping: /dev/uinput does not exist (CONFIG_INPUT_UINPUT); the pad is not mapped")
                 : QStringLiteral("gamepad mapping: no write access to /dev/uinput (install the udev rule: "
                                  "share/trebucket/udev/install-gamepad-rules.sh); the pad is not mapped"));
        return;
    }
    // Each player's mapping, or the one mapping every pad plays.
    QJsonObject mapping = *m_spec.gamepad;
    if (!m_players.isEmpty()) {
        QString werr;
        const QString file = playersFilePath(getpid());
        if (!writePlayers(file, m_players, &werr)) {
            warn(QStringLiteral("gamepad mapping: %1").arg(werr));
            return;
        }
        m_info.playersFile = file;
        QJsonArray seats;
        for (int i = 0; i < m_players.size(); ++i) {
            QJsonObject seat{{QStringLiteral("profile"), m_players.at(i).profile},
                             {QStringLiteral("name"), m_players.at(i).name}};
            if (i < m_spec.playerMappings.size() && m_spec.playerMappings.at(i))
                seat.insert(QStringLiteral("mapping"), *m_spec.playerMappings.at(i));
            seats.append(seat);
        }
        mapping = QJsonObject{{QStringLiteral("players"), seats}, {QStringLiteral("file"), file}};
    }
    SpawnSpec sp;
    sp.argv = QStringList{selfExecutable(), QStringLiteral("__padmap"), QString::number(getpid()),
                          QString::fromUtf8(QJsonDocument(mapping).toJson(QJsonDocument::Compact))};
    sp.stdoutFd = m_logFd;
    sp.stderrFd = m_logFd;
    sp.newSession = true;
    // The kiosk pauses the mapping (SIGUSR1) as soon as it sees the helper,
    // which can be before the helper's main() takes the signal over.
    sp.blockedSignals = {SIGUSR1, SIGUSR2, SIGTERM, SIGWINCH};
    QString e;
    m_padPid = spawnProcess(sp, &e);
    if (m_padPid < 0) {
        warn(QStringLiteral("gamepad mapping: cannot start the helper: %1").arg(e));
        return;
    }
    m_info.padHelper = m_padPid;
    log(QStringLiteral("gamepad mapping: helper pid %1").arg(m_padPid));
#endif
}

void Session::stopPad()
{
    if (m_padPid <= 0)
        return;
    const pid_t pid = m_padPid;
    m_padPid = -1;
    m_info.padHelper = 0;
    if (!m_info.playersFile.isEmpty()) {
        QFile::remove(m_info.playersFile);
        m_info.playersFile.clear();
    }
    ::kill(pid, SIGTERM);
    // It lets go of the keys and its devices at once.
    for (int i = 0; i < 100; ++i) {
        if (waitpid(pid, nullptr, WNOHANG) == pid)
            return;
        ::usleep(20000);
    }
    ::kill(pid, SIGKILL);
    waitpid(pid, nullptr, 0);
    log(QStringLiteral("the gamepad mapping did not exit after SIGTERM: killed"));
}

bool Session::onlyPadLeft() const
{
    const QList<pid_t> left = descendantsOf(getpid());
    return left.size() == 1 && left.first() == m_padPid;
}

bool Session::runRemoteHelper(const QString &step, QString *err)
{
    QTemporaryFile errFile(QDir::tempPath() + QStringLiteral("/trebucket-remote-XXXXXX"));
    if (!errFile.open()) {
        *err = QStringLiteral("cannot create a temporary file in %1").arg(QDir::tempPath());
        return false;
    }
    errFile.close();
    SpawnSpec sp;
    sp.argv = QStringList{selfExecutable(), QStringLiteral("__remote"), step, m_game.folder, m_v.id,
                          QStringLiteral("--local-profile=") + m_profile,
                          QStringLiteral("--error-file=") + errFile.fileName()};
    if (step == QLatin1String("prepare") && (m_update || m_buildOnly))
        sp.argv << QStringLiteral("--update");
    if (step == QLatin1String("finish") && m_started)
        sp.argv << QStringLiteral("--played=%1").arg((m_endMs - m_startMs) / 1000);
    // Its events are the session's.
    sp.stdoutFd = m_eventFd >= 0 ? m_eventFd : m_logFd;
    sp.stderrFd = m_logFd;
    sp.newSession = true;
    log(QStringLiteral("running: ") + shellQuote(sp.argv));
    QString e;
    const pid_t pid = spawnProcess(sp, &e);
    if (pid < 0) {
        *err = QStringLiteral("cannot run the remote helper: %1").arg(e);
        return false;
    }
    const int st = waitFor(pid, false);
    if (st != -1 && WIFEXITED(st) && WEXITSTATUS(st) == 0)
        return true;
    QFile f(errFile.fileName());
    if (f.open(QIODevice::ReadOnly))
        *err = QString::fromUtf8(f.readAll()).trimmed();
    if (err->isEmpty())
        *err = QStringLiteral("the remote helper failed: %1").arg(describeWaitStatus(st));
    return false;
}

void Session::syncLocalCopy(const QString &when)
{
    if (!localCopyEnabled())
        return;
    const SyncReport r = LocalCopy::syncGame(m_game);
    if (r.pulled || r.pushed || r.merged || r.removed || !r.conflicts.isEmpty())
        log(QStringLiteral("local copy, %1 the session: %2").arg(when, r.summary()));
    for (const SyncConflict &c : r.conflicts)
        warn(QStringLiteral("changed both here and on the share: %1 kept, the local version saved as %2").arg(c.file, c.copy));
    for (const QString &e : r.errors)
        warn(QStringLiteral("local copy: ") + e);
    if (r.pushed || r.merged)
        m_reloadGame = true;
}

void Session::emitEnded(int rc)
{
    QJsonObject o{{QStringLiteral("event"), QStringLiteral("ended")},
                  {QStringLiteral("ok"), rc == 0},
                  {QStringLiteral("game"), m_info.gameId},
                  {QStringLiteral("gameFolder"), m_info.gameFolder},
                  {QStringLiteral("version"), m_info.version},
                  {QStringLiteral("profile"), m_info.profile.isEmpty() ? QJsonValue(QJsonValue::Null) : QJsonValue(m_info.profile)},
                  {QStringLiteral("started"), m_started},
                  {QStringLiteral("log"), m_logPath}};
    if (m_started) {
        o.insert(QStringLiteral("playSeconds"), double((m_endMs - m_startMs) / 1000));
        if (m_gameStatus != -1 && WIFEXITED(m_gameStatus))
            o.insert(QStringLiteral("exitCode"), WEXITSTATUS(m_gameStatus));
        else if (m_gameStatus != -1 && WIFSIGNALED(m_gameStatus))
            o.insert(QStringLiteral("signal"), WTERMSIG(m_gameStatus));
        o.insert(QStringLiteral("stopped"), m_stopRequested);
    }
    if (m_buildOnly)
        o.insert(QStringLiteral("built"), m_built);
    if (m_v.isArchive() && m_started)
        o.insert(QStringLiteral("saved"), QJsonObject{{QStringLiteral("changed"), m_total.changed},
                                                      {QStringLiteral("new"), m_total.added},
                                                      {QStringLiteral("deleted"), m_total.deleted},
                                                      {QStringLiteral("reverted"), m_total.reverted},
                                                      {QStringLiteral("checkpoints"), m_checkpoints}});
    if (m_registry.ran) {
        QJsonObject r{{QStringLiteral("file"), m_registry.file},
                      {QStringLiteral("keys"), int(m_registry.keys.size())},
                      {QStringLiteral("values"), m_registry.values}};
        if (!m_registry.error.isEmpty())
            r.insert(QStringLiteral("error"), m_registry.error);
        o.insert(QStringLiteral("registry"), r);
    }
    if (!m_error.isEmpty()) {
        o.insert(QStringLiteral("error"), m_errorCode);
        o.insert(QStringLiteral("message"), m_error);
    }
    if (!m_warnings.isEmpty())
        o.insert(QStringLiteral("warnings"), QJsonArray::fromStringList(m_warnings));
    log(rc == 0 ? QStringLiteral("session ended") : QStringLiteral("session ended with an error"));
    // Unlock before reporting, so a caller may launch again right away.
    if (!m_sessionFile.isEmpty())
        QFile::remove(m_sessionFile);
    m_sessionFile.clear();
    m_buildLock.reset();
    m_lock.reset();
    m_hereLock.reset();
    emitEvent(o);
}

} // namespace

int runSupervisor(const QString &gameFolder, const QString &versionId, int eventFd, bool buildOnly, bool update,
                  const QStringList &players, std::optional<bool> network)
{
    Session s(eventFd, buildOnly, update, players, network);
    const int rc = s.run(gameFolder, versionId);
    s.emitEnded(rc);
    return rc;
}

} // namespace tb
