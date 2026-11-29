// SPDX-License-Identifier: EUPL-1.2
#pragma once

#include <QJsonObject>
#include <QList>
#include <QMap>
#include <QPair>
#include <QString>
#include <QStringList>
#include <optional>

namespace tb {

constexpr const char *kGameFile = "trebucket.json";
constexpr const char *kStatsFile = "stats.json";
constexpr const char *kLockFile = ".trebucket.lock";

struct DataRule {
    QStringList paths;
    QString dir;   // as written (relative to the game folder or absolute)
};

struct External {
    QString path;    // inside the work dir
    QString target;  // as written; placeholders allowed
};

struct WineOptions {
    QString binary;            // as written; empty = "wine" from PATH
    QString prefix;            // "game" (default), "version", or a path
    QString arch;              // win64 (default) / win32
    QJsonObject drives;        // letter -> {path, type}
    QStringList registry;
    QStringList saveDirs;
    QStringList dllOverrides;
    QString debug;             // empty = fixme-all
    bool waitWineserver = true;
    // What the game changes in the registry is saved (registry.h): off
    // (default), all (everything but Wine's own noise) or listed
    // (registryKeys); registryIgnore is never captured.
    QString registryCapture;
    QStringList registryKeys;
    QStringList registryIgnore;
    bool capturesRegistry() const { return registryCapture == QLatin1String("all") || registryCapture == QLatin1String("listed"); }
};

// Which processes a session waits for, besides the launched ones and what
// they start. Patterns are globs on a process's executable path, its
// argv[0] (backslashes read as /) or its name.
struct ProcessOptions {
    // Waited for after the launched tree has exited (launchers that hand the
    // game to something already running): processes of the same user started
    // since the launch. Searched for waitForSeconds, waited for while found.
    QStringList waitFor;
    int waitForSeconds = 30;
    // Descendants that don't keep the session open; stopped (SIGTERM) when
    // only they are left.
    QStringList ignore;
    // Typed (core/quitkeys.h) when the session is asked to stop, before
    // SIGTERM, which is sent quitSeconds later if the game is still there.
    QStringList quitKeys;
    int quitSeconds = 10;
};

// One part of a work dir (archive mode). Layers are applied in order, each
// over the ones below: files replace files, directories merge. Above the
// first layer, a path matches an existing one regardless of case (Windows
// patches rarely agree with the game on case: Data/ vs DATA/), and the
// existing spelling is kept.
struct Layer {
    QString type;              // archive / folder / lib
    QString path;              // as written; empty for a library
    // A shared library (libs.h): {"lib": name, "version": v}. Its files/
    // folder is the layer; no version = the newest installed.
    QString lib, libVersion;
    QString sha256;            // archive only
    QString contentHash;       // of the files it contributes (folderContentHash)
    QString encoding;          // ZIP names without the UTF-8 flag; default CP437
    int strip = 0;             // leading path components dropped
    QString into;              // subfolder of the work dir to put it in
    QStringList include;       // globs on the stripped path; empty = everything
    QStringList exclude;
    // Folder layers of a kept build: globs (on the stripped path) of the
    // files whose change means a rebuild; empty = every file the layer
    // contributes.
    QStringList track;
    // A file unpacked by an outside program instead of libarchive: the
    // command, {in} the file and {out} an empty folder it fills (as written;
    // see layerExtractor() for the one set per file extension).
    QStringList extractor;

    bool isArchive() const { return type == QLatin1String("archive"); }
    bool isLib() const { return !lib.isEmpty(); }
    static Layer fromJson(const QJsonObject &o);
};

// A patch applied to the work dir after the layers (archive mode): a .bps
// patch, or a unified diff / git diff (binary hunks included), see patch.h.
struct PatchRef {
    QString path;              // as written
    int strip = 1;             // like patch -p
    QString file;              // .bps: the work-dir file it patches
    QStringList skip;          // RTPatch: work-dir files left alone
    static PatchRef fromJson(const QJsonValue &v);
};

// A CD or DVD in a drive (discs.h): an image (.iso, .cue with its files,
// .mds with its .mdf), in the game folder or packed in an archive there.
struct DiscRef {
    QString image;             // as written: in the game folder, or a path inside `archive`
    QString label;             // its name in menus; empty: the image's base name (discName())
    QString archive;           // as written; empty = not packed
    QString encoding;          // ZIP names without the UTF-8 flag; default CP437
    QString drive;             // lower case letter, default "d"
    bool inserted = false;     // in the drive at launch (default: the drive's first disc)
    static DiscRef fromJson(const QJsonObject &o);
};

struct Version {
    QString id;
    QString label;
    QString runner;            // native / wine / dosbox-x / custom
    QString executable;
    QStringList arguments;
    QString workingDir;        // default {root}
    QList<QPair<QString, QString>> env;
    QString sourceType;        // folder / archive / layers
    QString sourcePath;        // as written (layers: the first layer's)
    QString sourceSha256;
    // Archive mode: what the work dir is built from. One layer for "archive",
    // source.layers for "layers", empty for "folder".
    QList<Layer> layers;
    QString encoding;          // ZIP name charset, default CP437
    QList<PatchRef> patches;   // applied in order after the layers
    bool readOnlyArchive = false;
    qint64 maxSize = 0;
    qint64 maxFiles = 0;
    QList<QStringList> pre;
    QList<QStringList> post;
    QString data;              // as written; default data/<id>
    QList<DataRule> dataRules;
    QStringList exclude;
    QList<External> external;
    bool checkpoints = true;
    // Archive mode: folders (globs per path component, anchored at the work
    // dir, ** = any depth) that live checkpoints watch; empty = all of it.
    QStringList checkpointWatch;
    ProcessOptions processes;
    QString workRoot;
    bool verifyBeforeLaunch = false;
    // Archive mode: keep the work dir between launches (build.h) and rebuild
    // it only when a source changes. Absent = false.
    bool keepBuild = false;
    // Archive mode: where the game's HOME files go (homeDir in the work dir,
    // so they are saved like the game's own): off (default), xdg
    // (XDG_CONFIG/DATA/STATE_HOME there, HOME stays) or full (HOME there
    // too). homeLinks: paths relative to the real HOME linked into it.
    QString home;
    QStringList homeLinks;
    static constexpr const char *kHomeDir = ".trebucket-home";
    bool redirectsHome() const { return isArchive() && (home == QLatin1String("xdg") || home == QLatin1String("full")); }
    WineOptions wine;
    // Discs in drives, in order. The cache (discs.h) of what was taken out
    // of them stays between launches unless keepDataTrackCache is false.
    QList<DiscRef> discs;
    bool keepDataTrackCache = true;
    // saveStates, pauseKeys and pause as written (savestates.h); the
    // libraries' come under them.
    QJsonObject stateControls;

