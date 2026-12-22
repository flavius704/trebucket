// SPDX-License-Identifier: EUPL-1.2
#include "localcopy.h"
#include "build.h"
#include "datastore.h"
#include "game.h"
#include "hash.h"
#include "library.h"
#include "lock.h"
#include "profiles.h"
#include "util.h"

#include <QDir>
#include <QDirIterator>
#include <QFile>
#include <QFileInfo>
#include <QJsonArray>
#include <QJsonDocument>
#include <QRegularExpression>
#include <QSet>
#include <QSysInfo>

#include <algorithm>
#include <cerrno>
#include <cstring>
#include <functional>
#include <sys/stat.h>

namespace tb {

QJsonObject SyncConflict::toJson() const
{
    QJsonObject o{{QStringLiteral("file"), file}, {QStringLiteral("copy"), copy}, {QStringLiteral("when"), when}};
    if (!game.isEmpty())
        o.insert(QStringLiteral("game"), game);
    return o;
}

QJsonObject SyncReport::toJson() const
{
    QJsonArray c;
    for (const SyncConflict &x : conflicts)
        c.append(x.toJson());
    return QJsonObject{{QStringLiteral("enabled"), enabled},
                       {QStringLiteral("configOnline"), configOnline},
                       {QStringLiteral("offlineGames"), QJsonArray::fromStringList(offlineGames)},
                       {QStringLiteral("pulled"), pulled},
                       {QStringLiteral("pushed"), pushed},
                       {QStringLiteral("merged"), merged},
                       {QStringLiteral("removed"), removed},
                       {QStringLiteral("conflicts"), c},
                       {QStringLiteral("skipped"), QJsonArray::fromStringList(skipped)},
                       {QStringLiteral("errors"), QJsonArray::fromStringList(errors)}};
}

QString SyncReport::summary() const
{
    if (!enabled)
        return QStringLiteral("no local copy (the config dir is not set by `trebucket config dir`)");
    QStringList parts;
    if (pulled)
        parts << QStringLiteral("%1 copied here").arg(pulled);
    if (pushed)
        parts << QStringLiteral("%1 copied back").arg(pushed);
    if (merged)
        parts << QStringLiteral("%1 merged").arg(merged);
    if (removed)
        parts << QStringLiteral("%1 removed").arg(removed);
    if (!conflicts.isEmpty())
        parts << QStringLiteral("%1 conflict%2").arg(conflicts.size()).arg(conflicts.size() == 1 ? QString() : QStringLiteral("s"));
    return parts.isEmpty() ? QStringLiteral("up to date") : parts.join(QLatin1String(", "));
}

namespace {

constexpr const char *kStateFile = "state.json";

struct Stat {
    qint64 size = -1;
    qint64 mtimeNs = 0;
    int error = 0;      // why it cannot be looked at (0: it can, or is not there)
    bool exists() const { return size >= 0; }
    bool gone() const { return !exists() && !error; }
    bool operator==(const Stat &o) const { return size == o.size && mtimeNs == o.mtimeNs; }
};

// Regular files only; anything else counts as missing.
Stat statOf(const QString &path)
{
    Stat s;
    struct stat st;
    const int r = ::lstat(enc(path).constData(), &st);
    if (r == 0 && S_ISREG(st.st_mode)) {
        s.size = st.st_size;
        s.mtimeNs = qint64(st.st_mtim.tv_sec) * 1000000000 + st.st_mtim.tv_nsec;
    } else if (r != 0 && errno != ENOENT && errno != ENOTDIR) {
        s.error = errno;
    }
    return s;
}

QJsonArray statJson(const Stat &s) { return QJsonArray{double(s.size), QString::number(s.mtimeNs)}; }
Stat statFrom(const QJsonValue &v)
{
    const QJsonArray a = v.toArray();
    Stat s;
    s.size = qint64(a.at(0).toDouble(-1));
    s.mtimeNs = a.at(1).toString().toLongLong();
    return s;
}

struct Rec {
    QString src;
    Stat s, c;
    QString hash;
};

struct State {
    QMap<QString, Rec> files;  // by path in the local copy
    QList<SyncConflict> conflicts;

