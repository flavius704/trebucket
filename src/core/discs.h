// SPDX-License-Identifier: EUPL-1.2
#pragma once

#include "disc.h"
#include "game.h"
#include "supervisor.h"

#include <QList>
#include <QPair>
#include <QString>
#include <QStringList>
#include <functional>

// A version's discs (Version::discs) as runners get them. Wine sees a drive
// letter of type cdrom holding the files of the inserted disc's data track,
// taken out of the image into the cache, with the disc's label and serial
// number. DOSBox-X and the rest get the image files through placeholders
// ({disc}, {discs}, {discN}); a packed image is taken out of its archive
// into the cache first.
//
// The cache is never in the work dir, so nothing in it is saved or tracked:
// archive mode keeps it beside the build in the work root
// (<game>@<version>.discs), folder mode in disc-cache/<version> of the game
// folder. It stays between launches unless keepDataTrackCache is false, and
// goes when the kept build is removed.
namespace tb {

QString discCacheRoot(const Game &g, const Version &v);

struct DiscSlot {
    int index = 0;            // in v.discs
    QString drive;            // lower case letter
    QString dir;              // the disc's dir in the cache
    QString image;            // what a runner reads: the image in the game folder, or the one taken out of the archive
    QString files;            // the data track's files (Wine): dir/files
    bool packed = false;
};
// Paths only; nothing is read.
QList<DiscSlot> discSlots(const Game &g, const Version &v);

// The drives in the order they first appear, each with the indexes of its
// discs: the one in the drive at launch first, the rest in order.
QList<QPair<QString, QList<int>>> discDrives(const Version &v);

struct DiscPrepareContext {
    bool files = false;       // take the data tracks' files out (Wine)
    std::function<void(const QString &)> status;
    std::function<void(const QString &)> log;
};

// Fills the cache for every disc: what is missing, or stale because the
// image (or its archive) changed. A disc whose source cannot be reached
// (an offline game) is played from the cache if it holds what is needed.
bool prepareDiscs(const Game &g, const Version &v, const DiscPrepareContext &ctx, QStringList *warnings,
                  QString *err);

// Deletes the version's cache (nothing to do if there is none).
bool dropDiscCache(const Game &g, const Version &v, QString *err);

// .trebucket-cd: what trbcda.dll, the CD audio driver trebucket puts in
// Wine prefixes (src/wine/trbcda.c), reads from the root of the drive to
// play the disc's audio tracks. One line per track, with the Unix path of
// the file its sectors are in:
//   trebucket-cd 1
//   leadout <lba>
//   track <n> audio|data <lba> <sectors> <sector size> <offset> <path>
// nullopt with *why when a path cannot be written there (a newline or a
// backslash in it).
constexpr const char *kCdDescriptor = ".trebucket-cd";
std::optional<QByteArray> cdDescriptor(const DiscToc &toc, QString *why);
// Whether a descriptor lists an audio track.
bool cdDescriptorHasAudio(const QByteArray &descriptor);

// The files a disc is read from, absolute: its archive, or the image and
// the files it names that are beside it.
QStringList discSourceFiles(const Game &g, const DiscRef &d);

// ---- changing discs while the game runs ------------------------------------
//
// A session with discs says in its registry entry (SessionInfo::discs) what
// they are and, under Wine, how to reach its prefix:
//   {"runner": "wine", "names": [disc names by place in v.discs],
//    "drives": [{"letter": "d", "discs": [indexes in order], "atLaunch": index}],
//    "files": [each disc's files dir], "noDisc": dir,
//    "wine": {"binary": …, "prefix": …, "env": {name: value}}}
// The disc in a drive is read from the prefix (where dosdevices/<letter>:
// points), so nothing else keeps it.
//
// Under Wine a change is done by trbdisc.exe (src/wine/trbdisc.c), run with
// the session's Wine: the mount manager then points the drive at the new
// disc's files and reads its label and serial number again. When a disc
// is in the drive it is first taken out: the drive is empty for
// DiscChangeContext::pauseMs, which games that wait for the tray to open
// need to see. Other runners read the images themselves and change discs
// their own way (DOSBox-X: its Drive menu).

struct LaunchSpec;

// What a disc is called: its label, else the image's name without the
// extension.
QString discName(const DiscRef &d);

// For SessionInfo::discs; `spec` is the launch's under Wine (for its
// prefix, binary and environment), else null. Empty without discs.
QJsonObject sessionDiscsInfo(const Game &g, const Version &v, const LaunchSpec *spec);

struct SessionDrive {
    QString letter;
    QList<int> discs;          // places in SessionDiscs::names
    int inserted = -1;         // the one in it; -1 none; kUnknownDisc when the prefix says something else
};
constexpr int kUnknownDisc = -2;

struct SessionDiscs {
    QString runner;
    QStringList names;
    QList<SessionDrive> drives;
    bool changeable = false;   // trebucket can change them (Wine)
};

// The discs of a running session, as it is now; nullopt without discs.
std::optional<SessionDiscs> sessionDiscs(const SessionInfo &s);

struct DiscChangeContext {
    int pauseMs = 2000;
    // Runs a command with that environment (KEY=VALUE, all of it) and
    // returns its exit code, -1 if it did not run; its output goes to *out.
    // Default: QProcess, with a time limit.
    std::function<int(const QStringList &argv, const QStringList &env, QString *out)> run;
    std::function<void(int ms)> sleep;      // default: the thread sleeps
    QString helper;   // trbdisc.exe; empty: the installed one (wineHelper); not a file: none
};

// Changes the disc in `drive` (empty: the drive of disc N for a number, else
// the first drive) of a running session. `target`: "next" and "previous"
// (round the drive's discs; from an empty drive, the first and the last),
// "eject", or a disc's number as in {discN} (its place in v.discs, from 1).
// On success *done says what is in the drive now. Fails while another
// change of that session is under way.
bool changeDisc(const SessionInfo &s, const QString &drive, const QString &target, const DiscChangeContext &ctx,
                QString *done, QString *err);

} // namespace tb
