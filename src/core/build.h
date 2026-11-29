// SPDX-License-Identifier: EUPL-1.2
#pragma once

#include "game.h"
#include "lock.h"

#include <QDateTime>
#include <QJsonObject>
#include <QList>
#include <QMap>
#include <QString>
#include <QStringList>
#include <atomic>
#include <functional>
#include <memory>
#include <optional>
#include <thread>

namespace tb {

class DataStore;
struct IgnoreRules;
struct Manifest;

// Kept builds (Version::keepBuild). The work dir of an archive-mode version
// stays in its work root between launches, as <workRoot>/<game>@<version>,
// next to these files:
//   <dir>.build.json    the record: what it was built from, when it was
//                       built and last launched
//   <dir>.manifest      its manifest, as for any work dir
//   <dir>.origin        which layer (or patch) each file came from, for a
//                       later incremental rebuild
//   <dir>.session.json  while a session uses it (crash recovery)
// The record sits beside the dir, not in it: the game never sees it, and a
// game's own manifest.json is left alone.
//
// A launch compares the record with the sources. A changed, added or
// removed layer or patch, or changed build settings (buildRecipe), mean a
// full rebuild in place. A missing source means the old build is used, with
// a warning. Sizes and mtimes are compared first; a source whose stamp
// differs counts as changed only if its hash differs too (or it has none
// yet). The data dirs stay the truth: changes are saved there as for a
// throwaway work dir, and saves another machine made are copied in before
// the game starts.

struct FileStamp {
    qint64 size = -1;    // -1: missing
    qint64 mtimeNs = 0;
    QString hash;        // archives: SHA-256 hex; other files: XXH3-128 hex; empty: not known yet
    bool missing() const { return size < 0; }
    bool sameStat(const FileStamp &o) const { return size == o.size && mtimeNs == o.mtimeNs; }
};

struct SourceStamp {
    QString kind;                    // archive, folder, patch
    QString path;                    // absolute
    bool missing = false;
    FileStamp file;                  // archive, patch
    QMap<QString, FileStamp> files;  // folder: the tracked files, by path in the folder
    QJsonObject toJson() const;
    static SourceStamp fromJson(const QJsonObject &o);
};

struct BuildRecord {
    QString dir;                     // the build dir (from the record's path, not stored)
    QString gameFolder, gameId, title, version;
    QString built, lastLaunch;       // ISO 8601; lastLaunch empty until the first launch
    bool complete = false;           // false while it is being built
    QString recipe;
    QList<SourceStamp> sources;      // layers in order, then patches
    QString storeStamp;              // DataStore::stamp() when last synced
    qint64 bytes = 0;                // of the files in it

