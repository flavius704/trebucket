// SPDX-License-Identifier: EUPL-1.2
#pragma once

#include "game.h"
#include "launchspec.h"

#include <QString>
#include <QStringList>
#include <functional>

namespace tb {

// Prepares a version's Wine prefix before launch (§4.1):
//  - creates it (wineboot -i, wineserver -w) if it does not exist;
//  - sandboxes the user profile (links into $HOME become empty dirs);
//  - maps wine.drives (dosdevices symlinks, drive types in the registry);
//  - imports wine.registry files that are new or changed;
//  - links wine.saveDirs out of the prefix (data dir or wine-saves/).
// Commands run with the launch environment; their output goes to logFd.
// `run` executes one command and returns its wait status (the supervisor
// passes a function that waits for that pid).
struct WinePrepareContext {
    const Game *game = nullptr;
    const Version *version = nullptr;
    const LaunchSpec *spec = nullptr;
    std::function<int(const QStringList &argv, const EnvList &extraEnv, QString *err)> run;
    std::function<void(const QString &)> status;   // progress messages
    std::function<void(const QString &)> log;      // lines for the session log
};

bool prepareWinePrefix(const WinePrepareContext &ctx, QStringList *warnings, QString *err);

// wine.registryCapture (registry.h). When it is on, prepareWinePrefix
// also, after the registry files:
//  - puts back what earlier captures changed (the undo file in the prefix),
//    so the prefix is as it was before any of them;
//  - copies user.reg and system.reg aside (the snapshot);
//  - imports this version's capture (of the profile in use).
// finishRegistryCapture, after the game and wineserver -w, saves the
// difference to the snapshot as the new capture and extends the undo file.
// A snapshot left by a session that never finished is saved first, on the
// next prepare of that prefix.
QString registryCaptureFile(const Game &g, const Version &v);

struct RegistryCapture {
    bool ran = false;      // there was a snapshot
    QString file;          // the capture written (or deleted: nothing changed)
    QStringList keys;      // keys in it
    int values = 0;
    QString error;
};
RegistryCapture finishRegistryCapture(const QString &prefix);

// Where a saveDir lives outside the prefix.
QString saveDirTarget(const Game &g, const Version &v, const QString &saveDir);

// The Windows user profile dir inside a prefix (drive_c/users/<user>): the
// Unix user, or "steamuser" when wineBinary is a Proton build.
QString wineUserProfile(const QString &prefix, const QString &wineBinary = QString());

// "Reset Wine prefix": deletes the prefix (only launcher-managed prefixes, or
// with force for an explicit path). Saves linked out stay where they are.
bool resetWinePrefix(const QString &prefix, bool managedOnly, QString *err);
bool isManagedPrefix(const QString &prefix);

// The wineserver of a prefix that runs now (0 if none): Wine names its
// server dir after the prefix's device and inode, .wine-<uid>/server-<dev>-
// <ino> (hex), and the server stays in it.
pid_t runningWineserver(const QString &prefix);
// The network namespace of a process ("net:[4026531840]"), empty if it is
// gone; 0 is this process.
QString netNamespaceOf(pid_t pid);

// Z:\path\to\file for a Unix path.
QString unixToWinePath(const QString &path);

// trbcda.dll for "i386" or "x86_64": installed in share/trebucket/wine/
// beside bin/, or in the build tree (wine/ beside src/ and tests/); empty
// if there is none. A version with discs gets it in its prefix (only one
// trebucket made) as winmm's cdaudio driver; the prefix gets Wine's back
// when the version has no discs any more.
QString cdAudioDriver(const QString &arch);
// One of trebucket's Windows helpers (src/wine/) for "i386" or "x86_64",
// found as cdAudioDriver() finds trbcda.dll; empty if there is none.
QString wineHelper(const QString &arch, const QString &file);

} // namespace tb
