// SPDX-License-Identifier: EUPL-1.2 AND MIT
//
// The cabinet layout, the volume spanning and the de-obfuscation are a port
// of unshield's reader (https://github.com/twogood/unshield), which carries
// this notice:
//
//   Copyright (c) 2003 David Eriksson <twogood@users.sourceforge.net>
//
//   Permission is hereby granted, free of charge, to any person obtaining a copy of
//   this software and associated documentation files (the "Software"), to deal in
//   the Software without restriction, including without limitation the rights to
//   use, copy, modify, merge, publish, distribute, sublicense, and/or sell copies
//   of the Software, and to permit persons to whom the Software is furnished to do
//   so, subject to the following conditions:
//
//   The above copyright notice and this permission notice shall be included in all
//   copies or substantial portions of the Software.
//
//   THE SOFTWARE IS PROVIDED "AS IS", WITHOUT WARRANTY OF ANY KIND, EXPRESS OR
//   IMPLIED, INCLUDING BUT NOT LIMITED TO THE WARRANTIES OF MERCHANTABILITY,
//   FITNESS FOR A PARTICULAR PURPOSE AND NONINFRINGEMENT. IN NO EVENT SHALL THE
//   AUTHORS OR COPYRIGHT HOLDERS BE LIABLE FOR ANY CLAIM, DAMAGES OR OTHER
//   LIABILITY, WHETHER IN AN ACTION OF CONTRACT, TORT OR OTHERWISE, ARISING FROM,
//   OUT OF OR IN CONNECTION WITH THE SOFTWARE OR THE USE OR OTHER DEALINGS IN THE
//   SOFTWARE.
//
// Differences from unshield 1.6.2:
// - Every read of the header is bounds-checked; a damaged header fails the
//   open instead of being read past.
// - A file whose part in one volume ends exactly at that volume's end goes
//   on in the next volume. unshield stops there ("bytes_to_read can't be
//   zero"), which loses the files that end there.
// - A compressed chunk may expand to more than 64 KiB, and a chunk longer
//   than what is left of the file fails instead of wrapping around.
// - Only the reader: no components, no files stored outside the cabinet,
//   no "old" decompression, and 8-bit names are read as Windows-1252.

#include "iscab.h"

#include "util.h"

#include <QCryptographicHash>
#include <QDir>
#include <QFile>
#include <QFileInfo>
#include <QHash>
#include <QSet>

#include <limits>

#include <zlib.h>