    static QString path() { return localCopyDir() + QLatin1Char('/') + QLatin1String(kStateFile); }

    void load()
    {
        files.clear();
        conflicts.clear();
        const auto o = readJsonObject(path());
        if (!o)
            return;
        const QJsonObject f = o->value(QLatin1String("files")).toObject();
        for (auto it = f.begin(); it != f.end(); ++it) {
            const QJsonObject r = it.value().toObject();
            files.insert(it.key(), Rec{r.value(QLatin1String("src")).toString(), statFrom(r.value(QLatin1String("s"))),
                                       statFrom(r.value(QLatin1String("c"))), r.value(QLatin1String("h")).toString()});
        }
        for (const QJsonValue &v : o->value(QLatin1String("conflicts")).toArray()) {
            const QJsonObject c = v.toObject();
            conflicts.append({c.value(QLatin1String("file")).toString(), c.value(QLatin1String("copy")).toString(),
                              c.value(QLatin1String("game")).toString(), c.value(QLatin1String("when")).toString()});
        }
    }

    bool save(QString *err) const
    {
        QJsonObject f;
        for (auto it = files.begin(); it != files.end(); ++it)
            f.insert(it.key(), QJsonObject{{QStringLiteral("src"), it->src},
                                           {QStringLiteral("s"), statJson(it->s)},
                                           {QStringLiteral("c"), statJson(it->c)},
                                           {QStringLiteral("h"), it->hash}});
        QJsonArray c;
        for (const SyncConflict &x : conflicts)
            c.append(x.toJson());
        return mkpath(localCopyDir(), err)
            && atomicWrite(path(), toJson(QJsonObject{{QStringLiteral("version"), 1},
                                                      {QStringLiteral("files"), f},
                                                      {QStringLiteral("conflicts"), c}}),
                           err);
    }
};

std::unique_ptr<FileLock> lockState(QString *err)
{
    if (!mkpath(localCopyDir(), err))
        return nullptr;
    return FileLock::acquire(localCopyDir() + QStringLiteral("/.sync.lock"), 60000, err);
}

QString hostTag()
{
    QString h = QSysInfo::machineHostName();
    h.replace(QRegularExpression(QStringLiteral("[^A-Za-z0-9_-]")), QStringLiteral("_"));
    return h.isEmpty() ? QStringLiteral("local") : h;
}

// "" for a file that is not there; *ok is false for one that cannot be read.
QString readAll(const QString &path, bool *ok = nullptr)
{
    QFile f(path);
    if (!f.open(QIODevice::ReadOnly)) {
        if (ok && !statOf(path).gone())
            *ok = false;
        return QString();
    }
    const QByteArray all = f.readAll();
    if (ok && f.error() != QFileDevice::NoError)
        *ok = false;
    return QString::fromUtf8(all);
}

// ---- merges ----------------------------------------------------------------

enum class Kind { Plain, Stats, Lines, Library };

// Play time: what each side added since the base is added up.
QByteArray mergeStats(const QString &b, const QString &s, const QString &c, bool haveBase)
{
    auto obj = [](const QString &t) { return QJsonDocument::fromJson(t.toUtf8()).object(); };
    const QJsonObject bo = obj(b), so = obj(s), co = obj(c);
    const QJsonObject bv = bo.value(QLatin1String("versions")).toObject();
    const QJsonObject sv = so.value(QLatin1String("versions")).toObject();
    const QJsonObject cv = co.value(QLatin1String("versions")).toObject();
    QSet<QString> keys;
    for (const QJsonObject *o : {&sv, &cv})
        for (auto it = o->begin(); it != o->end(); ++it)
            keys.insert(it.key());
    QJsonObject out;
    for (const QString &k : keys) {
        const QJsonObject x = bv.value(k).toObject(), y = sv.value(k).toObject(), z = cv.value(k).toObject();
        QJsonObject m = y;
        QSet<QString> fields;
        for (const QJsonObject *o : {&y, &z})
            for (auto it = o->begin(); it != o->end(); ++it)
                fields.insert(it.key());
        for (const QString &f : fields) {
            const QJsonValue yv = y.value(f), zv = z.value(f);
            if (yv.isDouble() || zv.isDouble()) {
                const double a = yv.toDouble(), d = zv.toDouble(), base = x.value(f).toDouble();
                m.insert(f, haveBase ? qMax(0.0, a + d - base) : qMax(a, d));
            } else {
                m.insert(f, yv.toString() >= zv.toString() ? yv : zv);
            }
        }
        out.insert(k, m);
    }
    QJsonObject res = so.isEmpty() ? co : so;
    res.insert(QStringLiteral("versions"), out);
    return toJson(res);
}

// Sets (deleted.txt lines, library entries): an item stays if both have
// it, or if one side added it; it goes if either side removed it.
QStringList mergeSets(const QStringList &b, const QStringList &s, const QStringList &c)
{
    const QSet<QString> bs(b.begin(), b.end()), ss(s.begin(), s.end()), cs(c.begin(), c.end());
    QStringList out;
    QSet<QString> taken;
    auto keep = [&](const QString &x) { return (ss.contains(x) && cs.contains(x)) || (!bs.contains(x) && (ss.contains(x) || cs.contains(x))); };
    for (const QStringList *side : {&s, &c})
        for (const QString &x : *side)
            if (keep(x) && !taken.contains(x)) {
                taken.insert(x);
                out << x;
            }
    return out;
}

QStringList lines(const QString &t)
{
    QStringList out;
    for (const QString &l : t.split(QLatin1Char('\n'))) {
        const QString x = l.trimmed();
        if (!x.isEmpty())
            out << x;
    }
    return out;
}

QStringList libraryItems(const QString &t, QJsonObject *doc = nullptr)
{
    const QJsonObject o = QJsonDocument::fromJson(t.toUtf8()).object();
    if (doc)
        *doc = o;
    QStringList out;
    for (const QJsonValue &v : o.value(QLatin1String("games")).toArray())
        out << QString::fromUtf8(QJsonDocument(QJsonArray{v}).toJson(QJsonDocument::Compact));
    return out;
}

QByteArray mergeLibrary(const QString &b, const QString &s, const QString &c)
{
    QJsonObject doc;
    const QStringList ss = libraryItems(s, &doc);
    QJsonArray games;
    for (const QString &x : mergeSets(libraryItems(b), ss, libraryItems(c)))
        games.append(QJsonDocument::fromJson(x.toUtf8()).array().at(0));
    if (!doc.contains(QLatin1String("version")))
        doc.insert(QStringLiteral("version"), 1);
    doc.insert(QStringLiteral("games"), games);
    return toJson(doc);
}

// ---- the engine ------------------------------------------------------------

class Engine {
public:
    State st;
    SyncReport r;
    const QString host = hostTag();
    const QString stamp = timestampForFile();
    QStringList guard;   // files the share is known by; one is there while it is mounted

