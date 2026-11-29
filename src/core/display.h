// SPDX-License-Identifier: EUPL-1.2
#pragma once

#include "game.h"

#include <QString>
#include <functional>

namespace tb {

// Per-game display settings, such as a lower resolution for a 4K TV whose
// iGPU cannot render games at 2160p. How it is done is still open (roadmap
// Phase 5): a mode switch of the output (XRandR, wlr-output-management,
// kscreen-doctor), a wrapper that renders small and scales up, or both.
// Whatever is chosen plugs in here.
//
// The supervisor applies it right before the version's pre commands and
// restores it right after the post commands. The destructor restores it on
// every other way out (a failed start, an error, a stop), so the screen
// never stays in a game's mode. For now nothing is applied.
class DisplayGuard {
public:
    using LogFn = std::function<void(const QString &)>;
    explicit DisplayGuard(LogFn log = {});
    ~DisplayGuard();
    DisplayGuard(const DisplayGuard &) = delete;
    DisplayGuard &operator=(const DisplayGuard &) = delete;

    // False (with a message) if the game must not start.
    bool apply(const Game &g, const Version &v, QString *err);
    // Puts back what apply() changed; does nothing if it changed nothing.
    void restore();
    bool active() const { return m_active; }

private:
    LogFn m_log;
    bool m_active = false;
};

} // namespace tb
