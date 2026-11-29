// SPDX-License-Identifier: EUPL-1.2
#pragma once

#include <QString>

class QQmlEngine;
class QQuickWindow;
class QWindow;

namespace tb {

// The volume bar's own window (qml/VolumeOverlay.qml), shown over a game
// whatever runs it: on Wayland a wlr-layer-shell surface in the overlay
// layer (KWin and the wlroots compositors: sway, Hyprland, river, labwc,
// Wayfire...), on X11 a window the window manager does not handle. Neither
// takes the focus or the pointer.
//
// Null, with why, where it cannot be kept over the game (GNOME has no layer
// shell, an ordinary window could take the game's focus): the volume
// changes all the same, without the bar.
QQuickWindow *createVolumeOverlay(QQmlEngine *engine, QString *why);

// Sizes it for `near`'s screen and shows it at the top, in the middle.
void placeVolumeOverlay(QQuickWindow *overlay, QWindow *near);

} // namespace tb
