// SPDX-License-Identifier: EUPL-1.2
#include "floppy.h"
#include "util.h"

#include <QCryptographicHash>
#include <QDir>
#include <QFile>
#include <QFileInfo>
#include <QScopeGuard>
#include <QSet>

#include <algorithm>
#include <cerrno>
#include <cstring>
#include <fcntl.h>
#include <linux/fs.h>
#include <map>
#include <sys/ioctl.h>
#include <sys/stat.h>
#include <unistd.h>

namespace tb {

namespace {

constexpr qint64 kMaxFloppy = 4LL << 20;   // a .img past this is a CD or a hard disk

QString suffixOf(const QString &path)
{
    return QFileInfo(path).suffix().toLower();
}

QString nameOf(const QString &path)
{
    return QFileInfo(path).fileName();
}

quint16 u16(const QByteArray &b, qint64 at)
{
    return quint16(uchar(b[at]) | uchar(b[at + 1]) << 8);
}

quint32 u32(const QByteArray &b, qint64 at)
{
    return quint32(u16(b, at)) | quint32(u16(b, at + 2)) << 16;
}

std::optional<QByteArray> readSmall(const QString &path, QString *why)
{
    QFile f(path);
    if (!f.open(QIODevice::ReadOnly)) {
        *why = QStringLiteral("cannot open %1: %2").arg(nameOf(path), f.errorString());
        return std::nullopt;
    }
    if (f.size() > kMaxFloppy) {
        *why = QStringLiteral("%1 is too big for a floppy image").arg(nameOf(path));
        return std::nullopt;
    }
    return f.readAll();
}

// ImageDisk: an ASCII header ending in 0x1A, then per track its mode,
// cylinder, head (and flags), sector count, size code, the sector numbers,
// optional cylinder and head maps, and each sector as a type byte and its
// data: none (0), all of it (odd) or one byte repeated (even).
std::optional<QByteArray> decodeImd(const QByteArray &d, const QString &name, QString *why, int *missing)
{
    const auto bad = [&](const QString &what) {
        *why = QStringLiteral("%1 is not a good ImageDisk file: %2").arg(name, what);
        return std::nullopt;
    };
    if (!d.startsWith("IMD "))
        return bad(QStringLiteral("no IMD header"));
    qint64 pos = d.indexOf('\x1a');
    if (pos < 0)
        return bad(QStringLiteral("the comment does not end"));
    ++pos;
    struct Sector {
        int id;
        QByteArray data;
    };
    std::map<std::pair<int, int>, QList<Sector>> tracks;
    // Counted as the tracks are read: absent and one-byte sectors cost a
    // byte or two in the file, so a small file could claim gigabytes.
    qint64 total = 0;
    const auto need = [&](qint64 n) { return pos + n <= d.size(); };
    while (pos < d.size()) {
        if (!need(5))
            return bad(QStringLiteral("a track header is cut short"));
        const int cyl = uchar(d[pos + 1]), headByte = uchar(d[pos + 2]), n = uchar(d[pos + 3]),
                  code = uchar(d[pos + 4]);
        const int head = headByte & 0x3f;
        pos += 5;
        if (code > 6 && code != 0xff)
            return bad(QStringLiteral("sector size code %1").arg(code));
        if (!need(n))
            return bad(QStringLiteral("a sector map is cut short"));
        const QByteArray ids = d.mid(pos, n);
        pos += n;
        if (headByte & 0x80)
            pos += n;   // cylinder numbers the sectors claim; the physical one counts
        if (headByte & 0x40)
            pos += n;
        QList<int> sizes;
        if (code == 0xff) {
            if (!need(2 * n))
                return bad(QStringLiteral("a size table is cut short"));
            for (int i = 0; i < n; ++i)
                sizes << u16(d, pos + 2 * i);
            pos += 2 * n;
        } else {
            for (int i = 0; i < n; ++i)
                sizes << (128 << code);
        }
        for (const int size : std::as_const(sizes))
            total += size;
        if (total > kMaxFloppy)
            return bad(QStringLiteral("too big for a floppy"));
        if (tracks.count({cyl, head}))
            return bad(QStringLiteral("cylinder %1 head %2 comes twice").arg(cyl).arg(head));
        QList<Sector> &t = tracks[{cyl, head}];
        for (int i = 0; i < n; ++i) {
            if (!need(1))
                return bad(QStringLiteral("cylinder %1 head %2 is cut short").arg(cyl).arg(head));
            const int type = uchar(d[pos++]);
            const int size = sizes.at(i);
            if (type == 0) {
                t.append({uchar(ids[i]), QByteArray(size, '\0')});
                if (missing)
                    ++*missing;
            } else if (type > 8) {
                return bad(QStringLiteral("sector type %1").arg(type));
            } else if (type % 2) {
                if (!need(size))
                    return bad(QStringLiteral("cylinder %1 head %2 is cut short").arg(cyl).arg(head));
                t.append({uchar(ids[i]), d.mid(pos, size)});
                pos += size;
            } else {
                if (!need(1))
                    return bad(QStringLiteral("cylinder %1 head %2 is cut short").arg(cyl).arg(head));
                t.append({uchar(ids[i]), QByteArray(size, d[pos++])});
            }
        }
        std::stable_sort(t.begin(), t.end(), [](const Sector &a, const Sector &b) { return a.id < b.id; });
    }
    QByteArray out;
    out.reserve(total);
    for (const auto &[at, t] : tracks)
        for (const Sector &s : t)
            out += s.data;
    return out;
}

// The geometry of a FAT file system: from the boot sector's BIOS
// parameter block, or for a DOS 1 disk (none) from its media byte.
struct Bpb {
    int bps = 0, spc = 0, reserved = 0, fats = 0, rootEntries = 0, spf = 0;
    qint64 total = 0;
};

bool pow2(int v)
{
    return v > 0 && (v & (v - 1)) == 0;
}

std::optional<Bpb> bpbOf(const QByteArray &b)
{
    if (b.size() < 512)
        return std::nullopt;
    Bpb p;
    p.bps = u16(b, 11);
    p.spc = uchar(b[13]);
    p.reserved = u16(b, 14);
    p.fats = uchar(b[16]);
    p.rootEntries = u16(b, 17);
    p.total = u16(b, 19) ? u16(b, 19) : u32(b, 32);
    p.spf = u16(b, 22);
    if (pow2(p.bps) && p.bps >= 128 && p.bps <= 4096 && pow2(p.spc) && p.reserved >= 1 && p.fats >= 1 && p.fats <= 4
        && p.rootEntries > 0 && p.spf > 0 && p.total > 0)
        return p;
    // DOS 1: no parameter block; the media byte opens the FAT.
    if (b.size() < 513)
        return std::nullopt;
    struct Known {
        uchar media;
        qint64 size;
        Bpb p;
    };
    static const Known known[] = {
        {0xfe, 163840, {512, 1, 1, 2, 64, 1, 320}},
        {0xfc, 184320, {512, 1, 1, 2, 64, 2, 360}},
        {0xff, 327680, {512, 2, 1, 2, 112, 1, 640}},
        {0xfd, 368640, {512, 2, 1, 2, 112, 2, 720}},
    };
    for (const Known &k : known)
        if (uchar(b[512]) == k.media && b.size() >= k.size)
            return k.p;
    return std::nullopt;
}

QString cp437(const QByteArray &b)
{
    static const char16_t high[128] = {
        0x00c7, 0x00fc, 0x00e9, 0x00e2, 0x00e4, 0x00e0, 0x00e5, 0x00e7, 0x00ea, 0x00eb, 0x00e8, 0x00ef, 0x00ee, 0x00ec,
        0x00c4, 0x00c5, 0x00c9, 0x00e6, 0x00c6, 0x00f4, 0x00f6, 0x00f2, 0x00fb, 0x00f9, 0x00ff, 0x00d6, 0x00dc, 0x00a2,
        0x00a3, 0x00a5, 0x20a7, 0x0192, 0x00e1, 0x00ed, 0x00f3, 0x00fa, 0x00f1, 0x00d1, 0x00aa, 0x00ba, 0x00bf, 0x2310,
        0x00ac, 0x00bd, 0x00bc, 0x00a1, 0x00ab, 0x00bb, 0x2591, 0x2592, 0x2593, 0x2502, 0x2524, 0x2561, 0x2562, 0x2556,
        0x2555, 0x2563, 0x2551, 0x2557, 0x255d, 0x255c, 0x255b, 0x2510, 0x2514, 0x2534, 0x252c, 0x251c, 0x2500, 0x253c,
        0x255e, 0x255f, 0x255a, 0x2554, 0x2569, 0x2566, 0x2560, 0x2550, 0x256c, 0x2567, 0x2568, 0x2564, 0x2565, 0x2559,
        0x2558, 0x2552, 0x2553, 0x256b, 0x256a, 0x2518, 0x250c, 0x2588, 0x2584, 0x258c, 0x2590, 0x2580, 0x03b1, 0x00df,
        0x0393, 0x03c0, 0x03a3, 0x03c3, 0x00b5, 0x03c4, 0x03a6, 0x0398, 0x03a9, 0x03b4, 0x221e, 0x03c6, 0x03b5, 0x2229,
        0x2261, 0x00b1, 0x2265, 0x2264, 0x2320, 0x2321, 0x00f7, 0x2248, 0x00b0, 0x2219, 0x00b7, 0x221a, 0x207f, 0x00b2,
        0x25a0, 0x00a0};
    QString s;
    for (const char c : b)
        s += uchar(c) < 0x80 ? QChar(uchar(c)) : QChar(high[uchar(c) - 0x80]);
    return s;
}

class FatReader {
public:
    FatReader(const QByteArray &img, const Bpb &p) : m_img(img), m_p(p)
    {
        m_rootStart = qint64(p.reserved) + qint64(p.fats) * p.spf;
        m_dataStart = m_rootStart + (qint64(p.rootEntries) * 32 + p.bps - 1) / p.bps;
        m_clusters = (p.total - m_dataStart) / p.spc;
        m_fat16 = m_clusters >= 4085;
    }

