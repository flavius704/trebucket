// SPDX-License-Identifier: EUPL-1.2
#include "lock.h"
#include "profiles.h"
#include "game.h"
#include "util.h"

#include <QCryptographicHash>
#include <QDir>
#include <QElapsedTimer>
#include <QFileInfo>
#include <QJsonDocument>
#include <QJsonObject>
#include <QDateTime>
#include <QRandomGenerator>
#include <QRegularExpression>
#include <QSysInfo>
#include <QThread>

#include <cerrno>
#include <cstring>
#include <fcntl.h>
#include <sys/file.h>
#include <unistd.h>
#include <sys/vfs.h>
#include <algorithm>
#include <atomic>
#include <chrono>
#include <condition_variable>
#include <csignal>
#include <cstdio>
#include <ctime>
#include <mutex>
#include <pthread.h>
#include <string>
#include <thread>

namespace tb {

std::unique_ptr<FileLock> FileLock::acquire(const QString &path, int timeoutMs, QString *err)
{
    QDir().mkpath(QFileInfo(path).absolutePath());
    const int fd = ::open(enc(path).constData(), O_RDWR | O_CREAT | O_CLOEXEC, 0600);
    if (fd < 0) {
        if (err)
            *err = QStringLiteral("cannot open lock %1: %2").arg(path, dec(strerror(errno)));
        return nullptr;
    }
    QElapsedTimer t;
    t.start();
    for (;;) {
        if (::flock(fd, LOCK_EX | LOCK_NB) == 0)
            return std::unique_ptr<FileLock>(new FileLock(fd));
        if (errno != EWOULDBLOCK && errno != EINTR)
            break;
        if (t.elapsed() >= timeoutMs)
            break;
        QThread::msleep(20);
    }
    ::close(fd);
    if (err)
        *err = QStringLiteral("timed out waiting for lock %1").arg(path);
    return nullptr;
}

FileLock::~FileLock()
{
    if (m_fd >= 0)
        ::close(m_fd);
}

std::unique_ptr<FileLock> lockForWrite(const QString &file, QString *err)
{
    const QByteArray key = QCryptographicHash::hash(enc(QDir::cleanPath(file)), QCryptographicHash::Sha1).toHex().left(16);
    return FileLock::acquire(runtimeDir() + QStringLiteral("/locks/") + QString::fromLatin1(key) + QStringLiteral(".lock"),
                             5000, err);
}

QString RunLock::path(const QString &gameFolder, const QString &profile)
{
    return offlinePath(gameFolder, gameFolder + QLatin1Char('/')
                                       + (profile.isEmpty() ? QLatin1String(kLockFile)
                                                            : QStringLiteral(".trebucket.%1.lock").arg(profile)));
}

std::unique_ptr<FileLock> lockGameHere(const QString &gameFolder, QString *err)
{
    const QByteArray key = QCryptographicHash::hash(enc(QDir::cleanPath(gameFolder)), QCryptographicHash::Sha1).toHex().left(16);
    QString e;
    auto l = FileLock::acquire(runtimeDir() + QStringLiteral("/locks/game-") + QString::fromLatin1(key) + QStringLiteral(".lock"),
                               0, &e);
    if (!l && err)
        *err = QStringLiteral("This game is running on this machine (in another profile?)");
    return l;
}

namespace {

QString &testHost()
{
    static QString s;
    return s;
}

QString &testMachine()
{
    static QString s;
    return s;
}

QString thisHost() { return testHost().isEmpty() ? QSysInfo::machineHostName() : testHost(); }

QString thisMachine()
{
    if (!testMachine().isEmpty())
        return testMachine();
    const QByteArray id = QSysInfo::machineUniqueId();
    return id.isEmpty() ? thisHost() : QString::fromLatin1(id);
}

qint64 nowSecs() { return QDateTime::currentSecsSinceEpoch(); }

int g_beatMs = RunLock::kBeatSeconds * 1000;

bool fresh(const RunInfo &i) { return i.beat > 0 && qAbs(nowSecs() - i.beat) < RunLock::kStaleSeconds; }

// Shares where another machine may hold the lock and flock() may be local only.
bool onNetworkFs(int fd)
{
    struct statfs st;
    if (fstatfs(fd, &st) != 0)
        return false;
    switch (quint32(st.f_type)) {
    case 0xFF534D42u:  // CIFS
    case 0xFE534D42u:  // SMB2
    case 0x517Bu:      // SMB
    case 0x6969u:      // NFS
    case 0x65735546u:  // FUSE (sshfs and friends)
    case 0x01021997u:  // 9p
    case 0x00C36400u:  // Ceph
        return true;
    default:
        return false;
    }
}

struct Parsed {
    RunInfo info;
    QString token;
};

Parsed parse(const QByteArray &bytes)
{
    Parsed p;
    const QJsonObject o = QJsonDocument::fromJson(bytes).object();
    p.info.version = o.value(QLatin1String("version")).toString();
    p.info.profile = o.value(QLatin1String("profile")).toString();
    p.info.pid = o.value(QLatin1String("pid")).toInteger();
    p.info.started = o.value(QLatin1String("started")).toString();
    p.info.host = o.value(QLatin1String("host")).toString();
    p.info.machine = o.value(QLatin1String("machine")).toString();
    p.info.beat = o.value(QLatin1String("beat")).toInteger();
    p.token = o.value(QLatin1String("token")).toString();
    // A lock from before heartbeats (no machine) is local.
    p.info.remote = !p.info.machine.isEmpty()
                    && (p.info.machine != thisMachine() || p.info.host != thisHost());
    return p;
}

QByteArray readAll(int fd)
{
    char buf[4096];
    const ssize_t n = pread(fd, buf, sizeof(buf), 0);
    return n > 0 ? QByteArray(buf, int(n)) : QByteArray();
}

QString runningMessage(const RunInfo &i, const QString &path)
{
    if (i.version.isEmpty())
        return QStringLiteral("This game is running");
    const QString who = i.profile.isEmpty() ? QString() : QStringLiteral(" for %1").arg(i.profile);
    if (!i.remote)
        return QStringLiteral("Version %1 is running%2 (pid %3)").arg(i.version, who).arg(i.pid);
    return QStringLiteral("Version %1 is running%6 on %2 (since %3). If it is not, the lock frees itself %4 s after "
                          "its last heartbeat; check that both clocks agree, or delete %5")
        .arg(i.version, i.host, i.started)
        .arg(RunLock::kStaleSeconds)
        .arg(path, who);
}

} // namespace

QString RunInfo::where() const { return remote ? QStringLiteral(" on %1").arg(host) : QString(); }

// The heartbeat: a thread that rewrites the lock every kBeatSeconds. It
// works only on buffers made beforehand (no allocation, no Qt), so it is
// harmless to a fork() in another thread.
struct RunLock::Beat {
    int fd = -1;
    std::string head;   // the JSON up to the beat value
    std::string token;  // "token":"…" as written
    std::thread thread;
    std::mutex mutex;
    std::condition_variable cv;
    bool stop = false;
    std::atomic<bool> lost{false};
    char lostBytes[4096];
    ssize_t lostLen = 0;