    // A share that went away in the middle of a sync looks empty (its mount
    // point is still a folder): then nothing on it was deleted.
    bool shareThere() const
    {
        return std::any_of(guard.begin(), guard.end(), [](const QString &f) { return statOf(f).exists(); });
    }

    static QString key(const QString &copy) { return relativeTo(copy, localCopyDir()); }
    static QString basePath(const QString &k) { return localCopyDir() + QStringLiteral("/base/") + k; }

    QString hashOf(const QString &path)
    {
        QString e;
        const QByteArray h = hashFile(path, &e);
        if (h.isEmpty())
            r.errors << QStringLiteral("%1: %2").arg(path, e);
        return QString::fromLatin1(h);
    }

    void record(const QString &S, const QString &C, Kind k, const QString &hash)
    {
        const QString kk = key(C);
        st.files.insert(kk, Rec{S, statOf(S), statOf(C), hash});
        if (k != Kind::Plain) {
            QString e;
            QFile::remove(basePath(kk));
            if (!mkpath(QFileInfo(basePath(kk)).absolutePath(), &e) || !QFile::copy(C, basePath(kk)))
                r.errors << QStringLiteral("cannot keep the base of %1 %2").arg(C, e);
        }
    }

    void forget(const QString &C)
    {
        st.files.remove(key(C));
        QFile::remove(basePath(key(C)));
    }