    std::optional<FatVolume> read(QString *why)
    {
        m_why = why;
        if (m_clusters < 1)
            return fail(QStringLiteral("its FAT file system has no room for data"));
        if (m_clusters >= 65525)
            return fail(QStringLiteral("it is FAT32, which no floppy has"));
        const QByteArray root = sectors(m_rootStart, m_dataStart - m_rootStart);
        if (root.isNull())
            return fail(QStringLiteral("the root folder is past the end of the image"));
        FatVolume v;
        if (!walk(root, QString(), 0, &v))
            return std::nullopt;
        return v;
    }

private:
    std::nullopt_t fail(const QString &w)
    {
        *m_why = w;
        return std::nullopt;
    }

    QByteArray sectors(qint64 first, qint64 n) const
    {
        const qint64 at = first * m_p.bps, len = n * m_p.bps;
        if (at < 0 || at + len > m_img.size())
            return QByteArray();
        return m_img.mid(at, len);
    }

    quint32 next(quint32 c) const
    {
        const qint64 fat = qint64(m_p.reserved) * m_p.bps;
        if (m_fat16) {
            const qint64 at = fat + qint64(c) * 2;
            return at + 2 <= m_img.size() ? u16(m_img, at) : 0;
        }
        const qint64 at = fat + qint64(c) * 3 / 2;
        if (at + 2 > m_img.size())
            return 0;
        const quint16 v = u16(m_img, at);
        return c & 1 ? v >> 4 : v & 0xfff;
    }