namespace tb {

namespace {

constexpr quint32 kSignature = 0x28635349;   // "ISc("
constexpr quint32 kMscf = 0x4643534d;        // "MSCF"
constexpr int kCommonHeader = 20;
constexpr int kVolumeHeaderV5 = 40;
constexpr int kVolumeHeaderV6 = 64;
constexpr int kGroupSlots = 71;
constexpr qint64 kMaxHeader = 64LL << 20;
constexpr qint64 kChunk = 64 * 1024;
constexpr qsizetype kMaxEntries = 1000000;

constexpr quint16 kSplit = 1;
constexpr quint16 kObfuscated = 2;
constexpr quint16 kCompressed = 4;
constexpr quint16 kInvalid = 8;
constexpr quint8 kLinkPrev = 1;

quint16 le16(const uchar *p) { return quint16(p[0] | p[1] << 8); }
quint32 le32(const uchar *p) { return quint32(p[0]) | quint32(p[1]) << 8 | quint32(p[2]) << 16 | quint32(p[3]) << 24; }
quint64 le64(const uchar *p) { return quint64(le32(p + 4)) << 32 | le32(p); }

QString cp1252(const QByteArray &b)
{
    static const char16_t high[32] = {
        0x20AC, 0xFFFD, 0x201A, 0x0192, 0x201E, 0x2026, 0x2020, 0x2021, 0x02C6, 0x2030, 0x0160,
        0x2039, 0x0152, 0xFFFD, 0x017D, 0xFFFD, 0xFFFD, 0x2018, 0x2019, 0x201C, 0x201D, 0x2022,
        0x2013, 0x2014, 0x02DC, 0x2122, 0x0161, 0x203A, 0x0153, 0xFFFD, 0x017E, 0x0178};
    QString s;
    s.reserve(b.size());
    for (const char ch : b) {
        const uchar c = uchar(ch);
        s += (c >= 0x80 && c < 0xA0) ? QChar(high[c - 0x80]) : QChar(c);
    }
    return s;
}

// The volume `n` of the set, e.g. ("data", 3, "cab") -> data3.cab as it is
// spelled in the folder.
QString member(const QHash<QString, QString> &listing, const QString &stem, int n, const char *suffix)
{
    return listing.value((stem + QString::number(n) + QLatin1Char('.') + QLatin1String(suffix)).toLower());
}

struct SetNames {
    QString dir, stem;
    QHash<QString, QString> listing;   // lower case -> as spelled
};

SetNames setNames(const QString &path)
{
    SetNames s;
    const QFileInfo fi(path);
    s.dir = fi.absolutePath();
    // As unshield: the name up to its first dot or digit.
    const QString name = fi.fileName();
    int i = 0;
    while (i < name.size() && name.at(i) != QLatin1Char('.') && !name.at(i).isDigit())
        ++i;
    s.stem = name.left(i);
    const QStringList names = QDir(s.dir).entryList(QDir::Files | QDir::Hidden | QDir::System, QDir::Name);
    for (const QString &n : names)
        if (!s.listing.contains(n.toLower()))
            s.listing.insert(n.toLower(), n);
    return s;
}

struct Desc {
    quint32 nameOffset = 0;
    quint32 dirIndex = 0;
    quint16 flags = 0;
    quint64 expanded = 0;
    quint64 compressed = 0;
    quint64 dataOffset = 0;
    QByteArray md5;
    int volume = 1;
    quint32 linkPrev = 0;
    quint8 linkFlags = 0;
};

struct VolumeHeader {
    quint32 firstIndex = 0, lastIndex = 0;
    quint64 firstOffset = 0, firstExpanded = 0, firstCompressed = 0;
    quint64 lastOffset = 0, lastExpanded = 0, lastCompressed = 0;
};

} // namespace

bool isIsCab(const QString &path)
{
    QFile f(path);
    if (!f.open(QIODevice::ReadOnly))
        return false;
    const QByteArray b = f.read(4);
    return b.size() == 4 && le32(reinterpret_cast<const uchar *>(b.constData())) == kSignature;
}

QStringList isCabSet(const QString &path)
{
    const SetNames s = setNames(path);
    QStringList out;
    const QString hdr = member(s.listing, s.stem, 1, "hdr");
    if (!hdr.isEmpty())
        out << s.dir + QLatin1Char('/') + hdr;
    for (int n = 1;; ++n) {
        const QString cab = member(s.listing, s.stem, n, "cab");
        if (cab.isEmpty())
            break;
        out << s.dir + QLatin1Char('/') + cab;
    }
    return out;
}

struct IsCab::Impl {
    SetNames names;
    QByteArray hdr;
    int major = 0;
    quint32 cdo = 0;          // cabinet descriptor offset; header offsets count from it
    quint32 fto = 0, fto2 = 0;
    quint32 dirCount = 0, fileCount = 0;
    QList<quint32> table;
    QList<IsCabEntry> entries;

    bool has(quint64 off, quint64 n) const
    {
        return off <= quint64(hdr.size()) && n <= quint64(hdr.size()) - off;
    }
    const uchar *at(quint64 off) const { return reinterpret_cast<const uchar *>(hdr.constData()) + off; }

    bool str(quint64 off, QString *out) const
    {
        if (!has(off, 0))
            return false;
        if (major >= 17) {
            QString s;
            for (quint64 p = off;; p += 2) {
                if (!has(p, 2))
                    return false;
                const quint16 c = le16(at(p));
                if (c == 0)
                    break;
                s += QChar(c);
            }
            *out = s;
            return true;
        }
        const qsizetype end = hdr.indexOf('\0', qsizetype(off));
        if (end < 0)
            return false;
        *out = cp1252(hdr.mid(qsizetype(off), end - qsizetype(off)));
        return true;
    }

    QString volumePath(int n) const
    {
        const QString cab = member(names.listing, names.stem, n, "cab");
        return cab.isEmpty() ? QString() : names.dir + QLatin1Char('/') + cab;
    }