    bool copy(const QString &from, const QString &to)
    {
        QString e;
        if (!mkpath(QFileInfo(to).absolutePath(), &e) || !copyFileAtomic(from, to, &e)) {
            r.errors << QStringLiteral("cannot copy %1 to %2: %3").arg(from, to, e);
            return false;
        }
        return true;
    }

    void pull(const QString &S, const QString &C, Kind k)
    {
        if (copy(S, C)) {
            ++r.pulled;
            record(S, C, k, hashOf(C));
        }
    }

    void push(const QString &S, const QString &C, Kind k)
    {
        if (copy(C, S)) {
            ++r.pushed;
            record(S, C, k, hashOf(S));
        }
    }

    void removeOne(const QString &path, const QString &S, const QString &C)
    {
        if (QFile::remove(path))
            ++r.removed;
        else
            r.errors << QStringLiteral("cannot remove %1").arg(path);
        forget(C);
        (void)S;
    }

    void writeBoth(const QString &S, const QString &C, Kind k, const QByteArray &data)
    {
        QString e;
        if (!mkpath(QFileInfo(S).absolutePath(), &e) || !atomicWrite(S, data, &e)
            || !mkpath(QFileInfo(C).absolutePath(), &e) || !atomicWrite(C, data, &e)) {
            r.errors << QStringLiteral("cannot write %1: %2").arg(S, e);
            return;
        }
        ++r.merged;
        record(S, C, k, hashOf(C));
    }

    void bothChanged(const QString &S, const QString &C, Kind k, bool haveBase,
                     const std::function<QString(const QString &)> &conflictPath, const QString &game)
    {
        if (k != Kind::Plain) {
            const QString b = haveBase ? readAll(basePath(key(C))) : QString();
            bool ok = true;
            const QString s = readAll(S, &ok), c = readAll(C, &ok);
            if (!ok) {
                r.errors << QStringLiteral("cannot read %1 or %2: not merged").arg(S, C);
                return;
            }
            QByteArray merged;
            if (k == Kind::Stats)
                merged = mergeStats(b, s, c, haveBase);
            else if (k == Kind::Lines) {
                const QStringList m = mergeSets(lines(b), lines(s), lines(c));
                merged = m.isEmpty() ? QByteArray() : (m.join(QLatin1Char('\n')) + QLatin1Char('\n')).toUtf8();
            } else
                merged = mergeLibrary(b, s, c);
            writeBoth(S, C, k, merged);
            return;
        }
        if (statOf(C).exists()) {
            // The share keeps its version; the local one is kept beside it.
            const QString cp = conflictPath(S);
            if (!copy(C, cp))
                return;
            r.conflicts.append({S, cp, game, nowIso()});
            st.conflicts.append(r.conflicts.last());
        }
        if (statOf(S).exists())
            pull(S, C, k);
        else
            removeOne(C, S, C);
    }