    // The data of a cluster chain; null if the chain is broken.
    QByteArray chain(quint32 c, qint64 limit, const QString &what)
    {
        QByteArray out;
        const quint32 end = m_fat16 ? 0xfff8 : 0xff8;
        for (qint64 steps = 0; out.size() < limit; ++steps) {
            if (c < 2 || c >= quint32(m_clusters) + 2 || steps > m_clusters) {
                *m_why = QStringLiteral("%1 has a broken cluster chain (a damaged disk)").arg(what);
                return QByteArray();
            }
            const QByteArray s = sectors(m_dataStart + qint64(c - 2) * m_p.spc, m_p.spc);
            if (s.isNull()) {
                *m_why = QStringLiteral("%1 lies past the end of the image (a cut image)").arg(what);
                return QByteArray();
            }
            out += s;
            c = next(c);
            if (c >= end)
                break;
        }
        return out;
    }

    bool walk(const QByteArray &dir, const QString &prefix, int depth, FatVolume *v)
    {
        if (depth > 32) {
            *m_why = QStringLiteral("%1 is nested too deep").arg(prefix);
            return false;
        }
        QMap<int, QString> parts;
        int lfnSum = -1, lfnCount = 0;
        for (qint64 at = 0; at + 32 <= dir.size(); at += 32) {
            const QByteArray e = dir.mid(at, 32);
            if (e[0] == '\0')
                break;
            if (uchar(e[0]) == 0xe5) {
                parts.clear();
                continue;
            }
            const int attr = uchar(e[11]);
            if (attr == 0x0f) {
                const int ord = uchar(e[0]);
                if (ord & 0x40) {
                    parts.clear();
                    lfnSum = uchar(e[13]);
                    lfnCount = ord & 0x1f;
                }
                QString chars;
                for (int i : {1, 3, 5, 7, 9, 14, 16, 18, 20, 22, 24, 28, 30})
                    chars += QChar(u16(e, i));
                parts.insert(ord & 0x1f, chars);
                continue;
            }
            if (attr & 0x08) {
                if (prefix.isEmpty() && v->label.isEmpty())
                    v->label = cp437(e.left(11)).trimmed();
                parts.clear();
                continue;
            }
            if (e[0] == '.') {
                parts.clear();
                continue;
            }
            QByteArray shortName = e.left(11);
            if (uchar(shortName[0]) == 0x05)
                shortName[0] = char(0xe5);
            uchar sum = 0;
            for (int i = 0; i < 11; ++i)
                sum = uchar(((sum & 1) << 7) + (sum >> 1) + uchar(e[i]));
            QString name;
            if (lfnCount > 0 && lfnSum == sum && parts.size() == lfnCount && parts.firstKey() == 1
                && parts.lastKey() == lfnCount) {
                for (const QString &p : std::as_const(parts))
                    name += p;
                const qsizetype nul = name.indexOf(QChar(0));
                if (nul >= 0)
                    name.truncate(nul);
            }
            parts.clear();
            lfnCount = 0;
            if (name.isEmpty()) {
                QString base = cp437(shortName.left(8)), ext = cp437(shortName.mid(8, 3));
                while (base.endsWith(QLatin1Char(' ')))
                    base.chop(1);
                while (ext.endsWith(QLatin1Char(' ')))
                    ext.chop(1);
                // Windows NT keeps an all-lower-case name or extension as a flag.
                if (e[12] & 0x08)
                    base = base.toLower();
                if (e[12] & 0x10)
                    ext = ext.toLower();
                name = ext.isEmpty() ? base : base + QLatin1Char('.') + ext;
            }
            if (name.isEmpty() || name == QLatin1String(".") || name == QLatin1String("..")
                || name.contains(QLatin1Char('/')) || name.contains(QLatin1Char('\\'))
                || std::any_of(name.cbegin(), name.cend(), [](QChar c) { return c.unicode() < 0x20; })) {
                *m_why = QStringLiteral("%1 holds a name no FAT disk has (a damaged disk)")
                             .arg(prefix.isEmpty() ? QStringLiteral("the root folder") : prefix);
                return false;
            }
            const QString path = prefix.isEmpty() ? name : prefix + QLatin1Char('/') + name;
            if (v->entries.size() > 100000) {
                *m_why = QStringLiteral("the disk holds too many entries");
                return false;
            }
            FatEntry f;
            f.path = path;
            f.dir = attr & 0x10;
            const quint16 time = u16(e, 22), date = u16(e, 24);
            if (date) {
                const QDate dd(1980 + (date >> 9), (date >> 5) & 15, date & 31);
                const QTime tt((time >> 11) % 24, ((time >> 5) & 63) % 60, (time & 31) * 2 % 60);
                if (dd.isValid())
                    f.mtime = QDateTime(dd, tt);   // DOS kept local time, as Linux vfat reads it
            }
            const quint32 first = u16(e, 26);
            if (f.dir) {
                if (first == 0 || m_dirs.contains(first)) {
                    *m_why = QStringLiteral("%1 loops back on itself (a damaged disk)").arg(path);
                    return false;
                }
                m_dirs.insert(first);
                v->entries.append(f);
                const QByteArray sub = chain(first, qint64(m_clusters) * m_p.spc * m_p.bps, path);
                if (sub.isNull() || !walk(sub, path, depth + 1, v))
                    return false;
            } else {
                const qint64 size = u32(e, 28);
                // Files share no clusters, so together they fit in the data
                // area; entries naming one chain over and over would
                // otherwise be read out once each.
                m_fileBytes += size;
                if (m_fileBytes > m_clusters * m_p.spc * m_p.bps) {
                    *m_why = QStringLiteral("%1: the files are larger than the disk (a damaged disk)").arg(path);
                    return false;
                }
                if (size > 0) {
                    f.data = chain(first, size, path);
                    if (f.data.isNull())
                        return false;
                    if (f.data.size() < size) {
                        *m_why = QStringLiteral("%1 is cut short (a damaged disk)").arg(path);
                        return false;
                    }
                    f.data.truncate(size);
                }
                v->entries.append(f);
            }
        }
        return true;
    }

