// SPDX-License-Identifier: EUPL-1.2
#pragma once

#include <QJsonObject>
#include <QList>
#include <QString>
#include <QStringList>
#include <optional>

namespace tb {

// Several people at one game. trebucket.json says what a game can do, the
// version's values over the game's:
//
//   isMultiplayer  false    (or absent) one player; any pad plays, as the
//                           profile in use, and pad assignments do not count
//                  "hotSeat" turns on the same buttons: played like false
//                  "split"  each player has their own input; launching asks
//                           who plays, or "alone" plays like false
//   maxPlayers     how many at once
//
// Whoever joins, saves, stats and the lock stay with the profile in use: the
// players of a session only decide whose pad does what. A player's pads are
// the ones on their profile (Profile::pads); while a session runs they are
// in its players file, which the `__padmap` helper reads again on SIGWINCH,
// so a pad can change hands mid-game (usePadFor()).
enum class PlayMode { Single, HotSeat, Split };

struct Multiplayer {
    PlayMode mode = PlayMode::Single;
    int maxPlayers = 1;
    bool split() const { return mode == PlayMode::Split; }
};
Multiplayer multiplayerOf(const QJsonObject &gameDoc, const QString &versionId);

struct Player {
    QString profile;       // id
    QString name;
    QStringList pads;      // PadDevice::key()
};

// The players `refs` (profile ids or names) make for this game; nullopt with
// why when one does not exist, repeats, or there are too many.
std::optional<QList<Player>> playersFor(const Multiplayer &m, const QStringList &refs, QString *err);

// The players file of a session (one per supervisor, in sessionsDir(), and
// not *.json: those are the sessions).
QString playersFilePath(qint64 supervisorPid);
bool writePlayers(const QString &file, const QList<Player> &players, QString *err = nullptr);
QList<Player> readPlayers(const QString &file);

// Makes pad `key` the profile's (assignPad(), empty `profile`: nobody's) and
// moves it in every running session of this machine. Returns why not, or
// empty.
QString usePadFor(const QString &key, const QString &profile);

// True while `pid` is still a `__padmap` helper.
bool isPadHelper(qint64 pid);

} // namespace tb