    // One file, against what both sides were at the last sync.
    void syncFile(const QString &S, const QString &C, Kind k, const std::function<QString(const QString &)> &conflictPath,
                  const QString &game)
    {
        const Stat s = statOf(S), c = statOf(C);
        if (s.error || c.error) {
            r.errors << QStringLiteral("cannot read %1: %2").arg(s.error ? S : C, dec(strerror(s.error ? s.error : c.error)));
            return;
        }
        if (s.gone() && !shareThere()) {
            const QString e = QStringLiteral("%1 can no longer be reached; the rest is synced once it is back")
                                  .arg(QFileInfo(guard.value(0)).absolutePath());
            if (!r.errors.contains(e))
                r.errors << e;
            return;
        }
        const auto it = st.files.constFind(key(C));
        if (it == st.files.cend()) {
            if (!s.exists() && !c.exists())
                return;
            if (!c.exists())
                return pull(S, C, k);
            if (!s.exists())
                return push(S, C, k);
            const QString hs = hashOf(S);
            if (!hs.isEmpty() && hs == hashOf(C))
                return record(S, C, k, hs);
            return bothChanged(S, C, k, false, conflictPath, game);
        }
        const Rec base = *it;
        if (!s.exists() && !c.exists())
            return forget(C);
        auto changed = [&](const Stat &now, const Stat &then, const QString &path) {
            if (!now.exists())
                return true;
            if (now == then)
                return false;
            return hashOf(path) != base.hash;
        };
        const bool sc = changed(s, base.s, S), cc = changed(c, base.c, C);
        if (!sc && !cc) {
            if (!(s == base.s) || !(c == base.c))
                st.files.insert(key(C), Rec{S, s, c, base.hash});  // touched, same content
            return;
        }
        if (sc && !cc)
            return s.exists() ? pull(S, C, k) : removeOne(C, S, C);
        if (!sc && cc)
            return c.exists() ? push(S, C, k) : removeOne(S, S, C);
        if (s.exists() && c.exists()) {
            const QString hs = hashOf(S);
            if (!hs.isEmpty() && hs == hashOf(C))
                return record(S, C, k, hs);
        }
        bothChanged(S, C, k, true, conflictPath, game);
    }

    // Files below `rel` dirs: a recursive list of regular files.
    static QStringList filesUnder(const QString &dir)
    {
        QStringList out;
        if (!QFileInfo(dir).isDir())
            return out;
        QDirIterator it(dir, QDir::Files | QDir::Hidden | QDir::System | QDir::NoDotAndDotDot,
                        QDirIterator::Subdirectories);
        while (it.hasNext()) {
            const QString p = it.next();
            if (it.fileInfo().isSymLink())
                continue;
            out << relativeTo(p, dir);
        }
        return out;
    }

    // A data dir: the parts the data store owns (not other profiles' dirs
    // below it, not the conflict copies).
    void syncDataDir(const QString &S, const QString &C, const QString &game)
    {
        auto owned = [](const QString &rel) {
            return rel == QLatin1String("deleted.txt") || rel == QLatin1String("registry.reg")
                || rel.startsWith(QLatin1String("files/")) || rel.startsWith(QLatin1String("wine/"));
        };
        QSet<QString> rels;
        for (const QString &x : filesUnder(S) + filesUnder(C))
            if (owned(x))
                rels.insert(x);
        const QString prefix = key(C) + QLatin1Char('/');
        for (auto it = st.files.cbegin(); it != st.files.cend(); ++it)
            if (it.key().startsWith(prefix) && owned(it.key().mid(prefix.size())))
                rels.insert(it.key().mid(prefix.size()));
        QStringList sorted(rels.begin(), rels.end());
        sorted.sort();
        for (const QString &rel : sorted) {
            const Kind k = rel == QLatin1String("deleted.txt") ? Kind::Lines : Kind::Plain;
            syncFile(S + QLatin1Char('/') + rel, C + QLatin1Char('/') + rel, k,
                     [&](const QString &) {
                         return S + QStringLiteral("/conflicts/") + host + QLatin1Char('-') + stamp + QLatin1Char('/') + rel;
                     },
                     game);
        }
    }

    // A plain folder (the cover, the libraries).
    void syncTree(const QString &S, const QString &C, const QString &game)
    {
        QSet<QString> rels;
        for (const QString &x : filesUnder(S) + filesUnder(C))
            rels.insert(x);
        const QString prefix = key(C) + QLatin1Char('/');
        for (auto it = st.files.cbegin(); it != st.files.cend(); ++it)
            if (it.key().startsWith(prefix))
                rels.insert(it.key().mid(prefix.size()));
        for (const QString &rel : rels)
            syncFile(S + QLatin1Char('/') + rel, C + QLatin1Char('/') + rel, Kind::Plain, besideConflict(), game);
    }

    std::function<QString(const QString &)> besideConflict() const
    {
        return [h = host, t = stamp](const QString &S) { return S + QStringLiteral(".conflict-%1-%2").arg(h, t); };
    }

