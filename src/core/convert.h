// SPDX-License-Identifier: EUPL-1.2
#pragma once

#include "game.h"

#include <QJsonObject>
#include <QString>
#include <QStringList>
#include <functional>

namespace tb {

struct ConvertPlan {
    QString sourceFolder;     // absolute
    QString output;           // absolute .zip path
    QStringList excluded;     // absolute paths left out (launcher files, data dirs, other archives)
    QString error;
};

// Plans "Convert folder game to archive" for a folder-mode version. `output`
// may be empty (default <game folder>/<version id>.zip) or relative to the
// game folder.
ConvertPlan planConversion(const Game &g, const Version &v, const QString &output);

struct ConvertResult {
    bool ok = false;
    QString error;
    QStringList warnings;
    qint64 files = 0;
    qint64 bytes = 0;
    QString sha256;
};

// Writes the ZIP (temp file + rename), then verifies it by reading every
// entry back and comparing content hashes. Never touches the source folder.
ConvertResult writeZipFromFolder(const ConvertPlan &plan, const std::function<void(qint64, qint64)> &progress = {});

enum class PackLevel { Store, Fast, Normal, Max };

struct PackJob {
    QString sourceFolder;     // absolute
    QString output;           // absolute; .zip or .7z decides the format
    QStringList excluded;     // absolute paths left out
    PackLevel level = PackLevel::Normal;
};

// The same for any folder: writeZipFromFolder is this at the normal level.
ConvertResult packFolder(const PackJob &job, const std::function<void(qint64, qint64)> &progress = {});

// The version object after conversion (source switched to the archive).
QJsonObject convertedVersion(const QJsonObject &version, const Game &g, const ConvertPlan &plan, const QString &sha256);

} // namespace tb