    bool save(QString *err = nullptr) const;
    static std::optional<BuildRecord> load(const QString &dir, QString *err = nullptr);
    // lastLaunch, or built if it was never launched.
    QDateTime lastUsed() const;
};

inline QString buildRecordPath(const QString &dir) { return dir + QStringLiteral(".build.json"); }
QString keptBuildDir(const Game &g, const Version &v);

// Hash of the version's settings that shape the build: the layers (type,
// path, encoding, strip, into, include, exclude), the patches, the
// encoding, the limits, the external paths and the data dirs and rules.
QString buildRecipe(const Game &g, const Version &v);

// The sources as they are now (stat only; folder layers are walked for
// their tracked files). Hashes are carried over from `known` where the
// stamp is unchanged.
QList<SourceStamp> snapshotSources(const Game &g, const Version &v, const QList<SourceStamp> &known = {});
// The files a folder layer contributes and tracks, by path in the folder.
QStringList trackedFiles(const QString &folder, const Layer &l);

struct BuildCheck {
    bool keep = false;               // the version has keepBuild
    bool exists = false;             // a record and the dir
    bool complete = false;           // built to the end, manifest present
    std::optional<BuildRecord> record;
    QStringList missing;             // sources not found (absolute paths)
    QStringList changes;             // why it is out of date
    QStringList unsure;              // stamps differ, not hashed (hash = false)
    QList<SourceStamp> now;          // stamps to record, hashes confirmed
    bool reusable() const { return exists && complete && changes.isEmpty() && unsure.isEmpty(); }
    // Built and usable, even if out of date: what a missing source falls back to.
    bool usable() const { return exists && complete; }
};
using HashProgress = std::function<void(const QString &path, qint64 done, qint64 total)>;
// With `hash`, a source whose stamp changed is hashed to decide; without,
// it goes into `unsure` (stat only: for front ends and `build list`).
BuildCheck checkBuild(const Game &g, const Version &v, bool hash, const HashProgress &progress = {});

// The sources that a launch would miss and fall back to the kept build for:
// empty unless the version keeps its build, the build is usable and
// something is missing. Stat only, for a confirmation before a launch.
QStringList missingSourcesForLaunch(const Game &g, const Version &v);

// Before a kept build is reused with a store that changed: true if every
// path the build holds differently from its sources is in the store (or
// ignored), so applying the store brings it up to date. Paths the store no
// longer has (reverted or reset elsewhere) need the original back, which
// only a rebuild gives.
bool storeCoversBuild(const DataStore &store, const Manifest &m, const IgnoreRules &ignore, QStringList *uncovered);

// Held by the session that uses a build, and by whatever removes one. Local
// (in the runtime dir): a work root belongs to one machine.
std::unique_ptr<FileLock> lockBuild(const QString &dir, int timeoutMs, QString *err = nullptr);

// Writes <dir>.origin: "<layer index or p<patch index>>\t<path>" per line.
bool writeOrigin(const QString &dir, const QMap<QString, QString> &origin, QString *err);
// Its contents: path -> layer index or p<patch index>; nullopt if unreadable.
std::optional<QMap<QString, QString>> readOrigin(const QString &dir);

// SHA-256 of the archives whose stamps have no hash, in a thread at idle
// I/O priority while the game runs. Stopped (and its partial work dropped)
// if the game ends first.
class BackgroundHasher {
public:
    BackgroundHasher() = default;
    ~BackgroundHasher();
    void start(const QList<SourceStamp> &sources);
    // Stops and joins; returns the sources with the hashes found.
    QList<SourceStamp> finish(const QList<SourceStamp> &sources);
private:
    struct Job { int index; QString path; FileStamp stamp; QString hash; };
    QList<Job> m_jobs;
    std::thread m_thread;
    std::atomic<bool> m_stop{false};
};

// ---- listing and removal ----------------------------------------------

struct BuildInfo {
    BuildRecord record;
    QString root;
    // current, changed (sizes or mtimes differ: a launch hashes to decide),
    // outdated, sources-missing, incomplete, running, unsaved (a session
    // ended badly; the next launch saves it), not-kept (keepBuild is off),
    // moved (the version's work root changed), orphan (game or version not
    // found).
    QString status;
    QStringList notes;
    bool running = false;
    QJsonObject toJson() const;
};

// Work roots that may hold kept builds: the default and the configured
// one, and the workRoot of every version of `games`.
QStringList buildRoots(const QList<Game> &games);
QList<BuildInfo> listBuilds(const QStringList &roots);
// Removes a build (dir and sidecars). Refuses while it is in use, and,
// unless `force`, while it holds unsaved changes.
bool removeBuild(const QString &dir, const QString &root, bool force, QString *err);

struct PruneResult {
    QStringList removed;   // dirs
    QStringList kept;      // "dir: why" for builds that are due but could not go
    qint64 bytes = 0;
};
// Removes builds not launched for `days` (0: none). Never one in use,
// one with unsaved changes or `exceptDir`.
PruneResult pruneBuilds(const QStringList &roots, int days, const QString &exceptDir = QString(),
                        bool dryRun = false);

} // namespace tb