    // Logs and screenshots written offline: moved to the share.
    void moveOut(const QString &S, const QString &C)
    {
        for (const QString &rel : filesUnder(C)) {
            const QString from = C + QLatin1Char('/') + rel;
            QString to = S + QLatin1Char('/') + rel;
            if (statOf(to).exists()) {
                // A file that cannot be read has no hash, and is not the same.
                const QString there = hashOf(to);
                if (!there.isEmpty() && there == hashOf(from)) {
                    QFile::remove(from);
                    continue;
                }
                const QFileInfo fi(to);
                to = fi.absolutePath() + QLatin1Char('/') + fi.completeBaseName() + QLatin1Char('-') + host
                     + (fi.suffix().isEmpty() ? QString() : QLatin1Char('.') + fi.suffix());
            }
            if (copy(from, to)) {
                QFile::remove(from);
                ++r.pushed;
            }
        }
        if (QFileInfo(C).isDir())
            QDir().rmpath(C);  // the empty dirs left
    }

    void syncConfig()
    {
        const QString target = configDirTarget();
        r.configOnline = dirReachable(target, configMarkers());
        if (!r.configOnline)
            return;
        guard.clear();
        for (const QString &m : configMarkers())
            guard << target + QLatin1Char('/') + m;
        const QString local = localCopyDir() + QStringLiteral("/config");
        QString e;
        if (!mkpath(local, &e)) {
            r.errors << e;
            return;
        }
        QList<QPair<QString, Kind>> files{{QStringLiteral("trebucket.conf"), Kind::Plain},
                                          {QStringLiteral("library.json"), Kind::Library},
                                          {QStringLiteral("profiles.json"), Kind::Plain},
                                          {QStringLiteral("gamepad.json"), Kind::Plain}};
        // The kiosk's favourites and looks, one file per profile.
        QSet<QString> kiosk;
        for (const QString &dir : {target, local})
            for (const QString &f : QDir(dir).entryList({QStringLiteral("kiosk.json"), QStringLiteral("kiosk.*.json")}, QDir::Files))
                kiosk.insert(f);
        for (const QString &f : std::as_const(kiosk))
            files.append({f, Kind::Plain});
        for (const auto &f : files) {
            const QString S = target + QLatin1Char('/') + f.first, C = local + QLatin1Char('/') + f.first;
            syncFile(S, C, f.second, besideConflict(), QString());
            if (f.first != QLatin1String("library.json"))  // secrets: the MCP key, password hashes
                for (const QString &p : {S, C})
                    keepOwnerOnly(p);
        }
        // Shared libraries (libs.h): games offline take them from here.
        if (QFileInfo(target + QStringLiteral("/libs")).isDir() || QFileInfo(local + QStringLiteral("/libs")).isDir())
            syncTree(target + QStringLiteral("/libs"), local + QStringLiteral("/libs"), QString());
    }

