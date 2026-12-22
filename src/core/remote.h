// SPDX-License-Identifier: EUPL-1.2
#pragma once

#include <QJsonArray>
#include <QJsonObject>
#include <QList>
#include <QMap>
#include <QString>
#include <QStringList>
#include <functional>
#include <optional>

namespace tb {

class Game;
struct Version;

// Remote games ("self-hosted Steam at home"): a machine points at another
// one's `trebucket serve` (serve/serve.h) and plays games from its library.
// The parts here need no network: what the server offers (the file set of a
// version, the doc with its paths rewritten, the data dirs), and what the
// client keeps (remote.json, the mirror folders). The HTTP client is
// remote/client.h.
//
// A remote game is a mirror folder on this machine, an ordinary game folder:
//   trebucket.json         the server's, its paths rewritten (remoteMirrorPath)
//                          and keepBuild on for archive-mode versions
//   Cover/                 the server's cover
//   <the sources>          downloaded when a version is first played, at the
//                          paths trebucket.json names (.ext/<server path> for
//                          those outside the server's game folder)
//   data/, logs/, stats…   as for any game, this machine's
//   .trebucket-remote/     mirror.json (the server, what was downloaded),
//                          saves/ (the save sync's state per local profile),
//                          pending/ (what could not be sent yet), conflicts/
// Mirror folders are listed in remote.json, not library.json: they belong to
// this machine, and Library::load adds them.

// Whether `id` may name a game in a request or a server's answer: one path
// segment, not an option, not hidden, without control characters. Spaces and
// the like are fine (a game's id can be its folder's name).
bool validGameRef(const QString &id);

// ---- the server side ----------------------------------------------------------

struct RemoteFile {
    QString path;      // in the mirror: relative, ".ext/<absolute>" for one outside the game folder
    QString abs;       // on the server (never sent)
    QString kind;      // layer, patch, registry, folder (folder mode), cover
    qint64 size = 0;
    qint64 mtime = 0;  // ms since the epoch
    QString sha256;    // archives that declare one
    bool exec = false; // executable (a mode bit is all that is kept)
    bool sameAs(const RemoteFile &o) const
    {
        return size == o.size && mtime == o.mtime && sha256 == o.sha256 && exec == o.exec;
    }
    QJsonObject toJson() const;
    static RemoteFile fromJson(const QJsonObject &o);
};

// Where `abs` (a path the server's game uses) goes in a mirror folder.
QString remoteMirrorPath(const QString &gameFolder, const QString &abs);
// A path a server sent: relative, clean, no "..", not empty.
bool validRemotePath(const QString &rel);
// No symlink on the way from `root` to root/rel (as far as it exists).
bool noSymlinkBelow(const QString &root, const QString &rel);

// What a client downloads to play a version: archive mode, its layers (an
// archive, or the files a folder layer contributes), patches and registry
// files; folder mode, every file of the source folder except trebucket's
// own (trebucket.json, logs, covers, screenshots, stats, locks).
QList<RemoteFile> remoteVersionFiles(const Game &g, const Version &v, QString *err = nullptr);
QList<RemoteFile> remoteCoverFiles(const Game &g);
// trebucket.json with the paths of the sources, patches, registry files and
// data dirs rewritten by remoteMirrorPath; covers, screenshots, work roots
// and file links left to the client.
QJsonObject remoteMirrorDocument(const Game &g);

// The files of a profile's data dirs (Game::dataDirs), each with its
// XXH3-128 hash; `dir` is the index into dataDirs. Regular files only.
struct RemoteDataFile {
    int dir = 0;
    QString path;      // in the data dir
    qint64 size = 0;
    qint64 mtime = 0;  // ms
    QString hash;
    QJsonObject toJson() const;
    static RemoteDataFile fromJson(const QJsonObject &o);
};
// Every regular file in the data dirs. nullopt when one of them cannot be
// read: the sync takes a file that is not listed as deleted. (A data dir that
// does not exist has no files.)
std::optional<QList<RemoteDataFile>> remoteDataFiles(const QStringList &dirs, QString *err);
// XXH3-128 of a file, remembered by path, size and mtime while the process runs.
QString cachedFileHash(const QString &path);

// ---- the client side ----------------------------------------------------------

// A local profile's sign-in (the one without profiles is "").
struct RemoteSignIn {
    QString profile;     // the server profile; empty when signed in with the key
    QString name;        // its display name
    QString token;       // a sign-in token, or the serve key
    bool key = false;    // `token` is the server's key
    bool admin = false;
    QString when;        // ISO 8601
    QJsonObject toJson() const;
    static RemoteSignIn fromJson(const QJsonObject &o);
};

struct RemoteGame {
    QString id;          // the server's
    QString folder;      // the mirror
};

// defaultConfigDir()/remote.json (0600: it holds sign-in tokens). This
// machine's, never in a config folder set elsewhere, and not copied when
// that is switched:
//   {"url": "https://…", "dir": "<mirror root>", "keepSources": true,
//    "syncSaves": true, "signIns": {"<local profile>": {…}},
//    "games": [{"id": …, "folder": …}]}
struct RemoteConfig {
    QString url;
    QString dir;                 // empty: $XDG_DATA_HOME/trebucket/remote
    bool keepSources = true;     // keep downloaded sources after building
    bool syncSaves = true;       // archive-mode data dirs go both ways
    QMap<QString, RemoteSignIn> signIns;
    QList<RemoteGame> games;

