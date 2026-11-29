// SPDX-License-Identifier: EUPL-1.2
#pragma once

#include <QDateTime>
#include <QList>
#include <QString>

namespace tb {

struct ImageFile {
    QString path;
    QDateTime mtime;
    qint64 size = 0;
    bool operator==(const ImageFile &o) const { return path == o.path && mtime == o.mtime && size == o.size; }
};

// Readable image files directly in `dir`, sorted by name (naturalCompare),
// in the formats Qt can read.
QList<ImageFile> imageFilesIn(const QString &dir);

// Case-insensitive, with digit runs compared as numbers: shot2 < shot10.
// (QCollator's numeric mode needs ICU, which not every Qt build has.)
int naturalCompare(const QString &a, const QString &b);

} // namespace tb
