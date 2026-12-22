// SPDX-License-Identifier: EUPL-1.2
#include "build.h"
#include "archive.h"
#include "datastore.h"
#include "glob.h"
#include "hash.h"
#include "manifest.h"
#include "remote.h"
#include "settings.h"
#include "supervisor.h"
#include "util.h"

#include <QCryptographicHash>
#include <QDateTime>
#include <QDir>
#include <QFile>
#include <QFileInfo>
#include <QHash>
#include <QJsonArray>
#include <QSet>

#include <cerrno>
#include <csignal>
#include <cstring>
#include <dirent.h>
#include <fcntl.h>
#include <pthread.h>
#include <sys/resource.h>
#include <sys/stat.h>
#include <sys/syscall.h>
#include <unistd.h>

namespace tb {

// ---- stamps and the record ----------------------------------------------

static FileStamp statFile(const QString &path)
{
    FileStamp s;
    struct stat st;
    if (stat(enc(path).constData(), &st) == 0 && S_ISREG(st.st_mode)) {
        s.size = qint64(st.st_size);
        s.mtimeNs = qint64(st.st_mtim.tv_sec) * 1000000000LL + st.st_mtim.tv_nsec;
    }
    return s;
}

static QJsonObject stampJson(const FileStamp &f)
{
    QJsonObject o{{QStringLiteral("size"), double(f.size)}, {QStringLiteral("mtimeNs"), QString::number(f.mtimeNs)}};
    if (!f.hash.isEmpty())
        o.insert(QStringLiteral("hash"), f.hash);
    return o;
}

static FileStamp stampFromJson(const QJsonObject &o)
{
    FileStamp f;
    f.size = qint64(o.value(QLatin1String("size")).toDouble(-1));
    f.mtimeNs = o.value(QLatin1String("mtimeNs")).toString().toLongLong();
    f.hash = o.value(QLatin1String("hash")).toString();
    return f;
}

QJsonObject SourceStamp::toJson() const
{
    QJsonObject o{{QStringLiteral("kind"), kind}, {QStringLiteral("path"), path}};
    if (kind == QLatin1String("folder")) {
        QJsonObject fs;
        for (auto it = files.cbegin(); it != files.cend(); ++it)
            fs.insert(it.key(), stampJson(it.value()));
        o.insert(QStringLiteral("files"), fs);
    } else {
        o.insert(QStringLiteral("file"), stampJson(file));
    }
    return o;
}

SourceStamp SourceStamp::fromJson(const QJsonObject &o)
{
    SourceStamp s;
    s.kind = o.value(QLatin1String("kind")).toString();
    s.path = o.value(QLatin1String("path")).toString();
    s.file = stampFromJson(o.value(QLatin1String("file")).toObject());
    const QJsonObject fs = o.value(QLatin1String("files")).toObject();
    for (auto it = fs.begin(); it != fs.end(); ++it)
        s.files.insert(it.key(), stampFromJson(it.value().toObject()));
    return s;
}

bool BuildRecord::save(QString *err) const
{
    QJsonArray src;
    for (const SourceStamp &s : sources)
        src.append(s.toJson());
    const QJsonObject o{{QStringLiteral("format"), 1},
                        {QStringLiteral("gameFolder"), gameFolder},
                        {QStringLiteral("game"), gameId},
                        {QStringLiteral("title"), title},
                        {QStringLiteral("version"), version},
                        {QStringLiteral("built"), built},
                        {QStringLiteral("lastLaunch"), lastLaunch},
                        {QStringLiteral("complete"), complete},
                        {QStringLiteral("recipe"), recipe},
                        {QStringLiteral("storeStamp"), storeStamp},
                        {QStringLiteral("bytes"), double(bytes)},
                        {QStringLiteral("sources"), src}};
    return atomicWrite(buildRecordPath(dir), toJson(o), err);
}

std::optional<BuildRecord> BuildRecord::load(const QString &dir, QString *err)
{
    const auto o = readJsonObject(buildRecordPath(dir), err);
    if (!o)
        return std::nullopt;
    if (o->value(QLatin1String("format")).toInt() != 1) {
        if (err)
            *err = QStringLiteral("%1: unknown format").arg(buildRecordPath(dir));
        return std::nullopt;
    }
    BuildRecord r;
    r.dir = dir;
    r.gameFolder = o->value(QLatin1String("gameFolder")).toString();
    r.gameId = o->value(QLatin1String("game")).toString();
    r.title = o->value(QLatin1String("title")).toString();
    r.version = o->value(QLatin1String("version")).toString();
    r.built = o->value(QLatin1String("built")).toString();
    r.lastLaunch = o->value(QLatin1String("lastLaunch")).toString();
    r.complete = o->value(QLatin1String("complete")).toBool();
    r.recipe = o->value(QLatin1String("recipe")).toString();
    r.storeStamp = o->value(QLatin1String("storeStamp")).toString();
    r.bytes = o->value(QLatin1String("bytes")).toInteger();
    for (const QJsonValue &v : o->value(QLatin1String("sources")).toArray())
        r.sources.append(SourceStamp::fromJson(v.toObject()));
    return r;
}

QDateTime BuildRecord::lastUsed() const
{
    QDateTime t = QDateTime::fromString(lastLaunch, Qt::ISODate);
    if (!t.isValid())
        t = QDateTime::fromString(built, Qt::ISODate);
    return t;
}

QString keptBuildDir(const Game &g, const Version &v)
{
    // '@' is in neither a game id nor a version id.
    return workRootFor(g, v) + QLatin1Char('/') + g.id() + QLatin1Char('@') + v.id;
}

QString buildRecipe(const Game &g, const Version &v)
{
    QJsonArray layers;
    for (const Layer &l : v.layers) {
        QJsonObject o{{QStringLiteral("type"), l.type},
                      {QStringLiteral("path"), g.layerPath(l)},
                      {QStringLiteral("encoding"), l.encoding},
                      {QStringLiteral("strip"), l.strip},
                      {QStringLiteral("into"), l.into},
                      {QStringLiteral("include"), QJsonArray::fromStringList(l.include)},
                      {QStringLiteral("exclude"), QJsonArray::fromStringList(l.exclude)}};
        // Only when there is one, so builds made before it stay current.
        if (const QStringList x = layerExtractor(l); !x.isEmpty())
            o.insert(QStringLiteral("extractor"), QJsonArray::fromStringList(x));
        layers.append(o);
    }
    QJsonArray patches;
    for (const PatchRef &p : v.patches)
        patches.append(QJsonObject{{QStringLiteral("path"), g.patchPath(p)},
                                   {QStringLiteral("strip"), p.strip},
                                   {QStringLiteral("file"), p.file},
                                   {QStringLiteral("skip"), QJsonArray::fromStringList(p.skip)}});
    QJsonArray external, rules;
    for (const External &x : v.external)
        external.append(x.path);
    for (const DataRule &r : v.dataRules)
        rules.append(QJsonObject{{QStringLiteral("paths"), QJsonArray::fromStringList(r.paths)},
                                 {QStringLiteral("dir"), g.resolveDir(r.dir)}});
    const QJsonObject o{{QStringLiteral("layers"), layers},
                        {QStringLiteral("patches"), patches},
                        {QStringLiteral("encoding"), v.encoding},
                        {QStringLiteral("maxSize"), double(v.maxSize)},
                        {QStringLiteral("maxFiles"), double(v.maxFiles)},
                        {QStringLiteral("external"), external},
                        {QStringLiteral("data"), g.dataDir(v, QString())},
                        {QStringLiteral("dataRules"), rules}};
    return QString::fromLatin1(
        QCryptographicHash::hash(toJson(QJsonValue(o), true), QCryptographicHash::Sha256).toHex());
}

QStringList trackedFiles(const QString &folder, const Layer &l)
{
    LayerMap map;
    map.strip = l.strip;
    map.include = l.include;
    map.exclude = l.exclude;
    QStringList out;
    std::function<void(const QString &)> walk = [&](const QString &rel) {
        DIR *d = opendir(enc(rel.isEmpty() ? folder : folder + QLatin1Char('/') + rel).constData());
        if (!d)
            return;
        QStringList names;
        while (struct dirent *de = readdir(d))
            if (strcmp(de->d_name, ".") && strcmp(de->d_name, ".."))
                names << dec(de->d_name);
        closedir(d);
        std::sort(names.begin(), names.end());
        for (const QString &n : names) {
            const QString p = rel.isEmpty() ? n : rel + QLatin1Char('/') + n;
            struct stat st;
            if (lstat(enc(folder + QLatin1Char('/') + p).constData(), &st) != 0)
                continue;
            if (S_ISDIR(st.st_mode)) {
                walk(p);
            } else if (S_ISREG(st.st_mode)) {
                const auto to = map.apply(p);
                if (to && !to->isEmpty() && (l.track.isEmpty() || globMatchAny(l.track, *to)))
                    out << p;
            }
        }
    };
    walk(QString());
    return out;
}

namespace {
// Names the sources of one list. Two layers may read the same folder (with
// other files, or into another place): the n-th is compared with the n-th.
class SourceKeys {
public:
    QString next(const SourceStamp &s)
    {
        const QString k = s.kind + QLatin1Char('\n') + s.path;
        return k + QLatin1Char('\n') + QString::number(m_count[k]++);
    }

private:
    QHash<QString, int> m_count;
};
} // namespace

QList<SourceStamp> snapshotSources(const Game &g, const Version &v, const QList<SourceStamp> &known)
{
    QHash<QString, const SourceStamp *> byKey;
    SourceKeys knownKeys, keys;
    for (const SourceStamp &k : known)
        byKey.insert(knownKeys.next(k), &k);
    const auto carry = [](FileStamp &now, const FileStamp *was) {
        if (was && !now.missing() && now.sameStat(*was))
            now.hash = was->hash;
    };
    QList<SourceStamp> out;
    for (const Layer &l : v.layers) {
        SourceStamp s;
        s.kind = l.isArchive() ? QStringLiteral("archive") : QStringLiteral("folder");
        s.path = g.layerPath(l);
        const SourceStamp *was = byKey.value(keys.next(s));
        if (l.isArchive()) {
            s.file = statFile(s.path);
            s.missing = s.file.missing();
            carry(s.file, was ? &was->file : nullptr);
        } else if (!QFileInfo(s.path).isDir()) {
            s.missing = true;
        } else {
            for (const QString &f : trackedFiles(s.path, l)) {
                FileStamp fs = statFile(s.path + QLatin1Char('/') + f);
                if (was) {
                    const auto it = was->files.constFind(f);
                    carry(fs, it != was->files.cend() ? &*it : nullptr);
                }
                s.files.insert(f, fs);
            }
        }
        out.append(s);
    }
    for (const PatchRef &p : v.patches) {
        SourceStamp s;
        s.kind = QStringLiteral("patch");
        s.path = g.patchPath(p);
        s.file = statFile(s.path);
        s.missing = s.file.missing();
        const SourceStamp *was = byKey.value(keys.next(s));
        carry(s.file, was ? &was->file : nullptr);
        out.append(s);
    }
    return out;
}

// ---- the check ------------------------------------------------------------

static QString describe(const SourceStamp &s)
{
    const QString name = QFileInfo(s.path).fileName();
    if (s.kind == QLatin1String("patch"))
        return QStringLiteral("patch %1").arg(name);
    return QStringLiteral("layer %1").arg(name);
}

// SHA-256 with a stop flag (nullptr: never stops) and progress.
static QString sha256Of(const QString &path, const std::atomic<bool> *stop, const HashProgress &progress)
{
    const int fd = ::open(enc(path).constData(), O_RDONLY | O_CLOEXEC);
    if (fd < 0)
        return {};
    struct stat st;
    const qint64 total = fstat(fd, &st) == 0 ? qint64(st.st_size) : 0;
    QCryptographicHash h(QCryptographicHash::Sha256);
    QByteArray buf(1 << 20, Qt::Uninitialized);
    qint64 done = 0, last = 0;
    if (progress)
        progress(path, 0, total);
    for (;;) {
        if (stop && stop->load()) {
            ::close(fd);
            return {};
        }
        const ssize_t n = ::read(fd, buf.data(), size_t(buf.size()));
        if (n < 0 && errno == EINTR)
            continue;
        if (n < 0) {
            ::close(fd);
            return {};
        }
        if (n == 0)
            break;
        h.addData(QByteArrayView(buf.constData(), n));
        done += n;
        if (progress && done - last >= (64 << 20)) {
            last = done;
            progress(path, done, total);
        }
    }
    ::close(fd);
    if (progress)
        progress(path, done, total);
    return QString::fromLatin1(h.result().toHex());
}

// Decides one file whose stamp may have changed. Returns false if it
// changed; `now` gets the hash when it was computed.
static bool sameFile(const QString &path, FileStamp &now, const FileStamp &was, bool sha, bool hash, bool *unsure,
                     const HashProgress &progress)
{
    if (now.sameStat(was)) {
        now.hash = was.hash;
        return true;
    }
    if (was.hash.isEmpty())
        return false;
    if (!hash) {
        *unsure = true;
        return true;
    }
    now.hash = sha ? sha256Of(path, nullptr, progress) : QString::fromLatin1(hashFile(path));
    return !now.hash.isEmpty() && now.hash == was.hash;
}

BuildCheck checkBuild(const Game &g, const Version &v, bool hash, const HashProgress &progress)
{
    BuildCheck c;
    c.keep = v.keepBuild;
    const QString dir = keptBuildDir(g, v);
    c.record = BuildRecord::load(dir);
    c.now = snapshotSources(g, v, c.record ? c.record->sources : QList<SourceStamp>());
    for (const SourceStamp &s : c.now)
        if (s.missing)
            c.missing << s.path;
    if (!c.record || !QFileInfo(dir).isDir())
        return c;
    c.exists = true;
    c.complete = c.record->complete && QFileInfo::exists(dir + QStringLiteral(".manifest"));
    if (!c.complete) {
        c.changes << QStringLiteral("the last build did not finish");
        return c;
    }

    QHash<QString, int> was;  // SourceKeys -> index in the record
    SourceKeys recordKeys, keys;
    for (int i = 0; i < c.record->sources.size(); ++i)
        was.insert(recordKeys.next(c.record->sources[i]), i);
    QSet<int> seen;
    for (SourceStamp &s : c.now) {
        const int i = was.value(keys.next(s), -1);
        seen.insert(i);
        if (i < 0) {
            c.changes << QStringLiteral("%1 was added").arg(describe(s));
            continue;
        }
        if (s.missing)
            continue;
        const SourceStamp &old = c.record->sources[i];
        bool unsure = false;
        if (s.kind == QLatin1String("folder")) {
            QStringList gone, added, changed;
            for (auto it = old.files.cbegin(); it != old.files.cend(); ++it)
                if (!s.files.contains(it.key()))
                    gone << it.key();
            for (auto it = s.files.begin(); it != s.files.end(); ++it) {
                const auto o = old.files.constFind(it.key());
                if (o == old.files.cend())
                    added << it.key();
                else if (!sameFile(s.path + QLatin1Char('/') + it.key(), it.value(), *o, false, hash, &unsure, progress))
                    changed << it.key();
            }
            const auto list = [](const QStringList &l) {
                return l.size() <= 3 ? l.join(QLatin1String(", "))
                                     : QStringLiteral("%1 and %2 more").arg(l.mid(0, 3).join(QLatin1String(", "))).arg(l.size() - 3);
            };
            if (!changed.isEmpty())
                c.changes << QStringLiteral("%1: %2 changed").arg(describe(s), list(changed));
            if (!added.isEmpty())
                c.changes << QStringLiteral("%1: %2 added").arg(describe(s), list(added));
            if (!gone.isEmpty())
                c.changes << QStringLiteral("%1: %2 removed").arg(describe(s), list(gone));
        } else if (!sameFile(s.path, s.file, old.file, s.kind == QLatin1String("archive"), hash, &unsure, progress)) {
            c.changes << QStringLiteral("%1 changed").arg(describe(s));
        }
        if (unsure)
            c.unsure << s.path;
    }
    for (int i = 0; i < c.record->sources.size(); ++i)
        if (!seen.contains(i))
            c.changes << QStringLiteral("%1 was removed").arg(describe(c.record->sources[i]));
    if (c.changes.isEmpty() && c.record->recipe != buildRecipe(g, v))
        c.changes << QStringLiteral("the build settings changed");
    return c;
}

QStringList missingSourcesForLaunch(const Game &g, const Version &v)
{
    // A remote game's come from the server when it starts.
    if (!v.isArchive() || !v.keepBuild || isRemoteMirror(g.folder))
        return {};
    const BuildCheck c = checkBuild(g, v, false);
    return c.usable() ? c.missing : QStringList();
}

bool storeCoversBuild(const DataStore &store, const Manifest &m, const IgnoreRules &ignore, QStringList *uncovered)
{
    QSet<QString> files, deleted;
    for (const DataStore::Item &it : store.list())
        (it.deleted ? deleted : files).insert(it.path);
    const auto underDeleted = [&](const QString &p) {
        for (QString q = p;; q = q.section(QLatin1Char('/'), 0, -2)) {
            if (deleted.contains(q))
                return true;
            if (!q.contains(QLatin1Char('/')))
                return false;
        }
    };
    QSet<QString> parents;   // of a stored file
    for (const QString &f : std::as_const(files))
        for (qsizetype i = f.lastIndexOf(QLatin1Char('/')); i > 0; i = f.lastIndexOf(QLatin1Char('/'), i - 1)) {
            const QString p = f.left(i);
            if (parents.contains(p))
                break;
            parents.insert(p);
        }
    for (auto it = m.current.cbegin(); it != m.current.cend(); ++it) {
        if (ignore.ignored(it.key()))
            continue;
        const auto o = m.original.constFind(it.key());
        if (o != m.original.cend() && o->sameContent(it.value()))
            continue;
        if (files.contains(it.key()))
            continue;
        if (it->type == EntryType::Dir && o == m.original.cend() && parents.contains(it.key()))
            continue;
        if (it->type == EntryType::Dir && o != m.original.cend())
            continue;  // same dir, other mode
        uncovered->append(it.key());
    }
    for (auto it = m.original.cbegin(); it != m.original.cend(); ++it) {
        if (m.current.contains(it.key()) || ignore.ignored(it.key()))
            continue;
        if (!underDeleted(it.key()))
            uncovered->append(it.key());
    }
    return uncovered->isEmpty();
}

std::unique_ptr<FileLock> lockBuild(const QString &dir, int timeoutMs, QString *err)
{
    const QByteArray key = QCryptographicHash::hash(enc(QDir::cleanPath(dir)), QCryptographicHash::Sha1).toHex().left(16);
    return FileLock::acquire(runtimeDir() + QStringLiteral("/locks/build-") + QString::fromLatin1(key) + QStringLiteral(".lock"),
                             timeoutMs, err);
}

bool writeOrigin(const QString &dir, const QMap<QString, QString> &origin, QString *err)
{
    QByteArray out;
    for (auto it = origin.cbegin(); it != origin.cend(); ++it) {
        out += enc(it.value());
        out += '\t';
        out += enc(it.key());
        out += '\n';
    }
    return atomicWrite(dir + QStringLiteral(".origin"), out, err);
}

std::optional<QMap<QString, QString>> readOrigin(const QString &dir)
{
    QFile f(dir + QStringLiteral(".origin"));
    if (!f.open(QIODevice::ReadOnly))
        return std::nullopt;
    QMap<QString, QString> out;
    for (const QByteArray &line : f.readAll().split('\n')) {
        const int tab = line.indexOf('\t');
        if (tab > 0)
            out.insert(QString::fromUtf8(line.mid(tab + 1)), QString::fromUtf8(line.left(tab)));
    }
    return out;
}

// ---- background hashing -----------------------------------------------------

BackgroundHasher::~BackgroundHasher()
{
    m_stop = true;
    if (m_thread.joinable())
        m_thread.join();
}

void BackgroundHasher::start(const QList<SourceStamp> &sources)
{
    for (int i = 0; i < sources.size(); ++i) {
        const SourceStamp &s = sources[i];
        if (s.kind == QLatin1String("archive") && !s.missing && s.file.hash.isEmpty())
            m_jobs.append({i, s.path, s.file, QString()});
    }
    if (m_jobs.isEmpty())
        return;
    // Like the run lock's heartbeat, the thread takes no signals: the
    // supervisor reads them from a signalfd.
    sigset_t all, old;
    sigfillset(&all);
    pthread_sigmask(SIG_BLOCK, &all, &old);
    m_thread = std::thread([this] {
        // Idle I/O class and the lowest CPU priority, for this thread only:
        // the game comes first.
        constexpr int whoProcess = 1, classIdle = 3, classShift = 13;
        syscall(SYS_ioprio_set, whoProcess, 0, classIdle << classShift);
        setpriority(PRIO_PROCESS, pid_t(syscall(SYS_gettid)), 19);
        for (Job &j : m_jobs) {
            if (m_stop)
                return;
            j.hash = sha256Of(j.path, &m_stop, {});
        }
    });
    pthread_sigmask(SIG_SETMASK, &old, nullptr);
}

QList<SourceStamp> BackgroundHasher::finish(const QList<SourceStamp> &sources)
{
    m_stop = true;
    if (m_thread.joinable())
        m_thread.join();
    QList<SourceStamp> out = sources;
    for (const Job &j : m_jobs) {
        if (j.hash.isEmpty() || j.index >= out.size() || out[j.index].path != j.path)
            continue;
        // Only if the file is still the one that was hashed.
        const FileStamp after = statFile(j.path);
        if (after.sameStat(j.stamp) && out[j.index].file.sameStat(j.stamp))
            out[j.index].file.hash = j.hash;
    }
    return out;
}

// ---- listing and removal ----------------------------------------------------

QJsonObject BuildInfo::toJson() const
{
    QJsonObject o{{QStringLiteral("dir"), record.dir},
                  {QStringLiteral("root"), root},
                  {QStringLiteral("game"), record.gameId},
                  {QStringLiteral("title"), record.title},
                  {QStringLiteral("gameFolder"), record.gameFolder},
                  {QStringLiteral("version"), record.version},
                  {QStringLiteral("status"), status},
                  {QStringLiteral("bytes"), double(record.bytes)},
                  {QStringLiteral("built"), record.built},
                  {QStringLiteral("lastLaunch"), record.lastLaunch.isEmpty() ? QJsonValue() : QJsonValue(record.lastLaunch)},
                  {QStringLiteral("running"), running}};
    if (!notes.isEmpty())
        o.insert(QStringLiteral("notes"), QJsonArray::fromStringList(notes));
    return o;
}

QStringList buildRoots(const QList<Game> &games)
{
    QStringList roots{defaultWorkRoot(), globalWorkRoot()};
    for (const Game &g : games)
        if (!g.missing)
            for (const Version &v : g.versions())
                roots << workRootFor(g, v);
    for (QString &r : roots)
        r = QDir::cleanPath(r);
    roots.removeDuplicates();
    return roots;
}

static bool inUse(const QString &dir)
{
    return !lockBuild(dir, 0);
}

QList<BuildInfo> listBuilds(const QStringList &roots)
{
    QList<BuildInfo> out;
    QHash<QString, Game> games;
    for (const QString &root : roots) {
        QDir d(root);
        for (const QFileInfo &fi : d.entryInfoList({QStringLiteral("*@*.build.json")}, QDir::Files, QDir::Name)) {
            const QString dir = fi.filePath().chopped(int(strlen(".build.json")));
            auto rec = BuildRecord::load(dir);
            if (!rec)
                continue;
            BuildInfo b;
            b.record = *rec;
            b.root = root;
            b.running = inUse(dir);
            if (!games.contains(rec->gameFolder))
                games.insert(rec->gameFolder, Game::load(rec->gameFolder));
            const Game &g = games[rec->gameFolder];
            const auto v = g.missing ? std::nullopt : g.version(rec->version);
            if (b.running) {
                b.status = QStringLiteral("running");
            } else if (QFileInfo::exists(dir + QStringLiteral(".session.json"))) {
                b.status = QStringLiteral("unsaved");
                b.notes << QStringLiteral("a session ended without saving; the next launch saves its changes");
            } else if (!v) {
                b.status = QStringLiteral("orphan");
                b.notes << (g.missing ? QStringLiteral("game not found: %1").arg(rec->gameFolder)
                                      : QStringLiteral("the game has no version '%1'").arg(rec->version));
            } else if (QDir::cleanPath(keptBuildDir(g, *v)) != QDir::cleanPath(dir)) {
                b.status = QStringLiteral("moved");
                b.notes << QStringLiteral("the version now builds in %1").arg(workRootFor(g, *v));
            } else if (!v->isArchive() || !v->keepBuild) {
                b.status = QStringLiteral("not-kept");
                b.notes << QStringLiteral("keepBuild is off for this version");
            } else {
                const BuildCheck c = checkBuild(g, *v, false);
                if (!c.complete)
                    b.status = QStringLiteral("incomplete");
                else if (!c.missing.isEmpty())
                    b.status = QStringLiteral("sources-missing");
                else if (!c.changes.isEmpty())
                    b.status = QStringLiteral("outdated");
                else if (!c.unsure.isEmpty())
                    b.status = QStringLiteral("changed");
                else
                    b.status = QStringLiteral("current");
                for (const QString &m : c.missing)
                    b.notes << QStringLiteral("missing: %1").arg(m);
                b.notes << c.changes;
                for (const QString &u : c.unsure)
                    b.notes << QStringLiteral("size or date changed (hashed at launch): %1").arg(u);
            }
            out.append(b);
        }
    }
    return out;
}

bool removeBuild(const QString &dir, const QString &root, bool force, QString *err)
{
    const auto lock = lockBuild(dir, 0);
    if (!lock) {
        *err = QStringLiteral("%1 is in use").arg(dir);
        return false;
    }
    if (!force && QFileInfo::exists(dir + QStringLiteral(".session.json"))) {
        *err = QStringLiteral("%1 holds changes of a session that ended without saving; launch the game to save them "
                              "(or remove it with --force, losing them)")
                   .arg(dir);
        return false;
    }
    // Marked incomplete first: a removal cut short is never reused.
    if (auto rec = BuildRecord::load(dir); rec && rec->complete) {
        rec->complete = false;
        rec->save();
    }
    if (QFileInfo::exists(dir) && !removeTree(dir, root, err))
        return false;
    // The disc cache (discs.h) goes with the build.
    if (QFileInfo::exists(dir + QStringLiteral(".discs")) && !removeTree(dir + QStringLiteral(".discs"), root, err))
        return false;
    for (const char *ext : {".manifest", ".origin", ".session.json", ".build.json"})
        QFile::remove(dir + QLatin1String(ext));
    return true;
}

PruneResult pruneBuilds(const QStringList &roots, int days, const QString &exceptDir, bool dryRun)
{
    PruneResult res;
    if (days <= 0)
        return res;
    const QDateTime cutoff = QDateTime::currentDateTime().addDays(-days);
    for (const QString &root : roots) {
        QDir d(root);
        for (const QFileInfo &fi : d.entryInfoList({QStringLiteral("*@*.build.json")}, QDir::Files, QDir::Name)) {
            const QString dir = fi.filePath().chopped(int(strlen(".build.json")));
            if (QDir::cleanPath(dir) == QDir::cleanPath(exceptDir))
                continue;
            const auto rec = BuildRecord::load(dir);
            if (!rec)
                continue;
            const QDateTime used = rec->lastUsed();
            if (used.isValid() && used >= cutoff)
                continue;
            if (inUse(dir)) {
                res.kept << QStringLiteral("%1: in use").arg(dir);
                continue;
            }
            if (QFileInfo::exists(dir + QStringLiteral(".session.json"))) {
                res.kept << QStringLiteral("%1: holds unsaved changes; launch the game to save them").arg(dir);
                continue;
            }
            QString e;
            if (!dryRun && !removeBuild(dir, root, false, &e)) {
                res.kept << QStringLiteral("%1: %2").arg(dir, e);
                continue;
            }
            res.removed << dir;
            res.bytes += rec->bytes;
        }
    }
    return res;
}

} // namespace tb