    static QString path();
    static RemoteConfig load(QString *err = nullptr);
    // Read-modify-write under the file's lock; `fn` returns false to abort.
    static bool modify(const std::function<bool(RemoteConfig &, QString *)> &fn, QString *err = nullptr);
    bool save(QString *err = nullptr) const;

    QString mirrorRoot() const;
    // A server's mirror folders: <root>/<host[-port]>/<id>.
    QString mirrorFolder(const QString &id) const;
    const RemoteSignIn *signIn(const QString &localProfile) const;
    const RemoteGame *game(const QString &idOrFolder) const;
    QJsonObject toJson(bool withTokens = false) const;
};

// The mirror folders remote.json lists (Library::load adds them).
QStringList remoteLibraryFolders();

constexpr const char *kRemoteDir = ".trebucket-remote";

// <mirror>/.trebucket-remote/mirror.json.
struct RemoteMirror {
    QString folder;
    QString url;               // the server
    QString id;                // the game's id there
    QString added, updated;    // ISO 8601
    QString docHash;           // of the server's mirror doc as last applied
    QJsonObject serverDoc;     // that doc
    QMap<QString, RemoteFile> cover;
    // Versions downloaded here: what each file was when it was fetched.
    QMap<QString, QMap<QString, RemoteFile>> versions;
    QStringList dropped;       // versions whose sources were deleted after building (keepSources off)
    bool folderMode(const QString &version) const;

    static QString path(const QString &folder);
    static std::optional<RemoteMirror> load(const QString &folder, QString *err = nullptr);
    bool save(QString *err = nullptr) const;
    QJsonObject toJson() const;
};
bool isRemoteMirror(const QString &folder);

// The server's mirror doc made into this machine's trebucket.json: `id` set,
// archive-mode versions keep their build, and work roots, cover and
// screenshot dirs, Wine prefix paths and file links dropped.
QJsonObject remoteLocalDocument(const QJsonObject &serverDoc, const QString &localId);
QString remoteDocHash(const QJsonObject &doc);

// Save sync state, per mirror and local profile ("_" without one).
QString remoteSavesStateFile(const QString &folder, const QString &localProfile);
QString remotePendingFile(const QString &folder, const QString &localProfile);
// Something queued for a server (any remote game, any profile).
bool remoteHasPending();
QString remoteConflictsDir(const QString &folder);

} // namespace tb
