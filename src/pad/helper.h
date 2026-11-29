// SPDX-License-Identifier: EUPL-1.2
#pragma once

#include <QStringList>

namespace tb::pad {

// `trebucket __padmap SUPERVISOR-PID MAPPING-JSON`: started by a session's
// supervisor for a game with a gamepad mapping (core/padmap.h), ended with
// SIGTERM (or when the supervisor goes away). Reads the pads with SDL,
// types and moves the mouse through uinput and, unless the mapping has
// "passthrough", grabs the pads' evdev devices so the game does not see
// them too. SIGUSR1 pauses the mapping (the kiosk's menu is over the game),
// SIGUSR2 resumes it. What it does goes to stdout: the session log.
//
// MAPPING-JSON is either one mapping, which every pad plays, or a split
// game's {"players": [{"profile", "name", "mapping"}], "file": the session's
// players file}: each pad then plays for the player whose it is in that file
// (core/players.h), which it reads again on SIGWINCH.
//
// Call first thing in main(), before any thread exists.
int runPadHelper(int argc, char **argv);

// Problems that stop a mapping on this machine (no uinput access, …),
// empty when it can run.
QString padHelperProblem();

// The evdev nodes (/dev/input/eventN) of a hidraw device: what a game
// would read the same pad through.
QStringList evdevNodesOfHidraw(const QString &hidrawPath);

} // namespace tb::pad
