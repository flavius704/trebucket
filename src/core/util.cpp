// SPDX-License-Identifier: EUPL-1.2
#include "util.h"

#include <QDateTime>
#include <QDir>
#include <QFile>
#include <QFileInfo>
#include <QJsonArray>
#include <QSettings>
#include <QStandardPaths>
#include <QCryptographicHash>
#include <QHash>
#include <QSet>

#include <condition_variable>
#include <memory>
#include <mutex>
#include <thread>

#include <cerrno>
#include <cstring>
#include <dirent.h>
#include <fcntl.h>
#include <sys/stat.h>
#include <unistd.h>

namespace tb {

static QString envOr(const char *name, const QString &fallback)
{
    const QByteArray v = qgetenv(name);
    if (!v.isEmpty() && v.startsWith('/'))
        return QString::fromUtf8(v);
    return fallback;
}

QString xdgConfigHome() { return envOr("XDG_CONFIG_HOME", QDir::homePath() + QStringLiteral("/.config")); }
QString xdgCacheHome() { return envOr("XDG_CACHE_HOME", QDir::homePath() + QStringLiteral("/.cache")); }
QString xdgDataHome() { return envOr("XDG_DATA_HOME", QDir::homePath() + QStringLiteral("/.local/share")); }

QString runtimeDir()
{
    const QByteArray v = qgetenv("XDG_RUNTIME_DIR");
    QString base = (!v.isEmpty() && QFileInfo(QString::fromUtf8(v)).isDir())
                       ? QString::fromUtf8(v)
                       : xdgCacheHome();
    return base + QStringLiteral("/trebucket");
}

QString defaultConfigDir() { return xdgConfigHome() + QStringLiteral("/trebucket"); }

static QString pointerTarget()
{
    const QString def = defaultConfigDir();
    const QString local = def + QStringLiteral("/trebucket.conf");
    if (QFileInfo::exists(local)) {
        const QString p = QSettings(local, QSettings::IniFormat).value(QStringLiteral("config/dir")).toString();
        if (!p.isEmpty())
            return QDir::cleanPath(resolvePath(def, p));
    }
    return QString();
}

QString configDirTarget()
{
    const QString env = QString::fromUtf8(qgetenv("TREBUCKET_CONFIG_DIR"));
    if (!env.isEmpty())
        return QDir::cleanPath(QFileInfo(expandTilde(env)).absoluteFilePath());
    const QString p = pointerTarget();
    return p.isEmpty() ? defaultConfigDir() : p;
}

QString localCopyDir() { return defaultConfigDir() + QStringLiteral("/local_copy"); }

bool localCopyEnabled() { return qgetenv("TREBUCKET_CONFIG_DIR").isEmpty() && !pointerTarget().isEmpty(); }

const QStringList &configMarkers()
{
    static const QStringList m{QStringLiteral("library.json"), QStringLiteral("trebucket.conf"),
                               QStringLiteral("profiles.json")};
    return m;
}

bool configDirOffline()
{
    if (!localCopyEnabled() || !QFileInfo::exists(localCopyDir() + QStringLiteral("/config")))
        return false;
    return !dirReachable(pointerTarget(), configMarkers());
}

QString configDir()
{
    return configDirOffline() ? localCopyDir() + QStringLiteral("/config") : configDirTarget();
}

// ---- reachability ----------------------------------------------------------

namespace {

struct Probe {
    std::mutex mu;
    std::condition_variable cv;
    bool done = false;
    bool ok = false;
};

struct ReachCache {
    std::mutex mu;
    QHash<QString, QPair<bool, qint64>> seen;  // key -> (reachable, when, ms since epoch)
};

ReachCache &reachCache()
{
    static ReachCache c;
    return c;
}

constexpr qint64 kReachTtlMs = 5000;

QString reachKey(const QString &dir, const QStringList &markers)
{
    return dir + QLatin1Char('\n') + markers.join(QLatin1Char('\n'));
}

bool probeNow(const QString &dir, const QStringList &markers)
{
    struct stat st;
    if (::stat(enc(dir).constData(), &st) != 0 || !S_ISDIR(st.st_mode) || ::access(enc(dir).constData(), R_OK | X_OK) != 0)
        return false;
    if (markers.isEmpty())
        return true;
    for (const QString &m : markers)
        if (::stat(enc(dir + QLatin1Char('/') + m).constData(), &st) == 0)
            return true;
    return false;
}

} // namespace

void probeDirs(const QList<QPair<QString, QStringList>> &dirs, int timeoutMs)
{
    const qint64 now = QDateTime::currentMSecsSinceEpoch();
    QList<QPair<QString, std::shared_ptr<Probe>>> running;
    {
        std::lock_guard<std::mutex> g(reachCache().mu);
        for (const auto &d : dirs) {
            const QString key = reachKey(d.first, d.second);
            const auto it = reachCache().seen.constFind(key);
            if (it != reachCache().seen.cend() && now - it->second < kReachTtlMs)
                continue;
            bool dup = false;
            for (const auto &r : running)
                dup = dup || r.first == key;
            if (dup)
                continue;
            auto p = std::make_shared<Probe>();
            running.append({key, p});
            // Detached: a stat stuck on a dead mount must not hold us up. The
            // thread ends whenever the kernel gives up.
            std::thread([p, dir = d.first, markers = d.second] {
                const bool ok = probeNow(dir, markers);
                std::lock_guard<std::mutex> l(p->mu);
                p->ok = ok;
                p->done = true;
                p->cv.notify_all();
            }).detach();
        }
    }
    const auto deadline = std::chrono::steady_clock::now() + std::chrono::milliseconds(timeoutMs);
    for (const auto &r : running) {
        bool ok = false;
        {
            std::unique_lock<std::mutex> l(r.second->mu);
            r.second->cv.wait_until(l, deadline, [&] { return r.second->done; });
            ok = r.second->done && r.second->ok;
        }
        std::lock_guard<std::mutex> g(reachCache().mu);
        reachCache().seen.insert(r.first, {ok, QDateTime::currentMSecsSinceEpoch()});
    }
}

bool dirReachable(const QString &dir, const QStringList &markers, int timeoutMs)
{
    probeDirs({{dir, markers}}, timeoutMs);
    std::lock_guard<std::mutex> g(reachCache().mu);
    return reachCache().seen.value(reachKey(dir, markers)).first;
}

void forgetReachability()
{
    std::lock_guard<std::mutex> g(reachCache().mu);
    reachCache().seen.clear();
}

// ---- offline game folders --------------------------------------------------

namespace {
struct OfflineSet {
    std::mutex mu;
    QSet<QString> folders;
};
OfflineSet &offlineSet()
{
    static OfflineSet s;
    return s;
}
} // namespace

QString localCopyGameDir(const QString &gameFolder)
{
    const QString clean = QDir::cleanPath(gameFolder);
    QString name = slugify(QFileInfo(clean).fileName());
    if (name.isEmpty())
        name = QStringLiteral("game");
    const QByteArray h = QCryptographicHash::hash(enc(clean), QCryptographicHash::Sha1).toHex().left(10);
    return localCopyDir() + QStringLiteral("/games/") + name + QLatin1Char('-') + QString::fromLatin1(h);
}

QString mirrorPath(const QString &gameFolder, const QString &path)
{
    const QString folder = QDir::cleanPath(gameFolder);
    const QString p = QDir::cleanPath(path);
    const QString root = localCopyGameDir(folder);
    if (p == folder)
        return root + QStringLiteral("/game");
    if (isInside(p, folder, false))
        return root + QStringLiteral("/game/") + relativeTo(p, folder);
    return root + QStringLiteral("/ext") + p;
}

void setFolderOffline(const QString &gameFolder, bool offline)
{
    std::lock_guard<std::mutex> g(offlineSet().mu);
    if (offline)
        offlineSet().folders.insert(QDir::cleanPath(gameFolder));
    else
        offlineSet().folders.remove(QDir::cleanPath(gameFolder));
}

bool folderOffline(const QString &gameFolder)
{
    std::lock_guard<std::mutex> g(offlineSet().mu);
    return offlineSet().folders.contains(QDir::cleanPath(gameFolder));
}

QString offlinePath(const QString &gameFolder, const QString &path)
{
    return folderOffline(gameFolder) ? mirrorPath(gameFolder, path) : path;
}
QString defaultWorkRoot() { return xdgCacheHome() + QStringLiteral("/trebucket/run"); }
QString winePrefixRoot() { return xdgDataHome() + QStringLiteral("/trebucket/wine"); }

QString expandTilde(const QString &path)
{
    if (path == QLatin1String("~"))
        return QDir::homePath();
    if (path.startsWith(QLatin1String("~/")))
        return QDir::homePath() + path.mid(1);
    return path;
}

QString resolvePath(const QString &base, const QString &path)
{
    const QString p = expandTilde(path);
    if (QDir::isAbsolutePath(p))
        return QDir::cleanPath(p);
    return QDir::cleanPath(base + QLatin1Char('/') + p);
}

bool isInside(const QString &path, const QString &root, bool allowEqual)
{
    const QString p = QDir::cleanPath(path);
    const QString r = QDir::cleanPath(root);
    if (p == r)
        return allowEqual;
    if (r == QLatin1String("/"))
        return p.startsWith(QLatin1Char('/'));
    return p.startsWith(r + QLatin1Char('/'));
}

QString relativeTo(const QString &path, const QString &root)
{
    return QDir(root).relativeFilePath(path);
}

bool mkpath(const QString &path, QString *err)
{
    if (QDir().mkpath(path))
        return true;
    if (err)
        *err = QStringLiteral("cannot create directory %1").arg(path);
    return false;
}

void keepOwnerOnly(const QString &path)
{
    const QByteArray p = enc(path);
    struct stat st;
    if (::stat(p.constData(), &st) == 0 && (st.st_mode & 07777) != 0600)
        ::chmod(p.constData(), 0600);
}

bool syncAndClose(int fd)
{
    int e = 0;
    int r;
    do {
        r = ::fsync(fd);
    } while (r != 0 && errno == EINTR);
    if (r != 0 && errno != EINVAL && errno != ENOSYS && errno != EOPNOTSUPP)
        e = errno;
    // A share may report a full disk only here.
    if (::close(fd) != 0 && errno != EINTR && !e)
        e = errno;
    errno = e;
    return e == 0;
}

bool atomicWrite(const QString &path, const QByteArray &data, QString *err, unsigned newFileMode)
{
    const QFileInfo fi(path);
    if (!QDir().mkpath(fi.absolutePath())) {
        if (err)
            *err = QStringLiteral("cannot create directory %1").arg(fi.absolutePath());
        return false;
    }
    QByteArray tmpl = enc(fi.absolutePath() + QStringLiteral("/.") + fi.fileName() + QStringLiteral(".tmp-XXXXXX"));
    int fd = mkostemp(tmpl.data(), O_CLOEXEC);
    if (fd < 0) {
        if (err)
            *err = QStringLiteral("cannot write %1: %2").arg(path, dec(strerror(errno)));
        return false;
    }
    // Keep the mode of an existing file.
    struct stat st;
    mode_t mode = mode_t(newFileMode);
    if (::stat(enc(path).constData(), &st) == 0)
        mode = st.st_mode & 07777;
    fchmod(fd, mode);
    const char *p = data.constData();
    qint64 left = data.size();
    while (left > 0) {
        ssize_t n = ::write(fd, p, size_t(left));
        if (n < 0) {
            if (errno == EINTR)
                continue;
            const int e = errno;
            ::close(fd);
            ::unlink(tmpl.constData());
            if (err)
                *err = QStringLiteral("cannot write %1: %2").arg(path, dec(strerror(e)));
            return false;
        }
        p += n;
        left -= n;
    }
    if (!syncAndClose(fd)) {
        const int e = errno;
        ::unlink(tmpl.constData());
        if (err)
            *err = QStringLiteral("cannot write %1: %2").arg(path, dec(strerror(e)));
        return false;
    }
    if (::rename(tmpl.constData(), enc(path).constData()) != 0) {
        const int e = errno;
        ::unlink(tmpl.constData());
        if (err)
            *err = QStringLiteral("cannot replace %1: %2").arg(path, dec(strerror(e)));
        return false;
    }
    return true;
}

std::optional<QJsonObject> readJsonObject(const QString &path, QString *err)
{
    QFile f(path);
    if (!f.open(QIODevice::ReadOnly)) {
        if (err)
            *err = QStringLiteral("cannot read %1: %2").arg(path, f.errorString());
        return std::nullopt;
    }
    QJsonParseError pe;
    const QJsonDocument doc = QJsonDocument::fromJson(f.readAll(), &pe);
    if (pe.error != QJsonParseError::NoError) {
        if (err)
            *err = QStringLiteral("%1: invalid JSON at offset %2: %3").arg(path).arg(pe.offset).arg(pe.errorString());
        return std::nullopt;
    }
    if (!doc.isObject()) {
        if (err)
            *err = QStringLiteral("%1: top level is not a JSON object").arg(path);
        return std::nullopt;
    }
    return doc.object();
}

QByteArray toJson(const QJsonObject &obj) { return QJsonDocument(obj).toJson(QJsonDocument::Indented); }

QByteArray toJson(const QJsonValue &v, bool compact)
{
    const auto fmt = compact ? QJsonDocument::Compact : QJsonDocument::Indented;
    if (v.isObject())
        return QJsonDocument(v.toObject()).toJson(fmt);
    if (v.isArray())
        return QJsonDocument(v.toArray()).toJson(fmt);
    // Scalars: wrap in an array and strip the brackets.
    QByteArray b = QJsonDocument(QJsonArray{v}).toJson(QJsonDocument::Compact);
    b = b.mid(1, b.size() - 2);
    if (!compact)
        b += '\n';
    return b;
}

static bool removeAt(int parentFd, const char *name, dev_t dev, QString *err)
{
    struct stat st;
    if (fstatat(parentFd, name, &st, AT_SYMLINK_NOFOLLOW) != 0)
        return errno == ENOENT;
    if (S_ISDIR(st.st_mode)) {
        if (st.st_dev != dev) {
            if (err)
                *err = QStringLiteral("refusing to cross a file system boundary at %1").arg(dec(name));
            return false;
        }
        // Best effort: if it fails, openat/unlinkat below report the error.
        if ((st.st_mode & 0700) != 0700 && fchmodat(parentFd, name, (st.st_mode & 07777) | 0700, 0) != 0) {
        }
        int fd = openat(parentFd, name, O_RDONLY | O_DIRECTORY | O_NOFOLLOW | O_CLOEXEC);
        if (fd < 0) {
            if (err)
                *err = QStringLiteral("cannot open %1: %2").arg(dec(name), dec(strerror(errno)));
            return false;
        }
        DIR *d = fdopendir(fd);
        if (!d) {
            ::close(fd);
            return false;
        }
        bool ok = true;
        while (struct dirent *e = readdir(d)) {
            if (!strcmp(e->d_name, ".") || !strcmp(e->d_name, ".."))
                continue;
            if (!removeAt(::dirfd(d), e->d_name, dev, err)) {
                ok = false;
                break;
            }
        }
        closedir(d);
        if (!ok)
            return false;
        if (unlinkat(parentFd, name, AT_REMOVEDIR) != 0 && errno != ENOENT) {
            if (err)
                *err = QStringLiteral("cannot remove %1: %2").arg(dec(name), dec(strerror(errno)));
            return false;
        }
        return true;
    }
    if (unlinkat(parentFd, name, 0) != 0 && errno != ENOENT) {
        if (err)
            *err = QStringLiteral("cannot remove %1: %2").arg(dec(name), dec(strerror(errno)));
        return false;
    }
    return true;
}

bool removeTree(const QString &pathIn, const QString &mustBeUnder, QString *err)
{
    const QString path = QDir::cleanPath(QFileInfo(pathIn).absoluteFilePath());
    if (path == QLatin1String("/") || path == QDir::homePath()) {
        if (err)
            *err = QStringLiteral("refusing to delete %1").arg(path);
        return false;
    }
    const QFileInfo fi(path);
    const QString parent = fi.absolutePath();
    if (!mustBeUnder.isEmpty()) {
        const QString under = QDir::cleanPath(QFileInfo(mustBeUnder).absoluteFilePath());
        QString canonParent = QFileInfo(parent).canonicalFilePath();
        QString canonUnder = QFileInfo(under).canonicalFilePath();
        if (canonParent.isEmpty())
            canonParent = parent;
        if (canonUnder.isEmpty())
            canonUnder = under;
        if (!isInside(path, under, false) || !isInside(canonParent, canonUnder, true)) {
            if (err)
                *err = QStringLiteral("refusing to delete %1: not inside %2").arg(path, under);
            return false;
        }
    }
    struct stat st;
    if (lstat(enc(path).constData(), &st) != 0)
        return errno == ENOENT;
    int pfd = open(enc(parent).constData(), O_RDONLY | O_DIRECTORY | O_CLOEXEC);
    if (pfd < 0) {
        if (err)
            *err = QStringLiteral("cannot open %1").arg(parent);
        return false;
    }
    const bool ok = removeAt(pfd, enc(fi.fileName()).constData(), st.st_dev, err);
    ::close(pfd);
    return ok;
}

std::optional<QString> moveAside(const QString &dir, QString *err)
{
    QString target = dir + QStringLiteral(".bak-") + timestampForFile();
    for (int i = 2; QFileInfo::exists(target); ++i)
        target = dir + QStringLiteral(".bak-") + timestampForFile() + QStringLiteral("-%1").arg(i);
    if (::rename(enc(dir).constData(), enc(target).constData()) != 0) {
        if (err)
            *err = QStringLiteral("cannot move %1: %2").arg(dir, dec(strerror(errno)));
        return std::nullopt;
    }
    return target;
}

QString slugify(const QString &title)
{
    const QString norm = title.normalized(QString::NormalizationForm_KD).toLower();
    QString out;
    bool dash = false;
    for (QChar c : norm) {
        if (c.isMark())
            continue;
        if ((c >= QLatin1Char('a') && c <= QLatin1Char('z')) || (c >= QLatin1Char('0') && c <= QLatin1Char('9'))) {
            if (dash && !out.isEmpty())
                out += QLatin1Char('-');
            out += c;
            dash = false;
        } else {
            dash = true;
        }
    }
    if (out.size() > 48)
        out = out.left(48);
    while (out.endsWith(QLatin1Char('-')))
        out.chop(1);
    return out.isEmpty() ? QStringLiteral("game") : out;
}

QString nowIso()
{
    // One reading of the clock: two could straddle a change of the UTC offset.
    const QDateTime now = QDateTime::currentDateTime();
    return now.toOffsetFromUtc(now.offsetFromUtc()).toString(Qt::ISODate);
}
QString timestampForFile() { return QDateTime::currentDateTime().toString(QStringLiteral("yyyyMMdd-HHmmss")); }

QString formatDuration(qint64 s)
{
    if (s <= 0)
        return QString();
    const qint64 h = s / 3600, m = (s % 3600) / 60;
    if (h > 0)
        return QStringLiteral("%1h %2m").arg(h).arg(m, 2, 10, QLatin1Char('0'));
    if (m > 0)
        return QStringLiteral("%1m").arg(m);
    return QStringLiteral("%1s").arg(s);
}

QString findExecutable(const QString &name)
{
    if (name.isEmpty())
        return QString();
    if (name.contains(QLatin1Char('/'))) {
        const QFileInfo fi(name);
        return (fi.isFile() && fi.isExecutable()) ? fi.absoluteFilePath() : QString();
    }
    return QStandardPaths::findExecutable(name);
}

} // namespace tb