    const QByteArray &m_img;
    Bpb m_p;
    qint64 m_rootStart = 0, m_dataStart = 0, m_clusters = 0, m_fileBytes = 0;
    bool m_fat16 = false;
    QSet<quint32> m_dirs;
    QString *m_why = nullptr;
};

QString readSys(const QString &path)
{
    QFile f(path);
    return f.open(QIODevice::ReadOnly) ? QString::fromUtf8(f.readAll()).trimmed() : QString();
}

} // namespace

bool isFloppyImageName(const QString &path)
{
    const QString s = suffixOf(path);
    return s == QLatin1String("ima") || s == QLatin1String("imd") || s == QLatin1String("img");
}

bool isFloppyImage(const QString &path)
{
    const QString s = suffixOf(path);
    if (s == QLatin1String("ima") || s == QLatin1String("imd"))
        return true;
    if (s != QLatin1String("img"))
        return false;
    QFile f(path);
    if (!f.open(QIODevice::ReadOnly) || f.size() > kMaxFloppy)
        return false;
    // An ISO 9660 descriptor at sector 16, in 2048-byte or raw sectors.
    for (const qint64 at : {16LL * 2048 + 1, 16LL * 2352 + 17, 16LL * 2352 + 25, 16LL * 2336 + 9})
        if (f.seek(at) && f.read(5) == "CD001")
            return false;
    return true;
}

std::optional<QByteArray> floppySectors(const QString &path, QString *why, int *missing)
{
    QString dummy;
    if (!why)
        why = &dummy;
    if (missing)
        *missing = 0;
    if (!isFloppyImage(path)) {
        *why = QStringLiteral("%1 is not a floppy image").arg(nameOf(path));
        return std::nullopt;
    }
    const auto d = readSmall(path, why);
    if (!d)
        return std::nullopt;
    if (suffixOf(path) == QLatin1String("imd"))
        return decodeImd(*d, nameOf(path), why, missing);
    if (d->isEmpty()) {
        *why = QStringLiteral("%1 is empty").arg(nameOf(path));
        return std::nullopt;
    }
    return d;
}

std::optional<QString> floppyHash(const QString &path, QString *why, int *missing)
{
    const auto s = floppySectors(path, why, missing);
    if (!s)
        return std::nullopt;
    return QStringLiteral("floppy-sha256:")
           + QString::fromLatin1(QCryptographicHash::hash(*s, QCryptographicHash::Sha256).toHex());
}

std::optional<FatVolume> fatVolume(const QByteArray &sectors, QString *why)
{
    QString dummy;
    if (!why)
        why = &dummy;
    const auto p = bpbOf(sectors);
    if (!p) {
        *why = QStringLiteral("it has no FAT file system");
        return std::nullopt;
    }
    FatReader r(sectors, *p);
    return r.read(why);
}

FloppyAccess::~FloppyAccess() = default;

QList<FloppyDrive> SystemFloppies::drives()
{
    QList<FloppyDrive> out;
    for (int i = 0; i < 4; ++i) {
        const QString dev = QStringLiteral("/dev/fd%1").arg(i);
        struct stat st;
        if (stat(enc(dev).constData(), &st) == 0 && S_ISBLK(st.st_mode))
            out.append({dev, QStringLiteral("Floppy drive %1: (%2)").arg(QChar(u'A' + i)).arg(dev)});
    }
    // A USB floppy drive is a removable SCSI disk of 2.88 MB or less (in
    // 512-byte units); with no disk in it, it cannot be told from a card
    // reader, so it shows once a disk is in.
    const QDir sys(QStringLiteral("/sys/block"));
    for (const QString &n : sys.entryList({QStringLiteral("sd*")}, QDir::Dirs | QDir::System | QDir::NoDotAndDotDot)) {
        const QString base = sys.filePath(n);
        if (readSys(base + QStringLiteral("/removable")) != QLatin1String("1"))
            continue;
        const qint64 size = readSys(base + QStringLiteral("/size")).toLongLong();
        if (size <= 0 || size > 5760)
            continue;
        const QString model = (readSys(base + QStringLiteral("/device/vendor")) + QLatin1Char(' ')
                               + readSys(base + QStringLiteral("/device/model")))
                                  .simplified();
        const QString dev = QStringLiteral("/dev/") + n;
        out.append({dev, QStringLiteral("%1 (%2)").arg(model.isEmpty() ? QStringLiteral("USB floppy drive") : model, dev)});
    }
    return out;
}

bool SystemFloppies::read(const QString &device, const QString &dest, int *bad,
                          const std::function<void(qint64, qint64)> &progress, QString *why)
{
    *bad = 0;
    const int fd = ::open(enc(device).constData(), O_RDONLY | O_CLOEXEC);
    if (fd < 0) {
        const int e = errno;
        *why = e == ENXIO || e == ENOMEDIUM ? QStringLiteral("there is no disk in %1").arg(device)
               : e == EACCES ? QStringLiteral("cannot open %1: %2 (the floppy or disk group may be needed)")
                                   .arg(device, dec(strerror(e)))
                             : QStringLiteral("cannot open %1: %2").arg(device, dec(strerror(e)));
        return false;
    }
    const auto closeFd = qScopeGuard([fd] { ::close(fd); });
    quint64 devSize = 0;
    if (ioctl(fd, BLKGETSIZE64, &devSize) != 0)
        devSize = 0;
    QByteArray boot(512, '\0');
    const bool bootRead = pread(fd, boot.data(), 512, 0) == 512;
    if (!bootRead && devSize == 0) {
        *why = QStringLiteral("cannot read the disk in %1: %2").arg(device, dec(strerror(errno)));
        return false;
    }
    // The size the drive found the disk to be; the boot sector may say less.
    if (devSize == 0 && bootRead)
        if (const auto p = bpbOf(boot))
            devSize = quint64(p->total) * quint64(p->bps);
    if (devSize == 0 || qint64(devSize) > kMaxFloppy) {
        *why = QStringLiteral("cannot tell the size of the disk in %1").arg(device);
        return false;
    }
    QFile out(dest);
    if (!out.open(QIODevice::WriteOnly | QIODevice::Truncate)) {
        *why = QStringLiteral("cannot write %1: %2").arg(dest, out.errorString());
        return false;
    }
    const qint64 total = qint64(devSize);
    constexpr qint64 kChunk = 18 * 512;
    QByteArray buf(kChunk, '\0');
    for (qint64 at = 0; at < total; at += kChunk) {
        const qint64 n = qMin(kChunk, total - at);
        if (pread(fd, buf.data(), size_t(n), at) != n) {
            // Sector by sector; what still fails is zeros.
            for (qint64 s = 0; s < n; s += 512) {
                if (pread(fd, buf.data() + s, 512, at + s) != 512) {
                    std::memset(buf.data() + s, 0, 512);
                    ++*bad;
                }
            }
        }
        if (out.write(buf.constData(), n) != n) {
            *why = QStringLiteral("cannot write %1: %2").arg(dest, out.errorString());
            return false;
        }
        if (progress)
            progress(at + n, total);
    }
    if (!out.flush()) {
        *why = QStringLiteral("cannot write %1: %2").arg(dest, out.errorString());
        return false;
    }
    return true;
}

} // namespace tb
