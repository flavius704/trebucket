// SPDX-License-Identifier: EUPL-1.2
#pragma once

#include "core/players.h"

#include <QStringList>
#include <optional>

class QWidget;

namespace tb {

// Asks who plays a split game: a profile and maybe a pad for each player. The
// pads picked are theirs from now on. Returns the profiles' ids, none for "I'm
// playing alone", nullopt when cancelled.
std::optional<QStringList> askWhoPlays(QWidget *parent, const QString &title, const Multiplayer &m);

} // namespace tb
