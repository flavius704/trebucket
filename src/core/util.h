// SPDX-License-Identifier: EUPL-1.2
#pragma once

#include <QByteArray>
#include <QJsonDocument>
#include <QJsonObject>
#include <QList>
#include <QPair>
#include <QString>
#include <QStringList>
#include <optional>

namespace tb {

// XDG base directories (environment honoured, defaults per the spec).
QString xdgConfigHome();
QString xdgCacheHome();
QString xdgDataHome();
QString runtimeDir();           // $XDG_RUNTIME_DIR/trebucket (fallback: cache)
// Where trebucket keeps its config. defaultConfigDir() always holds this
// machine's own settings (runners, MCP key, work root) and may point
// elsewhere for the rest (settings.h); configDir() is where the library and
// the portable settings are: $TREBUCKET_CONFIG_DIR if set, else the
// config/dir pointer in the default dir's trebucket.conf, else the
// default dir.
QString defaultConfigDir();     // $XDG_CONFIG_HOME/trebucket
QString configDir();
// The config dir as set (env, pointer or default), whether it can be
// reached or not. configDir() is that, except while offline.
QString configDirTarget();

// Offline use (localcopy.h). With a config dir set by the pointer, a copy
// of it and of each library game's files is kept in localCopyDir(). While
// the config dir cannot be reached and that copy exists, configDir() is
// localCopyDir()/config.
QString localCopyDir();         // defaultConfigDir()/local_copy
bool localCopyEnabled();        // the config dir comes from the pointer
bool configDirOffline();
// Files that show a config dir is really there (not an empty mount point).
const QStringList &configMarkers();

// Whether `dir` can be reached and holds one of `markers` (if any): stat()s
// in a thread, given up after timeoutMs, since a dead network mount can
// block for minutes. Results are cached for a few seconds. probeDirs()
// checks several at once.
bool dirReachable(const QString &dir, const QStringList &markers = {}, int timeoutMs = 3000);
void probeDirs(const QList<QPair<QString, QStringList>> &dirs, int timeoutMs = 3000);
void forgetReachability();

// A game folder's place in the local copy, and where a path under (or used
// by) it is kept there: <game dir>/game/<path in the folder>, or
// <game dir>/ext/<absolute path> for one outside it.
QString localCopyGameDir(const QString &gameFolder);
QString mirrorPath(const QString &gameFolder, const QString &path);
// Game folders that cannot be reached and are used from the local copy
// (Game::load sets it): offlinePath() maps their paths into the copy.
void setFolderOffline(const QString &gameFolder, bool offline);
bool folderOffline(const QString &gameFolder);
QString offlinePath(const QString &gameFolder, const QString &path);
QString defaultWorkRoot();      // $XDG_CACHE_HOME/trebucket/run
QString winePrefixRoot();       // $XDG_DATA_HOME/trebucket/wine

QString expandTilde(const QString &path);
// Resolves `path` against `base` unless it is absolute; result is cleaned.
QString resolvePath(const QString &base, const QString &path);
// Lexical containment check on cleaned absolute paths.
bool isInside(const QString &path, const QString &root, bool allowEqual = true);
QString relativeTo(const QString &path, const QString &root);

bool mkpath(const QString &path, QString *err = nullptr);
// Makes a file readable only by its owner (0600), and leaves it alone when it
// already is: a chmod to the same mode still writes the inode (its ctime),
// which keeps an idle disk from spinning down.
void keepOwnerOnly(const QString &path);

// fsync + close: false (errno set) when the data did not reach the disk. A
// filesystem that has no fsync is no error.
bool syncAndClose(int fd);

// temp file in the same directory + fsync + rename.
bool atomicWrite(const QString &path, const QByteArray &data, QString *err = nullptr, unsigned newFileMode = 0644);
std::optional<QJsonObject> readJsonObject(const QString &path, QString *err = nullptr);
QByteArray toJson(const QJsonObject &obj);
QByteArray toJson(const QJsonValue &v, bool compact = false);

// Recursive delete that never follows symlinks, stays on one file system and
// refuses anything outside `mustBeUnder` (if non-empty).
bool removeTree(const QString &path, const QString &mustBeUnder, QString *err = nullptr);
// Rename-based "move aside" used by reset operations: <dir>.bak-<date>.
std::optional<QString> moveAside(const QString &dir, QString *err = nullptr);

QString slugify(const QString &title);
QString nowIso();
QString timestampForFile();     // yyyyMMdd-HHmmss
QString formatDuration(qint64 seconds);

// Byte-exact path encoding for POSIX calls.
inline QByteArray enc(const QString &s) { return s.toUtf8(); }
inline QString dec(const char *s) { return QString::fromUtf8(s); }

// Looks up an executable name in PATH (names containing '/' are checked as is).
QString findExecutable(const QString &name);

} // namespace tb