    // Archive mode: the game runs in a throwaway work dir built from
    // `layers`, and changes are saved to the data dirs. True for "archive"
    // and "layers".
    bool isArchive() const { return sourceType == QLatin1String("archive") || isLayered(); }
    bool isLayered() const { return sourceType == QLatin1String("layers"); }
    bool isWine() const { return runner == QLatin1String("wine"); }
    QString displayName() const { return label.isEmpty() ? id : label; }

    static Version fromJson(const QJsonObject &o);
};

// An entry of `links`. A url without a scheme is a file: inside `archive`
// when that is set (extracted on demand), else in the game folder.
struct Link {
    QString title;
    QString url;
    QString archive;           // as written; empty = not packed
    QString encoding;          // ZIP names without the UTF-8 flag; default CP437
    bool isFile() const;
    static Link fromJson(const QJsonObject &o);
};

struct VersionStats {
    qint64 playSeconds = 0;
    QString lastPlayed;  // ISO 8601
    int launches = 0;
};

struct Stats {
    QMap<QString, VersionStats> versions;
    qint64 totalSeconds() const;
    QString lastPlayed() const;  // max over versions
    // Of the profile in use (profiles.h), or of `profile`.
    static Stats load(const QString &gameFolder);
    static Stats load(const QString &gameFolder, const QString &profile);
    bool save(const QString &gameFolder, const QString &profile, QString *err = nullptr) const;
    QJsonObject toJson() const;
};

class Game {
public:
    QString folder;        // absolute, cleaned
    QJsonObject doc;       // the parsed trebucket.json
    bool missing = false;  // folder or trebucket.json missing
    // The folder cannot be reached and the game is read from the local copy
    // (localcopy.h); its data dirs, logs, stats and locks are there too.
    bool offline = false;
    QString loadError;     // JSON could not be read, or is newer than this build
    int fileSchema = 0;    // "schema" as written; doc is migrated to the current one
    Stats stats;

    static Game load(const QString &folder);
    bool save(QString *err = nullptr);  // atomic write of doc
    QString filePath() const;

    QString id() const;
    QString title() const;
    QString str(const char *key) const;
    QList<Version> versions() const;
    std::optional<Version> version(const QString &id) const;
    QString defaultVersionId() const;
    std::optional<Version> defaultVersion() const;

    // Absolute paths.
    QString sourcePath(const Version &v) const;
    QString layerPath(const Layer &l) const;
    QString patchPath(const PatchRef &p) const;
    QList<Link> links() const;
    // Data dirs are per profile (profiles.h): without an explicit one, of
    // the profile in use. An empty profile is the layout without profiles.
    QString dataDir(const Version &v) const;               // default data dir
    QString dataDir(const Version &v, const QString &profile) const;
    QStringList dataDirs(const Version &v) const;          // default + rule dirs, unique
    QStringList dataDirs(const Version &v, const QString &profile) const;
    QString resolveDir(const QString &asWritten) const;
    // Other versions that use `dir` (absolute) as a data dir.
    QStringList versionsUsingDataDir(const QString &dir, const QString &exceptVersion = QString()) const;
    QStringList versionsUsingDataDir(const QString &dir, const QString &exceptVersion, const QString &profile) const;
    QString winePrefix(const Version &v) const;
    QString logsDir() const;
    QString coverDir() const;        // coverDir, default Cover/
    // screenshotsDir, default Screenshots/; per profile: {profile} in it,
    // else the profile's copy of a data dir it is in, else <dir>/<profile>.
    QString screenshotsDir() const;
    QString screenshotsDir(const QString &profile) const;
    QString wineSavesDir() const;  // folder-mode Wine saveDirs

    // Summary used by list/show and the table.
    QString runnerSummary() const;
    QString sourceSummary() const;
};

QString defaultDataDirFor(const QString &versionId);

} // namespace tb
