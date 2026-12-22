// SPDX-License-Identifier: EUPL-1.2
#include "remote.h"
#include "discs.h"
#include "profiles.h"

#include "build.h"
#include "game.h"
#include "hash.h"
#include "libs.h"
#include "lock.h"
#include "util.h"

#include <QCryptographicHash>
#include <QDateTime>
#include <QDir>
#include <QFile>
#include <QFileInfo>
#include <QHash>
#include <QJsonDocument>
#include <QRegularExpression>
#include <QSet>
#include <QUrl>

#include <dirent.h>
#include <sys/stat.h>

#include <algorithm>
#include <cerrno>
#include <cstring>

namespace tb {

namespace {

qint64 mtimeMs(const struct stat &st) { return qint64(st.st_mtim.tv_sec) * 1000 + st.st_mtim.tv_nsec / 1000000; }

// Regular files under `root`, relative, sorted; symlinks are not followed.
// `skip` (on the relative path) leaves out a file or a whole folder. What
// cannot be read is added to `errors`; what does not exist is not an error.
void walkFiles(const QString &root, const std::function<bool(const QString &rel, bool dir)> &skip,
               const std::function<void(const QString &rel, const struct stat &)> &found, QStringList *errors)
{
    const auto failed = [&](const QString &path) {
        if (errno != ENOENT)
            *errors << QStringLiteral("cannot read %1: %2").arg(path, dec(strerror(errno)));
    };
    std::function<void(const QString &)> walk = [&](const QString &rel) {
        const QString dir = rel.isEmpty() ? root : root + QLatin1Char('/') + rel;
        DIR *d = opendir(enc(dir).constData());
        if (!d)
            return failed(dir);
        QStringList names;
        for (;;) {
            errno = 0;
            const struct dirent *de = readdir(d);
            if (!de) {
                if (errno != 0)
                    failed(dir);
                break;
            }
            if (std::strcmp(de->d_name, ".") && std::strcmp(de->d_name, ".."))
                names << dec(de->d_name);
        }
        closedir(d);
        std::sort(names.begin(), names.end());
        for (const QString &n : names) {
            const QString p = rel.isEmpty() ? n : rel + QLatin1Char('/') + n;
            struct stat st;
            if (lstat(enc(root + QLatin1Char('/') + p).constData(), &st) != 0) {
                failed(root + QLatin1Char('/') + p);
                continue;
            }
            if (S_ISDIR(st.st_mode)) {
                if (!skip || !skip(p, true))
                    walk(p);
            } else if (S_ISREG(st.st_mode) && (!skip || !skip(p, false))) {
                found(p, st);
            }
        }
    };
    walk(QString());
}

std::optional<RemoteFile> statFile(const QString &abs, const QString &rel, const QString &kind)
{
    struct stat st;
    if (stat(enc(abs).constData(), &st) != 0 || !S_ISREG(st.st_mode))
        return std::nullopt;
    RemoteFile f;
    f.path = rel;
    f.abs = abs;
    f.kind = kind;
    f.size = st.st_size;
    f.mtime = mtimeMs(st);
    f.exec = (st.st_mode & 0111) != 0;
    return f;
}

bool isImage(const QString &name)
{
    static const QStringList exts{QStringLiteral("png"), QStringLiteral("jpg"), QStringLiteral("jpeg"),
                                  QStringLiteral("webp"), QStringLiteral("gif"), QStringLiteral("bmp"),
                                  QStringLiteral("svg")};
    return exts.contains(QFileInfo(name).suffix().toLower());
}

QString rewrite(const QString &folder, const QString &asWritten)
{
    if (asWritten.isEmpty())
        return asWritten;
    return remoteMirrorPath(folder, resolvePath(folder, asWritten));
}

QJsonArray rewriteList(const QString &folder, const QJsonArray &a)
{
    QJsonArray out;
    for (const QJsonValue &x : a)
        out.append(x.isString() ? QJsonValue(rewrite(folder, x.toString())) : x);
    return out;
}

void writeOwnerOnly(const QString &file)
{
    QFile::setPermissions(file, QFileDevice::ReadOwner | QFileDevice::WriteOwner);
}

QString hostSlug(const QString &url)
{
    const QUrl u(url);
    QString h = u.host().toLower();
    if (h.isEmpty())
        h = QStringLiteral("server");
    h.replace(QRegularExpression(QStringLiteral("[^a-z0-9.-]")), QStringLiteral("_"));
    if (u.port() > 0)
        h += QLatin1Char('-') + QString::number(u.port());
    return h;
}

} // namespace

// ---- the server side ----------------------------------------------------------

QJsonObject RemoteFile::toJson() const
{
    QJsonObject o{{QStringLiteral("path"), path},
                  {QStringLiteral("kind"), kind},
                  {QStringLiteral("size"), double(size)},
                  {QStringLiteral("mtime"), double(mtime)}};
    if (!sha256.isEmpty())
        o.insert(QStringLiteral("sha256"), sha256);
    if (exec)
        o.insert(QStringLiteral("exec"), true);
    return o;
}

bool validGameRef(const QString &id)
{
    if (id.isEmpty() || id.size() > 255 || id.front() == QLatin1Char('-') || id.front() == QLatin1Char('.')
        || id.front() == QLatin1Char('~'))
        return false;
    for (const QChar c : id)
        if (c == QLatin1Char('/') || c == QLatin1Char('\\') || c == QLatin1Char(':') || c.unicode() < 0x20 || c.unicode() == 0x7f)
            return false;
    return true;
}

RemoteFile RemoteFile::fromJson(const QJsonObject &o)
{
    RemoteFile f;
    f.path = o.value(QLatin1String("path")).toString();
    f.kind = o.value(QLatin1String("kind")).toString();
    f.size = qMax<qint64>(0, o.value(QLatin1String("size")).toInteger());
    f.mtime = o.value(QLatin1String("mtime")).toInteger();
    f.sha256 = o.value(QLatin1String("sha256")).toString();
    f.exec = o.value(QLatin1String("exec")).toBool();
    return f;
}

QString remoteMirrorPath(const QString &gameFolder, const QString &abs)
{
    const QString folder = QDir::cleanPath(gameFolder);
    const QString p = QDir::cleanPath(abs);
    if (p == folder)
        return QStringLiteral(".");
    if (isInside(p, folder, false))
        return relativeTo(p, folder);
    return QStringLiteral(".ext") + p;
}

bool validRemotePath(const QString &rel)
{
    if (rel.isEmpty() || rel.startsWith(QLatin1Char('/')) || rel.contains(QLatin1Char('\\'))
        || rel.contains(QChar(0)) || QDir::cleanPath(rel) != rel || rel == QLatin1String("."))
        return false;
    const QStringList parts = rel.split(QLatin1Char('/'));
    if (parts.contains(QStringLiteral("..")) || parts.first() == QLatin1String(kRemoteDir))
        return false;
    return true;
}

bool noSymlinkBelow(const QString &root, const QString &rel)
{
    QString p = root;
    for (const QString &part : rel.split(QLatin1Char('/'))) {
        p += QLatin1Char('/') + part;
        struct stat st;
        if (lstat(enc(p).constData(), &st) != 0)
            return true;   // the rest does not exist yet
        if (S_ISLNK(st.st_mode))
            return false;
    }
    return true;
}

QList<RemoteFile> remoteVersionFiles(const Game &g, const Version &v, QString *err)
{
    QList<RemoteFile> out;
    QStringList missing, unread;
    QSet<QString> seen;
    const auto add = [&](const std::optional<RemoteFile> &f) {
        if (f && !seen.contains(f->path)) {
            seen.insert(f->path);
            out.append(*f);
        }
    };
    if (v.isArchive()) {
        for (const Layer &l : v.layers) {
            const QString abs = g.layerPath(l);
            if (l.isArchive()) {
                auto f = statFile(abs, remoteMirrorPath(g.folder, abs), QStringLiteral("layer"));
                if (!f) {
                    missing << abs;
                    continue;
                }
                f->sha256 = l.sha256.toLower();
                add(f);
            } else {
                if (!QFileInfo(abs).isDir()) {
                    missing << abs;
                    continue;
                }
                Layer all = l;
                all.track.clear();
                for (const QString &rel : trackedFiles(abs, all))
                    add(statFile(abs + QLatin1Char('/') + rel, remoteMirrorPath(g.folder, abs + QLatin1Char('/') + rel),
                                 QStringLiteral("layer")));
            }
        }
        for (const PatchRef &p : v.patches) {
            const QString abs = g.patchPath(p);
            const auto f = statFile(abs, remoteMirrorPath(g.folder, abs), QStringLiteral("patch"));
            if (!f)
                missing << abs;
            add(f);
        }
    } else {
        const QString src = g.sourcePath(v);
        if (!QFileInfo(src).isDir()) {
            missing << src;
        } else {
            // trebucket's own files of the game folder stay on the server.
            const QString folder = QDir::cleanPath(g.folder);
            QStringList skipDirs{g.logsDir(), g.coverDir(), g.wineSavesDir(), folder + QStringLiteral("/Screenshots"),
                                 folder + QStringLiteral("/data"), folder + QLatin1Char('/') + QLatin1String(kRemoteDir),
                                 folder + QStringLiteral("/disc-cache")};
            const QString shots = g.doc.value(QLatin1String("screenshotsDir")).toString();
            if (!shots.isEmpty() && !shots.contains(QLatin1String("{profile}")))
                skipDirs << g.resolveDir(shots);
            // Archive versions' data dirs (and their profiles' copies under them).
            const auto profileFree = [&](const QString &asWritten) {
                const int i = asWritten.indexOf(QLatin1String("{profile}"));
                const QString d = g.resolveDir(i < 0 ? asWritten : asWritten.left(i));
                if (d != folder && d != QDir::cleanPath(src))
                    skipDirs << d;
            };
            for (const Version &o : g.versions())
                if (o.isArchive()) {
                    profileFree(o.data.isEmpty() ? defaultDataDirFor(o.id) : o.data);
                    for (const DataRule &r : o.dataRules)
                        profileFree(r.dir);
                }
            const auto skip = [&](const QString &rel, bool dir) {
                const QString abs = QDir::cleanPath(src + QLatin1Char('/') + rel);
                if (dir)
                    return skipDirs.contains(abs);
                if (QFileInfo(abs).absolutePath() != folder)
                    return false;
                const QString n = QFileInfo(abs).fileName();
                return n == QLatin1String(kGameFile) || n.startsWith(QLatin1String(".trebucket"))
                       || (n.startsWith(QLatin1String("stats")) && n.endsWith(QLatin1String(".json")));
            };
            walkFiles(src, skip, [&](const QString &rel, const struct stat &st) {
                RemoteFile f;
                f.abs = src + QLatin1Char('/') + rel;
                f.path = remoteMirrorPath(g.folder, f.abs);
                f.kind = QStringLiteral("folder");
                f.size = st.st_size;
                f.mtime = mtimeMs(st);
                f.exec = (st.st_mode & 0111) != 0;
                add(f);
            }, &unread);
        }
    }
    for (const QString &abs : libRegistryFiles(v))
        add(statFile(abs, remoteMirrorPath(g.folder, abs), QStringLiteral("registry")));
    for (const QString &r : v.wine.registry) {
        const QString abs = resolvePath(g.folder, r);
        add(statFile(abs, remoteMirrorPath(g.folder, abs), QStringLiteral("registry")));
    }
    for (const DiscRef &d : v.discs)
        for (const QString &abs : discSourceFiles(g, d)) {
            const auto f = statFile(abs, remoteMirrorPath(g.folder, abs), QStringLiteral("disc"));
            if (!f)
                missing << abs;
            add(f);
        }
    if (!missing.isEmpty() && err)
        *err = QStringLiteral("missing on the server: %1").arg(missing.join(QLatin1String(", ")));
    else if (!unread.isEmpty() && err)
        *err = QStringLiteral("on the server: %1").arg(unread.mid(0, 3).join(QLatin1String("; ")));
    return out;
}

QList<RemoteFile> remoteCoverFiles(const Game &g)
{
    QList<RemoteFile> out;
    const QString dir = g.coverDir();
    for (const QString &n : QDir(dir).entryList(QDir::Files | QDir::Readable, QDir::Name | QDir::IgnoreCase))
        if (isImage(n))
            if (const auto f = statFile(dir + QLatin1Char('/') + n, QStringLiteral("Cover/") + n, QStringLiteral("cover")))
                out.append(*f);
    return out;
}

QJsonObject remoteMirrorDocument(const Game &g)
{
    QJsonObject doc = g.doc;
    QJsonArray versions;
    for (const QJsonValue &vv : doc.value(QLatin1String("versions")).toArray()) {
        QJsonObject v = vv.toObject();
        QJsonObject src = v.value(QLatin1String("source")).toObject();
        if (src.contains(QLatin1String("path")))
            src.insert(QStringLiteral("path"), rewrite(g.folder, src.value(QLatin1String("path")).toString()));
        if (src.contains(QLatin1String("layers"))) {
            QJsonArray layers;
            for (const QJsonValue &lv : src.value(QLatin1String("layers")).toArray()) {
                QJsonObject l = lv.toObject();
                // A library is a folder layer on the client: the client has
                // no libraries of its own, and the server's may change.
                if (l.contains(QLatin1String("lib"))) {
                    const QString files = g.layerPath(Layer::fromJson(l));
                    l.remove(QStringLiteral("lib"));
                    l.remove(QStringLiteral("version"));
                    l.insert(QStringLiteral("type"), QStringLiteral("folder"));
                    l.insert(QStringLiteral("path"), remoteMirrorPath(g.folder, files));
                } else {
                    l.insert(QStringLiteral("path"), rewrite(g.folder, l.value(QLatin1String("path")).toString(QStringLiteral("."))));
                }
                layers.append(l);
            }
            src.insert(QStringLiteral("layers"), layers);
        }
        if (!src.isEmpty())
            v.insert(QStringLiteral("source"), src);
        if (v.contains(QLatin1String("patches"))) {
            QJsonArray patches;
            for (const QJsonValue &pv : v.value(QLatin1String("patches")).toArray()) {
                if (pv.isString()) {
                    patches.append(rewrite(g.folder, pv.toString()));
                } else {
                    QJsonObject p = pv.toObject();
                    p.insert(QStringLiteral("path"), rewrite(g.folder, p.value(QLatin1String("path")).toString()));
                    patches.append(p);
                }
            }
            v.insert(QStringLiteral("patches"), patches);
        }
        if (v.contains(QLatin1String("discs"))) {
            QJsonArray discs;
            for (const QJsonValue &dv : v.value(QLatin1String("discs")).toArray()) {
                QJsonObject d = dv.toObject();
                // A packed image is a path inside its archive.
                const char *key = d.contains(QLatin1String("archive")) ? "archive" : "image";
                d.insert(QLatin1String(key), rewrite(g.folder, d.value(QLatin1String(key)).toString()));
                discs.append(d);
            }
            v.insert(QStringLiteral("discs"), discs);
        }
        if (v.contains(QLatin1String("data")))
            v.insert(QStringLiteral("data"), rewrite(g.folder, v.value(QLatin1String("data")).toString()));
        if (v.contains(QLatin1String("dataRules"))) {
            QJsonArray rules;
            for (const QJsonValue &rv : v.value(QLatin1String("dataRules")).toArray()) {
                QJsonObject r = rv.toObject();
                r.insert(QStringLiteral("dir"), rewrite(g.folder, r.value(QLatin1String("dir")).toString()));
                rules.append(r);
            }
            v.insert(QStringLiteral("dataRules"), rules);
        }
        QJsonObject w = v.value(QLatin1String("wine")).toObject();
        const auto parsed = g.version(v.value(QLatin1String("id")).toString());
        const QStringList libReg = parsed ? libRegistryFiles(*parsed) : QStringList();
        if (w.contains(QLatin1String("registry")) || !libReg.isEmpty()) {
            QJsonArray reg;
            for (const QString &abs : libReg)
                reg.append(remoteMirrorPath(g.folder, abs));
            for (const QJsonValue &x : rewriteList(g.folder, w.value(QLatin1String("registry")).toArray()))
                reg.append(x);
            w.insert(QStringLiteral("registry"), reg);
            v.insert(QStringLiteral("wine"), w);
        }
        if (parsed && !versionLibs(*parsed).isEmpty()) {
            const QStringList ov = mergedDllOverrides(*parsed);
            if (!ov.isEmpty()) {
                w.insert(QStringLiteral("dllOverrides"), QJsonArray::fromStringList(ov));
                v.insert(QStringLiteral("wine"), w);
            }
        }
        versions.append(v);
    }
    doc.insert(QStringLiteral("versions"), versions);
    return doc;
}

QJsonObject RemoteDataFile::toJson() const
{
    return QJsonObject{{QStringLiteral("dir"), dir},
                       {QStringLiteral("path"), path},
                       {QStringLiteral("size"), double(size)},
                       {QStringLiteral("mtime"), double(mtime)},
                       {QStringLiteral("hash"), hash}};
}

RemoteDataFile RemoteDataFile::fromJson(const QJsonObject &o)
{
    RemoteDataFile f;
    f.dir = o.value(QLatin1String("dir")).toInt();
    f.path = o.value(QLatin1String("path")).toString();
    f.size = qMax<qint64>(0, o.value(QLatin1String("size")).toInteger());
    f.mtime = o.value(QLatin1String("mtime")).toInteger();
    f.hash = o.value(QLatin1String("hash")).toString();
    return f;
}

QString cachedFileHash(const QString &path)
{
    struct Known {
        qint64 size;
        qint64 mtimeNs;
        QString hash;
    };
    static QHash<QString, Known> cache;
    struct stat st;
    if (lstat(enc(path).constData(), &st) != 0 || !S_ISREG(st.st_mode))
        return QString();
    const qint64 ns = qint64(st.st_mtim.tv_sec) * 1000000000 + st.st_mtim.tv_nsec;
    if (auto it = cache.constFind(path); it != cache.constEnd() && it->size == st.st_size && it->mtimeNs == ns)
        return it->hash;
    const QString h = QString::fromLatin1(hashFile(path));
    if (h.isEmpty())
        return h;
    if (cache.size() > 100000)
        cache.clear();
    cache.insert(path, Known{st.st_size, ns, h});
    return h;
}

std::optional<QList<RemoteDataFile>> remoteDataFiles(const QStringList &dirs, QString *err)
{
    QList<RemoteDataFile> out;
    QStringList errors;
    for (int i = 0; i < dirs.size(); ++i) {
        const QString root = dirs.at(i);
        walkFiles(root, {}, [&](const QString &rel, const struct stat &st) {
            RemoteDataFile f;
            f.dir = i;
            f.path = rel;
            f.size = st.st_size;
            f.mtime = mtimeMs(st);
            const QString abs = root + QLatin1Char('/') + rel;
            f.hash = cachedFileHash(abs);
            if (!f.hash.isEmpty())
                out.append(f);
            else if (QFileInfo::exists(abs))   // else deleted meanwhile
                errors << QStringLiteral("cannot read %1").arg(abs);
        }, &errors);
    }
    if (errors.isEmpty())
        return out;
    if (err)
        *err = errors.mid(0, 3).join(QLatin1String("; "));
    return std::nullopt;
}

// ---- the client side ----------------------------------------------------------

QJsonObject RemoteSignIn::toJson() const
{
    QJsonObject o{{QStringLiteral("profile"), profile},
                  {QStringLiteral("name"), name},
                  {QStringLiteral("token"), token},
                  {QStringLiteral("admin"), admin},
                  {QStringLiteral("when"), when}};
    if (key)
        o.insert(QStringLiteral("key"), true);
    return o;
}

RemoteSignIn RemoteSignIn::fromJson(const QJsonObject &o)
{
    RemoteSignIn s;
    s.profile = o.value(QLatin1String("profile")).toString();
    s.name = o.value(QLatin1String("name")).toString();
    s.token = o.value(QLatin1String("token")).toString();
    s.key = o.value(QLatin1String("key")).toBool();
    s.admin = o.value(QLatin1String("admin")).toBool();
    s.when = o.value(QLatin1String("when")).toString();
    return s;
}

QString RemoteConfig::path() { return defaultConfigDir() + QStringLiteral("/remote.json"); }

RemoteConfig RemoteConfig::load(QString *err)
{
    RemoteConfig c;
    if (!QFileInfo::exists(path()))
        return c;
    const auto o = readJsonObject(path(), err);
    if (!o)
        return c;
    c.url = o->value(QLatin1String("url")).toString();
    c.dir = o->value(QLatin1String("dir")).toString();
    c.keepSources = o->value(QLatin1String("keepSources")).toBool(true);
    c.syncSaves = o->value(QLatin1String("syncSaves")).toBool(true);
    const QJsonObject s = o->value(QLatin1String("signIns")).toObject();
    for (auto it = s.begin(); it != s.end(); ++it)
        c.signIns.insert(it.key(), RemoteSignIn::fromJson(it.value().toObject()));
    for (const QJsonValue &g : o->value(QLatin1String("games")).toArray()) {
        const QJsonObject go = g.toObject();
        const RemoteGame rg{go.value(QLatin1String("id")).toString(), go.value(QLatin1String("folder")).toString()};
        if (!rg.id.isEmpty() && !rg.folder.isEmpty())
            c.games.append(rg);
    }
    return c;
}

QJsonObject RemoteConfig::toJson(bool withTokens) const
{
    QJsonObject s;
    for (auto it = signIns.begin(); it != signIns.end(); ++it) {
        QJsonObject o = it->toJson();
        if (!withTokens)
            o.remove(QStringLiteral("token"));
        s.insert(it.key(), o);
    }
    QJsonArray games;
    for (const RemoteGame &g : this->games)
        games.append(QJsonObject{{QStringLiteral("id"), g.id}, {QStringLiteral("folder"), g.folder}});
    QJsonObject o{{QStringLiteral("url"), url},
                  {QStringLiteral("keepSources"), keepSources},
                  {QStringLiteral("syncSaves"), syncSaves},
                  {QStringLiteral("signIns"), s},
                  {QStringLiteral("games"), games}};
    if (!dir.isEmpty())
        o.insert(QStringLiteral("dir"), dir);
    return o;
}

bool RemoteConfig::save(QString *err) const
{
    if (!mkpath(defaultConfigDir(), err))
        return false;
    // Created owner-only before anything is written into it.
    const QString tmp = path() + QStringLiteral(".new");
    QFile f(tmp);
    if (!f.open(QIODevice::WriteOnly | QIODevice::Truncate)) {
        if (err)
            *err = QStringLiteral("cannot write %1: %2").arg(tmp, f.errorString());
        return false;
    }
    writeOwnerOnly(tmp);
    f.close();
    if (!atomicWrite(tmp, tb::toJson(toJson(true)), err))
        return false;
    writeOwnerOnly(tmp);
    if (::rename(enc(tmp).constData(), enc(path()).constData()) != 0) {
        if (err)
            *err = QStringLiteral("cannot write %1").arg(path());
        return false;
    }
    return true;
}

bool RemoteConfig::modify(const std::function<bool(RemoteConfig &, QString *)> &fn, QString *err)
{
    if (!mkpath(defaultConfigDir(), err))
        return false;
    auto lock = lockForWrite(path(), err);
    if (!lock)
        return false;
    QString e;
    RemoteConfig c = load(&e);
    if (!e.isEmpty()) {
        if (err)
            *err = e;
        return false;
    }
    if (!fn(c, err))
        return false;
    return c.save(err);
}

QString RemoteConfig::mirrorRoot() const
{
    return dir.isEmpty() ? xdgDataHome() + QStringLiteral("/trebucket/remote") : QDir::cleanPath(expandTilde(dir));
}

QString RemoteConfig::mirrorFolder(const QString &id) const
{
    return mirrorRoot() + QLatin1Char('/') + hostSlug(url) + QLatin1Char('/') + id;
}

const RemoteSignIn *RemoteConfig::signIn(const QString &localProfile) const
{
    auto it = signIns.constFind(localProfile);
    if (it == signIns.constEnd() || it->token.isEmpty() || isLocalProfile(localProfile))
        return nullptr;
    return &*it;
}

const RemoteGame *RemoteConfig::game(const QString &ref) const
{
    const QString clean = ref.contains(QLatin1Char('/')) ? QDir::cleanPath(expandTilde(ref)) : QString();
    for (const RemoteGame &g : games)
        if ((!clean.isEmpty() && QDir::cleanPath(g.folder) == clean) || (clean.isEmpty() && g.id == ref))
            return &g;
    return nullptr;
}

QStringList remoteLibraryFolders()
{
    QStringList out;
    for (const RemoteGame &g : RemoteConfig::load().games)
        out << QDir::cleanPath(g.folder);
    return out;
}

QString RemoteMirror::path(const QString &folder)
{
    return folder + QLatin1Char('/') + QLatin1String(kRemoteDir) + QStringLiteral("/mirror.json");
}

bool isRemoteMirror(const QString &folder) { return QFileInfo::exists(RemoteMirror::path(folder)); }

bool RemoteMirror::folderMode(const QString &version) const
{
    for (const QJsonValue &v : serverDoc.value(QLatin1String("versions")).toArray()) {
        const QJsonObject o = v.toObject();
        if (o.value(QLatin1String("id")).toString() == version) {
            const QString t = o.value(QLatin1String("source")).toObject().value(QLatin1String("type")).toString();
            return t.isEmpty() || t == QLatin1String("folder");
        }
    }
    return false;
}

std::optional<RemoteMirror> RemoteMirror::load(const QString &folder, QString *err)
{
    const auto o = readJsonObject(path(folder), err);
    if (!o)
        return std::nullopt;
    RemoteMirror m;
    m.folder = QDir::cleanPath(folder);
    m.url = o->value(QLatin1String("url")).toString();
    m.id = o->value(QLatin1String("id")).toString();
    m.added = o->value(QLatin1String("added")).toString();
    m.updated = o->value(QLatin1String("updated")).toString();
    m.docHash = o->value(QLatin1String("docHash")).toString();
    m.serverDoc = o->value(QLatin1String("serverDoc")).toObject();
    for (const QJsonValue &f : o->value(QLatin1String("cover")).toArray()) {
        const RemoteFile rf = RemoteFile::fromJson(f.toObject());
        m.cover.insert(rf.path, rf);
    }
    const QJsonObject vs = o->value(QLatin1String("versions")).toObject();
    for (auto it = vs.begin(); it != vs.end(); ++it) {
        QMap<QString, RemoteFile> files;
        for (const QJsonValue &f : it.value().toArray()) {
            const RemoteFile rf = RemoteFile::fromJson(f.toObject());
            files.insert(rf.path, rf);
        }
        m.versions.insert(it.key(), files);
    }
    for (const QJsonValue &d : o->value(QLatin1String("dropped")).toArray())
        m.dropped << d.toString();
    return m;
}

QJsonObject RemoteMirror::toJson() const
{
    QJsonArray cov;
    for (const RemoteFile &f : cover)
        cov.append(f.toJson());
    QJsonObject vs;
    for (auto it = versions.begin(); it != versions.end(); ++it) {
        QJsonArray files;
        for (const RemoteFile &f : *it)
            files.append(f.toJson());
        vs.insert(it.key(), files);
    }
    return QJsonObject{{QStringLiteral("url"), url},
                       {QStringLiteral("id"), id},
                       {QStringLiteral("added"), added},
                       {QStringLiteral("updated"), updated},
                       {QStringLiteral("docHash"), docHash},
                       {QStringLiteral("serverDoc"), serverDoc},
                       {QStringLiteral("cover"), cov},
                       {QStringLiteral("versions"), vs},
                       {QStringLiteral("dropped"), QJsonArray::fromStringList(dropped)}};
}

bool RemoteMirror::save(QString *err) const
{
    return mkpath(QFileInfo(path(folder)).absolutePath(), err) && atomicWrite(path(folder), tb::toJson(toJson()), err);
}

QJsonObject remoteLocalDocument(const QJsonObject &serverDoc, const QString &localId)
{
    QJsonObject doc = serverDoc;
    doc.insert(QStringLiteral("id"), localId);
    doc.remove(QStringLiteral("coverDir"));
    doc.remove(QStringLiteral("screenshotsDir"));
    QJsonArray versions;
    for (const QJsonValue &vv : doc.value(QLatin1String("versions")).toArray()) {
        QJsonObject v = vv.toObject();
        const QString type = v.value(QLatin1String("source")).toObject().value(QLatin1String("type")).toString();
        if (type == QLatin1String("archive") || type == QLatin1String("layers"))
            v.insert(QStringLiteral("keepBuild"), true);
        v.remove(QStringLiteral("workRoot"));
        QJsonObject w = v.value(QLatin1String("wine")).toObject();
        const QString prefix = w.value(QLatin1String("prefix")).toString();
        if (!prefix.isEmpty() && prefix != QLatin1String("game") && prefix != QLatin1String("version")) {
            w.remove(QStringLiteral("prefix"));
            v.insert(QStringLiteral("wine"), w);
        }
        versions.append(v);
    }
    doc.insert(QStringLiteral("versions"), versions);
    if (doc.contains(QLatin1String("links"))) {
        QJsonArray links;
        for (const QJsonValue &l : doc.value(QLatin1String("links")).toArray()) {
            const QJsonObject o = l.toObject();
            const QString scheme = QUrl(o.value(QLatin1String("url")).toString()).scheme();
            if (o.value(QLatin1String("archive")).toString().isEmpty()
                && (scheme == QLatin1String("http") || scheme == QLatin1String("https")))
                links.append(o);
        }
        doc.insert(QStringLiteral("links"), links);
    }
    return doc;
}

QString remoteDocHash(const QJsonObject &doc)
{
    return QString::fromLatin1(
        QCryptographicHash::hash(QJsonDocument(doc).toJson(QJsonDocument::Compact), QCryptographicHash::Sha256).toHex());
}

static QString profileFileName(const QString &p) { return p.isEmpty() ? QStringLiteral("_") : p; }

QString remoteSavesStateFile(const QString &folder, const QString &localProfile)
{
    return folder + QLatin1Char('/') + QLatin1String(kRemoteDir) + QStringLiteral("/saves/") + profileFileName(localProfile)
           + QStringLiteral(".json");
}

QString remotePendingFile(const QString &folder, const QString &localProfile)
{
    return folder + QLatin1Char('/') + QLatin1String(kRemoteDir) + QStringLiteral("/pending/")
           + profileFileName(localProfile) + QStringLiteral(".json");
}

bool remoteHasPending()
{
    for (const RemoteGame &g : RemoteConfig::load().games)
        if (!QDir(QFileInfo(remotePendingFile(g.folder, QString())).absolutePath())
                 .entryList({QStringLiteral("*.json")}, QDir::Files)
                 .isEmpty())
            return true;
    return false;
}

QString remoteConflictsDir(const QString &folder)
{
    return folder + QLatin1Char('/') + QLatin1String(kRemoteDir) + QStringLiteral("/conflicts");
}

} // namespace tb
