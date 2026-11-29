// SPDX-License-Identifier: EUPL-1.2
//
// The layout, all numbers big-endian:
//   u32 count, u32 directory offset
//   the files' bytes, stored as they are, from offset 8
//   the directory: count entries of 40 bytes, ending at the end of the file:
//     name[32] (Windows-1251, '\' separated, NUL padded), u32 offset, u32 size

#include "bukadat.h"

#include "util.h"

#include <QFile>
#include <QFileInfo>

namespace tb {

namespace {

constexpr qint64 kEntry = 40;
constexpr qint64 kName = 32;
constexpr quint32 kMaxCount = 100000;

quint32 be32(const char *p)
{
    const auto *u = reinterpret_cast<const uchar *>(p);
    return quint32(u[0]) << 24 | quint32(u[1]) << 16 | quint32(u[2]) << 8 | quint32(u[3]);
}

// 0x80..0xFF of Windows-1251; 0x98 is unassigned.
constexpr char16_t kHigh[128] = {
    0x0402, 0x0403, 0x201A, 0x0453, 0x201E, 0x2026, 0x2020, 0x2021, 0x20AC, 0x2030, 0x0409, 0x2039, 0x040A, 0x040C, 0x040B, 0x040F,
    0x0452, 0x2018, 0x2019, 0x201C, 0x201D, 0x2022, 0x2013, 0x2014, 0xFFFD, 0x2122, 0x0459, 0x203A, 0x045A, 0x045C, 0x045B, 0x045F,
    0x00A0, 0x040E, 0x045E, 0x0408, 0x00A4, 0x0490, 0x00A6, 0x00A7, 0x0401, 0x00A9, 0x0404, 0x00AB, 0x00AC, 0x00AD, 0x00AE, 0x0407,
    0x00B0, 0x00B1, 0x0406, 0x0456, 0x0491, 0x00B5, 0x00B6, 0x00B7, 0x0451, 0x2116, 0x0454, 0x00BB, 0x0458, 0x0405, 0x0455, 0x0457,
};

QString cp1251(const QByteArray &b)
{
    QString s;
    s.reserve(b.size());
    for (const char c : b) {
        const auto u = uchar(c);
        if (u < 0x80)
            s += QChar(u);
        else if (u >= 0xC0)
            s += QChar(char16_t(0x0410 + (u - 0xC0)));
        else
            s += QChar(kHigh[u - 0x80]);
    }
    return s;
}

void fail(QString *why, const QString &s)
{
    if (why)
        *why = s;
}

} // namespace

std::optional<QList<BukaDatEntry>> bukaDatEntries(const QString &path, QString *why)
{
    QFile f(path);
    if (!f.open(QIODevice::ReadOnly)) {
        fail(why, f.errorString());
        return std::nullopt;
    }
    const qint64 size = f.size();
    const QByteArray head = f.read(8);
    if (head.size() != 8) {
        fail(why, QStringLiteral("too short"));
        return std::nullopt;
    }
    const quint32 count = be32(head.constData());
    const qint64 dir = be32(head.constData() + 4);
    // The directory must end exactly at the end of the file.
    if (count == 0 || count > kMaxCount || dir < 8 || dir + qint64(count) * kEntry != size) {
        fail(why, QStringLiteral("not a Buka .dat"));
        return std::nullopt;
    }
    if (!f.seek(dir)) {
        fail(why, f.errorString());
        return std::nullopt;
    }
    const QByteArray raw = f.read(qint64(count) * kEntry);
    if (raw.size() != qint64(count) * kEntry) {
        fail(why, QStringLiteral("short directory"));
        return std::nullopt;
    }
    QList<BukaDatEntry> out;
    out.reserve(count);
    for (quint32 i = 0; i < count; ++i) {
        const char *e = raw.constData() + qint64(i) * kEntry;
        const QByteArray name(e, qstrnlen(e, kName));
        BukaDatEntry b;
        b.offset = be32(e + kName);
        b.size = be32(e + kName + 4);
        if (name.isEmpty() || b.offset < 8 || b.offset + b.size > dir) {
            fail(why, QStringLiteral("not a Buka .dat (entry %1)").arg(i));
            return std::nullopt;
        }
        b.path = cp1251(name).replace(QLatin1Char('\\'), QLatin1Char('/'));
        out << b;
    }
    return out;
}

ExtractResult extractBukaDat(const QString &path, const QString &dest, const ArchiveLimits &limits,
                             const std::function<void(qint64, qint64)> &progress)
{
    ExtractResult r;
    const auto entries = bukaDatEntries(path, &r.error);
    if (!entries)
        return r;
    qint64 total = 0;
    for (const BukaDatEntry &e : *entries)
        total += e.size;
    if (entries->size() > limits.maxFiles || total > limits.maxSize) {
        r.error = QStringLiteral("%1 files, %2 MB: over the extraction limits").arg(entries->size()).arg(total >> 20);
        return r;
    }
    QFile in(path);
    if (!in.open(QIODevice::ReadOnly)) {
        r.error = in.errorString();
        return r;
    }
    qint64 done = 0;
    for (const BukaDatEntry &e : *entries) {
        QString why;
        const auto rel = safeEntryPath(e.path, &why);
        if (!rel) {
            r.error = QStringLiteral("unsafe name %1: %2").arg(e.path, why);
            return r;
        }
        if (rel->isEmpty())
            continue;
        const QString full = dest + QLatin1Char('/') + *rel;
        if (!mkpath(QFileInfo(full).absolutePath(), &r.error))
            return r;
        QFile out(full);
        if (QFileInfo(full).isDir() || !out.open(QIODevice::WriteOnly | QIODevice::Truncate)) {
            r.error = QStringLiteral("cannot write %1: %2").arg(*rel, out.errorString());
            return r;
        }
        if (!in.seek(e.offset)) {
            r.error = QStringLiteral("%1: %2").arg(e.path, in.errorString());
            return r;
        }
        qint64 todo = e.size;
        while (todo > 0) {
            const QByteArray chunk = in.read(qMin<qint64>(todo, 1 << 20));
            if (chunk.isEmpty()) {
                r.error = QStringLiteral("%1: short read").arg(e.path);
                return r;
            }
            if (out.write(chunk) != chunk.size()) {
                r.error = QStringLiteral("cannot write %1: %2").arg(*rel, out.errorString());
                return r;
            }
            todo -= chunk.size();
            done += chunk.size();
            if (progress)
                progress(done, total);
        }
        if (!out.flush()) {
            r.error = QStringLiteral("cannot write %1: %2").arg(*rel, out.errorString());
            return r;
        }
        ++r.files;
        r.bytes += e.size;
    }
    r.ok = true;
    return r;
}

} // namespace tb
