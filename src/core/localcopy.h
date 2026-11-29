// SPDX-License-Identifier: EUPL-1.2
#pragma once

#include <QJsonObject>
#include <QList>
#include <QString>
#include <QStringList>

namespace tb {

class Game;

// Offline play. With a config dir set by the pointer (a share, a NAS), a
// copy is kept in localCopyDir() (util.h):
//   config/              trebucket.conf, library.json, profiles.json
//   games/<name>-<hash>/ per library game: game/<path in its folder> for
//                        trebucket.json, the stats, the cover and the data
//                        dirs of the versions kept-built on this machine
//                        (every profile's), ext/<absolute path> for data
//                        dirs outside the folder
//   base/                what merged files (stats, deleted.txt, the
//                        library) were at the last sync
//   state.json           each copied file as last synced, and the conflicts
// While the config dir cannot be reached, configDir() is config/ here; a
// game folder that cannot be reached is read from here (Game::offline) and
// its kept builds still launch, saving to the copied data dirs.
//
// sync() brings both sides together, file by file, against the state of
// the last sync: a side that changed wins; when both changed, play time and
// the library are merged, anything else keeps the share's version and the
// local one is saved next to it as a conflict copy (conflicts()) for the
// user to pick. Logs and screenshots written offline are moved over.
struct SyncConflict {
    QString file;     // the shared file, which kept its own version
    QString copy;     // the local version, saved as a conflict copy
    QString game;     // game folder, empty for the config
    QString when;     // ISO 8601
    QJsonObject toJson() const;
};

struct SyncReport {
    bool enabled = false;        // localCopyEnabled()
    bool configOnline = false;
    QStringList offlineGames;    // folders that could not be reached
    int pulled = 0;              // copied from the share
    int pushed = 0;              // copied to the share
    int merged = 0;
    int removed = 0;             // deleted on one side as on the other
    QList<SyncConflict> conflicts;  // new ones
    QStringList errors;
    QStringList skipped;         // "folder: why" (e.g. a game running here)
    bool changedShare() const { return pushed > 0 || merged > 0; }
    QJsonObject toJson() const;
    QString summary() const;
};

namespace LocalCopy {

enum class Scope {
    Light,  // config, each game's trebucket.json and stats
    Full    // also covers, kept builds' data dirs, offline logs and screenshots
};

SyncReport sync(Scope scope);
// One game, full (the supervisor, before and after a session: it holds the
// game's lock already, so its data dirs are not skipped as in use).
SyncReport syncGame(const Game &g);

QList<SyncConflict> conflicts();
// useLocal: the conflict copy replaces the shared file; else it is dropped.
bool resolve(int index, bool useLocal, QString *err = nullptr);

// Drops the copy of the config folder (it was switched).
void forgetConfig();

// The local copy of a game: whether it holds changes not yet on the share.
bool hasLocalChanges(const QString &gameFolder);

} // namespace LocalCopy

} // namespace tb