    bool desc(quint32 index, Desc *d) const
    {
        if (index >= fileCount)
            return false;
        if (major <= 5) {
            const quint64 p = quint64(cdo) + fto + table.at(dirCount + index);
            if (!has(p, major == 5 ? 0x3a : 0x2a))
                return false;
            const uchar *b = at(p);
            d->nameOffset = le32(b);
            d->dirIndex = le32(b + 4);
            d->flags = le16(b + 8);
            d->expanded = le32(b + 10);
            d->compressed = le32(b + 14);
            d->dataOffset = le32(b + 38);
            if (major == 5)
                d->md5 = QByteArray(reinterpret_cast<const char *>(b + 42), 16);
            d->volume = 1;
        } else {
            const quint64 p = quint64(cdo) + fto + fto2 + quint64(index) * 0x57;
            if (!has(p, 0x57))
                return false;
            const uchar *b = at(p);
            d->flags = le16(b);
            d->expanded = le64(b + 2);
            d->compressed = le64(b + 10);
            d->dataOffset = le64(b + 18);
            d->md5 = QByteArray(reinterpret_cast<const char *>(b + 26), 16);
            d->nameOffset = le32(b + 58);
            d->dirIndex = le16(b + 62);
            d->linkPrev = le32(b + 76);
            d->linkFlags = b[84];
            d->volume = le16(b + 85);
        }
        return true;
    }

    bool valid(const Desc &d) const { return !(d.flags & kInvalid) && d.nameOffset && d.dataOffset; }
};

namespace {

// Reads one file's stored bytes across volumes, as unshield's UnshieldReader.
struct Reader {
    const IsCab::Impl &c;
    quint32 index;
    Desc fd;
    int volume = 0;
    QFile f;
    VolumeHeader vh;
    quint64 left = 0;          // of this file, in this volume
    quint32 seed = 0;

    Reader(const IsCab::Impl &cab, quint32 i, const Desc &d) : c(cab), index(i), fd(d) {}

    bool openVolume(int n, QString *err)
    {
        const QString path = c.volumePath(n);
        if (path.isEmpty()) {
            *err = QStringLiteral("volume %1 (%2) is missing").arg(QString::number(n), c.names.stem + QString::number(n) + QStringLiteral(".cab"));
            return false;
        }
        f.close();
        f.setFileName(path);
        if (!f.open(QIODevice::ReadOnly)) {
            *err = QStringLiteral("cannot open %1: %2").arg(path, f.errorString());
            return false;
        }
        const bool v5 = c.major <= 5;
        const QByteArray h = f.read(kCommonHeader + (v5 ? kVolumeHeaderV5 : kVolumeHeaderV6));
        if (h.size() != kCommonHeader + (v5 ? kVolumeHeaderV5 : kVolumeHeaderV6)
            || le32(reinterpret_cast<const uchar *>(h.constData())) != kSignature) {
            *err = QStringLiteral("%1 is not an InstallShield cabinet volume").arg(path);
            return false;
        }
        const uchar *b = reinterpret_cast<const uchar *>(h.constData()) + kCommonHeader;
        vh = {};
        if (v5) {
            vh.firstIndex = le32(b + 8);
            vh.lastIndex = le32(b + 12);
            vh.firstOffset = le32(b + 16);
            vh.firstExpanded = le32(b + 20);
            vh.firstCompressed = le32(b + 24);
            vh.lastOffset = le32(b + 28);
            vh.lastExpanded = le32(b + 32);
            vh.lastCompressed = le32(b + 36);
            if (vh.lastOffset == 0)
                vh.lastOffset = 0x7FFFFFFF;
            // InstallShield 5 does not flag split files: a volume's first or
            // last file whose part here is smaller than the file is one.
            if (index + 1 < c.fileCount && index == vh.lastIndex && vh.lastCompressed != fd.compressed)
                fd.flags |= kSplit;
            else if (index > 0 && index == vh.firstIndex && vh.firstCompressed != fd.compressed)
                fd.flags |= kSplit;
        } else {
            vh.firstIndex = le32(b + 8);
            vh.lastIndex = le32(b + 12);
            vh.firstOffset = le64(b + 16);
            vh.firstExpanded = le64(b + 24);
            vh.firstCompressed = le64(b + 32);
            vh.lastOffset = le64(b + 40);
            vh.lastExpanded = le64(b + 48);
            vh.lastCompressed = le64(b + 56);
        }

        quint64 offset, expanded, compressed;
        if (fd.flags & kSplit) {
            if (index == vh.lastIndex && vh.lastOffset != 0x7FFFFFFF) {
                offset = vh.lastOffset;
                expanded = vh.lastExpanded;
                compressed = vh.lastCompressed;
            } else if (index == vh.firstIndex) {
                offset = vh.firstOffset;
                expanded = vh.firstExpanded;
                compressed = vh.firstCompressed;
            } else {
                // No part of it here: the caller moves on to the next volume.
                left = 0;
                volume = n;
                return true;
            }
        } else {
            offset = fd.dataOffset;
            expanded = fd.expanded;
            compressed = fd.compressed;
        }
        left = (fd.flags & kCompressed) ? compressed : expanded;
        if (offset > quint64(std::numeric_limits<qint64>::max()) || !f.seek(qint64(offset))) {
            *err = QStringLiteral("cannot seek to %1 in %2").arg(offset).arg(path);
            return false;
        }
        volume = n;
        return true;
    }

