// SPDX-License-Identifier: EUPL-1.2
#pragma once

#include <QJsonObject>
#include <QList>
#include <QMap>
#include <QString>
#include <QStringList>
#include <optional>

// Shared libraries: files many games use (a DirectDraw wrapper, a Glide
// emulator, a runtime), kept once and taken into a version as a layer
// ({"lib": name, "version": v} in source.layers). Each version of a library
// is a folder libs/<name>/<version>/ holding
//   lib.json         the manifest: name, version, description, licence, url,
//                    wine.dllOverrides and wine.registry (.reg file names),
//                    and for an emulator gamepad (padmap.h), saveStates,
//                    pauseKeys and pause (savestates.h)
//   *.reg            the registry files the manifest names
//   files/           what the layer contributes to the work dir
//   provenance.json  where it came from (the projectile that installed it)
// Libraries bundled with trebucket (share/trebucket/libs) are looked up
// before the ones in the config dir, and cannot be removed.
namespace tb {

class Game;
struct Version;

QString libsDir();          // configDir()/libs
QString builtinLibsDir();   // share/trebucket/libs next to the program; "" if there is none

// ^[a-z0-9][a-z0-9._+-]{0,63}$
bool validLibName(const QString &name);
// ^[0-9A-Za-z][0-9A-Za-z._+-]{0,63}$
bool validLibVersion(const QString &version);
// Numeric parts compare as numbers, the rest as text: 1.10 > 1.9 > 1.9b.
int compareLibVersions(const QString &a, const QString &b);
// What is wrong with one WINEDLLOVERRIDES entry ("ddraw=n,b",
// "d3d9,d3d11=n"); "" if nothing is.
QString dllOverrideError(const QString &entry);

struct LibInfo {
    QString name, version, description, licence, url;
    QString dir;                 // libs/<name>/<version>
    bool builtin = false;
    QStringList dllOverrides;
    QStringList registry;        // absolute paths, in manifest order
    QJsonObject manifest;        // lib.json as it is
    QJsonObject provenance;      // provenance.json; empty if there is none
    QString filesDir() const { return dir + QStringLiteral("/files"); }
};

// One installed version, checked: a manifest that names it, overrides and
// registry files that are valid and present.
std::optional<LibInfo> readLib(const QString &dir, QString *err);
// Every version found, by name, newest first; a version both bundled and
// in the config dir is listed once, as the bundled one. Broken ones go to
// *warnings.
QList<LibInfo> installedLibs(QStringList *warnings = nullptr);
// `version` empty: the newest installed.
std::optional<LibInfo> findLib(const QString &name, const QString &version, QString *err);

// What identifies a version's content: the manifest, the registry files and
// files/, hashed (sha256:...). Equal keys = the same library.
QString libKey(const QJsonObject &manifest, const QMap<QString, QByteArray> &registry,
               const QMap<QString, QByteArray> &files);
std::optional<QString> installedLibKey(const LibInfo &l, QString *err);

// A folder about to become a library: lib.json and the .reg files it names
// at its top, everything else goes to files/. Nothing written.
struct LibStage {
    QString from;
    QString name, version;
    QJsonObject manifest;                // as it will be installed (with the name)
    QStringList dllOverrides, registryNames;
    QMap<QString, QByteArray> registry;  // name -> sha256 hex
    QMap<QString, QByteArray> files;     // path under files/ -> sha256 hex
    qint64 bytes = 0;
    QString contentHash;                 // of files/, as a layer's contentHash
    QString key;                         // libKey()
};
std::optional<LibStage> stageLib(const QString &from, const QString &name, QString *err);
// The person's view of it: manifest, overrides, every registry line, every
// file with its hash. Untrusted text is made safe for a terminal.
QString libStageText(const LibStage &s);
// A .reg file's non-blank lines (UTF-16 decoded), safe for a terminal.
QStringList libRegistryLines(const QString &path);
// name, version, description, licence, url, builtin, dir, dllOverrides,
// registry (file names) and provenance (when there is one).
QJsonObject libJson(const LibInfo &l);
// `trebucket lib show`: manifest, overrides, registry text, provenance, the
// versions that take it (users, as from libUsers) and the other installed
// versions.
QString libShowText(const LibInfo &l, const QStringList &users, const QStringList &others);

// Copies the stage into libsDir()/<name>/<version>, replacing what is there
// (in one rename), with `provenance` as provenance.json.
bool installLib(const LibStage &s, const QJsonObject &provenance, QString *err);
// Config-dir libraries only.
bool removeLib(const QString &name, const QString &version, QString *err);

// The libraries a version's layers take, in layer order (nullopt entries
// skipped: validate reports those).
QList<LibInfo> versionLibs(const Version &v);
// The version's WINEDLLOVERRIDES entries with its libraries' in front: a DLL
// the version names itself is dropped from the libraries' entries, and of
// two libraries the later layer wins.
QStringList mergedDllOverrides(const Version &v);
// The libraries' registry files (absolute), in layer order: imported before
// the version's own.
QStringList libRegistryFiles(const Version &v);

// Games (id:version) whose layers take this library version, explicitly or
// as the newest.
QStringList libUsers(const QList<Game> &games, const QString &name, const QString &version);

} // namespace tb
