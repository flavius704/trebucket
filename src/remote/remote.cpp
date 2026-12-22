// SPDX-License-Identifier: EUPL-1.2
#include "remote/remote.h"

#include "core/build.h"
#include "core/game.h"
#include "core/hash.h"
#include "core/library.h"
#include "core/lock.h"
#include "core/util.h"

#include <QDir>
#include <QDirIterator>
#include <QFile>
#include <QFileInfo>
#include <QJsonDocument>
#include <QUrl>

#include <cstdio>
#include <sys/stat.h>
#include <unistd.h>

namespace tb::remote {

namespace {

bool fail(Error *err, const QString &msg, int code = 1)
{
    if (err) {
        err->message = msg;
        err->code = code;
        err->unreachable = false;
    }
    return false;
}

bool failReply(Error *err, const RemoteClient::Reply &r, const QString &what)
{
    if (err) {
        err->message = QStringLiteral("%1: %2").arg(what, r.message());
        err->unreachable = r.unreachable();
        err->code = r.status == 404 ? 3 : r.status == 409 ? 4 : r.status == 401 || r.status == 403 ? 5 : 1;
    }
    return false;
}

QString gamePath(const QString &id) { return QStringLiteral("games/") + id; }

QString validUrl(const QString &url, QString *why)
{
    const QUrl u(url.trimmed());
    if (!u.isValid() || (u.scheme() != QLatin1String("http") && u.scheme() != QLatin1String("https")) || u.host().isEmpty()) {
        *why = QStringLiteral("not an http(s) URL: %1").arg(url);
        return QString();
    }
    if (!u.userInfo().isEmpty()) {
        *why = QStringLiteral("leave the user and password out of the URL: %1").arg(u.toString(QUrl::RemoveUserInfo));
        return QString();
    }
    return u.toString(QUrl::RemoveQuery | QUrl::RemoveFragment | QUrl::StripTrailingSlash);
}

std::optional<qint64> fileSize(const QString &path)
{
    struct stat st;
    if (lstat(enc(path).constData(), &st) != 0 || !S_ISREG(st.st_mode))
        return std::nullopt;
    return qint64(st.st_size);
}

// A path the server named may go here: in the mirror, not over trebucket's own files.
bool mirrorPathOk(const QString &folder, const QString &rel)
{
    if (!validRemotePath(rel) || rel == QLatin1String(kGameFile) || !noSymlinkBelow(folder, rel))
        return false;
    return !(rel.indexOf(QLatin1Char('/')) < 0 && rel.startsWith(QLatin1String("stats")) && rel.endsWith(QLatin1String(".json")));
}

struct Loaded {
    RemoteConfig cfg;
    RemoteMirror m;
    const RemoteSignIn *signIn = nullptr;
    std::unique_ptr<RemoteClient> client;
};

// The mirror, its config and a signed-in client.
bool open(const QString &folder, const QString &localProfile, Loaded *l, Error *err)
{
    QString e;
    l->cfg = RemoteConfig::load(&e);
    if (!e.isEmpty())
        return fail(err, e);
    const auto m = RemoteMirror::load(folder, &e);
    if (!m)
        return fail(err, QStringLiteral("%1 is not a remote game: %2").arg(folder, e), 3);
    l->m = *m;
    if (l->cfg.url.isEmpty() || l->m.url != l->cfg.url)
        return fail(err, QStringLiteral("this game was added from %1, but the server is now %2")
                             .arg(l->m.url, l->cfg.url.isEmpty() ? QStringLiteral("not set") : l->cfg.url));
    l->client = clientFor(l->cfg, localProfile, err);
    return l->client != nullptr;
}

QString idOf(const QString &folder)
{
    const auto o = readJsonObject(folder + QLatin1Char('/') + QLatin1String(kGameFile));
    return o ? o->value(QLatin1String("id")).toString() : QString();
}

// The server's trebucket.json and cover applied to the mirror.
bool applyDoc(Loaded &l, const QJsonObject &doc, const QString &docHash, const QJsonArray &cover, RemoteClient &client,
              Error *err)
{
    const QString folder = l.m.folder;
    QString id = idOf(folder);
    if (id.isEmpty())
        id = QFileInfo(folder).fileName();
    QString e;
    if (l.m.docHash != docHash) {
        if (!atomicWrite(folder + QLatin1Char('/') + QLatin1String(kGameFile), toJson(remoteLocalDocument(doc, id)), &e))
            return fail(err, e);
        l.m.serverDoc = doc;
        l.m.docHash = docHash;
    }
    QMap<QString, RemoteFile> now;
    for (const QJsonValue &v : cover) {
        const RemoteFile f = RemoteFile::fromJson(v.toObject());
        if (!f.path.startsWith(QLatin1String("Cover/")) || !mirrorPathOk(folder, f.path))
            continue;
        now.insert(f.path, f);
        const QString dest = folder + QLatin1Char('/') + f.path;
        if (l.m.cover.contains(f.path) && l.m.cover.value(f.path).sameAs(f) && fileSize(dest) == f.size)
            continue;
        QUrlQuery q;
        q.addQueryItem(QStringLiteral("path"), f.path);
        const auto r = client.download(gamePath(l.m.id) + QStringLiteral("/file"), q, dest, f.size);
        if (!r.ok())
            return failReply(err, r, QStringLiteral("cover %1").arg(f.path));
    }
    for (auto it = l.m.cover.begin(); it != l.m.cover.end(); ++it)
        if (!now.contains(it.key()))
            QFile::remove(folder + QLatin1Char('/') + it.key());
    l.m.cover = now;
    return true;
}

// Paths of the files other downloaded versions use.
QSet<QString> usedElsewhere(const RemoteMirror &m, const QString &version)
{
    QSet<QString> out;
    for (auto it = m.versions.begin(); it != m.versions.end(); ++it)
        if (it.key() != version && !m.dropped.contains(it.key()))
            for (const QString &p : it->keys())
                out.insert(p);
    return out;
}

void removeFileAndEmptyParents(const QString &root, const QString &rel)
{
    const QString abs = root + QLatin1Char('/') + rel;
    if (!noSymlinkBelow(root, rel))
        return;
    QFile::remove(abs);
    QString d = QFileInfo(abs).absolutePath();
    while (d != root && isInside(d, root, false) && ::rmdir(enc(d).constData()) == 0)
        d = QFileInfo(d).absolutePath();
}

// ---- save sync state ----

using SaveState = QMap<QString, QString>;   // "dir/path" -> hash

SaveState loadState(const QString &file, const QString &version)
{
    SaveState s;
    const auto o = readJsonObject(file);
    if (!o)
        return s;
    const QJsonObject v = o->value(version).toObject();
    for (auto it = v.begin(); it != v.end(); ++it)
        s.insert(it.key(), it.value().toString());
    return s;
}

bool saveState(const QString &file, const QString &version, const SaveState &s, QString *err)
{
    QJsonObject all;
    if (const auto o = readJsonObject(file))
        all = *o;
    QJsonObject v;
    for (auto it = s.begin(); it != s.end(); ++it)
        v.insert(it.key(), it.value());
    all.insert(version, v);
    return mkpath(QFileInfo(file).absolutePath(), err) && atomicWrite(file, toJson(all), err);
}

QString keyOf(int dir, const QString &path) { return QString::number(dir) + QLatin1Char('/') + path; }

std::pair<int, QString> splitKey(const QString &key)
{
    const qsizetype slash = key.indexOf(QLatin1Char('/'));
    return {key.left(slash).toInt(), key.mid(slash + 1)};
}

// ---- pending ----

QJsonObject loadPending(const QString &folder, const QString &localProfile)
{
    return readJsonObject(remotePendingFile(folder, localProfile)).value_or(QJsonObject());
}

void savePending(const QString &folder, const QString &localProfile, const QJsonObject &o)
{
    const QString file = remotePendingFile(folder, localProfile);
    if (o.value(QLatin1String("saves")).toArray().isEmpty() && o.value(QLatin1String("played")).toArray().isEmpty()) {
        QFile::remove(file);
        return;
    }
    mkpath(QFileInfo(file).absolutePath());
    atomicWrite(file, toJson(o));
}

} // namespace

QJsonObject Check::toJson() const
{
    QJsonObject o{{QStringLiteral("downloaded"), downloaded},
                  {QStringLiteral("updateAvailable"), available()},
                  {QStringLiteral("docChanged"), docChanged},
                  {QStringLiteral("files"), files},
                  {QStringLiteral("bytes"), double(bytes)},
                  {QStringLiteral("removed"), removed}};
    if (!serverError.isEmpty())
        o.insert(QStringLiteral("serverError"), serverError);
    return o;
}

QString SaveSync::summary() const
{
    QStringList parts;
    if (pulled)
        parts << QStringLiteral("%1 from the server").arg(pulled);
    if (pushed)
        parts << QStringLiteral("%1 to the server").arg(pushed);
    if (deleted)
        parts << QStringLiteral("%1 deleted").arg(deleted);
    if (!conflicts.isEmpty())
        parts << QStringLiteral("%1 changed on both sides (the server's kept)").arg(conflicts.size());
    if (deferred)
        parts << QStringLiteral("some changes held back");
    return parts.isEmpty() ? QStringLiteral("in sync") : parts.join(QLatin1String(", "));
}

QJsonObject SaveSync::toJson() const
{
    return QJsonObject{{QStringLiteral("pulled"), pulled},
                       {QStringLiteral("pushed"), pushed},
                       {QStringLiteral("deleted"), deleted},
                       {QStringLiteral("conflicts"), QJsonArray::fromStringList(conflicts)},
                       {QStringLiteral("deferred"), deferred}};
}

std::unique_ptr<RemoteClient> clientFor(const RemoteConfig &cfg, const QString &localProfile, Error *err)
{
    if (cfg.url.isEmpty()) {
        fail(err, QStringLiteral("no server set: trebucket remote url URL"));
        return nullptr;
    }
    const RemoteSignIn *s = cfg.signIn(localProfile);
    if (!s) {
        fail(err, localProfile.isEmpty()
                      ? QStringLiteral("not signed in to %1: trebucket remote login").arg(cfg.url)
                      : QStringLiteral("profile %1 is not signed in to %2: trebucket remote login").arg(localProfile, cfg.url),
             5);
        return nullptr;
    }
    return std::make_unique<RemoteClient>(cfg.url, RemoteClient::bearer(s->token));
}

bool login(const QString &urlIn, const QString &localProfile, const QString &name, const QString &password, bool key,
           RemoteSignIn *out, Error *err)
{
    QString e;
    RemoteConfig cfg = RemoteConfig::load(&e);
    if (!e.isEmpty())
        return fail(err, e);
    QString url = cfg.url;
    if (!urlIn.isEmpty()) {
        url = validUrl(urlIn, &e);
        if (url.isEmpty())
            return fail(err, e, 2);
    }
    if (url.isEmpty())
        return fail(err, QStringLiteral("no server set: trebucket remote url URL"), 2);
    if (password.isEmpty())
        return fail(err, key ? QStringLiteral("the key is empty") : QStringLiteral("the password is empty"), 2);
    RemoteClient c(url, key ? RemoteClient::bearer(password) : RemoteClient::basic(name, password));
    c.setTimeout(20000);
    const auto r = c.request("POST", QStringLiteral("login"));
    if (!r.ok())
        return failReply(err, r, QStringLiteral("cannot sign in to %1").arg(url));
    const QJsonObject o = r.json();
    RemoteSignIn s;
    s.key = o.value(QLatin1String("key")).toBool();
    s.token = s.key ? password : o.value(QLatin1String("token")).toString();
    s.profile = o.value(QLatin1String("profile")).toString();
    s.name = o.value(QLatin1String("name")).toString();
    s.admin = o.value(QLatin1String("admin")).toBool();
    s.when = nowIso();
    if (s.token.isEmpty())
        return fail(err, QStringLiteral("the server gave no sign-in token"));
    if (!RemoteConfig::modify(
            [&](RemoteConfig &c2, QString *) {
                if (c2.url != url) {
                    // Sign-ins are the old server's.
                    c2.signIns.clear();
                    c2.url = url;
                }
                c2.signIns.insert(localProfile, s);
                return true;
            },
            &e))
        return fail(err, e);
    if (out)
        *out = s;
    return true;
}

bool logout(const QString &localProfile, Error *err)
{
    QString e;
    if (!RemoteConfig::modify(
            [&](RemoteConfig &c, QString *) {
                c.signIns.remove(localProfile);
                return true;
            },
            &e))
        return fail(err, e);
    return true;
}

std::optional<QJsonArray> library(const QString &localProfile, Error *err)
{
    QString e;
    const RemoteConfig cfg = RemoteConfig::load(&e);
    if (!e.isEmpty()) {
        fail(err, e);
        return std::nullopt;
    }
    const auto client = clientFor(cfg, localProfile, err);
    if (!client)
        return std::nullopt;
    const auto r = client->request("GET", QStringLiteral("library"));
    if (!r.ok()) {
        failReply(err, r, QStringLiteral("cannot list the server's library"));
        return std::nullopt;
    }
    QJsonArray out;
    for (const QJsonValue &v : r.json().value(QLatin1String("games")).toArray()) {
        QJsonObject g = v.toObject();
        g.remove(QStringLiteral("folder"));   // the server's
        const RemoteGame *mine = cfg.game(g.value(QLatin1String("id")).toString());
        g.insert(QStringLiteral("added"), mine && isRemoteMirror(mine->folder) ? QJsonValue(mine->folder) : QJsonValue());
        out.append(g);
    }
    return out;
}

std::optional<QString> add(const QString &localProfile, const QString &id, Error *err)
{
    QString e;
    RemoteConfig cfg = RemoteConfig::load(&e);
    if (!e.isEmpty()) {
        fail(err, e);
        return std::nullopt;
    }
    const auto client = clientFor(cfg, localProfile, err);
    if (!client)
        return std::nullopt;
    if (const RemoteGame *have = cfg.game(id); have && isRemoteMirror(have->folder)) {
        fail(err, QStringLiteral("%1 is added already (%2)").arg(id, have->folder), 4);
        return std::nullopt;
    }
    const auto r = client->request("GET", gamePath(id) + QStringLiteral("/files"));
    if (!r.ok()) {
        failReply(err, r, QStringLiteral("cannot get %1").arg(id));
        return std::nullopt;
    }
    const QJsonObject o = r.json();
    const QString serverId = o.value(QLatin1String("game")).toString(id);
    if (!validGameRef(serverId)) {
        fail(err, QStringLiteral("the server named the game %1, which cannot be a folder here").arg(serverId));
        return std::nullopt;
    }
    const QString folder = cfg.mirrorFolder(serverId);
    if (QFileInfo::exists(folder + QLatin1Char('/') + QLatin1String(kGameFile)) && !isRemoteMirror(folder)) {
        fail(err, QStringLiteral("%1 holds a game that is not a remote one").arg(folder));
        return std::nullopt;
    }
    if (!mkpath(folder + QLatin1Char('/') + QLatin1String(kRemoteDir), &e)) {
        fail(err, e);
        return std::nullopt;
    }
    // The id here: the server's, unless the library has it already.
    Library lib;
    lib.load();
    const QString localId = lib.uniqueId(serverId, folder);

    Loaded l;
    l.cfg = cfg;
    l.m.folder = QDir::cleanPath(folder);
    l.m.url = cfg.url;
    l.m.id = serverId;
    l.m.added = nowIso();
    l.m.updated = l.m.added;
    if (!atomicWrite(folder + QLatin1Char('/') + QLatin1String(kGameFile),
                     toJson(remoteLocalDocument(o.value(QLatin1String("doc")).toObject(), localId)), &e)) {
        fail(err, e);
        return std::nullopt;
    }
    if (!applyDoc(l, o.value(QLatin1String("doc")).toObject(), o.value(QLatin1String("docHash")).toString(),
                  o.value(QLatin1String("cover")).toArray(), *client, err))
        return std::nullopt;
    if (!l.m.save(&e)) {
        fail(err, e);
        return std::nullopt;
    }
    if (!RemoteConfig::modify(
            [&](RemoteConfig &c, QString *) {
                c.games.erase(std::remove_if(c.games.begin(), c.games.end(),
                                             [&](const RemoteGame &g) { return g.id == serverId; }),
                              c.games.end());
                c.games.append(RemoteGame{serverId, l.m.folder});
                return true;
            },
            &e)) {
        fail(err, e);
        return std::nullopt;
    }
    return l.m.folder;
}

bool remove(const QString &ref, bool deleteFiles, QString *folderOut, Error *err)
{
    QString e;
    const RemoteConfig cfg = RemoteConfig::load(&e);
    if (!e.isEmpty())
        return fail(err, e);
    const RemoteGame *g = cfg.game(ref);
    if (!g) {
        // By the id it has here.
        for (const RemoteGame &rg : cfg.games)
            if (idOf(rg.folder) == ref)
                g = &rg;
    }
    if (!g)
        return fail(err, QStringLiteral("no remote game '%1'").arg(ref), 3);
    const QString folder = g->folder;
    const QString id = g->id;
    auto here = lockGameHere(folder, &e);
    if (!here)
        return fail(err, QStringLiteral("%1 is running").arg(id), 4);
    if (!RemoteConfig::modify(
            [&](RemoteConfig &c, QString *) {
                c.games.erase(std::remove_if(c.games.begin(), c.games.end(),
                                             [&](const RemoteGame &x) { return x.folder == folder; }),
                              c.games.end());
                return true;
            },
            &e))
        return fail(err, e);
    if (folderOut)
        *folderOut = folder;
    if (deleteFiles && isRemoteMirror(folder)) {
        // Its kept builds too: nothing could rebuild or use them again.
        const Game game = Game::load(folder);
        if (!game.missing) {
            for (const QString &root : buildRoots({game})) {
                const QFileInfoList recs = QDir(root).entryInfoList(
                    {game.id() + QStringLiteral("@*.build.json")}, QDir::Files);
                for (const QFileInfo &fi : recs) {
                    const QString dir = fi.filePath().chopped(int(strlen(".build.json")));
                    const auto rec = BuildRecord::load(dir);
                    if (rec && QDir::cleanPath(rec->gameFolder) == QDir::cleanPath(folder)
                        && !removeBuild(dir, root, true, &e))
                        return fail(err, e);
                }
            }
        }
        here.reset();
        if (!removeTree(folder, cfg.mirrorRoot(), &e))
            return fail(err, e);
    }
    return true;
}

bool update(const QString &folder, const QString &version, const QString &localProfile, Fetch mode, Check *out,
            const Progress &progress, Error *err)
{
    Loaded l;
    if (!open(folder, localProfile, &l, err))
        return false;
    QUrlQuery q;
    q.addQueryItem(QStringLiteral("version"), version);
    const auto r = l.client->request("GET", gamePath(l.m.id) + QStringLiteral("/files"), q);
    if (!r.ok())
        return failReply(err, r, QStringLiteral("cannot get %1 from the server").arg(l.m.id));
    const QJsonObject o = r.json();
    const QJsonObject sv = o.value(QLatin1String("versions")).toObject().value(version).toObject();
    QMap<QString, RemoteFile> files;
    for (const QJsonValue &v : sv.value(QLatin1String("files")).toArray()) {
        const RemoteFile f = RemoteFile::fromJson(v.toObject());
        if (!mirrorPathOk(l.m.folder, f.path))
            return fail(err, QStringLiteral("the server named a file that cannot go here: %1").arg(f.path));
        files.insert(f.path, f);
    }
    const QMap<QString, RemoteFile> record = l.m.versions.value(version);
    Check c;
    c.downloaded = l.m.versions.contains(version);
    c.docChanged = o.value(QLatin1String("docHash")).toString() != l.m.docHash;
    c.serverError = sv.value(QLatin1String("error")).toString();
    QStringList gone;
    for (const QString &p : record.keys())
        if (!files.contains(p))
            gone << p;
    c.removed = int(gone.size());
    const auto unchanged = [&](const RemoteFile &f) {
        const auto it = record.constFind(f.path);
        return it != record.constEnd() && it->sameAs(f);
    };
    bool changed = !gone.isEmpty();
    for (const RemoteFile &f : files)
        changed = changed || !unchanged(f);
    // Sources deleted after building (keepSources off) come back only for a rebuild.
    const bool dropped = l.m.dropped.contains(version);
    QList<RemoteFile> need;
    for (const RemoteFile &f : files) {
        if (!unchanged(f) || ((!dropped || changed) && fileSize(l.m.folder + QLatin1Char('/') + f.path) != f.size)) {
            need.append(f);
            c.bytes += f.size;
        }
    }
    c.files = int(need.size());
    if (out)
        *out = c;
    if (mode == Fetch::Check)
        return true;

    if (mode == Fetch::DocIfSame) {
        if (!c.downloaded || c.files > 0 || c.removed > 0)
            return true;
        if (!applyDoc(l, o.value(QLatin1String("doc")).toObject(), o.value(QLatin1String("docHash")).toString(),
                      o.value(QLatin1String("cover")).toArray(), *l.client, err))
            return false;
        QString e;
        return l.m.save(&e) || fail(err, e);
    }

    if (!c.serverError.isEmpty())
        return fail(err, QStringLiteral("the server cannot give version %1: %2").arg(version, c.serverError));
    qint64 done = 0;
    for (const RemoteFile &f : need) {
        QUrlQuery fq;
        fq.addQueryItem(QStringLiteral("path"), f.path);
        const QString dest = l.m.folder + QLatin1Char('/') + f.path;
        const qint64 base = done;
        const auto d = l.client->download(gamePath(l.m.id) + QStringLiteral("/file"), fq, dest, f.size,
                                          [&](qint64 n) {
                                              if (progress)
                                                  progress(base + n, c.bytes);
                                          });
        if (!d.ok())
            return failReply(err, d, QStringLiteral("cannot download %1").arg(f.path));
        if (!f.sha256.isEmpty()) {
            if (QString::fromLatin1(sha256File(dest)) != f.sha256.toLower()) {
                QFile::remove(dest);
                return fail(err, QStringLiteral("%1 does not match its SHA-256").arg(f.path));
            }
        }
        ::chmod(enc(dest).constData(), f.exec ? 0755 : 0644);
        done += f.size;
        if (progress)
            progress(done, c.bytes);
        // What is here so far, in case the next one fails.
        l.m.versions[version].insert(f.path, f);
        l.m.save();
    }
    const QSet<QString> keep = usedElsewhere(l.m, version);
    for (const QString &p : gone)
        if (!keep.contains(p))
            removeFileAndEmptyParents(l.m.folder, p);
    l.m.versions.insert(version, files);
    if (!dropped || changed)
        l.m.dropped.removeAll(version);
    l.m.updated = nowIso();
    if (!applyDoc(l, o.value(QLatin1String("doc")).toObject(), o.value(QLatin1String("docHash")).toString(),
                  o.value(QLatin1String("cover")).toArray(), *l.client, err))
        return false;
    QString e;
    return l.m.save(&e) || fail(err, e);
}

bool syncSaves(const QString &folder, const QString &version, const QString &localProfile, SaveSync *out, Error *err)
{
    SaveSync result;
    const Game g = Game::load(folder);
    const auto v = g.version(version);
    if (g.missing || !v)
        return fail(err, QStringLiteral("%1 has no version '%2'").arg(folder, version), 3);
    if (!v->isArchive()) {
        if (out)
            *out = result;
        return true;
    }
    Loaded l;
    if (!open(folder, localProfile, &l, err))
        return false;
    QUrlQuery q;
    q.addQueryItem(QStringLiteral("version"), version);
    const auto r = l.client->request("GET", gamePath(l.m.id) + QStringLiteral("/data"), q);
    if (!r.ok())
        return failReply(err, r, QStringLiteral("cannot get the saves of %1").arg(l.m.id));
    const QJsonObject o = r.json();
    const QStringList dirs = g.dataDirs(*v, localProfile);
    if (o.value(QLatin1String("dirs")).toInt() != dirs.size())
        return fail(err, QStringLiteral("the data dirs here and on the server differ: update the game first"));
    const bool running = o.value(QLatin1String("running")).toBool();

    QMap<QString, RemoteDataFile> server, local;
    for (const QJsonValue &x : o.value(QLatin1String("files")).toArray()) {
        const RemoteDataFile f = RemoteDataFile::fromJson(x.toObject());
        if (f.dir >= 0 && f.dir < dirs.size() && validRemotePath(f.path))
            server.insert(keyOf(f.dir, f.path), f);
    }
    QString listError;
    const auto here = remoteDataFiles(dirs, &listError);
    if (!here)
        return fail(err, QStringLiteral("the saves here cannot be read, so they are not synced: %1").arg(listError));
    for (const RemoteDataFile &f : *here)
        if (validRemotePath(f.path))
            local.insert(keyOf(f.dir, f.path), f);
    const QString stateFile = remoteSavesStateFile(folder, localProfile);
    SaveState base = loadState(stateFile, version);
    // The state is a file like any other: what it names must be in a data dir
    // there is (the dirs may have changed since, or the file be damaged).
    for (auto it = base.begin(); it != base.end();) {
        const qsizetype slash = it.key().indexOf(QLatin1Char('/'));
        bool isNumber = false;
        const int d = it.key().left(std::max<qsizetype>(slash, 0)).toInt(&isNumber);
        if (!isNumber || d < 0 || d >= dirs.size() || !validRemotePath(it.key().mid(slash + 1)))
            it = base.erase(it);
        else
            ++it;
    }

    QSet<QString> keys;
    for (const QString &k : server.keys())
        keys.insert(k);
    for (const QString &k : local.keys())
        keys.insert(k);
    for (const QString &k : base.keys())
        keys.insert(k);
    QStringList sorted(keys.begin(), keys.end());
    std::sort(sorted.begin(), sorted.end());

    const QString stamp = timestampForFile();
    QString firstError;
    const auto query = [&](const QString &k) {
        const auto [d, p] = splitKey(k);
        QUrlQuery fq;
        fq.addQueryItem(QStringLiteral("version"), version);
        fq.addQueryItem(QStringLiteral("dir"), QString::number(d));
        fq.addQueryItem(QStringLiteral("path"), p);
        return fq;
    };
    const auto localAbs = [&](const QString &k) {
        const auto [d, p] = splitKey(k);
        return dirs.at(d) + QLatin1Char('/') + p;
    };
    const auto pull = [&](const QString &k) -> bool {
        const auto [d, p] = splitKey(k);
        if (!noSymlinkBelow(dirs.at(d), p)) {
            firstError = QStringLiteral("%1: a symlink is in the way").arg(p);
            return false;
        }
        if (!server.contains(k)) {
            removeFileAndEmptyParents(dirs.at(d), p);
            base.remove(k);
            ++result.deleted;
            return true;
        }
        const auto dl = l.client->download(gamePath(l.m.id) + QStringLiteral("/data/file"), query(k), localAbs(k),
                                           server.value(k).size);
        if (!dl.ok()) {
            firstError = QStringLiteral("%1: %2").arg(p, dl.message());
            return false;
        }
        base.insert(k, server.value(k).hash);
        ++result.pulled;
        return true;
    };

    for (const QString &k : sorted) {
        const QString L = local.value(k).hash, S = server.value(k).hash, B = base.value(k);
        if (L == S) {
            if (L.isEmpty())
                base.remove(k);
            else
                base.insert(k, L);
            continue;
        }
        if (L == B) {
            pull(k);
            continue;
        }
        if (S == B) {
            // Changed here: to the server, if it still has what this machine last saw.
            if (running) {
                result.deferred = true;
                continue;
            }
            RemoteClient::Headers h;
            if (B.isEmpty())
                h.append(qMakePair(QByteArray("If-None-Match"), QByteArray("*")));
            else
                h.append(qMakePair(QByteArray("If-Match"), '"' + B.toLatin1() + '"'));
            RemoteClient::Reply pr;
            if (L.isEmpty()) {
                pr = l.client->request("DELETE", gamePath(l.m.id) + QStringLiteral("/data/file"), query(k), {}, h);
            } else {
                h.append(qMakePair(QByteArray("X-Trebucket-Mtime"), QByteArray::number(local.value(k).mtime)));
                pr = l.client->upload("PUT", gamePath(l.m.id) + QStringLiteral("/data/file"), query(k), localAbs(k), h);
            }
            if (pr.ok()) {
                if (L.isEmpty()) {
                    base.remove(k);
                    ++result.deleted;
                } else {
                    base.insert(k, L);
                    ++result.pushed;
                }
            } else if (pr.status == 409 || pr.status == 412) {
                result.deferred = true;   // the next sync sees it again
            } else if (firstError.isEmpty()) {
                firstError = QStringLiteral("%1: %2").arg(splitKey(k).second, pr.message());
            }
            continue;
        }
        // Changed on both sides: the server's wins, this machine's is kept aside.
        if (!L.isEmpty()) {
            const auto [d, p] = splitKey(k);
            const QString aside = remoteConflictsDir(folder) + QLatin1Char('/') + stamp + QLatin1Char('/')
                                  + (localProfile.isEmpty() ? QStringLiteral("_") : localProfile) + QLatin1Char('/')
                                  + version + QLatin1Char('/') + QString::number(d) + QLatin1Char('/') + p;
            mkpath(QFileInfo(aside).absolutePath());
            QFile::remove(aside);
            if (!QFile::copy(localAbs(k), aside)) {
                if (firstError.isEmpty())
                    firstError = QStringLiteral("cannot keep this machine's %1 aside").arg(p);
                continue;
            }
            result.conflicts << aside;
        }
        pull(k);
    }

    QString e;
    if (!saveState(stateFile, version, base, &e) && firstError.isEmpty())
        firstError = e;
    if (result.deferred)
        queueSaves(folder, version, localProfile);
    if (out)
        *out = result;
    if (!firstError.isEmpty())
        return fail(err, QStringLiteral("save sync: %1").arg(firstError));
    return true;
}

void queueSaves(const QString &folder, const QString &version, const QString &localProfile)
{
    QJsonObject p = loadPending(folder, localProfile);
    QJsonArray saves = p.value(QLatin1String("saves")).toArray();
    if (!saves.contains(version))
        saves.append(version);
    p.insert(QStringLiteral("saves"), saves);
    savePending(folder, localProfile, p);
}

bool pushPlayed(const QString &folder, const QString &version, const QString &localProfile, qint64 seconds,
                const QString &lastPlayed, Error *err)
{
    const QJsonObject entry{{QStringLiteral("version"), version},
                            {QStringLiteral("seconds"), double(seconds)},
                            {QStringLiteral("launches"), 1},
                            {QStringLiteral("lastPlayed"), lastPlayed}};
    Loaded l;
    bool ok = open(folder, localProfile, &l, err);
    if (ok) {
        const auto r = l.client->request("POST", gamePath(l.m.id) + QStringLiteral("/played"), {},
                                         QJsonDocument(entry).toJson(QJsonDocument::Compact));
        ok = r.ok() || failReply(err, r, QStringLiteral("cannot send the play time"));
    }
    if (!ok) {
        QJsonObject p = loadPending(folder, localProfile);
        QJsonArray played = p.value(QLatin1String("played")).toArray();
        played.append(entry);
        p.insert(QStringLiteral("played"), played);
        savePending(folder, localProfile, p);
    }
    return ok;
}

bool flushPending(const QString &folder, const QString &localProfile, Error *err)
{
    QJsonObject p = loadPending(folder, localProfile);
    if (p.isEmpty())
        return true;
    Loaded l;
    if (!open(folder, localProfile, &l, err))
        return false;
    bool ok = true;
    QJsonArray played;
    for (const QJsonValue &e : p.value(QLatin1String("played")).toArray()) {
        const auto r = l.client->request("POST", gamePath(l.m.id) + QStringLiteral("/played"), {},
                                         QJsonDocument(e.toObject()).toJson(QJsonDocument::Compact));
        if (!r.ok()) {
            // A version the server no longer has would stay forever.
            if (r.status != 400 && r.status != 404)
                played.append(e);
            if (ok)
                failReply(err, r, QStringLiteral("cannot send the play time"));
            ok = false;
        }
    }
    p.insert(QStringLiteral("played"), played);
    savePending(folder, localProfile, p);
    QJsonArray saves;
    for (const QJsonValue &v : p.value(QLatin1String("saves")).toArray()) {
        SaveSync s;
        Error e;
        // syncSaves queues the version again if it is still held back.
        QJsonObject now = loadPending(folder, localProfile);
        QJsonArray rest;
        for (const QJsonValue &x : now.value(QLatin1String("saves")).toArray())
            if (x != v)
                rest.append(x);
        now.insert(QStringLiteral("saves"), rest);
        savePending(folder, localProfile, now);
        if (!syncSaves(folder, v.toString(), localProfile, &s, &e)) {
            if (e.code != 3)
                queueSaves(folder, v.toString(), localProfile);
            if (ok && err)
                *err = e;
            ok = false;
        }
    }
    return ok;
}

bool hasPending() { return remoteHasPending(); }

QStringList syncPending()
{
    QStringList errors;
    const RemoteConfig cfg = RemoteConfig::load();
    for (const RemoteGame &g : cfg.games) {
        const QDir dir(QFileInfo(remotePendingFile(g.folder, QString())).absolutePath());
        const QStringList files = dir.entryList({QStringLiteral("*.json")}, QDir::Files);
        if (files.isEmpty())
            continue;
        QString e;
        auto here = lockGameHere(g.folder, &e);
        if (!here)
            continue;   // running: its session sends it
        for (const QString &f : files) {
            const QString profile = f.chopped(5) == QLatin1String("_") ? QString() : f.chopped(5);
            if (!cfg.signIn(profile))
                continue;
            Error err;
            if (!flushPending(g.folder, profile, &err) && !err.unreachable)
                errors << QStringLiteral("%1: %2").arg(g.id, err.message);
        }
    }
    return errors;
}

bool dropSources(const QString &folder, const QString &version, Error *err)
{
    QString e;
    auto m = RemoteMirror::load(folder, &e);
    if (!m)
        return fail(err, e);
    if (!m->versions.contains(version) || m->dropped.contains(version))
        return true;
    const QSet<QString> keep = usedElsewhere(*m, version);
    for (const QString &p : m->versions.value(version).keys())
        if (!keep.contains(p))
            removeFileAndEmptyParents(m->folder, p);
    m->dropped << version;
    return m->save(&e) || fail(err, e);
}

// ---- the helper -----------------------------------------------------------------

namespace {

void emitLine(const QJsonObject &o)
{
    const QByteArray line = QJsonDocument(o).toJson(QJsonDocument::Compact) + '\n';
    std::fwrite(line.constData(), 1, size_t(line.size()), stdout);
    std::fflush(stdout);
}

void logLine(const QString &s)
{
    const QByteArray b = (QStringLiteral("[trebucket remote] ") + s + QLatin1Char('\n')).toUtf8();
    std::fwrite(b.constData(), 1, size_t(b.size()), stderr);
    std::fflush(stderr);
}

void status(const QString &s)
{
    logLine(s);
    emitLine({{QStringLiteral("event"), QStringLiteral("status")}, {QStringLiteral("message"), s}});
}

void warning(const QString &s)
{
    logLine(QStringLiteral("warning: ") + s);
    emitLine({{QStringLiteral("event"), QStringLiteral("warning")}, {QStringLiteral("message"), s}});
}

QString sizeText(qint64 b)
{
    if (b >= qint64(1) << 30)
        return QStringLiteral("%1 GiB").arg(double(b) / double(qint64(1) << 30), 0, 'f', 1);
    if (b >= 1 << 20)
        return QStringLiteral("%1 MiB").arg(double(b) / double(1 << 20), 0, 'f', 1);
    return QStringLiteral("%1 KiB").arg((b + 1023) / 1024);
}

} // namespace

int runHelper(const QStringList &args)
{
    QStringList pos;
    QString profile, errorFile;
    bool doUpdate = false;
    qint64 played = -1;
    for (const QString &a : args) {
        if (a.startsWith(QLatin1String("--local-profile=")))
            profile = a.mid(16);
        else if (a.startsWith(QLatin1String("--error-file=")))
            errorFile = a.mid(13);
        else if (a.startsWith(QLatin1String("--played=")))
            played = a.mid(9).toLongLong();
        else if (a == QLatin1String("--update"))
            doUpdate = true;
        else
            pos << a;
    }
    const auto failWith = [&](const QString &msg, int code = 1) {
        logLine(QStringLiteral("error: ") + msg);
        if (!errorFile.isEmpty())
            atomicWrite(errorFile, msg.toUtf8());
        return code;
    };
    if (pos.size() != 3 || (pos[0] != QLatin1String("prepare") && pos[0] != QLatin1String("finish")))
        return failWith(QStringLiteral("usage: __remote prepare|finish FOLDER VERSION [--local-profile=P] [--update] [--played=S]"), 2);
    const QString folder = QDir::cleanPath(pos[1]), version = pos[2];
    QString e;
    const RemoteConfig cfg = RemoteConfig::load(&e);
    const auto m = RemoteMirror::load(folder, &e);
    if (!m)
        return failWith(e);
    const Game g = Game::load(folder);
    const auto v = g.version(version);
    if (!v)
        return failWith(QStringLiteral("no version '%1'").arg(version), 3);
    const bool signedIn = cfg.signIn(profile) && cfg.url == m->url;

    if (pos[0] == QLatin1String("prepare")) {
        const bool have = m->versions.contains(version);
        const bool dropped = m->dropped.contains(version);
        const bool usableBuild = v->isArchive() && v->keepBuild && checkBuild(g, *v, false).usable();
        // Without its files (or a build of them) it cannot run.
        const bool mandatory = !have || (dropped && !usableBuild);
        const bool full = mandatory || doUpdate;
        if (mandatory && dropped) {
            // The build is gone too: the sources again.
            RemoteMirror again = *m;
            again.dropped.removeAll(version);
            again.save();
        }
        if (!signedIn) {
            const QString why = cfg.url != m->url ? QStringLiteral("the server is no longer %1").arg(m->url)
                                                  : QStringLiteral("not signed in to %1").arg(m->url);
            if (mandatory)
                return failWith(QStringLiteral("%1 is not here yet and %2").arg(g.title(), why));
            warning(QStringLiteral("%1: playing what is here").arg(why));
            return 0;
        }
        status(full ? QStringLiteral("Getting %1 from the server…").arg(g.title())
                    : QStringLiteral("Checking the server…"));
        Check c;
        Error err;
        qint64 lastPct = -1;
        const bool ok = update(folder, version, profile, full ? Fetch::Full : Fetch::DocIfSame, &c,
                               [&](qint64 done, qint64 total) {
                                   const qint64 pct = total > 0 ? done * 100 / total : 100;
                                   if (pct == lastPct)
                                       return;
                                   lastPct = pct;
                                   emitLine({{QStringLiteral("event"), QStringLiteral("progress")},
                                             {QStringLiteral("phase"), QStringLiteral("download")},
                                             {QStringLiteral("done"), double(done)},
                                             {QStringLiteral("total"), double(total)}});
                               },
                               &err);
        if (!ok) {
            if (mandatory)
                return failWith(err.message, err.code);
            warning(QStringLiteral("%1; playing what is here").arg(err.message));
        } else if (full && c.files > 0) {
            logLine(QStringLiteral("downloaded %1 file(s), %2").arg(c.files).arg(sizeText(c.bytes)));
        } else if (!full && c.available()) {
            status(QStringLiteral("An update is available (%1 file(s), %2): playing the current one")
                       .arg(c.files + c.removed)
                       .arg(sizeText(c.bytes)));
        }
        Error pe;
        if (!flushPending(folder, profile, &pe) && !pe.unreachable)
            logLine(QStringLiteral("queued changes: ") + pe.message);
        if (v->isArchive() && cfg.syncSaves && ok) {
            SaveSync s;
            Error se;
            if (!syncSaves(folder, version, profile, &s, &se))
                warning(QStringLiteral("%1; playing with this machine's saves").arg(se.message));
            else
                logLine(QStringLiteral("saves: ") + s.summary());
            for (const QString &c2 : s.conflicts)
                warning(QStringLiteral("changed both here and on the server: the server's kept, this machine's copy is %1").arg(c2));
        }
        return 0;
    }

    // finish
    if (!signedIn) {
        if (v->isArchive() && cfg.syncSaves)
            queueSaves(folder, version, profile);
        return 0;
    }
    if (v->isArchive() && cfg.syncSaves) {
        status(QStringLiteral("Sending the saves to the server…"));
        SaveSync s;
        Error se;
        if (!syncSaves(folder, version, profile, &s, &se)) {
            queueSaves(folder, version, profile);
            warning(QStringLiteral("%1; they go later").arg(se.message));
        } else {
            logLine(QStringLiteral("saves: ") + s.summary());
            if (s.deferred)
                warning(QStringLiteral("the game runs on the server for this profile: the saves go later"));
        }
        for (const QString &c2 : s.conflicts)
            warning(QStringLiteral("changed both here and on the server: the server's kept, this machine's copy is %1").arg(c2));
    }
    if (played >= 0) {
        Error pe;
        if (!pushPlayed(folder, version, profile, played, nowIso(), &pe))
            logLine(QStringLiteral("play time queued: ") + pe.message);
    }
    if (!cfg.keepSources && v->isArchive() && v->keepBuild && checkBuild(g, *v, false).usable()) {
        Error de;
        if (dropSources(folder, version, &de))
            logLine(QStringLiteral("deleted the downloaded sources (remote keepSources is off)"));
        else
            logLine(QStringLiteral("cannot delete the sources: ") + de.message);
    }
    return 0;
}

} // namespace tb::remote
