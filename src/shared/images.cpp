// SPDX-License-Identifier: EUPL-1.2
#include "images.h"

#include <QDir>
#include <QFileInfo>
#include <QImageReader>

#include <algorithm>

namespace tb {

namespace {

QStringList imageNameFilters()
{
    static const QStringList filters = [] {
        QStringList out;
        for (const QByteArray &f : QImageReader::supportedImageFormats())
            out << QStringLiteral("*.") + QString::fromLatin1(f);
        return out;
    }();
    return filters;
}

} // namespace

// Case-insensitive, with digit runs compared as numbers: shot2 < shot10.
// (QCollator's numeric mode needs ICU, which not every Qt build has.)
int naturalCompare(const QString &a, const QString &b)
{
    qsizetype i = 0, j = 0;
    while (i < a.size() && j < b.size()) {
        if (a.at(i).isDigit() && b.at(j).isDigit()) {
            qsizetype ie = i, je = j;
            while (ie < a.size() && a.at(ie).isDigit())
                ++ie;
            while (je < b.size() && b.at(je).isDigit())
                ++je;
            QStringView na = QStringView(a).mid(i, ie - i), nb = QStringView(b).mid(j, je - j);
            while (na.size() > 1 && na.front() == QLatin1Char('0'))
                na = na.mid(1);
            while (nb.size() > 1 && nb.front() == QLatin1Char('0'))
                nb = nb.mid(1);
            if (na.size() != nb.size())
                return na.size() < nb.size() ? -1 : 1;
            if (const int c = na.compare(nb))
                return c;
            i = ie;
            j = je;
            continue;
        }
        const QChar ca = a.at(i).toCaseFolded(), cb = b.at(j).toCaseFolded();
        if (ca != cb)
            return ca < cb ? -1 : 1;
        ++i;
        ++j;
    }
    if (i < a.size() || j < b.size())
        return i < a.size() ? 1 : -1;
    return a.compare(b);  // differ only in case or leading zeros: keep a stable order
}

QList<ImageFile> imageFilesIn(const QString &dir)
{
    QList<ImageFile> out;
    if (dir.isEmpty())
        return out;
    const QFileInfoList infos = QDir(dir).entryInfoList(imageNameFilters(), QDir::Files | QDir::Readable);
    for (const QFileInfo &fi : infos)
        out.append({fi.absoluteFilePath(), fi.lastModified(), fi.size()});
    std::sort(out.begin(), out.end(), [](const ImageFile &a, const ImageFile &b) {
        return naturalCompare(QFileInfo(a.path).fileName(), QFileInfo(b.path).fileName()) < 0;
    });
    return out;
}

} // namespace tb
