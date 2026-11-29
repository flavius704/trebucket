// SPDX-License-Identifier: EUPL-1.2
#pragma once

#include <QString>
#include <QStringList>

namespace tb {

// Local socket of a running GUI, used by `trebucket launch` to hand a launch
// over. Protocol: JSON lines. Request {"cmd":"launch","folder":F,"version":V,
// "wait":bool}; replies {"event":"accepted","supervisor":PID} or
// {"event":"error",...}, then (with wait) the session's events up to "ended".
QString guiSocketPath();

namespace cli {

// Runs a CLI command; `args` excludes the program name. Needs a
// QCoreApplication (or QApplication).
int run(const QStringList &args);

// help.cpp
QString helpText(const QString &command = QString());
bool isCommand(const QString &name);

} // namespace cli
} // namespace tb
