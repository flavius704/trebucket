// SPDX-License-Identifier: EUPL-1.2
#pragma once

#include "game.h"
#include "players.h"

#include <QJsonObject>
#include <QList>
#include <QPair>
#include <QString>
#include <QStringList>
#include <optional>

namespace tb {

struct Placeholders {
    QString gamedir;
    QString root;
    QString data;     // empty in folder mode
    QString version;
    QString profile;  // the profile playing; empty without profiles
    bool archive = false;
    // Discs (discs.h): each one's image as a runner reads it, in order, and
    // the drives with the indexes of their discs, the one inserted first.
    QStringList discImages;
    QList<QPair<QString, QList<int>>> discDrives;
};

// Known names: gamedir, root, data, version, profile, and for discs:
//   disc      the image of the disc in the first drive at launch
//   discN     the image of disc N (1 = the first in the list)
//   discs     every image of the first drive, each in double quotes,
//             separated by spaces, the one in the drive first: for a
//             command line such as DOSBox's imgmount
//   disc_X, discs_X   the same for drive X
// Unknown names are left as is and reported; {data} in folder mode is
// reported via usedDataInFolderMode, a disc that is not there via problems.
QString expandPlaceholders(const QString &s, const Placeholders &ph, QStringList *unknown = nullptr,
                           bool *usedDataInFolderMode = nullptr, QStringList *problems = nullptr);

using EnvList = QList<QPair<QString, QString>>;

struct LaunchSpec {
    QStringList argv;
    QString workingDir;
    EnvList env;               // variables set on top of the launcher's env
    QList<QStringList> pre;
    QList<QStringList> post;
    Placeholders ph;
    // Wine
    QString winePrefix;
    QString wineBinary;        // resolved
    QString wineserver;        // resolved
    // The gamepad mapping (padmap.h), merged, when the version has one. The
    // env then keeps the real pad from the game unless it says passthrough.
    std::optional<QJsonObject> gamepad;
    // A split game's players' mappings, in the order they were given; a
    // player can have none. gamepad is then the first one there is. Without
    // players a split game plays as its player 1.
    QList<std::optional<QJsonObject>> playerMappings;
    QStringList errors;
    QStringList warnings;
};

// `root` is {root}: the work dir in archive mode, the source folder otherwise.
LaunchSpec buildLaunchSpec(const Game &g, const Version &v, const QString &root, const QList<Player> &players = {});

// A program name without '/' that is a runner on this machine (runners/<name>
// in the local settings) becomes its path; anything else is returned as is.
QString mapRunner(const QString &program);
// The runner name wine.binary refers to: "wine" when empty, the value when it
// has no '/', else empty (a path).
QString wineRunnerName(const QString &asWritten);
// wine.binary as written (empty = runner "wine"): a runner name, a wine
// executable (from PATH if no '/') or a wine/Proton build folder.
QString resolveWineBinary(const QString &asWritten);
QString wineserverFor(const QString &wineBinary);

// Why `v` cannot start on this machine because of a runner, or empty: Wine
// not found for a wine version; a program name without '/' (executable,
// pre/post) that is neither a runner nor on PATH, or a runner whose path is
// not an executable file. Paths into the game are not checked here.
QString runnerProblem(const Version &v);

// Full environment for a child: current environment + `changes`.
QStringList mergedEnvironment(const EnvList &changes);

} // namespace tb