    bool start(QString *err)
    {
        for (int n = fd.volume;; ++n) {
            if (!openVolume(n, err))
                return false;
            // InstallShield 5 names volume 1 for every file.
            if (c.major <= 5 && index > vh.lastIndex)
                continue;
            return true;
        }
    }

    bool read(char *buf, qint64 size, QString *err)
    {
        qint64 got = 0;
        while (got < size) {
            // The rest is in the next volume, also when the previous read
            // ended exactly at this one's end.
            if (left == 0) {
                if (!openVolume(volume + 1, err))
                    return false;
                continue;
            }
            const qint64 n = qint64(std::min<quint64>(quint64(size - got), left));
            if (f.read(buf + got, n) != n) {
                *err = QStringLiteral("%1 is shorter than the cabinet says").arg(f.fileName());
                return false;
            }
            got += n;
            left -= quint64(n);
        }
        if (fd.flags & kObfuscated)
            for (qint64 i = 0; i < size; ++i, ++seed) {
                const uchar x = uchar(buf[i]) ^ 0xd5;
                buf[i] = char(uchar(((x >> 2) | (x << 6)) - (seed % 0x47)));
            }
        return true;
    }
};

} // namespace

IsCab::IsCab() : d(std::make_unique<Impl>()) {}
IsCab::~IsCab() = default;

int IsCab::majorVersion() const { return d->major; }
QList<IsCabEntry> IsCab::entries() const { return d->entries; }

bool IsCab::open(const QString &path, QString *err)
{
    *d = Impl{};
    d->names = setNames(path);
    QString headerPath = member(d->names.listing, d->names.stem, 1, "hdr");
    if (headerPath.isEmpty())
        headerPath = member(d->names.listing, d->names.stem, 1, "cab");
    if (headerPath.isEmpty()) {
        *err = QStringLiteral("no %1 or %2 beside %3")
                   .arg(d->names.stem + QStringLiteral("1.hdr"), d->names.stem + QStringLiteral("1.cab"), QFileInfo(path).fileName());
        return false;
    }
    headerPath = d->names.dir + QLatin1Char('/') + headerPath;
    QFile f(headerPath);
    if (!f.open(QIODevice::ReadOnly)) {
        *err = QStringLiteral("cannot open %1: %2").arg(headerPath, f.errorString());
        return false;
    }
    d->hdr = f.read(kMaxHeader);
    const auto damaged = [&](const char *what) {
        *err = QStringLiteral("%1: damaged cabinet header (%2)").arg(headerPath, QLatin1String(what));
        return false;
    };
    if (!d->has(0, kCommonHeader))
        return damaged("too short");
    const quint32 sig = le32(d->at(0));
    if (sig != kSignature) {
        *err = sig == kMscf ? QStringLiteral("%1 is a Microsoft cabinet, not an InstallShield one").arg(headerPath)
                            : QStringLiteral("%1 is not an InstallShield cabinet").arg(headerPath);
        return false;
    }
    const quint32 version = le32(d->at(4));
    if (version >> 24 == 1)
        d->major = int((version >> 12) & 0xf);
    else if (version >> 24 == 2 || version >> 24 == 4)
        d->major = int(version & 0xffff) / 100;
    d->cdo = le32(d->at(12));
    if (le32(d->at(16)) == 0)
        return damaged("no cabinet descriptor");
    const quint64 cd = d->cdo;
    if (!d->has(cd, 0x3e + 4 * kGroupSlots))
        return damaged("descriptor");
    d->fto = le32(d->at(cd + 0x0c));
    d->dirCount = le32(d->at(cd + 0x1c));
    d->fileCount = le32(d->at(cd + 0x28));
    d->fto2 = le32(d->at(cd + 0x2c));
    const quint64 count = quint64(d->dirCount) + d->fileCount;
    if (!d->has(cd + d->fto, count * 4))
        return damaged("file table");
    d->table.reserve(qsizetype(count));
    for (quint64 i = 0; i < count; ++i)
        d->table << le32(d->at(cd + d->fto + i * 4));

    QList<QString> dirs;
    for (quint32 i = 0; i < d->dirCount; ++i) {
        QString name;
        if (!d->str(cd + d->fto + d->table.at(i), &name))
            return damaged("directory name");
        dirs << name;
    }

    QSet<quint32> seen;
    for (int slot = 0; slot < kGroupSlots; ++slot) {
        for (quint32 next = le32(d->at(cd + 0x3e + 4 * slot)); next;) {
            if (seen.contains(next))
                return damaged("file group list loops");
            seen.insert(next);
            if (!d->has(cd + next, 12))
                return damaged("file group list");
            const quint32 descriptor = le32(d->at(cd + next + 4));
            next = le32(d->at(cd + next + 8));
            const quint64 g = cd + descriptor;
            const quint64 skip = d->major <= 5 ? 0x48 : 0x12;
            if (!descriptor || !d->has(g, 4 + skip + 8))
                return damaged("file group");
            QString group;
            if (!d->str(cd + le32(d->at(g)), &group))
                return damaged("file group name");
            const quint32 first = le32(d->at(g + 4 + skip));
            const quint32 last = le32(d->at(g + 8 + skip));
            if (first > last || last >= d->fileCount) {
                if (first == last + 1)
                    continue;   // an empty group
                return damaged("file group range");
            }
            for (quint32 i = first; i <= last; ++i) {
                Desc fd;
                if (!d->desc(i, &fd))
                    return damaged("file descriptor");
                if (!d->valid(fd))
                    continue;
                QString name;
                if (!d->str(cd + d->fto + fd.nameOffset, &name) || fd.dirIndex >= d->dirCount)
                    return damaged("file name");
                QStringList parts;
                for (const QString &p : {group, dirs.at(fd.dirIndex), name})
                    if (!p.isEmpty())
                        parts << p;
                IsCabEntry e;
                e.index = int(i);
                e.path = parts.join(QLatin1Char('/')).replace(QLatin1Char('\\'), QLatin1Char('/'));
                e.size = qint64(std::min<quint64>(fd.expanded, quint64(std::numeric_limits<qint64>::max())));
                d->entries << e;
                // Groups may name the same files over and over.
                if (d->entries.size() > kMaxEntries)
                    return damaged("too many files");
            }
        }
    }
    return true;
}

bool IsCab::extract(int indexIn, QIODevice *out, QString *err, const std::function<void(qint64)> &progress) const
{
    if (indexIn < 0) {
        *err = QStringLiteral("no file %1").arg(indexIn);
        return false;
    }
    quint32 index = quint32(indexIn);
    Desc fd;
    // A file stored once for two names links to the stored one.
    for (quint32 hops = 0;; ++hops) {
        if (!d->desc(index, &fd) || hops > d->fileCount) {
            *err = QStringLiteral("no file %1 in the cabinet").arg(indexIn);
            return false;
        }
        if (!d->valid(fd)) {
            *err = QStringLiteral("file %1 is marked invalid").arg(indexIn);
            return false;
        }
        if (!(fd.linkFlags & kLinkPrev))
            break;
        index = fd.linkPrev;
    }

    Reader r(*d, index, fd);
    if (!r.start(err))
        return false;
    if (r.f.size() >= 0 && quint64(r.f.size()) == fd.dataOffset) {
        *err = QStringLiteral("file %1 is stored outside the cabinet").arg(indexIn);
        return false;
    }

    QCryptographicHash md5(QCryptographicHash::Md5);
    QByteArray in(kChunk + 1, '\0');
    QByteArray buf(kChunk, '\0');
    quint64 written = 0;
    const auto put = [&](const char *data, qint64 n) {
        written += quint64(n);
        if (written > fd.expanded) {
            *err = QStringLiteral("file %1 expands past its size of %2 bytes").arg(indexIn).arg(fd.expanded);
            return false;
        }
        md5.addData(QByteArrayView(data, n));
        if (out->write(data, n) != n) {
            *err = QStringLiteral("cannot write: %1").arg(out->errorString());
            return false;
        }
        return true;
    };

    quint64 todo = (fd.flags & kCompressed) ? fd.compressed : fd.expanded;
    while (todo > 0) {
        if (fd.flags & kCompressed) {
            char len2[2];
            if (todo < 2 || !r.read(len2, 2, err)) {
                if (err->isEmpty())
                    *err = QStringLiteral("file %1 is cut short").arg(indexIn);
                return false;
            }
            const quint16 len = le16(reinterpret_cast<const uchar *>(len2));
            if (len == 0 || quint64(len) + 2 > todo) {
                *err = QStringLiteral("file %1 has a damaged chunk").arg(indexIn);
                return false;
            }
            if (!r.read(in.data(), len, err))
                return false;
            in[len] = '\0';   // as unshield: a spare byte for inflate
            z_stream z{};
            if (inflateInit2(&z, -MAX_WBITS) != Z_OK) {
                *err = QStringLiteral("cannot start zlib");
                return false;
            }
            z.next_in = reinterpret_cast<Bytef *>(in.data());
            z.avail_in = uInt(len) + 1;
            int rc = Z_OK;
            while (rc != Z_STREAM_END) {
                z.next_out = reinterpret_cast<Bytef *>(buf.data());
                z.avail_out = uInt(kChunk);
                rc = inflate(&z, Z_NO_FLUSH);
                const qint64 n = kChunk - qint64(z.avail_out);
                if ((rc != Z_OK && rc != Z_STREAM_END) || (rc == Z_OK && n == 0 && z.avail_in == 0)) {
                    inflateEnd(&z);
                    *err = QStringLiteral("file %1 does not decompress (zlib %2)").arg(indexIn).arg(rc);
                    return false;
                }
                if (n > 0 && !put(buf.constData(), n)) {
                    inflateEnd(&z);
                    return false;
                }
            }
            inflateEnd(&z);
            todo -= quint64(len) + 2;
        } else {
            const qint64 n = qint64(std::min<quint64>(todo, quint64(kChunk)));
            if (!r.read(buf.data(), n, err) || !put(buf.constData(), n))
                return false;
            todo -= quint64(n);
        }
        if (progress)
            progress(qint64(written));
    }
    if (written != fd.expanded) {
        *err = QStringLiteral("file %1 is %2 bytes, the cabinet says %3").arg(indexIn).arg(written).arg(fd.expanded);
        return false;
    }
    // InstallShield 5 stores no usable MD5.
    if (d->major >= 6 && md5.result() != fd.md5) {
        *err = QStringLiteral("file %1 fails its MD5 check").arg(indexIn);
        return false;
    }
    return true;
}

ExtractResult extractIsCab(const QString &path, const QString &dest, const ArchiveLimits &limits,
                           const std::function<void(qint64, qint64)> &progress)
{
    ExtractResult r;
    IsCab cab;
    if (!cab.open(path, &r.error))
        return r;
    const QList<IsCabEntry> entries = cab.entries();
    qint64 total = 0;
    for (const IsCabEntry &e : entries)
        total += e.size;
    if (entries.size() > limits.maxFiles || total > limits.maxSize) {
        r.error = QStringLiteral("%1 files, %2 MB: over the extraction limits").arg(entries.size()).arg(total >> 20);
        return r;
    }
    qint64 done = 0;
    for (const IsCabEntry &e : entries) {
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
        const qint64 before = done;
        QString err;
        const bool ok = cab.extract(e.index, &out, &err, [&](qint64 n) {
            if (progress)
                progress(before + n, total);
        });
        out.close();
        if (!ok) {
            r.error = QStringLiteral("%1: %2").arg(e.path, err);
            return r;
        }
        done += e.size;
        ++r.files;
        r.bytes += e.size;
    }
    r.ok = true;
    return r;
}

} // namespace tb
