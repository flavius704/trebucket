// SPDX-License-Identifier: EUPL-1.2
#include "doclinks.h"

#include "core/archive.h"
#include "core/game.h"
#include "core/util.h"

#include <QCoreApplication>
#include <QCryptographicHash>
#include <QDir>
#include <QFile>
#include <QFileInfo>
#include <QStringDecoder>
#include <QUrl>

namespace tb {

namespace {

QString tr(const char *s)
{
    return QCoreApplication::translate("tb::DocLinks", s);
}

} // namespace

QString linkFile(const Game &g, const Link &link, QString *err)
{
    auto fail = [err](const QString &why) {
        if (err)
            *err = why;
        return QString();
    };
    if (!link.isFile())
        return fail(tr("%1 is a web address.").arg(link.url));
    if (link.archive.isEmpty()) {
        const QString local = resolvePath(g.folder, link.url);
        if (!QFileInfo(local).isFile())
            return fail(tr("%1 does not exist.").arg(local));
        return local;
    }
    const QString archive = resolvePath(g.folder, link.archive);
    const QFileInfo ai(archive);
    if (!ai.isFile())
        return fail(tr("%1 does not exist.").arg(archive));
    const QByteArray key = QCryptographicHash::hash(
        enc(ai.absoluteFilePath() + QLatin1Char('\n') + QString::number(ai.size()) + QLatin1Char('\n')
            + QString::number(ai.lastModified().toMSecsSinceEpoch())),
        QCryptographicHash::Sha256).toHex().left(16);
    const QString entry = QDir::cleanPath(link.url);
    // An entry path stays under the cache folder.
    if (entry.isEmpty() || entry == QLatin1String("..") || entry.startsWith(QLatin1String("../"))
        || QDir::isAbsolutePath(entry))
        return fail(tr("%1 was not found in %2.").arg(link.url, archive));
    const QString dest = xdgCacheHome() + QStringLiteral("/trebucket/docs/%1/%2/%3")
                                              .arg(g.id(), QString::fromLatin1(key), entry);
    if (QFileInfo(dest).isFile())
        return dest;
    QString e;
    if (extractEntry(archive, link.encoding, entry, dest, &e))
        return dest;
    return fail(e.isEmpty() ? tr("%1 was not found in %2.").arg(entry, archive) : e);
}

QString linkKind(const Link &link)
{
    if (!link.isFile())
        return QStringLiteral("web");
    const QString suffix = QFileInfo(link.url).suffix().toLower();
    if (suffix == QLatin1String("pdf"))
        return QStringLiteral("pdf");
    static const QStringList text{QStringLiteral("txt"), QStringLiteral("md"), QStringLiteral("markdown"),
                                  QStringLiteral("nfo"), QStringLiteral("diz"), QStringLiteral("1st"),
                                  QStringLiteral("me"), QStringLiteral("log"), QStringLiteral("ini"),
                                  QStringLiteral("cfg"), QString()};
    if (text.contains(suffix))
        return QStringLiteral("text");
    static const QStringList images{QStringLiteral("png"), QStringLiteral("jpg"), QStringLiteral("jpeg"),
                                    QStringLiteral("gif"), QStringLiteral("bmp"), QStringLiteral("webp")};
    if (images.contains(suffix))
        return QStringLiteral("image");
    return QStringLiteral("other");
}

QString readTextDocument(const QString &path, qint64 maxBytes)
{
    QFile f(path);
    if (!f.open(QIODevice::ReadOnly))
        return QString();
    QByteArray data = f.read(maxBytes);
    if (data.startsWith("\xEF\xBB\xBF"))
        data.remove(0, 3);
    {
        QStringDecoder utf8(QStringDecoder::Utf8);
        const QString s = utf8.decode(data);
        if (!utf8.hasError())
            return s;
    }
    // Cyrillic text in Windows-1251 is mostly bytes C0–FF (the letters);
    // Western text in Windows-1252 has far fewer of them.
    int high = 0, letters = 0;
    for (const char c : std::as_const(data)) {
        const auto b = static_cast<unsigned char>(c);
        if (b >= 0x80) {
            ++high;
            if (b >= 0xC0)
                ++letters;
        }
    }
    const char *name = high > 8 && letters * 10 >= high * 7 ? "windows-1251" : "windows-1252";
    QStringDecoder legacy(name);
    if (legacy.isValid())
        return legacy.decode(data);
    return QString::fromLatin1(data);
}

} // namespace tb
