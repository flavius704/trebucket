// SPDX-License-Identifier: EUPL-1.2
#pragma once

#include <QObject>
#include <functional>

namespace tb {

// SIGTERM (logout), SIGINT and SIGHUP call `fn` on the event loop (through
// a self-pipe), so a window can save its state and quit. Running games are
// not affected: their supervisors run in their own sessions. Call once.
void onQuitSignals(QObject *context, std::function<void()> fn);

} // namespace tb