    bool write(qint64 now)
    {
        char out[4096];
        const int n = std::snprintf(out, sizeof(out), "%s%lld}", head.c_str(), static_cast<long long>(now));
        if (n <= 0 || n >= int(sizeof(out)))
            return false;
        if (pwrite(fd, out, size_t(n), 0) != n)
            return false;
        return ftruncate(fd, n) == 0;
    }

    void run()
    {
        std::unique_lock lk(mutex);
        bool emptyBefore = false;
        while (!cv.wait_for(lk, std::chrono::milliseconds(g_beatMs), [this] { return stop; })) {
            char buf[4096];
            const ssize_t n = pread(fd, buf, sizeof(buf), 0);
            if (n > 0 && !memmem(buf, size_t(n), token.data(), token.size())) {
                std::memcpy(lostBytes, buf, size_t(n));
                lostLen = n;
                lost = true;  // someone else's claim: leave it alone
                return;
            }
            // Empty: another machine may be between truncating the file and
            // writing its claim. Writing now would bury that claim, so skip
            // a beat; only a file still empty on the next one gets ours.
            if (n == 0 && !emptyBefore) {
                emptyBefore = true;
                continue;
            }
            emptyBefore = false;
            write(static_cast<qint64>(::time(nullptr)));
        }
    }
};

RunLock::RunLock(int fd) : m_fd(fd) {}

void RunLock::setIdentityForTest(const QString &host, const QString &machine)
{
    testHost() = host;
    testMachine() = machine;
}

void RunLock::setBeatIntervalForTest(int ms) { g_beatMs = ms; }

std::unique_ptr<RunLock> RunLock::acquire(const QString &gameFolder, const QString &version, QString *err,
                                          const QString &profile)
{
    const QString path = RunLock::path(gameFolder, profile);
    const int fd = ::open(enc(path).constData(), O_RDWR | O_CREAT | O_CLOEXEC, 0644);
    if (fd < 0) {
        if (err)
            *err = QStringLiteral("cannot create %1: %2").arg(path, dec(strerror(errno)));
        return nullptr;
    }
    const auto refuse = [&](const RunInfo &i) -> std::unique_ptr<RunLock> {
        ::close(fd);
        if (err)
            *err = runningMessage(i, path);
        return nullptr;
    };
    // A concurrent probe() holds a shared lock for microseconds; retry briefly.
    bool got = false;
    for (int i = 0; i < 25 && !got; ++i) {
        got = ::flock(fd, LOCK_EX | LOCK_NB) == 0;
        if (!got && errno != EWOULDBLOCK && errno != EINTR)
            break;
        if (!got)
            QThread::msleep(20);
    }
    if (!got)
        return refuse(parse(readAll(fd)).info);
    // Held here now; another machine's live claim still counts.
    if (const Parsed cur = parse(readAll(fd)); cur.info.remote && fresh(cur.info))
        return refuse(cur.info);

    const QString token = QString::number(QRandomGenerator::system()->generate64(), 16);
    QJsonObject claim{{QStringLiteral("version"), version},
                                                {QStringLiteral("pid"), double(getpid())},
                                                {QStringLiteral("started"), nowIso()},
                                                {QStringLiteral("host"), thisHost()},
                                                {QStringLiteral("machine"), thisMachine()},
                                                {QStringLiteral("token"), token}};
    if (!profile.isEmpty())
        claim.insert(QStringLiteral("profile"), profile);
    QByteArray json = QJsonDocument(claim).toJson(QJsonDocument::Compact);
    json.chop(1);  // the closing brace: the beat goes last
    auto beat = std::make_unique<Beat>();
    beat->fd = fd;
    beat->head = (json + ",\"beat\":").toStdString();
    beat->token = QStringLiteral("\"token\":\"%1\"").arg(token).toStdString();
    if (!beat->write(nowSecs())) {
        ::close(fd);
        if (err)
            *err = QStringLiteral("cannot write %1: %2").arg(path, dec(strerror(errno)));
        return nullptr;
    }
    if (onNetworkFs(fd)) {
        // Two machines may both have got here; the later write wins, and
        // both read back to see which.
        QThread::msleep(1500);
        if (const Parsed back = parse(readAll(fd)); back.token != token) {
            RunInfo i = back.info;
            if (!i.remote)
                i.remote = true;  // our own machine would hold the flock
            return refuse(i);
        }
    }
    std::unique_ptr<RunLock> lock(new RunLock(fd));
    // The thread blocks every signal: the supervisor takes them via signalfd.
    sigset_t all, old;
    sigfillset(&all);
    pthread_sigmask(SIG_BLOCK, &all, &old);
    Beat *b = beat.get();
    beat->thread = std::thread([b] { b->run(); });
    pthread_sigmask(SIG_SETMASK, &old, nullptr);
    lock->m_beat = std::move(beat);
    return lock;
}

std::optional<RunInfo> RunLock::probe(const QString &gameFolder, const QString &profile)
{
    const int fd = ::open(enc(path(gameFolder, profile)).constData(), O_RDONLY | O_CLOEXEC);
    if (fd < 0)
        return std::nullopt;
    std::optional<RunInfo> result;
    if (::flock(fd, LOCK_SH | LOCK_NB) == 0) {
        ::flock(fd, LOCK_UN);
        // Free here; another machine may still hold it.
        if (const Parsed p = parse(readAll(fd)); p.info.remote && fresh(p.info))
            result = p.info;
    } else if (errno == EWOULDBLOCK) {
        result = parse(readAll(fd)).info;
    }
    ::close(fd);
    return result;
}

QList<RunInfo> RunLock::probeAll(const QString &gameFolder)
{
    QList<RunInfo> out;
    if (auto i = probe(gameFolder))
        out << *i;
    static const QRegularExpression re(QStringLiteral("^\\.trebucket\\.([a-z0-9][a-z0-9_-]*)\\.lock$"));
    const QStringList files = QDir(offlinePath(gameFolder, gameFolder))
                                  .entryList({QStringLiteral(".trebucket.*.lock")}, QDir::Files | QDir::Hidden);
    for (const QString &f : files) {
        const auto m = re.match(f);
        if (!m.hasMatch())
            continue;
        if (auto i = probe(gameFolder, m.captured(1))) {
            if (i->profile.isEmpty())
                i->profile = m.captured(1);
            out << *i;
        }
    }
    return out;
}

std::optional<RunInfo> launchBlocker(const QString &gameFolder, const QString &lockProfile)
{
    if (auto r = RunLock::probe(gameFolder, lockProfile))
        return r;
    for (const RunInfo &r : RunLock::probeAll(gameFolder))
        if (!r.remote)
            return r;
    return std::nullopt;
}

std::vector<std::unique_ptr<RunLock>> lockWholeGame(const QString &gameFolder, const QString &what, QString *err)
{
    std::vector<std::unique_ptr<RunLock>> out;
    QStringList ids{QString()};
    for (const Profile &p : Profiles::loadOrEmpty().list)
        ids << p.id;
    for (const QString &id : std::as_const(ids)) {
        auto l = RunLock::acquire(gameFolder, what, err, id);
        if (!l)
            return {};
        out.push_back(std::move(l));
    }
    // A lock file of a profile no longer listed.
    if (const QList<RunInfo> held = RunLock::probeAll(gameFolder); std::any_of(held.begin(), held.end(), [&](const RunInfo &r) {
            return !ids.contains(r.profile);
        })) {
        if (err)
            *err = QStringLiteral("the game is running in a profile that is no longer listed");
        return {};
    }
    return out;
}

bool RunLock::lost() const { return m_beat && m_beat->lost; }

QString RunLock::lostTo() const
{
    if (!lost())
        return {};
    const RunInfo i = parse(QByteArray(m_beat->lostBytes, int(m_beat->lostLen))).info;
    return i.host.isEmpty() ? QStringLiteral("another machine") : i.host;
}

RunLock::~RunLock()
{
    if (m_beat) {
        {
            std::lock_guard lk(m_beat->mutex);
            m_beat->stop = true;
        }
        m_beat->cv.notify_all();
        if (m_beat->thread.joinable())
            m_beat->thread.join();
    }
    if (m_fd >= 0) {
        if (!lost() && ftruncate(m_fd, 0) != 0) {
        }
        ::close(m_fd);
    }
}

} // namespace tb
