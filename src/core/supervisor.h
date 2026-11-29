// SPDX-License-Identifier: EUPL-1.2
#pragma once

#include "game.h"

#include <QJsonObject>
#include <QList>
#include <QString>
#include <QStringList>
#include <optional>

namespace tb {

// A running session, as registered in $XDG_RUNTIME_DIR/trebucket/sessions/
// <pid>.json by its supervisor. The GUI watches that dir; `running` lists it.
struct SessionInfo {
    qint64 pid = 0;
    QString gameFolder;
    QString gameId;
    QString title;
    QString version;
    QString profile;    // profiles.h; empty without profiles
    QString state;      // preparing, running, saving
    QString started;    // ISO 8601
    QString log;
    qint64 padHelper = 0;   // the gamepad mapping's helper (pad/helper.h), 0 without one
    bool quitKeys = false;  // a stop types processes.quitKeys first, to the focused window
    QString playersFile;    // who plays a split game (core/players.h), empty when one does
    QJsonObject discs;      // the version's discs, for changing them (discs.h sessionDiscsInfo); empty without
    // saveStates, pauseKeys and pause, the libraries' merged in (savestates.h
    // stateControls); empty without. `root`: the game's tree, which
    // saveStates.files is relative to.
    QJsonObject controls;
    QString root;
    QJsonObject toJson() const;
    static SessionInfo fromJson(const QJsonObject &o);
};

QString sessionsDir();
// Registered sessions whose supervisor is alive and holds the game lock.
// Stale entries are removed.
QList<SessionInfo> runningSessions();

// Call first thing in main() for "__supervise", before any thread exists:
// blocks SIGCHLD/SIGTERM/SIGINT/SIGHUP (read via signalfd) and ignores
// SIGPIPE.
void prepareSupervisorProcess();

// Runs one session of `versionId` (empty = default version) and returns the
// process exit code (0 ok, 1 error, 3 not found, 4 locked). Progress is
// written to `eventFd` as JSON lines:
//   {"event":"status","message":…}
//   {"event":"progress","phase":"extract","done":N,"total":N}
//   {"event":"running","pid":N,"log":…}
//   {"event":"checkpoint","changed":N,"new":N,"deleted":N}
//   {"event":"warning","message":…}
//   {"event":"error","code":…,"message":…}
//   {"event":"ended", …report…}   (always last, also after errors)
// With `buildOnly` (a version with keepBuild), (re)builds the kept build
// and returns without starting the game; "ended" then has "built".
// `players`: the profiles at a split game (core/players.h); empty is one
// player, on every pad. `network`: `launch --network=on|off`, nullopt when
// not given (core/gamenetwork.h).
int runSupervisor(const QString &gameFolder, const QString &versionId, int eventFd = 1, bool buildOnly = false,
                  bool update = false, const QStringList &players = {}, std::optional<bool> network = {});

// Recovers work dirs left by a crashed session of this game (saves their
// changes, then deletes them). Must be called with the run lock held.
// Returns false if a work dir could not be saved (it is then kept).
bool recoverWorkDirs(const Game &g, QStringList *log, QStringList *warnings, QString *err);

// Work roots that may hold this game's work dirs.
QStringList workRootsFor(const Game &g);
QString workRootFor(const Game &g, const Version &v);

// Log files of a version (or all versions if empty), newest first.
QStringList logFiles(const Game &g, const QString &versionId = QString());

} // namespace tb