    // A game whose folder can be reached (loaded online).
    void syncGame(const Game &g, bool full, bool holdsGameLock)
    {
        guard = {g.filePath()};
        const QString root = localCopyGameDir(g.folder);
        QString e;
        if (!mkpath(root, &e) || !atomicWrite(root + QStringLiteral("/folder.txt"), g.folder.toUtf8() + '\n', &e)) {
            r.errors << e;
            return;
        }
        const QString id = g.folder;
        auto mp = [&](const QString &p) { return mirrorPath(g.folder, p); };
        syncFile(g.filePath(), mp(g.filePath()), Kind::Plain, besideConflict(), id);
        // Play time of every profile.
        QSet<QString> stats;
        for (const QString &dir : {g.folder, mp(g.folder)})
            for (const QString &f : QDir(dir).entryList({QStringLiteral("stats.json"), QStringLiteral("stats.*.json")}, QDir::Files))
                stats.insert(f);
        for (const QString &f : stats) {
            const QString S = g.folder + QLatin1Char('/') + f;
            syncFile(S, mp(S), Kind::Stats, besideConflict(), id);
        }
        if (!full)
            return;

        std::unique_ptr<FileLock> here;
        if (!holdsGameLock) {
            here = lockGameHere(g.folder);
            if (!here) {
                r.skipped << QStringLiteral("%1: running here, its saves are synced after the session").arg(g.folder);
                return;
            }
        }
        syncTree(g.coverDir(), mp(g.coverDir()), id);

        QStringList profiles;
        for (const Profile &p : Profiles::loadOrEmpty().list)
            profiles << p.id;
        if (profiles.isEmpty())
            profiles << QString();
        QStringList seen;
        for (const Version &v : g.versions()) {
            if (!v.isArchive() || !v.keepBuild)
                continue;
            const auto rec = BuildRecord::load(keptBuildDir(g, v));
            if (!rec || !rec->complete)
                continue;
            for (const QString &p : profiles)
                for (const QString &d : g.dataDirs(v, p)) {
                    if (seen.contains(d))
                        continue;
                    seen << d;
                    syncDataDir(d, mp(d), id);
                }
        }
        moveOut(g.logsDir(), mp(g.logsDir()));
        QStringList shots{g.screenshotsDir(QString())};
        for (const QString &p : profiles)
            if (!p.isEmpty() && !shots.contains(g.screenshotsDir(p)))
                shots << g.screenshotsDir(p);
        for (const QString &d : shots)
            moveOut(d, mp(d));
    }

    // Copies of games no longer in the library go, unless they hold
    // changes the share has not seen.
    void prune(const QStringList &folders)
    {
        QSet<QString> keep;
        for (const QString &f : folders)
            keep.insert(QDir::cleanPath(f));
        const QString games = localCopyDir() + QStringLiteral("/games");
        for (const QString &d : QDir(games).entryList(QDir::Dirs | QDir::NoDotAndDotDot)) {
            const QString dir = games + QLatin1Char('/') + d;
            const QString folder = readAll(dir + QStringLiteral("/folder.txt")).trimmed();
            if (folder.isEmpty() || keep.contains(folder))
                continue;
            if (localChanges(folder)) {
                r.skipped << QStringLiteral("%1: no longer in the library, but its local copy holds changes").arg(folder);
                continue;
            }
            QString e;
            if (!removeTree(dir, localCopyDir(), &e)) {
                r.errors << e;
                continue;
            }
            const QString prefix = key(dir) + QLatin1Char('/');
            for (auto it = st.files.begin(); it != st.files.end();)
                it = it.key().startsWith(prefix) ? st.files.erase(it) : std::next(it);
            removeTree(basePath(key(dir)), localCopyDir());
        }
    }

    bool localChanges(const QString &folder) const
    {
        const QString dir = localCopyGameDir(folder);
        const QString prefix = key(dir) + QLatin1Char('/');
        QSet<QString> known;
        for (auto it = st.files.cbegin(); it != st.files.cend(); ++it) {
            if (!it.key().startsWith(prefix))
                continue;
            known.insert(it.key());
            if (!(statOf(localCopyDir() + QLatin1Char('/') + it.key()) == it->c))
                return true;
        }
        for (const QString &rel : filesUnder(dir)) {
            if (rel == QLatin1String("folder.txt"))
                continue;
            if (!known.contains(prefix + rel))
                return true;
        }
        return false;
    }

