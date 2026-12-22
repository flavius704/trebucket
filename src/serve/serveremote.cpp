// SPDX-License-Identifier: EUPL-1.2
// The routes the remote client (remote/client.h) uses: signing in, a game's
// files, a profile's data dirs and play time.
#include "serve/serve.h"

#include "core/game.h"
#include "core/library.h"
#include "core/lock.h"
#include "core/profiles.h"
#include "core/remote.h"
#include "core/util.h"
#include "serve/http.h"

#include <QCryptographicHash>
#include <QDir>
#include <QFile>
#include <QFileInfo>
#include <QJsonArray>
#include <QJsonDocument>
#include <QMessageAuthenticationCode>
#include <QTemporaryFile>

#include <fcntl.h>
#include <sys/stat.h>
#include <unistd.h>

namespace tb {

namespace {

constexpr auto kB64 = QByteArray::Base64UrlEncoding | QByteArray::OmitTrailingEquals;
constexpr qint64 kFileSetMs = 10 * 60 * 1000;
constexpr qint64 kMaxUpload = qint64(4) << 30;

QByteArray tokenMac(const QByteArray &payload, const Profile &p)
{
    return QMessageAuthenticationCode::hash(payload + '\n' + p.password.toUtf8(), serveTokenSecret().toUtf8(),
                                            QCryptographicHash::Sha256)
        .toBase64(kB64);
}

const Profile *profileById(const Profiles &ps, const QString &id)
{
    for (const Profile &p : ps.list)
        if (p.id == id)
            return &p;
    return nullptr;
}

QString quoted(const QString &s) { return QLatin1Char('"') + s + QLatin1Char('"'); }

QString unquoted(QByteArray s)
{
    s = s.trimmed();
    if (s.startsWith("W/"))
        s = s.mid(2);
    if (s.size() >= 2 && s.startsWith('"') && s.endsWith('"'))
        s = s.mid(1, s.size() - 2);
    return QString::fromLatin1(s);
}

HttpResponse jsonError(int status, const char *code, const QString &msg)
{
    return HttpResponse::error(status, QString::fromLatin1(code), msg);
}

// With every symlink resolved, as far as the path exists.
QString realPath(QString path)
{
    QString tail;
    while (path.size() > 1) {
        const QString real = QFileInfo(path).canonicalFilePath();
        if (!real.isEmpty())
            return QDir::cleanPath(real + tail);
        tail.prepend(QLatin1Char('/') + QFileInfo(path).fileName());
        path = QFileInfo(path).absolutePath();
    }
    return QDir::cleanPath(path + tail);
}

} // namespace

QString makeSignInToken(const Profile &p)
{
    const QByteArray payload =
        QJsonDocument(QJsonObject{{QStringLiteral("p"), p.id}, {QStringLiteral("t"), double(QDateTime::currentSecsSinceEpoch())}})
            .toJson(QJsonDocument::Compact)
            .toBase64(kB64);
    return QStringLiteral("tbt_") + QString::fromLatin1(payload) + QLatin1Char('.') + QString::fromLatin1(tokenMac(payload, p));
}

std::optional<Profile> checkSignInToken(const QByteArray &token, bool *expired, qint64 *expiresMs)
{
    if (!token.startsWith("tbt_"))
        return std::nullopt;
    const QByteArray body = token.mid(4);
    const qsizetype dot = body.indexOf('.');
    if (dot <= 0)
        return std::nullopt;
    const QByteArray payload = body.left(dot);
    const QJsonObject o = QJsonDocument::fromJson(QByteArray::fromBase64(payload, kB64)).object();
    const Profiles ps = Profiles::loadOrEmpty();
    const Profile *p = profileById(ps, o.value(QLatin1String("p")).toString());
    // The same work whether or not the profile exists.
    static const Profile dummy{QStringLiteral("-"), QString(), QStringLiteral("-"), false, {}, false, {}, {}};
    const bool good = sameSecret(body.mid(dot + 1), tokenMac(payload, p ? *p : dummy));
    if (!good || !p || p->password.isEmpty())
        return std::nullopt;
    if (const int days = serveSettings().tokenDays; days > 0) {
        const qint64 ends = o.value(QLatin1String("t")).toInteger() + days * 86400LL;
        if (QDateTime::currentSecsSinceEpoch() >= ends) {
            if (expired)
                *expired = true;
            return std::nullopt;
        }
        if (expiresMs)
            *expiresMs = ends * 1000;
    }
    return *p;
}

qint64 ServeDaemon::bodyLimit(const HttpRequest &req)
{
    if (req.method == "PUT" && req.path.startsWith(QLatin1String("/api/v1/games/"))
        && req.path.endsWith(QLatin1String("/data/file")) && !req.header("authorization").isEmpty()) {
        HttpResponse ignored;
        if (authenticate(req, &ignored).ok)
            return kMaxUpload;
    }
    return 1 << 20;
}

std::optional<Game> ServeDaemon::findGame(const QString &id, QString *err, bool *broken, bool mirrors)
{
    *broken = false;
    const QDateTime t = QFileInfo(Library::path()).lastModified();
    if (t != m_gameFoldersTime) {
        m_gameFolders.clear();
        m_gameFoldersTime = t;
    }
    if (auto it = m_gameFolders.constFind(id); it != m_gameFolders.constEnd()) {
        Game g = Game::load(*it);
        if (!g.missing && g.id() == id)
            return g;
        m_gameFolders.erase(it);
    }
    // Shared only: this machine's own remote games are not passed on.
    Library lib;
    if (!lib.loadShared(err)) {
        *broken = true;
        return std::nullopt;
    }
    std::optional<Game> g = lib.resolve(id, err);
    if (g) {
        m_gameFolders.insert(id, g->folder);
        return g;
    }
    if (!mirrors)
        return g;
    // Not cached: the cache is shared with requests that must not see them.
    Library all;
    if (!all.load(err)) {
        *broken = true;
        return std::nullopt;
    }
    g = all.resolve(id, err);
    if (g && !isRemoteMirror(g->folder)) {
        g.reset();
        *err = QStringLiteral("no such game");
    }
    return g;
}

void ServeDaemon::storeFileSet(const QString &folder, FileSet fs)
{
    if (m_fileSets.size() >= 64 && !m_fileSets.contains(folder))
        m_fileSets.clear();
    m_fileSets.insert(folder, std::move(fs));
}

const QHash<QString, RemoteFile> &ServeDaemon::fileSet(const Game &g)
{
    const QDateTime docTime = QFileInfo(g.filePath()).lastModified();
    const qint64 now = QDateTime::currentMSecsSinceEpoch();
    auto it = m_fileSets.constFind(g.folder);
    if (it == m_fileSets.constEnd() || it->at + kFileSetMs < now || it->docTime != docTime) {
        FileSet fs;
        fs.at = now;
        fs.docTime = docTime;
        for (const RemoteFile &f : remoteCoverFiles(g))
            fs.files.insert(f.path, f);
        for (const Version &v : g.versions())
            for (const RemoteFile &f : remoteVersionFiles(g, v))
                fs.files.insert(f.path, f);
        storeFileSet(g.folder, std::move(fs));
    }
    return m_fileSets[g.folder].files;
}

bool ServeDaemon::handleRemote(const HttpRequest &req, const Principal &who, const QString &rest,
                               const std::function<void(const HttpResponse &)> &respond)
{
    const bool get = req.method == "GET" || req.method == "HEAD";
    const bool post = req.method == "POST";
    const auto notAllowed = [&](const char *allow) {
        HttpResponse r = jsonError(405, "method_not_allowed", QStringLiteral("method not allowed"));
        r.header("Allow", allow);
        respond(r);
        return true;
    };

    if (rest == QLatin1String("login")) {
        if (!post)
            return notAllowed("POST");
        if (who.viaKey) {
            respond(HttpResponse::json(QJsonObject{{QStringLiteral("key"), true},
                                                   {QStringLiteral("admin"), true},
                                                   {QStringLiteral("profile"), QJsonValue::Null},
                                                   {QStringLiteral("name"), QJsonValue::Null}}));
            return true;
        }
        const Profiles ps = Profiles::loadOrEmpty();
        const Profile *p = profileById(ps, who.profile);
        if (!p || p->password.isEmpty()) {
            respond(jsonError(401, "unauthorized", QStringLiteral("this profile cannot sign in")));
            return true;
        }
        // Signing in with a token proves no more than the token did: it gets
        // that token back, or it would never have to expire.
        QByteArray token;
        if (who.viaToken) {
            token = req.header("authorization").mid(7).trimmed();
        } else {
            token = makeSignInToken(*p).toLatin1();
            log(QStringLiteral("sign-in: %1 from %2").arg(p->id, req.client.toString()));
        }
        qint64 ends = 0;
        checkSignInToken(token, nullptr, &ends);
        respond(HttpResponse::json(QJsonObject{{QStringLiteral("token"), QString::fromLatin1(token)},
                                               {QStringLiteral("expires"),
                                                ends > 0 ? QJsonValue(QDateTime::fromMSecsSinceEpoch(ends).toUTC().toString(Qt::ISODate))
                                                         : QJsonValue(QJsonValue::Null)},
                                               {QStringLiteral("profile"), p->id},
                                               {QStringLiteral("name"), p->displayName()},
                                               {QStringLiteral("admin"), p->admin}}));
        return true;
    }

    const QStringList parts = rest.split(QLatin1Char('/'));
    if (parts.size() < 3 || parts.size() > 4 || parts[0] != QLatin1String("games"))
        return false;
    const QString what = parts.size() == 4 ? parts[2] + QLatin1Char('/') + parts[3] : parts[2];
    static const QStringList mine{QStringLiteral("files"), QStringLiteral("file"), QStringLiteral("data"),
                                  QStringLiteral("data/file"), QStringLiteral("played")};
    if (!mine.contains(what))
        return false;

    if (!validGameRef(parts[1])) {
        respond(jsonError(404, "not_found", QStringLiteral("no such game")));
        return true;
    }
    QString err;
    bool libraryBroken = false;
    const std::optional<Game> g = findGame(parts[1], &err, &libraryBroken);
    if (libraryBroken) {
        respond(jsonError(500, "library_error", err));
        return true;
    }
    if (!g || g->missing || !g->loadError.isEmpty()) {
        respond(jsonError(404, "not_found", g ? QStringLiteral("the game cannot be read") : err));
        return true;
    }
    if (g->offline) {
        respond(jsonError(503, "offline", QStringLiteral("the game's folder cannot be reached on the server")));
        return true;
    }
    const QString vid = req.query.queryItemValue(QStringLiteral("version"), QUrl::FullyDecoded);
    const auto version = [&]() -> std::optional<Version> {
        const auto v = vid.isEmpty() ? g->defaultVersion() : g->version(vid);
        if (!v)
            respond(jsonError(404, "no_version", QStringLiteral("no version '%1'").arg(vid)));
        return v;
    };

    if (what == QLatin1String("files")) {
        if (!get)
            return notAllowed("GET, HEAD");
        const QJsonObject doc = remoteMirrorDocument(*g);
        // The listing doubles as what /file may hand out (of all versions,
        // this listing may be of one).
        FileSet fs;
        fs.at = QDateTime::currentMSecsSinceEpoch();
        fs.docTime = QFileInfo(g->filePath()).lastModified();
        QJsonArray cover;
        for (const RemoteFile &f : remoteCoverFiles(*g)) {
            cover.append(f.toJson());
            fs.files.insert(f.path, f);
        }
        QJsonObject versions;
        for (const Version &v : g->versions()) {
            QString missing;
            const QList<RemoteFile> list = remoteVersionFiles(*g, v, &missing);
            for (const RemoteFile &f : list)
                fs.files.insert(f.path, f);
            if (!vid.isEmpty() && v.id != vid)
                continue;
            QJsonArray files;
            for (const RemoteFile &f : list)
                files.append(f.toJson());
            QJsonObject o{{QStringLiteral("mode"), v.isArchive() ? QStringLiteral("archive") : QStringLiteral("folder")},
                          {QStringLiteral("files"), files}};
            if (!missing.isEmpty())
                o.insert(QStringLiteral("error"), missing);
            versions.insert(v.id, o);
        }
        if (!vid.isEmpty() && versions.isEmpty()) {
            respond(jsonError(404, "no_version", QStringLiteral("no version '%1'").arg(vid)));
            return true;
        }
        storeFileSet(g->folder, std::move(fs));
        HttpResponse r = HttpResponse::json(QJsonObject{{QStringLiteral("game"), g->id()},
                                                        {QStringLiteral("doc"), doc},
                                                        {QStringLiteral("docHash"), remoteDocHash(doc)},
                                                        {QStringLiteral("cover"), cover},
                                                        {QStringLiteral("versions"), versions}});
        r.header("Cache-Control", "private, no-cache");
        respond(r);
        return true;
    }

    if (what == QLatin1String("file")) {
        if (!get)
            return notAllowed("GET, HEAD");
        const QString rel = req.query.queryItemValue(QStringLiteral("path"), QUrl::FullyDecoded);
        const QHash<QString, RemoteFile> &set = fileSet(*g);
        auto it = set.constFind(rel);
        if (!validRemotePath(rel) || it == set.constEnd()) {
            respond(jsonError(404, "not_found", QStringLiteral("no such file in this game")));
            return true;
        }
        struct stat st;
        if (lstat(enc(it->abs).constData(), &st) != 0 || !S_ISREG(st.st_mode)) {
            respond(jsonError(404, "not_found", QStringLiteral("the file is gone")));
            return true;
        }
        const qint64 mtime = qint64(st.st_mtim.tv_sec) * 1000 + st.st_mtim.tv_nsec / 1000000;
        const QByteArray tag = '"'
            + QCryptographicHash::hash(QStringLiteral("%1:%2:%3").arg(st.st_size).arg(mtime).arg(it->sha256).toUtf8(),
                                       QCryptographicHash::Sha256)
                  .toHex()
                  .left(32)
            + '"';
        HttpResponse r = HttpResponse::fromFile(req, it->abs, "application/octet-stream", tag);
        r.header("X-Trebucket-Mtime", QByteArray::number(mtime));
        respond(r);
        return true;
    }

    if (what == QLatin1String("played")) {
        if (!post)
            return notAllowed("POST");
        const QJsonObject body = QJsonDocument::fromJson(req.body).object();
        const QString v = body.value(QLatin1String("version")).toString();
        const qint64 seconds = body.value(QLatin1String("seconds")).toInteger(-1);
        const int launches = body.value(QLatin1String("launches")).toInt();
        const QDateTime when = QDateTime::fromString(body.value(QLatin1String("lastPlayed")).toString(), Qt::ISODate);
        if (!g->version(v) || seconds < 0 || seconds > 10'000'000 || launches < 0 || launches > 10'000) {
            respond(jsonError(400, "bad_request", QStringLiteral("expected {version, seconds, launches, lastPlayed}")));
            return true;
        }
        const QString file = statsFile(g->folder, who.profile);
        auto lk = lockForWrite(file, &err);
        if (!lk) {
            respond(jsonError(500, "lock_error", err));
            return true;
        }
        Stats st = Stats::load(g->folder, who.profile);
        VersionStats &vs = st.versions[v];
        vs.playSeconds += seconds;
        vs.launches += launches;
        const QDateTime had = QDateTime::fromString(vs.lastPlayed, Qt::ISODate);
        if (when.isValid() && (!had.isValid() || when > had))
            vs.lastPlayed = when.toString(Qt::ISODate);
        if (!st.save(g->folder, who.profile, &err)) {
            respond(jsonError(500, "write_error", err));
            return true;
        }
        respond(HttpResponse::json(QJsonObject{{QStringLiteral("version"), v},
                                               {QStringLiteral("playSeconds"), double(vs.playSeconds)},
                                               {QStringLiteral("launches"), vs.launches},
                                               {QStringLiteral("lastPlayed"), vs.lastPlayed}}));
        return true;
    }

    // The data dirs: of the profile signed in (the key: the layout without
    // profiles), archive-mode versions only.
    const std::optional<Version> v = version();
    if (!v)
        return true;
    if (!v->isArchive()) {
        respond(jsonError(409, "folder_mode", QStringLiteral("a folder-mode version has no data dir")));
        return true;
    }
    const QStringList dirs = g->dataDirs(*v, who.profile);
    const auto runningHere = [&]() {
        for (const RunInfo &ri : RunLock::probeAll(g->folder))
            if (ri.profile == who.profile)
                return true;
        return false;
    };

    if (what == QLatin1String("data")) {
        if (!get)
            return notAllowed("GET, HEAD");
        QString listError;
        const auto list = remoteDataFiles(dirs, &listError);
        if (!list) {
            // Half a list would read as deletions on the client.
            respond(jsonError(500, "read_error", QStringLiteral("the saves on the server cannot be read: %1").arg(listError)));
            return true;
        }
        QJsonArray files;
        for (const RemoteDataFile &f : *list)
            files.append(f.toJson());
        respond(HttpResponse::json(QJsonObject{
            {QStringLiteral("profile"), who.profile.isEmpty() ? QJsonValue(QJsonValue::Null) : QJsonValue(who.profile)},
            {QStringLiteral("version"), v->id},
            {QStringLiteral("dirs"), int(dirs.size())},
            {QStringLiteral("running"), runningHere()},
            {QStringLiteral("files"), files}}));
        return true;
    }

    // data/file
    const QString rel = req.query.queryItemValue(QStringLiteral("path"), QUrl::FullyDecoded);
    bool okDir = false;
    const int dir = req.query.queryItemValue(QStringLiteral("dir")).toInt(&okDir);
    if (!okDir || dir < 0 || dir >= dirs.size() || !validRemotePath(rel) || !noSymlinkBelow(dirs[dir], rel)) {
        respond(jsonError(400, "bad_path", QStringLiteral("expected dir=N&path=a relative path in that data dir")));
        return true;
    }
    const QString abs = dirs[dir] + QLatin1Char('/') + rel;
    struct stat st;
    const bool exists = lstat(enc(abs).constData(), &st) == 0;
    if (exists && !S_ISREG(st.st_mode)) {
        respond(jsonError(409, "not_a_file", QStringLiteral("not a regular file on the server")));
        return true;
    }
    if (get) {
        if (!exists) {
            respond(jsonError(404, "not_found", QStringLiteral("no such file")));
            return true;
        }
        const QString hash = cachedFileHash(abs);
        HttpResponse r = HttpResponse::fromFile(req, abs, "application/octet-stream", quoted(hash).toLatin1());
        r.header("X-Trebucket-Mtime",
                 QByteArray::number(qint64(st.st_mtim.tv_sec) * 1000 + st.st_mtim.tv_nsec / 1000000));
        respond(r);
        return true;
    }
    if (req.method != "PUT" && req.method != "DELETE")
        return notAllowed("GET, HEAD, PUT, DELETE");
    // trebucket.json says where a game's files are: rewritten from here, it
    // would hand every later request the whole disk.
    if (QFileInfo(rel).fileName() == QLatin1String(kGameFile)) {
        respond(jsonError(403, "forbidden", QStringLiteral("a game's %1 is not saved data").arg(QLatin1String(kGameFile))));
        return true;
    }
    if (!codeExecutionAllowed()) {
        // Nor, with code execution forbidden, trebucket's own settings.
        const QString real = realPath(abs);
        if (isInside(real, realPath(defaultConfigDir()), true) || isInside(real, realPath(configDir()), true)) {
            respond(jsonError(403, "forbidden", QStringLiteral("not in trebucket's config folder")));
            return true;
        }
    }
    if (req.method == "PUT" && !req.headers.contains("content-length")) {
        respond(jsonError(411, "length_required", QStringLiteral("send a Content-Length")));   // or a save is replaced by nothing
        return true;
    }
    if (runningHere()) {
        respond(jsonError(409, "running", QStringLiteral("the game is running for this profile on the server")));
        return true;
    }
    const QString have = exists ? cachedFileHash(abs) : QString();
    const QByteArray ifMatch = req.header("if-match");
    const QByteArray ifNoneMatch = req.header("if-none-match");
    if ((!ifMatch.isEmpty() && (!exists || (ifMatch.trimmed() != "*" && unquoted(ifMatch) != have)))
        || (ifNoneMatch.trimmed() == "*" && exists)) {
        HttpResponse r = jsonError(412, "changed", QStringLiteral("the file changed on the server"));
        if (exists)
            r.header("ETag", quoted(have).toLatin1());
        respond(r);
        return true;
    }

    if (req.method == "DELETE") {
        if (exists && ::unlink(enc(abs).constData()) != 0) {
            respond(jsonError(500, "write_error", QStringLiteral("cannot delete: %1").arg(QString::fromUtf8(strerror(errno)))));
            return true;
        }
        // Empty folders it leaves go too.
        QString d = QFileInfo(abs).absolutePath();
        while (d != dirs[dir] && isInside(d, dirs[dir], false) && ::rmdir(enc(d).constData()) == 0)
            d = QFileInfo(d).absolutePath();
        respond(HttpResponse::json(QJsonObject{{QStringLiteral("deleted"), exists}}));
        return true;
    }

    // PUT: into a temp file next to it, then renamed over.
    const QString parent = QFileInfo(abs).absolutePath();
    if (!mkpath(parent, &err) || !noSymlinkBelow(dirs[dir], rel)) {
        respond(jsonError(500, "write_error", err.isEmpty() ? QStringLiteral("cannot write there") : err));
        return true;
    }
    QTemporaryFile tmp(parent + QStringLiteral("/.tb-upload-XXXXXX"));
    tmp.setAutoRemove(true);
    bool written = tmp.open();
    if (written) {
        if (!req.bodyFile.isEmpty()) {
            QFile in(req.bodyFile);
            written = in.open(QIODevice::ReadOnly);
            QByteArray buf;
            while (written && !in.atEnd()) {
                buf = in.read(1 << 20);
                written = !buf.isEmpty() && tmp.write(buf) == buf.size();
            }
        } else {
            written = tmp.write(req.body) == req.body.size();
        }
        written = written && tmp.flush() && ::fsync(tmp.handle()) == 0;
    }
    bool mtimeOk = false;
    const qint64 mtime = req.header("x-trebucket-mtime").toLongLong(&mtimeOk);
    if (written && mtimeOk && mtime > 0) {
        const struct timespec times[2] = {{0, UTIME_OMIT}, {time_t(mtime / 1000), long((mtime % 1000) * 1000000)}};
        ::futimens(tmp.handle(), times);
    }
    if (written)
        ::fchmod(tmp.handle(), 0644);
    if (!written || ::rename(enc(tmp.fileName()).constData(), enc(abs).constData()) != 0) {
        respond(jsonError(500, "write_error", QStringLiteral("cannot write %1").arg(rel)));
        return true;
    }
    tmp.setAutoRemove(false);
    const QString hash = cachedFileHash(abs);
    respond(HttpResponse::json(QJsonObject{{QStringLiteral("hash"), hash}}, exists ? 200 : 201));
    return true;
}

} // namespace tb
