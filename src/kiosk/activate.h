// SPDX-License-Identifier: EUPL-1.2
#pragma once

namespace tb {

// Asks the compositor to unminimize, raise and focus this process's window.
//
// A Wayland client cannot do that itself without an xdg-activation token,
// and the PS button is not compositor input, so there is none: the kiosk's
// popup would open behind the game. KWin takes a short script over D-Bus
// that sets workspace.activeWindow; sway takes `[pid=N] focus` over its IPC.
// Fire and forget: false when no known compositor is there, and then
// QWindow::requestActivate() is all there is.
bool compositorActivate();

} // namespace tb