    void dropResolved()
    {
        for (int i = st.conflicts.size() - 1; i >= 0; --i)
            if (!QFileInfo::exists(st.conflicts[i].copy))
                st.conflicts.removeAt(i);
    }
};

} // namespace

namespace LocalCopy {

SyncReport sync(Scope scope)
{
    Engine en;
    en.r.enabled = localCopyEnabled();
    if (!en.r.enabled)
        return en.r;
    QString err;
    auto lock = lockState(&err);
    if (!lock) {
        en.r.errors << err;
        return en.r;
    }
    forgetReachability();
    en.st.load();
    en.syncConfig();

    Library lib;
    if (!lib.loadShared(&err)) {
        en.r.errors << err;
    } else {
        QList<QPair<QString, QStringList>> probe;
        for (const QString &f : lib.folders)
            probe.append({QDir::cleanPath(f), {QLatin1String(kGameFile)}});
        probeDirs(probe);
        for (const QString &f : lib.folders) {
            if (!dirReachable(QDir::cleanPath(f), {QLatin1String(kGameFile)})) {
                en.r.offlineGames << QDir::cleanPath(f);
                continue;
            }
            const Game g = Game::load(f);
            if (g.missing || !g.loadError.isEmpty() || g.offline)
                continue;
            en.syncGame(g, scope == Scope::Full, false);
        }
        if (en.r.configOnline)
            en.prune(lib.folders);
    }
    en.dropResolved();
    if (!en.st.save(&err))
        en.r.errors << err;
    return en.r;
}

SyncReport syncGame(const Game &g)
{
    Engine en;
    en.r.enabled = localCopyEnabled();
    if (!en.r.enabled || g.offline || g.missing)
        return en.r;
    QString err;
    auto lock = lockState(&err);
    if (!lock) {
        en.r.errors << err;
        return en.r;
    }
    en.st.load();
    en.r.configOnline = !configDirOffline();
    en.syncGame(g, true, true);
    if (!en.st.save(&err))
        en.r.errors << err;
    return en.r;
}

QList<SyncConflict> conflicts()
{
    State st;
    st.load();
    QList<SyncConflict> out;
    for (const SyncConflict &c : st.conflicts)
        if (QFileInfo::exists(c.copy))
            out << c;
    return out;
}

bool resolve(int index, bool useLocal, QString *err)
{
    auto lock = lockState(err);
    if (!lock)
        return false;
    State st;
    st.load();
    QList<int> live;
    for (int i = 0; i < st.conflicts.size(); ++i)
        if (QFileInfo::exists(st.conflicts[i].copy))
            live << i;
    if (index < 0 || index >= live.size()) {
        if (err)
            *err = QStringLiteral("no conflict %1 (there %2 %3)")
                       .arg(index + 1)
                       .arg(live.size() == 1 ? QStringLiteral("is") : QStringLiteral("are"))
                       .arg(live.size());
        return false;
    }
    const SyncConflict c = st.conflicts.at(live[index]);
    if (useLocal) {
        QString e;
        if (!mkpath(QFileInfo(c.file).absolutePath(), &e) || !copyFileAtomic(c.copy, c.file, &e)) {
            if (err)
                *err = QStringLiteral("cannot copy %1 to %2: %3").arg(c.copy, c.file, e);
            return false;
        }
    }
    QFile::remove(c.copy);
    // Data dir conflict copies sit in conflicts/<host>-<time>/: drop the
    // folders left empty.
    const int at = c.copy.indexOf(QLatin1String("/conflicts/"));
    if (at > 0) {
        const QString top = c.copy.left(at + 10);
        for (QString d = QFileInfo(c.copy).absolutePath(); d.startsWith(top) && QDir(d).isEmpty(); d = QFileInfo(d).absolutePath())
            if (!QDir().rmdir(d))
                break;
    }
    st.conflicts.removeAt(live[index]);
    return st.save(err);
}

void forgetConfig()
{
    QString err;
    auto lock = lockState(&err);
    if (!lock)
        return;
    State st;
    st.load();
    for (auto it = st.files.begin(); it != st.files.end();)
        it = it.key().startsWith(QLatin1String("config/")) ? st.files.erase(it) : std::next(it);
    for (int i = st.conflicts.size() - 1; i >= 0; --i)
        if (st.conflicts[i].game.isEmpty())
            st.conflicts.removeAt(i);
    removeTree(localCopyDir() + QStringLiteral("/config"), localCopyDir());
    removeTree(localCopyDir() + QStringLiteral("/base/config"), localCopyDir());
    if (QFileInfo::exists(State::path()))
        st.save(nullptr);
}

bool hasLocalChanges(const QString &gameFolder)
{
    Engine en;
    en.st.load();
    return en.localChanges(QDir::cleanPath(gameFolder));
}

} // namespace LocalCopy

} // namespace tb
