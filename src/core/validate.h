// SPDX-License-Identifier: EUPL-1.2
#pragma once

#include "game.h"
#include "schema.h"

#include <QStringList>

namespace tb {

struct ValidateOptions {
    QStringList otherIds;     // ids of the other games in the library
    bool checkFiles = true;   // sources, executables, registry files, archives
    // Wine and programs from PATH: whether this machine has them, which says
    // nothing about the entry. A projectile's entry may well be for a runner
    // set up later.
    bool checkPrograms = true;
};

// Schema check plus semantic checks: unique ids, defaultVersion, paths,
// executables, archives (listing), placeholders, globs, Wine options,
// data dir sharing.
Issues validateDocument(const QJsonObject &doc, const QString &folder, const ValidateOptions &opts = {});
Issues validateGame(const Game &g, const ValidateOptions &opts = {});

bool hasErrors(const Issues &issues);

} // namespace tb
