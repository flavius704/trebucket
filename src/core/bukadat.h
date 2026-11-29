// SPDX-License-Identifier: EUPL-1.2
//
// Buka's .dat archives: the one-file packages its own installer reads.
// Files are stored whole, one after another; the directory is at the end.
#pragma once

#include "archive.h"

#include <QList>
#include <QString>

#include <functional>

namespace tb {

struct BukaDatEntry {
    QString path;      // as stored, '\' turned to '/'
    qint64 offset = 0;
    qint64 size = 0;
};

// The entries of `path` when it is a Buka .dat, else nothing (and `why`
// says what did not fit, when given).
std::optional<QList<BukaDatEntry>> bukaDatEntries(const QString &path, QString *why = nullptr);

inline bool isBukaDat(const QString &path) { return bukaDatEntries(path).has_value(); }

// Extracts every entry to dest/<path>. Unsafe paths abort it.
ExtractResult extractBukaDat(const QString &path, const QString &dest, const ArchiveLimits &limits,
                             const std::function<void(qint64 done, qint64 total)> &progress = {});

} // namespace tb
