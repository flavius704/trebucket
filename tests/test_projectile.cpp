// SPDX-License-Identifier: EUPL-1.2
// The projectile language: what it refuses before running, and what a run
// does to the folder. The person and the network are stand-ins.
#include "core/archive.h"
#include "core/bps.h"
#include "core/convert.h"
#include "core/disc.h"
#include "core/discstrip.h"
#include "core/floppy.h"
#include "core/hash.h"
#include "core/bukadat.h"
#include "core/iscab.h"
#include "core/library.h"
#include "core/libs.h"
#include "core/patch.h"
#include "core/projectile.h"
#include "core/projectilerun.h"
#include "core/rip.h"
#include "core/settings.h"
#include "core/util.h"

#include <QBuffer>
#include <QCryptographicHash>
#include <QDir>
#include <QFile>
#include <QFileInfo>
#include <QJsonArray>
#include <QJsonDocument>
#include <QJsonObject>
#include <QProcess>
#include <QRandomGenerator>
#include <QRegularExpression>
#include <QTemporaryDir>
#include <QTest>

#include <archive.h>
#include <archive_entry.h>
#include <sys/stat.h>
#include <unistd.h>
#include <zlib.h>

using namespace tb;
using namespace tb::projectile;

namespace {

const QByteArray kHead = "projectile(1, \"t\", \"1.0\");\nworkdir(\"game\");\n";

class FakeHost : public Host {
public:
    QStringList lines, scriptLines;
    QList<Prompt> prompts;
    QList<Answer> answers;              // in order; then Nobody
    QList<std::optional<QString>> files;
    void say(const QString &l, bool fromScript) override { (fromScript ? scriptLines : lines) << l; }
    void progress(const QString &, qint64, qint64) override {}
    Answer ask(const Prompt &p) override
    {
        prompts << p;
        return answers.isEmpty() ? Answer::Nobody : answers.takeFirst();
    }
    std::optional<QString> askFile(const QString &) override
    {
        return files.isEmpty() ? std::nullopt : files.takeFirst();
    }
};

// A drive with whatever disc a test puts in it.
class FakeDrives : public DriveAccess {
public:
    QList<OpticalDrive> list{{QStringLiteral("/dev/sr0"), QStringLiteral("MATSHITA"), QStringLiteral("DVD-RAM UJ890AS"),
                              QStringLiteral("1.00")}};
    std::optional<DriveToc> disc;      // nullopt: the tray is empty
    QByteArray iso;                    // what readIso gives, and the files listed
    int isoReads = 0;
    int retries = 32;                  // the drive's read retries
    QList<int> retriesSet;             // what setReadRetries was given
    bool retriesFixed = false;         // the drive takes no setting
    QList<OpticalDrive> drives() override { return list; }
    std::optional<DriveToc> toc(const QString &device, QString *why) override
    {
        if (!disc)
            *why = QStringLiteral("there is no disc in %1").arg(device);
        return disc;
    }
    bool readIso(const QString &, const QString &dest, const std::function<void(qint64, qint64)> &progress,
                 QString *why) override
    {
        ++isoReads;
        QFile f(dest);
        if (!f.open(QIODevice::WriteOnly) || f.write(iso) != iso.size()) {
            *why = f.errorString();
            return false;
        }
        progress(iso.size(), iso.size());
        return true;
    }
    std::optional<QList<IsoExtent>> files(const QString &, QString *why) override
    {
        return isoExtents([&](qint64 lba, QByteArray *b) {
            *b = iso.mid(lba * 2048, 2048);
            return b->size() == 2048;
        }, why);
    }
    std::optional<int> readRetries(const QString &, QString *) override { return retries; }
    bool setReadRetries(const QString &, int count, QString *why) override
    {
        if (retriesFixed) {
            *why = QStringLiteral("refused");
            return false;
        }
        retriesSet << count;
        retries = count;
        return true;
    }
};

// A floppy drive holding whatever disk a test puts in it.
class FakeFloppies : public FloppyAccess {
public:
    QList<FloppyDrive> list{{QStringLiteral("/dev/fd0"), QStringLiteral("Floppy drive A: (/dev/fd0)")}};
    std::optional<QByteArray> disk;    // nullopt: no disk
    QList<int> badSectors;             // read as zeros
    int reads = 0;
    QList<FloppyDrive> drives() override { return list; }
    bool read(const QString &device, const QString &dest, int *bad, const std::function<void(qint64, qint64)> &progress,
              QString *why) override
    {
        ++reads;
        *bad = 0;
        if (!disk) {
            *why = QStringLiteral("there is no disk in %1").arg(device);
            return false;
        }
        QByteArray d = *disk;
        for (int s : badSectors) {
            d.replace(s * 512, 512, QByteArray(512, '\0'));
            ++*bad;
        }
        QFile f(dest);
        if (!f.open(QIODevice::WriteOnly) || f.write(d) != d.size()) {
            *why = f.errorString();
            return false;
        }
        progress(d.size(), d.size());
        return true;
    }
};

// A 1.44 MB FAT12 disk, built by hand: what DOS and Windows 95 wrote.
struct FatItem {
    QByteArray shortName;              // "README  TXT", 11 bytes
    QString longName;                  // a VFAT name, if any
    QByteArray data;
    QList<FatItem> kids;               // a folder if dir
    bool dir = false;
    uchar ntCase = 0;                  // 0x08 lower-case name, 0x10 extension
};

QByteArray fatOf(const QList<FatItem> &root, const QByteArray &label)
{
    QByteArray img(2880 * 512, '\0');
    const auto w16 = [&](qint64 at, int v) {
        img[at] = char(v & 0xff);
        img[at + 1] = char(v >> 8 & 0xff);
    };
    img.replace(0, 3, QByteArray("\xeb\x3c\x90", 3));
    img.replace(3, 8, "MSDOS5.0");
    w16(11, 512);
    img[13] = 1;
    w16(14, 1);
    img[16] = 2;
    w16(17, 224);
    w16(19, 2880);
    img[21] = char(0xf0);
    w16(22, 9);
    w16(24, 18);
    w16(26, 2);
    img[510] = 0x55;
    img[511] = char(0xaa);
    const auto setFat = [&](int c, int v) {
        for (int copy = 0; copy < 2; ++copy) {
            const qint64 at = 512 + copy * 9 * 512 + c * 3 / 2;
            int cur = uchar(img[at]) | uchar(img[at + 1]) << 8;
            cur = c & 1 ? (cur & 0x000f) | v << 4 : (cur & 0xf000) | v;
            w16(at, cur);
        }
    };
    setFat(0, 0xff0);
    setFat(1, 0xfff);
    int next = 2;
    const auto chain = [&](const QByteArray &data) {
        const int n = int((data.size() + 511) / 512), first = next;
        for (int i = 0; i < n; ++i) {
            img.replace((33 + next - 2) * 512, qMin<qint64>(512, data.size() - i * 512), data.mid(i * 512, 512));
            setFat(next, i + 1 < n ? next + 1 : 0xfff);
            ++next;
        }
        return first;
    };
    const auto entry = [](const QByteArray &name, int attr, int first, qint64 size, uchar ntCase) {
        QByteArray e(32, '\0');
        e.replace(0, 11, name.leftJustified(11, ' ', true));
        e[11] = char(attr);
        e[12] = char(ntCase);
        e[22] = char(0x20);            // 04:01:00
        e[23] = char(0x20);
        e[24] = char(0x67);            // 1996-03-07
        e[25] = char(0x20);
        e[26] = char(first & 0xff);
        e[27] = char(first >> 8);
        for (int i = 0; i < 4; ++i)
            e[28 + i] = char(size >> (8 * i) & 0xff);
        return e;
    };
    std::function<QByteArray(const QList<FatItem> &, int, int)> dir = [&](const QList<FatItem> &items, int self,
                                                                         int parent) {
        QByteArray out;
        if (self) {
            out += entry(".", 0x10, self, 0, 0);
            out += entry("..", 0x10, parent, 0, 0);
        } else if (!label.isEmpty()) {
            out += entry(label, 0x08, 0, 0, 0);
        }
        for (const FatItem &it : items) {
            if (!it.longName.isEmpty()) {
                uchar sum = 0;
                for (int i = 0; i < 11; ++i)
                    sum = uchar(((sum & 1) << 7) + (sum >> 1) + uchar(it.shortName[i]));
                QList<ushort> u;
                for (QChar c : it.longName)
                    u << c.unicode();
                u << 0;
                while (u.size() % 13)
                    u << 0xffff;
                const int parts = int(u.size() / 13);
                for (int k = parts; k >= 1; --k) {
                    QByteArray l(32, '\0');
                    l[0] = char(k | (k == parts ? 0x40 : 0));
                    l[11] = 0x0f;
                    l[13] = char(sum);
                    const int at[] = {1, 3, 5, 7, 9, 14, 16, 18, 20, 22, 24, 28, 30};
                    for (int i = 0; i < 13; ++i) {
                        l[at[i]] = char(u[(k - 1) * 13 + i] & 0xff);
                        l[at[i] + 1] = char(u[(k - 1) * 13 + i] >> 8);
                    }
                    out += l;
                }
            }
            if (it.dir) {
                const int c = next++;
                setFat(c, 0xfff);
                const QByteArray sub = dir(it.kids, c, self);
                img.replace((33 + c - 2) * 512, sub.size(), sub);
                out += entry(it.shortName, 0x10, c, 0, it.ntCase);
            } else {
                out += entry(it.shortName, 0x20, it.data.isEmpty() ? 0 : chain(it.data), it.data.size(), it.ntCase);
            }
        }
        return out;
    };
    const QByteArray r = dir(root, 0, 0);
    img.replace(19 * 512, r.size(), r);
    return img;
}

// The same disk as an ImageDisk file: sectors in interleaved order, a
// sector of one byte compressed, and `gone` sectors left without data.
QByteArray imdOf(const QByteArray &img, const QList<int> &gone = {})
{
    QByteArray out = "IMD 1.18: 07/11/2026 12:00:00\r\ntest disk\x1a";
    const int order[18] = {1, 10, 2, 11, 3, 12, 4, 13, 5, 14, 6, 15, 7, 16, 8, 17, 9, 18};
    for (int cyl = 0; cyl < 80; ++cyl)
        for (int head = 0; head < 2; ++head) {
            out += char(5);
            out += char(cyl);
            out += char(head);
            out += char(18);
            out += char(2);
            for (int id : order)
                out += char(id);
            for (int id : order) {
                const int lba = (cyl * 2 + head) * 18 + id - 1;
                const QByteArray s = img.mid(lba * 512, 512);
                if (gone.contains(lba))
                    out += char(0);
                else if (s.count(s[0]) == 512)
                    out += char(2) + QByteArray(1, s[0]);
                else
                    out += char(1) + s;
            }
        }
    return out;
}

class FakeFetcher : public Fetcher {
public:
    QMap<QString, QByteArray> site;
    QStringList asked;
    bool get(const QString &url, const QString &dest, qint64 maxSize, const std::function<void(qint64, qint64)> &,
             QString *why) override
    {
        asked << url;
        const auto it = site.constFind(url);
        if (it == site.cend()) {
            *why = QStringLiteral("HTTP 404");
            return false;
        }
        if (it->size() > maxSize) {
            *why = QStringLiteral("too big");
            return false;
        }
        QFile f(dest);
        return f.open(QIODevice::WriteOnly) && f.write(*it) == it->size();
    }
};

struct Item {
    QString name;
    QByteArray data;
    QString link = {};
};

void writeArchive(const QString &path, const QList<Item> &entries, bool tarGz = false)
{
    archive *a = archive_write_new();
    if (tarGz) {
        archive_write_set_format_pax_restricted(a);
        archive_write_add_filter_gzip(a);
    } else {
        archive_write_set_format_zip(a);
    }
    archive_write_open_filename(a, enc(path).constData());
    for (const Item &e : entries) {
        archive_entry *en = archive_entry_new();
        archive_entry_set_pathname(en, enc(e.name).constData());
        if (!e.link.isEmpty()) {
            archive_entry_set_filetype(en, AE_IFLNK);
            archive_entry_set_symlink(en, enc(e.link).constData());
            archive_entry_set_perm(en, 0777);
        } else {
            archive_entry_set_filetype(en, AE_IFREG);
            archive_entry_set_perm(en, 0644);
            archive_entry_set_size(en, e.data.size());
        }
        archive_write_header(a, en);
        if (e.link.isEmpty())
            archive_write_data(a, e.data.constData(), size_t(e.data.size()));
        archive_entry_free(en);
    }
    archive_write_close(a);
    archive_write_free(a);
}

void put(const QString &path, const QByteArray &data)
{
    QDir().mkpath(QFileInfo(path).absolutePath());
    QFile f(path);
    QVERIFY(f.open(QIODevice::WriteOnly));
    f.write(data);
}

// An ISO 9660 image of `entries`, as libarchive writes one.
QByteArray isoOf(const QList<Item> &entries, const char *label = nullptr, bool joliet = true)
{
    QTemporaryDir d;
    const QString path = d.filePath(QStringLiteral("x.iso"));
    archive *a = archive_write_new();
    archive_write_set_format_iso9660(a);
    if (label)
        archive_write_set_option(a, "iso9660", "volume-id", label);
    if (!joliet)
        archive_write_set_option(a, "iso9660", "joliet", nullptr);
    archive_write_open_filename(a, enc(path).constData());
    for (const Item &e : entries) {
        archive_entry *en = archive_entry_new();
        archive_entry_set_pathname(en, enc(e.name).constData());
        archive_entry_set_filetype(en, AE_IFREG);
        archive_entry_set_perm(en, 0644);
        archive_entry_set_size(en, e.data.size());
        archive_write_header(a, en);
        archive_write_data(a, e.data.constData(), size_t(e.data.size()));
        archive_entry_free(en);
    }
    archive_write_close(a);
    archive_write_free(a);
    QFile f(path);
    if (!f.open(QIODevice::ReadOnly))
        return {};
    return f.readAll();
}

// The same sectors as a raw image: sync, header, the data at `at`, and
// whatever a sector of `size` has after it left as zeros.
QByteArray rawOf(const QByteArray &iso, int size, int at)
{
    QByteArray out;
    for (qsizetype i = 0; i < iso.size(); i += 2048) {
        QByteArray s(size, '\0');
        s.replace(0, 12, QByteArray("\x00\xff\xff\xff\xff\xff\xff\xff\xff\xff\xff\x00", 12));
        s[15] = char(at == 16 ? 1 : 2);
        s.replace(at, 2048, iso.mid(i, 2048));
        out += s;
    }
    return out;
}

// An Alcohol 120% .mds (version 1) for game.mdf, written as "*.mdf". The
// tracks lie end to end in the file; a track's pregap is on the disc only.
struct MdsTrack {
    bool audio;
    int size;
    qint64 sectors;
    qint64 pregap;
};

QByteArray mdsOf(const QList<MdsTrack> &tracks)
{
    const int n = int(tracks.size());
    const int sessionAt = 0x58, blocksAt = sessionAt + 24, extraAt = blocksAt + 80 * (n + 1);
    const int footerAt = extraAt + 8 * n, nameAt = footerAt + 8;
    QByteArray d(nameAt + 6, '\0');
    const auto w = [&](int at, quint64 v, int bytes) {
        for (int i = 0; i < bytes; ++i)
            d[at + i] = char(v >> (8 * i));
    };
    d.replace(0, 16, "MEDIA DESCRIPTOR");
    w(0x10, 1, 1);
    w(0x11, 5, 1);
    w(0x14, 1, 2);
    w(0x50, sessionAt, 4);
    qint64 lba = 0, offset = 0;
    for (int i = 0; i < n; ++i) {
        const MdsTrack &t = tracks.at(i);
        if (i)
            lba += t.pregap;
        const int b = blocksAt + 80 * i;
        w(b, t.audio ? 0xA9 : 0xAA, 1);
        w(b + 4, quint64(i + 1), 1);
        w(b + 12, quint64(extraAt + 8 * i), 4);
        w(b + 16, quint64(t.size), 2);
        w(b + 36, quint64(lba), 4);
        w(b + 40, quint64(offset), 8);
        w(b + 48, 1, 4);
        w(b + 52, quint64(footerAt), 4);
        w(extraAt + 8 * i, quint64(t.pregap), 4);
        w(extraAt + 8 * i + 4, quint64(t.sectors), 4);
        lba += t.sectors;
        offset += t.sectors * t.size;
    }
    const int lo = blocksAt + 80 * n;
    w(lo + 4, 0xA2, 1);
    w(lo + 9, quint64((lba + 150) / 4500), 1);
    w(lo + 10, quint64((lba + 150) / 75 % 60), 1);
    w(lo + 11, quint64((lba + 150) % 75), 1);
    w(sessionAt, quint64(quint32(-150)), 4);
    w(sessionAt + 4, quint64(lba), 4);
    w(sessionAt + 8, 1, 2);
    w(sessionAt + 10, quint64(n + 1), 1);
    w(sessionAt + 12, 1, 2);
    w(sessionAt + 14, quint64(n), 2);
    w(sessionAt + 20, quint64(blocksAt), 4);
    w(footerAt, quint64(nameAt), 4);
    d.replace(nameAt, 5, "*.mdf");
    return d;
}

// "mm:ss:ff" of a sector count, as a .cue writes it.
QByteArray msfOf(qint64 sectors)
{
    return QByteArray::number(sectors / 4500).rightJustified(2, '0') + ":"
           + QByteArray::number(sectors / 75 % 60).rightJustified(2, '0') + ":"
           + QByteArray::number(sectors % 75).rightJustified(2, '0');
}

// The disc hash of an .iso: its sectors up to the volume space size.
QString discHashOf(const QByteArray &iso)
{
    const char *p = iso.constData() + 16 * 2048 + 80;
    const qint64 blocks = qint64(uchar(p[0]) | uchar(p[1]) << 8 | uchar(p[2]) << 16 | uchar(p[3]) << 24);
    return QStringLiteral("disc-sha256:")
           + QString::fromLatin1(QCryptographicHash::hash(iso.left(blocks * 2048), QCryptographicHash::Sha256).toHex());
}

QByteArray slurp(const QString &path)
{
    QFile f(path);
    return f.open(QIODevice::ReadOnly) ? f.readAll() : QByteArray();
}

void setLe(QByteArray &b, qsizetype at, quint64 v, int n)
{
    for (int i = 0; i < n; ++i)
        b[at + i] = char((v >> (8 * i)) & 0xff);
}

QByteArray leOf(quint64 v, int n)
{
    QByteArray b(n, '\0');
    setLe(b, 0, v, n);
    return b;
}

// A file of an InstallShield cabinet set. One with `cut` keeps that many of
// its stored bytes at the end of `volume` and the rest at the start of the
// next one.
struct CabFile {
    QString group, dir, name;
    QByteArray data;
    bool compress = true;
    bool obfuscate = false;
    int volume = 1;
    qint64 cut = -1;
    int link = -1;          // InstallShield 6: the file stored for this one
    bool invalid = false;
    bool badMd5 = false;
};

// As InstallShield stores it: 700-byte pieces, each a 16-bit length and a
// raw deflate stream, optionally obfuscated as a whole.
QByteArray cabStored(const CabFile &f)
{
    QByteArray s;
    if (f.compress) {
        for (qsizetype i = 0; i < f.data.size(); i += 700) {
            const QByteArray piece = f.data.mid(i, 700);
            z_stream z{};
            deflateInit2(&z, 9, Z_DEFLATED, -MAX_WBITS, 8, Z_DEFAULT_STRATEGY);
            QByteArray out(qsizetype(deflateBound(&z, uLong(piece.size()))) + 16, '\0');
            z.next_in = reinterpret_cast<Bytef *>(const_cast<char *>(piece.constData()));
            z.avail_in = uInt(piece.size());
            z.next_out = reinterpret_cast<Bytef *>(out.data());
            z.avail_out = uInt(out.size());
            deflate(&z, Z_FINISH);
            out.resize(qsizetype(z.total_out));
            deflateEnd(&z);
            s += leOf(quint64(out.size()), 2) + out;
        }
    } else {
        s = f.data;
    }
    if (f.obfuscate)
        for (qsizetype i = 0; i < s.size(); ++i) {
            const uchar p = uchar(uchar(s[i]) + uchar(i % 0x47));
            s[i] = char(uchar((p << 2) | (p >> 6)) ^ 0xd5);
        }
    return s;
}

// A header and its volumes as InstallShield 5 or 6 writes them, under
// `names` (the header's, then one per volume).
QList<Item> cabSet(int major, const QList<CabFile> &files, const QStringList &names)
{
    const quint32 version = major <= 5 ? 0x01005201u : (2u << 24) | quint32(major * 100);
    int volumes = 1;
    for (const CabFile &f : files)
        volumes = std::max(volumes, f.volume + (f.cut >= 0 ? 1 : 0));
    Q_ASSERT(names.size() == volumes + 1);
    struct Part {
        qint64 offset = 0, size = 0, expanded = 0;
    };
    QList<QByteArray> vol(volumes, QByteArray(0x200, '\0'));
    QList<QMap<int, Part>> parts(volumes);
    QList<QByteArray> stored;
    QList<quint64> dataOffset;
    for (int i = 0; i < files.size(); ++i) {
        const CabFile &f = files.at(i);
        if (f.link >= 0) {
            stored << QByteArray();
            dataOffset << dataOffset.at(f.link);
            continue;
        }
        const QByteArray s = cabStored(f);
        stored << s;
        QByteArray &v = vol[f.volume - 1];
        const qint64 keep = f.cut >= 0 ? f.cut : s.size();
        dataOffset << quint64(v.size());
        parts[f.volume - 1].insert(i, {v.size(), keep, f.compress ? f.data.size() : keep});
        v += s.left(keep);
        if (f.cut >= 0) {
            QByteArray &w = vol[f.volume];
            parts[f.volume].insert(i, {w.size(), s.size() - keep, f.compress ? f.data.size() : s.size() - keep});
            w += s.mid(keep);
        }
    }
    for (int n = 0; n < volumes; ++n) {
        QByteArray h = leOf(0x28635349, 4) + leOf(version, 4) + leOf(0, 4) + leOf(0x200, 4) + leOf(0, 4);
        const QMap<int, Part> &p = parts.at(n);
        const int first = p.isEmpty() ? 0 : p.firstKey();
        const int last = p.isEmpty() ? 0 : p.lastKey();
        const Part a = p.value(first), z = p.value(last);
        if (major <= 5)
            h += leOf(0x200, 4) + leOf(0, 4) + leOf(quint64(first), 4) + leOf(quint64(last), 4)
                 + leOf(quint64(a.offset), 4) + leOf(quint64(a.expanded), 4) + leOf(quint64(a.size), 4)
                 + leOf(quint64(z.offset), 4) + leOf(quint64(z.expanded), 4) + leOf(quint64(z.size), 4);
        else
            h += leOf(0x200, 8) + leOf(quint64(first), 4) + leOf(quint64(last), 4) + leOf(quint64(a.offset), 8)
                 + leOf(quint64(a.expanded), 8) + leOf(quint64(a.size), 8) + leOf(quint64(z.offset), 8)
                 + leOf(quint64(z.expanded), 8) + leOf(quint64(z.size), 8);
        vol[n].replace(0, h.size(), h);
    }

    // The header: the descriptor, with the file table at 0x300 and strings,
    // file descriptors and file groups after it.
    QStringList dirs, groups;
    for (const CabFile &f : files) {
        if (!dirs.contains(f.dir))
            dirs << f.dir;
        if (!groups.contains(f.group))
            groups << f.group;
    }
    const quint32 fto = 0x300;
    const int nd = int(dirs.size()), nf = int(files.size());
    QByteArray d(fto + 4 * (nd + nf), '\0');
    const auto fromTable = [&](const QByteArray &b) {
        const quint32 o = quint32(d.size()) - fto;
        d += b;
        return o;
    };
    const auto fromStart = [&](const QByteArray &b) {
        const quint32 o = quint32(d.size());
        d += b;
        return o;
    };
    for (int i = 0; i < nd; ++i)
        setLe(d, fto + 4 * i, fromTable(dirs.at(i).toLatin1() + '\0'), 4);
    QList<quint32> nameAt;
    for (const CabFile &f : files)
        nameAt << fromTable(f.name.toLatin1() + '\0');
    const quint32 fto2 = major > 5 ? quint32(d.size()) - fto : 0;
    for (int i = 0; i < nf; ++i) {
        const CabFile &f = files.at(i);
        const int si = f.link >= 0 ? f.link : i;
        const CabFile &t = files.at(si);
        quint16 flags = quint16((t.compress ? 4 : 0) | (t.obfuscate ? 2 : 0) | (f.invalid ? 8 : 0));
        if (major > 5 && t.cut >= 0)
            flags |= 1;
        const quint64 expanded = quint64(t.data.size());
        const quint64 compressed = t.compress ? quint64(stored.at(si).size()) : expanded;
        QByteArray md5 = QCryptographicHash::hash(t.data, QCryptographicHash::Md5);
        if (f.badMd5)
            md5[0] = char(md5[0] ^ 1);
        if (major <= 5) {
            const QByteArray e = leOf(nameAt.at(i), 4) + leOf(quint64(dirs.indexOf(f.dir)), 4) + leOf(flags, 2)
                                 + leOf(expanded, 4) + leOf(compressed, 4) + QByteArray(0x14, '\0')
                                 + leOf(dataOffset.at(i), 4) + md5;
            setLe(d, fto + 4 * (nd + i), fromTable(e), 4);
        } else {
            d += leOf(flags, 2) + leOf(expanded, 8) + leOf(compressed, 8) + leOf(dataOffset.at(i), 8) + md5
                 + QByteArray(16, '\0') + leOf(nameAt.at(i), 4) + leOf(quint64(dirs.indexOf(f.dir)), 2)
                 + QByteArray(12, '\0') + leOf(quint64(f.link >= 0 ? f.link : 0), 4) + leOf(0, 4)
                 + QByteArray(1, f.link >= 0 ? '\1' : '\0') + leOf(quint64(t.volume), 2);
        }
    }
    // All groups chained in the first slot.
    quint32 previous = 0;
    for (const QString &g : std::as_const(groups)) {
        int first = -1, last = -1;
        for (int i = 0; i < nf; ++i)
            if (files.at(i).group == g) {
                if (first < 0)
                    first = i;
                last = i;
            }
        const quint32 name = fromStart(g.toLatin1() + '\0');
        const quint32 desc = fromStart(leOf(name, 4) + QByteArray(major <= 5 ? 0x48 : 0x12, '\0')
                                       + leOf(quint64(first), 4) + leOf(quint64(last), 4) + QByteArray(16, '\0'));
        const quint32 node = fromStart(leOf(name, 4) + leOf(desc, 4) + leOf(0, 4));
        setLe(d, previous ? previous + 8 : 0x3e, node, 4);
        previous = node;
    }
    setLe(d, 0x0c, fto, 4);
    setLe(d, 0x14, quint64(d.size()) - fto, 4);
    setLe(d, 0x18, quint64(d.size()) - fto, 4);
    setLe(d, 0x1c, quint64(nd), 4);
    setLe(d, 0x28, quint64(nf), 4);
    setLe(d, 0x2c, fto2, 4);
    QByteArray hdr = leOf(0x28635349, 4) + leOf(version, 4) + leOf(0, 4) + leOf(0x200, 4) + leOf(quint64(d.size()), 4);
    hdr += QByteArray(0x200 - hdr.size(), '\0') + d;

    QList<Item> out{{names.at(0), hdr}};
    for (int n = 0; n < volumes; ++n)
        out << Item{names.at(n + 1), vol.at(n)};
    return out;
}

// An InstallShield 5 set over three volumes: big.bin goes on in volume 2
// right after a whole chunk, at volume 1's very end (what unshield 1.6.2
// loses), and raw.bin goes on in volume 3 from the middle of its bytes.
QList<CabFile> cabFiles5()
{
    QByteArray big;
    for (int i = 0; i < 5000; ++i)
        big += QByteArray::number(i * 7919 % 10007) + ' ';
    QByteArray raw;
    for (int i = 0; i < 3000; ++i)
        raw += char(i * 31 % 251);
    CabFile b{"Support", "DATA\\SUB", "big.bin", big};
    const QByteArray s = cabStored(b);
    b.cut = 2 + (uchar(s[0]) | uchar(s[1]) << 8);
    return {{"Program Files", "DATA", "a.txt", QByteArray(3000, 'a') + "end"},
            {"Program Files", "", QString::fromUtf8("café.txt"), "plain\n", false},
            {"Program Files", "DATA", "gone.txt", "x", true, false, 1, -1, -1, true},
            b,
            {"Support", "", "raw.bin", raw, false, false, 2, 1000},
            {"Support", "", "tail.dat", "tail\n", true, false, 3}};
}

const QStringList kCabNames5{"DATA1.HDR", "data1.cab", "Data2.CAB", "DATA3.cab"};

// Writes `items` into `dir`.
void putAll(const QString &dir, const QList<Item> &items)
{
    for (const Item &i : items)
        put(dir + QLatin1Char('/') + i.name, i.data);
}

QString shaOf(const QByteArray &data)
{
    QTemporaryDir d;
    const QString p = d.filePath(QStringLiteral("x"));
    put(p, data);
    QString err;
    return QStringLiteral("sha256:") + QString::fromLatin1(sha256File(p, &err));
}

QString errors(const QByteArray &body, const QStringList &bundled = {})
{
    Script s;
    QStringList texts;
    for (const Issue &i : parse(body, &s, &bundled))
        texts << i.text();
    return texts.join(QLatin1Char('\n'));
}

} // namespace

class TestProjectile : public QObject {
    Q_OBJECT

    QTemporaryDir m_dir;
    int m_n = 0;

    QString collection() const { return m_dir.filePath(QStringLiteral("games")); }
    QString folder() const { return collection() + QStringLiteral("/game"); }

    // A fresh package; `extra` holds its bundled files.
    Package package(const QByteArray &body) { return package(body, QList<Item>()); }

    Package package(const QByteArray &body, const QList<Item> &extra) { return packageOf(kHead + body, extra); }

    // Without workdir(): the run happens in a scratch folder.
    Package scratchPackage(const QByteArray &body, const QList<Item> &extra = {})
    {
        return packageOf("projectile(1, \"lib\", \"1.0\");\n" + body, extra);
    }

    static QString scratchParent() { return configDir() + QStringLiteral("/scratch"); }

    Package packageOf(const QByteArray &script, const QList<Item> &extra)
    {
        QList<Item> all{{QStringLiteral("projectile.txt"), script}};
        all += extra;
        const QString path = m_dir.filePath(QStringLiteral("p%1.projectile").arg(++m_n));
        writeArchive(path, all);
        Package p;
        QList<Issue> issues;
        QString err;
        if (!openPackage(path, &p, &issues, &err)) {
            for (const Issue &i : std::as_const(issues))
                err += i.text() + QLatin1Char('\n');
            qFatal("package does not open: %s", qPrintable(err));
        }
        return p;
    }

    // A package with p<n>.bundle beside it, holding `bundle`; the script pins
    // that bundle, or (pinIt false) another one.
    Package bundledPackage(const QByteArray &body, const QList<Item> &bundle, bool pinIt = true)
    {
        const QString b = m_dir.filePath(QStringLiteral("p%1.bundle").arg(m_n + 1));
        writeArchive(b, bundle);
        QString err;
        const QByteArray sha = pinIt ? sha256File(b, &err) : QByteArray(64, '0');
        return packageOf(kHead + "bundle(\"sha256:" + sha + "\");\n" + body, {});
    }

    // A package with p<n>.bundle (`main`, if not empty) and p<n>-gray.bundle
    // (`gray`) beside it; the script pins the main one if there is one and
    // the gray one when grayPin, else another hash for gray.
    Package grayPackage(const QByteArray &body, const QList<Item> &main, const QList<Item> &gray, bool grayPin = true,
                        bool writeGray = true)
    {
        QByteArray head = kHead;
        QString err;
        if (!main.isEmpty()) {
            const QString b = m_dir.filePath(QStringLiteral("p%1.bundle").arg(m_n + 1));
            writeArchive(b, main);
            head += "bundle(\"sha256:" + sha256File(b, &err) + "\");\n";
        }
        const QString g = m_dir.filePath(QStringLiteral("p%1-gray.bundle").arg(m_n + 1));
        if (writeGray)
            writeArchive(g, gray);
        head += "bundle(\"gray\", \"sha256:" + (grayPin && writeGray ? sha256File(g, &err) : QByteArray(64, '0')) + "\");\n";
        return packageOf(head + body, {});
    }

    Report go(const Package &p, FakeHost &h) { return go(p, h, RunOptions()); }

    Report go(const Package &p, FakeHost &h, RunOptions o)
    {
        o.collection = collection();
        return run(p, o, h);
    }

    // A game that builds and runs; `more` goes in before build_config().
    static QByteArray game(const QByteArray &more = {})
    {
        return "fput(\"#!/bin/sh\\n\", \"run.sh\");\n"
               "json['id'] = \"t\";\n"
               "json['title'] = \"Test\";\n"
               "json['versions'][1]['id'] = \"main\";\n"
               "json['versions'][1]['executable'] = \"./run.sh\";\n"
               + more + "build_config();\n";
    }

    static QJsonObject entry(const QString &dir)
    {
        return readJsonObject(dir + QStringLiteral("/trebucket.json"), nullptr).value_or(QJsonObject());
    }

    static QStringList libraryFolders()
    {
        Library l;
        QString err;
        l.load(&err);
        return l.folders;
    }

    // Fails with the run's message in view.
    static bool done(const Report &r)
    {
        if (r.outcome != Outcome::Done)
            qWarning("%s", qPrintable(r.message));
        return r.outcome == Outcome::Done;
    }

    // whipper.conf comes from here in the fdsc tests; there is none unless
    // a test writes one.
    QString useWhipperConf(const QByteArray &conf)
    {
        const QString xdg = m_dir.filePath(QStringLiteral("xdg"));
        QDir(xdg).removeRecursively();
        qputenv("XDG_CONFIG_HOME", xdg.toUtf8());
        if (!conf.isNull())
            put(xdg + QStringLiteral("/whipper/whipper.conf"), conf);
        return xdg;
    }

    static QByteArray fdscScript(const QByteArray &formats = "iso,cue")
    {
        return "d = fdsc(\"Insert CD 1\", \"" + formats + "\");\nif (d === false) { echo(\"none\"); } else { echo(d); }\n";
    }

private Q_SLOTS:
    void initTestCase() { qputenv("TREBUCKET_CONFIG_DIR", m_dir.filePath(QStringLiteral("config")).toUtf8()); }

    void init()
    {
        QDir(collection()).removeRecursively();
        QFile::remove(Library::path());
        QDir(libsDir()).removeRecursively();
    }

    void syntaxErrors_data()
    {
        QTest::addColumn<QByteArray>("source");
        QTest::addColumn<QString>("needle");
        const auto row = [](const char *name, const char *source, const char *needle) {
            QTest::newRow(name) << QByteArray(source) << QString::fromLatin1(needle);
        };
        row("single quote", "a = 'x';", "double quotes");
        row("dollar", "$a = \"x\";", "$");
        row("slashes", "// no\n", "#");
        row("assign in if", "a = true; if (a = false) { }", "==");
        row("chained compare", "a = true; if (a == a == a) { }", "");
        row("no braces", "a = true; if (a) echo(\"x\");", "");
        row("number", "a = 1;", "");
        row("typo", "fgte(\"x\", \"url\");", "fgte");
        row("unset", "echo(b);", "b");
        row("builtin as name", "echo = \"x\";", "echo");
        row("arg count", "ask();", "ask");
        row("workdir twice", "workdir(\"x\");", "workdir");
        row("bad escape", "echo(\"\\q\");", "");
        row("bad hash", "verify(\"a\", \"sha256:xyz\");", "");
        row("upper hash", "verify(\"a\", \"sha256:ABCDEF\");", "");
        row("non-constant hash", "f = ask(\"q\"); verify(\"a\", f);", "");
        row("non-constant url", "f = ask(\"q\"); fget(f, \"url\");", "");
        row("non-constant question", "f = fget(\"http://a/b\", \"url\"); ask(f);", "");
        row("non-constant fask", "f = fget(\"http://a/b\", \"url\"); fask(f);", "");
        row("non-constant dask", "f = ask(\"q\"); dask(f);", "constant");
        row("dask of the folder", "dask(\".\");", "inside the working folder");
        row("dask of the state", "dask(\".projectile/x\");", "reserved");
        row("dask dotdot", "dask(\"../up\");", "..");
        row("bad strategy", "fget(\"x\", \"ftp\");", "");
        row("ftp url", "fget(\"ftp://a/b\", \"url\");", "");
        row("url with no name", "fget(\"https://a/\", \"url\");", "");
        row("dotdot", "fput(\"x\", \"../up\");", "");
        row("frem of the folder", "frem(\"\");", "");
        row("frem dotdot", "frem(\"../up\");", "");
        row("frem of the game file", "frem(\"trebucket.json\");", "");
        row("frem of the state", "frem(\".projectile/state.json\");", "");
        row("frem of a folder", "frem(\"docs/\");", "file");
        row("frdr of the folder", "frdr(\".\");", "working folder");
        row("frdr dotdot", "frdr(\"../up\");", "");
        row("frdr of the state", "frdr(\".projectile\");", "");
        row("reading json", "echo(json);", "json");
        row("json as a name", "json = \"x\";", "json");
        row("bare json", "json = true;", "");
        row("key out of the schema", "json['titel'] = \"x\"; build_config();", "titel");
        row("key from a variable", "a = \"title\"; json[a] = \"x\"; build_config();", "");
        row("number as a key", "json[1] = \"x\"; build_config();", "");
        row("number where a key goes", "json['versions']['x'] = \"x\"; build_config();", "");
        row("key where a number goes", "json['title'][1] = \"x\"; build_config();", "");
        row("append to objects", "json['versions'][]['id'] = \"x\"; build_config();", "");
        row("the schema is not the script's", "json['schema'] = 1; build_config();", "schema");
        row("string for a number", "json['year'] = \"1999\"; build_config();", "");
        row("number for a string", "json['title'] = 3; build_config();", "");
        row("run value from outside", "a = ask(\"q\"); json['versions'][1]['executable'] = a; build_config();", "");
        row("argument from outside", "a = ask(\"q\"); json['versions'][1]['arguments'][] = a; build_config();", "");
        row("wine binary from outside", "a = ask(\"q\"); json['versions'][1]['wine']['binary'] = a; build_config();", "");
        row("path out of the game", "json['screenshotsDir'] = \"../x\"; build_config();", "");
        row("absolute path", "json['screenshotsDir'] = \"/etc\"; build_config();", "");
        row("no build_config", "json['title'] = \"x\";", "build_config");
        row("nothing to build", "build_config();", "nothing");
        row("build twice", "json['title'] = \"x\"; build_config(); build_config();", "");
        row("build in a branch", "json['title'] = \"x\"; if (ask(\"q\")) { build_config(); }", "");
        row("build not last", "json['title'] = \"x\"; build_config(); echo(\"more\");", "");
        row("block in a block", "json['gamepad'] { ['buttons'] { ['south'] = \"x\"; } } build_config();", "");
        row("statement in a block", "json['gamepad'] { echo(\"x\"); } build_config();", "");
        row("block with no keys", "json { ['title'] = \"x\"; } build_config();", "");
        row("append before a block", "json['versions'][] { ['id'] = \"x\"; } build_config();", "");
        row("too many keys", "json['a']['a']['a']['a']['a']['a']['a']['a']['a']['a']['a']['a']['a']['a']['a']['a']['a'] = true;", "");
        row("hidden dotdot", "fput(\"x\", \"a/../../up\");", "");
        row("absolute", "fput(\"x\", \"/etc/passwd\");", "");
        row("backslash", "fput(\"x\", \"a\\\\b\");", "");
        row("drive", "fput(\"x\", \"c:/a\");", "");
        row("state", "fput(\"x\", \".projectile/state.json\");", "");
        row("state, other case", "fput(\"x\", \".PROJECTILE/state.json\");", "");
        row("game file", "fput(\"x\", \"trebucket.json\");", "");
        row("game file, other case", "fput(\"x\", \"TreBucket.JSON\");", "");
        row("not bundled", "fint(\"nope.bin\");", "nope.bin");
        row("fdsc format", "fdsc(\"cd\", \"iso,bin\");", "comma list");
        row("fdsc no format", "fdsc(\"cd\", \"\");", "comma list");
        row("non-constant fdsc text", "f = ask(\"q\"); fdsc(f, \"iso\");", "");
        row("non-constant fdsc formats", "f = ask(\"q\"); fdsc(\"cd\", f);", "");
        row("pack format", "pack(\"a\", \"a.rar\");", "");
        row("pack level", "pack(\"a\", \"a.zip\", \"ultra\");", "");
        row("too deep",
            "a = true; if(a){if(a){if(a){if(a){if(a){if(a){if(a){if(a){if(a){if(a){if(a){if(a){if(a){if(a){if(a){if(a){if(a){"
            "}}}}}}}}}}}}}}}}}", "");
    }

    void syntaxErrors()
    {
        QFETCH(QByteArray, source);
        QFETCH(QString, needle);
        const QString e = errors(kHead + source);
        QVERIFY2(!e.isEmpty(), source.constData());
        QVERIFY2(e.contains(needle), qPrintable(e));
    }

    void headerRules()
    {
        QVERIFY(!errors("workdir(\"a\");").isEmpty());
        QVERIFY(errors("projectile(1, \"a\", \"1\");").isEmpty());   // no workdir(): a scratch folder
        QVERIFY(!errors("projectile(1, \"a\", \"1\");\necho(\"x\");\nworkdir(\"a\");").isEmpty());
        QVERIFY(!errors("projectile(9, \"a\", \"1\");\nworkdir(\"a\");").isEmpty());
        QVERIFY(!errors("projectile(1, \"a\", \"1\");\nworkdir(\"..\");").isEmpty());
        QVERIFY(!errors("projectile(1, \"a\", \"1\");\nworkdir(\"a/b\");").isEmpty());
        QVERIFY(!errors("projectile(1, \"a\", \"1\");\nworkdir(\".a\");").isEmpty());
        QVERIFY(errors("projectile(1, \"a\", \"1\");\nworkdir(\"a\");").isEmpty());
        // Invisible characters would let a script read differently from what it does.
        QVERIFY(!errors(kHead + "echo(\"a\xe2\x80\xae" "b\");").isEmpty());
        QVERIFY(!errors("\xef\xbb\xbf" + kHead).isEmpty());
        QVERIFY(!errors(kHead + "echo(\"\xff\");").isEmpty());
        QVERIFY(!errors(kHead + QByteArray(kMaxScript, ' ')).isEmpty());
    }

    void longButFlatScripts()
    {
        // The script limit, not the stack, is what stops these.
        QByteArray chain = "a = \"x\"";
        while (chain.size() < 200000)
            chain += " . \"x\"";
        QVERIFY(!errors(kHead + chain + ";\n").contains(QLatin1String("deep")));
        QByteArray nots = "a = true; b = " + QByteArray(200000, '!') + "a;\n";
        QCOMPARE(errors(kHead + nots), QString());
        QByteArray brackets = "a = " + QByteArray(100000, '(') + "\"x\"" + QByteArray(100000, ')') + ";\n";
        QVERIFY(!errors(kHead + brackets).isEmpty());
        QByteArray elseIf = "a = true; if (a) { }";
        while (elseIf.size() < 200000)
            elseIf += " else if (a) { }";
        QCOMPARE(errors(kHead + elseIf + "\n"), QString());
    }

    void fuzz()
    {
        const QByteArray seed = kHead
            + "H = \"sha256:" + QByteArray(64, 'a') + "\";\n"
              "A = fget(\"https://a.org/b.zip\", \"url\") ?: fask(\"where\");\n"
              "if (!verify(A, H) || A === false) { stop(\"no\"); } else if (ask(\"q\")) { unpack(A, \"x/\", \"*.dll\"); }\n"
              "A .= \"x\\n\"; pack(\"x\", \"x.7z\", \"max\"); fput(\"a\" . A, \"credits.txt\"); # end\n";
        auto *rng = QRandomGenerator::global();
        const QByteArray bytes = "(){};\"\\.=!?:&|#, \nabc019";
        for (int i = 0; i < 20000; ++i) {
            QByteArray s = seed;
            const int edits = 1 + int(rng->bounded(8));
            for (int e = 0; e < edits; ++e) {
                const int at = int(rng->bounded(s.size()));
                switch (rng->bounded(3)) {
                case 0:
                    s[at] = bytes[int(rng->bounded(bytes.size()))];
                    break;
                case 1:
                    s.remove(at, 1 + int(rng->bounded(12)));
                    break;
                default:
                    s.insert(at, s.mid(int(rng->bounded(s.size())), 8));
                }
                if (s.isEmpty())
                    s = seed;
            }
            Script out;
            parse(s, &out);
        }
    }

    void checkPaths()
    {
        QString why;
        QCOMPARE(checkPath("a//b/./c/", PathUse::Write, &why).value_or(QStringLiteral("!")), QStringLiteral("a/b/c"));
        QCOMPARE(checkPath(".", PathUse::Read, &why).value_or(QStringLiteral("!")), QString());
        QVERIFY(checkPath("x/trebucket.json", PathUse::Write, &why));
        QVERIFY(checkPath("trebucket.json", PathUse::Read, &why));
        QVERIFY(!checkPath("trebucket.json", PathUse::Write, &why));
        QVERIFY(!checkPath(".projectile", PathUse::Read, &why));
    }

    void language()
    {
        FakeHost h;
        const Package p = package(
            "E = \"\";\n"
            "echo(\"join \" . true . \"|\" . false . \"|\");\n"
            "if (E == false)  { echo(\"1 loose\"); }\n"
            "if (E === false) { echo(\"bad\"); }\n"
            "if (E === \"\")  { echo(\"2 strict\"); }\n"
            "if (\"0\")       { echo(\"3 zero is true\"); }\n"
            "if (\"1e3\" == \"1000\") { echo(\"bad\"); }\n"
            "if (!!\"x\")     { echo(\"4 notnot\"); }\n"
            "if (true == \"x\") { echo(\"5 bool side\"); }\n"
            "if (true === \"1\") { echo(\"bad\"); }\n"
            "if (false) { echo(\"bad\"); } else if (true) { echo(\"6 elseif\"); } else { echo(\"bad\"); }\n"
            "echo(false ?: \"\" ?: \"7 elvis\");\n"
            "if (false) { Never = \"x\"; }\n"
            "if (Never === false) { echo(\"8 unset branch\"); }\n"
            "S = \"a\"; S .= \"b\"; echo(S);\n"
            "if (false && stop(\"bad\")) { }\n"
            "if (true || stop(\"bad\")) { }\n"
            "echo(\"two\\nlines\");\n");
        const Report r = go(p, h);
        QCOMPARE(r.message, QString());
        QCOMPARE(int(r.outcome), int(Outcome::Done));
        QCOMPARE(h.scriptLines,
                 (QStringList{"join 1||", "1 loose", "2 strict", "3 zero is true", "4 notnot", "5 bool side", "6 elseif",
                              "7 elvis", "8 unset branch", "ab", "two", "lines"}));
    }

    void stringsCannotGrowForever()
    {
        QByteArray body = "a = ask(\"q\") . \"xxxxxxxxxxxxxxxx\";\n";
        for (int i = 0; i < 40; ++i)
            body += "a .= a;\n";
        FakeHost h;
        h.answers << Answer::Yes;
        const Report r = go(package(body), h);
        QCOMPARE(int(r.outcome), int(Outcome::Failed));
        QVERIFY2(r.message.contains(QLatin1String("longer")), qPrintable(r.message));
        // The same growth among constants is caught before anything runs.
        QByteArray folded = "a = \"xxxxxxxxxxxxxxxx\";\n";
        QByteArray prev = "a";
        for (int i = 0; i < 40; ++i) {
            const QByteArray next = "b" + QByteArray::number(i);
            folded += next + " = " + prev + " . " + prev + ";\n";
            prev = next;
        }
        QVERIFY(!errors(kHead + folded).isEmpty());
    }

    void fileBasics()
    {
        FakeHost h;
        const Package p = package("fput(\"hello\", \"Docs/a.txt\");\n"
                                  "fcpy(\"Docs/a.txt\", \"b.txt\");\n"
                                  "fmov(\"b.txt\", \"x/y/c.txt\");\n"
                                  "f = fint(\"patches/m.bps\");\n"
                                  "fmov(f, \"p/m.bps\");\n"
                                  "fput(\"\\xE0\", \"cp1251.txt\");\n",
                                  {{QStringLiteral("patches/m.bps"), "BPS1"}});
        const Report r = go(p, h);
        QCOMPARE(r.message, QString());
        QCOMPARE(int(r.outcome), int(Outcome::Done));
        QCOMPARE(slurp(folder() + "/Docs/a.txt"), QByteArray("hello"));
        QCOMPARE(slurp(folder() + "/x/y/c.txt"), QByteArray("hello"));
        QVERIFY(!QFileInfo::exists(folder() + "/b.txt"));
        QCOMPARE(slurp(folder() + "/p/m.bps"), QByteArray("BPS1"));
        QCOMPARE(slurp(folder() + "/cp1251.txt"), QByteArray("\xE0"));
        struct stat st;
        QCOMPARE(stat(enc(folder() + "/p/m.bps").constData(), &st), 0);
        QCOMPARE(st.st_mode & 0777, mode_t(0644));
        const auto state = readJsonObject(folder() + "/.projectile/state.json", nullptr);
        QVERIFY(state);
        QCOMPARE(state->value("status").toString(), QStringLiteral("finished"));
    }

    void falseIsNotAString()
    {
        FakeHost h;
        const Report r = go(package("f = fget(\"nothing.bin\", \"local\");\nfput(\"x\", f);\n"), h);
        QCOMPARE(int(r.outcome), int(Outcome::Failed));
        QVERIFY2(r.message.contains(QLatin1String("false")), qPrintable(r.message));
        QCOMPARE(r.soft.size(), 1);
    }

    void folderRules()
    {
        // An existing folder is left alone.
        QDir().mkpath(folder());
        put(folder() + "/save.dat", "mine");
        FakeHost h;
        Report r = go(package("fput(\"x\", \"save.dat\");\n"), h);
        QCOMPARE(int(r.outcome), int(Outcome::Failed));
        QCOMPARE(slurp(folder() + "/save.dat"), QByteArray("mine"));
        QVERIFY(!QFileInfo::exists(folder() + "/.projectile"));
        QDir(folder()).removeRecursively();

        // A finished one too, even for the same projectile.
        const Package p = package("fput(\"x\", \"a.txt\");\n");
        QCOMPARE(int(go(p, h).outcome), int(Outcome::Done));
        r = go(p, h);
        QCOMPARE(int(r.outcome), int(Outcome::Failed));
        QVERIFY2(r.message.contains(QLatin1String("finished")), qPrintable(r.message));
        QDir(folder()).removeRecursively();

        // A symlink in the folder's place is not a folder.
        QDir().mkpath(collection());
        QVERIFY(QFile::link(m_dir.path(), folder()));
        r = go(p, h);
        QCOMPARE(int(r.outcome), int(Outcome::Failed));
        QFile::remove(folder());
    }

    void resuming()
    {
        const Package p = package("a = ask(\"go on?\");\nfput(\"x\", \"a.txt\");\n"
                                  "f = fget(\"https://a.org/b.bin\", \"url\");\nb = ask(\"last?\");\n");
        FakeFetcher net;
        net.site["https://a.org/b.bin"] = "data";
        RunOptions o;
        o.network = true;
        o.fetcher = &net;
        FakeHost h;
        h.answers << Answer::Yes;
        Report r = go(p, h, o);
        QCOMPARE(int(r.outcome), int(Outcome::NeedsAnswer));
        QCOMPARE(r.needKind, QStringLiteral("ask"));
        QCOMPARE(r.needText, QStringLiteral("last?"));
        QCOMPARE(net.asked.size(), 1);

        // Only the same projectile may carry on.
        FakeHost other;
        r = go(package("fput(\"y\", \"z.txt\");\n"), other);
        QCOMPARE(int(r.outcome), int(Outcome::Failed));
        QVERIFY(!QFileInfo::exists(folder() + "/z.txt"));

        FakeHost again;
        o.answers.insert("go on?", true);
        o.answers.insert("last?", false);
        r = go(p, again, o);
        QCOMPARE(r.message, QString());
        QCOMPARE(int(r.outcome), int(Outcome::Done));
        QCOMPARE(net.asked.size(), 1);   // found again, not fetched again
        QVERIFY(again.prompts.isEmpty());
        QVERIFY(again.lines.join("\n").contains("Already have b.bin"));
    }

    void reuseNoticesAChangedFile()
    {
        const QByteArray good = "good";
        const QString hash = shaOf(good);
        const Package p = package("f = fget(\"https://a.org/b.bin\", \"url\");\nverify(f, \"" + hash.toUtf8()
                                  + "\");\nask(\"x\");\n");
        FakeFetcher net;
        net.site["https://a.org/b.bin"] = good;
        RunOptions o;
        o.network = true;
        o.fetcher = &net;
        FakeHost h;
        QCOMPARE(int(go(p, h, o).outcome), int(Outcome::NeedsAnswer));
        put(folder() + "/b.bin", "swapped");
        FakeHost h2;
        const Report r = go(p, h2, o);
        QCOMPARE(int(r.outcome), int(Outcome::NeedsAnswer));
        QCOMPARE(r.needKind, QStringLiteral("accept"));
    }

    void verifying()
    {
        const QByteArray body = "good";
        const QString hash = shaOf(body);
        const QByteArray script =
            "f = fget(\"https://a.org/b.bin\", \"url\");\n"
            "if (verify(f, \"" + hash.toUtf8() + "\")) { echo(\"ok\"); } else { echo(\"not ok\"); }\n";
        FakeFetcher net;
        RunOptions o;
        o.network = true;
        o.fetcher = &net;

        // It matches: nobody is asked.
        {
            net.site["https://a.org/b.bin"] = body;
            FakeHost h;
            const Report r = go(package(script), h, o);
            QCOMPARE(int(r.outcome), int(Outcome::Done));
            QCOMPARE(h.scriptLines, QStringList{"ok"});
            QVERIFY(h.prompts.isEmpty());
            QVERIFY(r.unverified.isEmpty());
        }
        net.site["https://a.org/b.bin"] = "evil";
        const QString evil = shaOf("evil");
        // N.
        {
            init();
            FakeHost h;
            h.answers << Answer::No;
            const Report r = go(package(script), h, o);
            QCOMPARE(int(r.outcome), int(Outcome::Done));
            QCOMPARE(h.scriptLines, QStringList{"not ok"});
            QCOMPARE(h.prompts.size(), 1);
            QCOMPARE(int(h.prompts.at(0).kind), int(Prompt::Mismatch));
            QCOMPARE(h.prompts.at(0).received, evil);
            QCOMPARE(h.prompts.at(0).known, QStringList{hash});
            QVERIFY(h.prompts.at(0).text.contains(folder() + "/b.bin"));
            QCOMPARE(r.unverified.size(), 1);
            QCOMPARE(r.unverified.at(0).state, QStringLiteral("declined"));
        }
        // Y.
        {
            init();
            FakeHost h;
            h.answers << Answer::Yes;
            const Report r = go(package(script), h, o);
            QCOMPARE(h.scriptLines, QStringList{"ok"});
            QCOMPARE(r.accepted.size(), 1);
            QCOMPARE(r.accepted.at(0).sha256, evil);
        }
        // Nobody there: the run stops and says what it needs, rather than guessing N.
        {
            init();
            FakeHost h;
            const Report r = go(package(script), h, o);
            QCOMPARE(int(r.outcome), int(Outcome::NeedsAnswer));
            QCOMPARE(r.needKind, QStringLiteral("accept"));
            QCOMPARE(r.needHash, evil);
            // Approving that one hash answers it.
            RunOptions o2 = o;
            o2.accept.insert(evil);
            FakeHost h2;
            const Report r2 = go(package(script), h2, o2);
            QCOMPARE(int(r2.outcome), int(Outcome::Done));
            QVERIFY(h2.prompts.isEmpty());
            // Approving another hash does not.
            init();
            RunOptions o3 = o;
            o3.accept.insert(shaOf("something else"));
            FakeHost h3;
            QCOMPARE(int(go(package(script), h3, o3).outcome), int(Outcome::NeedsAnswer));
        }
    }

    void usingUnverifiedFiles()
    {
        QTemporaryDir d;
        const QString zip = d.filePath("c.zip");
        writeArchive(zip, {{"a.txt", "a"}});
        const QByteArray bytes = slurp(zip);
        FakeFetcher net;
        net.site["https://a.org/c.zip"] = bytes;
        RunOptions o;
        o.network = true;
        o.fetcher = &net;
        const QByteArray script = "f = fget(\"https://a.org/c.zip\", \"url\");\nfmov(f, \"k/c.zip\");\nunpack(\"k/c.zip\", \"out\");\n";
        {
            FakeHost h;
            h.answers << Answer::No;
            const Report r = go(package(script), h, o);
            QCOMPARE(int(r.outcome), int(Outcome::Failed));
            QCOMPARE(int(h.prompts.at(0).kind), int(Prompt::NoHash));
            QVERIFY(!QFileInfo::exists(folder() + "/out/a.txt"));
        }
        {
            init();
            FakeHost h;
            h.answers << Answer::Yes;
            const Report r = go(package(script), h, o);
            QCOMPARE(r.message, QString());
            QCOMPARE(int(r.outcome), int(Outcome::Done));
            QCOMPARE(slurp(folder() + "/out/a.txt"), QByteArray("a"));
            QCOMPARE(r.accepted.size(), 1);
        }
        // Bundled files are part of the projectile.
        {
            init();
            FakeHost h;
            const Report r = go(package("f = fint(\"c.zip\");\nunpack(f, \"out\");\n", {{"c.zip", bytes}}), h);
            QCOMPARE(int(r.outcome), int(Outcome::Done));
            QVERIFY(h.prompts.isEmpty());
        }
    }

    void fetchFailures()
    {
        FakeFetcher net;
        RunOptions o;
        o.network = true;
        o.fetcher = &net;
        net.site["https://mirror.org/b.bin"] = "x";
        FakeHost h;
        const Report r = go(package("f = fget(\"https://a.org/b.bin\", \"url\") ?: fget(\"https://mirror.org/b.bin\", \"url\");\necho(f);\n"), h, o);
        QCOMPARE(int(r.outcome), int(Outcome::Done));
        QCOMPARE(h.scriptLines, QStringList{"b.bin"});
        QCOMPARE(r.soft.size(), 1);
        QVERIFY2(r.soft.at(0).contains(QLatin1String("404")), qPrintable(r.soft.at(0)));

        // With the network off nothing is even tried.
        init();
        FakeHost h2;
        RunOptions off = o;
        off.network = false;
        net.asked.clear();
        const Report r2 = go(package("f = fget(\"https://a.org/b.bin\", \"url\");\n"), h2, off);
        QCOMPARE(int(r2.outcome), int(Outcome::Done));
        QVERIFY(net.asked.isEmpty());
        QVERIFY2(r2.soft.at(0).contains(QLatin1String("network")), qPrintable(r2.soft.at(0)));
    }

    void strategies()
    {
        FakeFetcher net;
        RunOptions o;
        o.network = true;
        o.fetcher = &net;
        net.site["https://archive.org/download/game-patch/a%20b.exe"] = "ia";
        const auto asset = [](const char *name, const char *url) {
            return QJsonObject{{"name", name}, {"browser_download_url", url}};
        };
        net.site["https://api.github.com/repos/o/r/releases/latest"] = QJsonDocument(QJsonObject{
            {"assets", QJsonArray{asset("x-linux.tar.xz", "https://github.com/o/r/x-linux.tar.xz"),
                                  asset("x-win.zip", "https://github.com/o/r/x-win.zip")}}}).toJson();
        net.site["https://api.github.com/repos/o/r/releases/tags/v1"] = QJsonDocument(QJsonObject{
            {"assets", QJsonArray{asset("../../evil", "https://github.com/e")}}}).toJson();
        net.site["https://github.com/o/r/x-linux.tar.xz"] = "gh";
        put(m_dir.filePath("from/local.bin"), "here");
        o.fromDirs << m_dir.filePath("from");
        FakeHost h;
        const Report r = go(package("echo(fget(\"game-patch/a b.exe\", \"ia\"));\n"
                                    "echo(fget(\"o/r *linux*\", \"github_release\"));\n"
                                    "echo(fget(\"o/r *\", \"github_release\") ?: \"several\");\n"
                                    "echo(fget(\"o/r *mac*\", \"github_release\") ?: \"none\");\n"
                                    "echo(fget(\"o/r@v1 *\", \"github_release\") ?: \"bad name\");\n"
                                    "echo(fget(\"local.bin\", \"local\"));\n"
                                    "echo(fget(\"absent.bin\", \"local\") ?: \"absent\");\n"),
                              h, o);
        QCOMPARE(r.message, QString());
        QCOMPARE(h.scriptLines, (QStringList{"a b.exe", "x-linux.tar.xz", "several", "none", "bad name", "local.bin", "absent"}));
        QCOMPARE(slurp(folder() + "/a b.exe"), QByteArray("ia"));
        QCOMPARE(slurp(folder() + "/x-linux.tar.xz"), QByteArray("gh"));
        QCOMPARE(slurp(folder() + "/local.bin"), QByteArray("here"));
        QVERIFY(!QFileInfo::exists(m_dir.filePath("evil")));
        QVERIFY(!QFileInfo::exists(collection() + "/evil"));
    }

    void nameCollisions()
    {
        FakeFetcher net;
        net.site["https://a.org/x.bin"] = "a";
        net.site["https://b.org/x.bin"] = "b";
        RunOptions o;
        o.network = true;
        o.fetcher = &net;
        FakeHost h;
        Report r = go(package("fget(\"https://a.org/x.bin\", \"url\");\nfget(\"https://b.org/x.bin\", \"url\");\n"), h, o);
        QCOMPARE(int(r.outcome), int(Outcome::Failed));
        QVERIFY2(r.message.contains(QLatin1String("taken")), qPrintable(r.message));
        QCOMPARE(slurp(folder() + "/x.bin"), QByteArray("a"));
    }

    void askingForFiles()
    {
        put(m_dir.filePath("given/GOG Setup.exe"), "gog");
        const QString path = m_dir.filePath("given/GOG Setup.exe");
        const QByteArray script = "f = fask(\"Where is it?\");\nif (f === false) { echo(\"none\"); } else { echo(f); }\n";
        {
            FakeHost h;
            h.files << path;
            const Report r = go(package(script), h);
            QCOMPARE(int(r.outcome), int(Outcome::Done));
            QCOMPARE(h.scriptLines, QStringList{"GOG Setup.exe"});
            QCOMPARE(slurp(folder() + "/GOG Setup.exe"), QByteArray("gog"));
            QCOMPARE(slurp(path), QByteArray("gog"));
        }
        {
            init();
            FakeHost h;
            h.files << QString();     // cancelled
            const Report r = go(package(script), h);
            QCOMPARE(int(r.outcome), int(Outcome::Done));
            QCOMPARE(h.scriptLines, QStringList{"none"});
            QCOMPARE(r.soft.size(), 1);
        }
        {
            init();
            FakeHost h;
            const Report r = go(package(script), h);
            QCOMPARE(int(r.outcome), int(Outcome::NeedsAnswer));
            QCOMPARE(r.needKind, QStringLiteral("file"));
            QCOMPARE(r.needText, QStringLiteral("Where is it?"));
        }
        {
            init();
            FakeHost h;
            RunOptions o;
            o.files.insert("Where is it?", path);
            QCOMPARE(int(go(package(script), h, o).outcome), int(Outcome::Done));
            QCOMPARE(h.scriptLines, QStringList{"GOG Setup.exe"});
        }
        {
            init();
            FakeHost h;
            h.files << m_dir.filePath("given");    // a folder
            const Report r = go(package(script), h);
            QCOMPARE(h.scriptLines, QStringList{"none"});
            QCOMPARE(r.soft.size(), 1);
        }
    }

    void askingForFolders()
    {
        const QString src = m_dir.filePath("steam/My Game");
        put(src + "/game.exe", "exe");
        put(src + "/data/levels.pak", "pak");
        put(src + "/bin/run.sh", "#!/bin/sh\n");
        QVERIFY(QFile::setPermissions(src + "/bin/run.sh", QFile::ReadOwner | QFile::WriteOwner | QFile::ExeOwner));
        QVERIFY(QFile::link("data/levels.pak", src + "/levels.pak"));     // stays inside: kept
        QVERIFY(QFile::link("/etc/passwd", src + "/passwd"));             // absolute: left out
        QVERIFY(QFile::link("../../outside", src + "/up"));               // leads out: left out
        const QByteArray script = "d = dask(\"vanilla\");\nif (d === false) { echo(\"none\"); } else { echo(d); }\n";
        {
            FakeHost h;
            h.files << src;
            const Report r = go(package(script), h);
            QCOMPARE(r.message, QString());
            QCOMPARE(int(r.outcome), int(Outcome::Done));
            QCOMPARE(h.scriptLines, QStringList{"vanilla"});
            QCOMPARE(slurp(folder() + "/vanilla/game.exe"), QByteArray("exe"));
            QCOMPARE(slurp(folder() + "/vanilla/data/levels.pak"), QByteArray("pak"));
            QVERIFY(QFileInfo(folder() + "/vanilla/bin/run.sh").isExecutable());
            QCOMPARE(QFileInfo(folder() + "/vanilla/levels.pak").symLinkTarget(), folder() + "/vanilla/data/levels.pak");
            QVERIFY(!QFileInfo(folder() + "/vanilla/passwd").isSymLink());
            QVERIFY(!QFileInfo(folder() + "/vanilla/up").isSymLink());
            QVERIFY(h.lines.join("\n").contains("Left out of vanilla: 2"));
            QCOMPARE(slurp(src + "/game.exe"), QByteArray("exe"));   // the original stays
            // Nothing is left beside the state.
            QCOMPARE(QDir(folder() + "/.projectile").entryList({"tmp.*", "part.*"}, QDir::AllEntries | QDir::Hidden),
                     QStringList());
        }
        {
            init();
            FakeHost h;
            h.files << QString();     // cancelled
            const Report r = go(package(script), h);
            QCOMPARE(int(r.outcome), int(Outcome::Done));
            QCOMPARE(h.scriptLines, QStringList{"none"});
            QCOMPARE(r.soft.size(), 1);
        }
        {
            init();
            FakeHost h;
            const Report r = go(package(script), h);
            QCOMPARE(int(r.outcome), int(Outcome::NeedsAnswer));
            QCOMPARE(r.needKind, QStringLiteral("folder"));
            QCOMPARE(r.needText, QStringLiteral("vanilla"));
            QCOMPARE(r.json().value("need").toObject().value("kind").toString(), QStringLiteral("folder"));
        }
        {
            init();
            FakeHost h;
            RunOptions o;
            o.files.insert("vanilla", src);
            QCOMPARE(int(go(package(script), h, o).outcome), int(Outcome::Done));
            QCOMPARE(slurp(folder() + "/vanilla/game.exe"), QByteArray("exe"));
        }
        // A file, or a folder holding the working folder, is refused.
        for (const QString &bad : {src + "/game.exe", collection()}) {
            init();
            FakeHost h;
            h.files << bad;
            const Report r = go(package(script), h);
            QCOMPARE(h.scriptLines, QStringList{"none"});
            QCOMPARE(r.soft.size(), 1);
            QVERIFY(!QFileInfo::exists(folder() + "/vanilla"));
        }
        {
            // Something already there by that name stops the run.
            init();
            FakeHost h;
            h.files << src;
            const Report r = go(package("fput(\"x\", \"vanilla\");\n" + script), h);
            QCOMPARE(int(r.outcome), int(Outcome::Failed));
            QVERIFY2(r.message.contains("already there"), qPrintable(r.message));
        }
        {
            // A repeat run keeps the copy and does not ask again.
            init();
            const Package p = package(script + "b = ask(\"last?\");\n");
            FakeHost h;
            h.files << src;
            QCOMPARE(int(go(p, h).outcome), int(Outcome::NeedsAnswer));
            put(src + "/game.exe", "changed");
            FakeHost again;
            RunOptions o;
            o.answers.insert("last?", true);
            QCOMPARE(int(go(p, again, o).outcome), int(Outcome::Done));
            QVERIFY(again.lines.join("\n").contains("Already have vanilla"));
            QCOMPARE(slurp(folder() + "/vanilla/game.exe"), QByteArray("exe"));
            put(src + "/game.exe", "exe");
        }
        QCOMPARE(previewJson(package(script)).value("folders").toArray().toVariantList(), QVariantList{"vanilla"});
    }

    void archivesStayInTheirLane()
    {
        const QString zip = m_dir.filePath("hostile.tar.gz");
        writeArchive(zip,
                     {{"trebucket.json", "{\"hijack\":1}"},
                      {"TREBUCKET.JSON", "{\"hijack\":2}"},
                      {".projectile/state.json", "{}"},
                      {".Projectile/x", "x"},
                      {"fine.txt", "fine"}},
                     true);
        FakeHost h;
        const Report r = go(package("unpack(fint(\"h.tar.gz\"), \".\");\n", {{"h.tar.gz", slurp(zip)}}), h);
        QCOMPARE(r.message, QString());
        QCOMPARE(int(r.outcome), int(Outcome::Done));
        QCOMPARE(slurp(folder() + "/fine.txt"), QByteArray("fine"));
        QVERIFY(!QFileInfo::exists(folder() + "/trebucket.json"));
        QVERIFY(!QFileInfo::exists(folder() + "/TREBUCKET.JSON"));
        QVERIFY(!QFileInfo::exists(folder() + "/.Projectile"));
        const auto state = readJsonObject(folder() + "/.projectile/state.json", nullptr);
        QVERIFY(state && state->value("status").toString() == QLatin1String("finished"));
    }

    void linksCannotCarryAPathOut()
    {
        const QString outside = m_dir.filePath("outside");
        QDir().mkpath(outside);
        put(outside + "/secret", "secret");
        const QString tar = m_dir.filePath("links.tar.gz");
        writeArchive(tar,
                     {{"out", {}, outside},
                      {"up", {}, "../.."},
                      {"self", {}, "."},
                      {"state", {}, ".projectile"},
                      {"tj", {}, "trebucket.json"},
                      {"ok.txt", "ok"}},
                     true);
        const QList<Item> bundle{{"l.tar.gz", slurp(tar)}};
        const auto fails = [&](const QByteArray &step) {
            init();
            FakeHost h;
            const Report r = go(package("unpack(fint(\"l.tar.gz\"), \".\");\n" + step, bundle), h);
            if (r.outcome != Outcome::Failed)
                qWarning("expected a failure: %s", step.constData());
            return r.outcome == Outcome::Failed;
        };
        // The extractor refuses the links that leave; these are the ones it keeps.
        QVERIFY(fails("fput(\"x\", \"state/state.json\");\n"));
        QVERIFY(fails("fcpy(\"ok.txt\", \"state/copy\");\n"));
        QVERIFY(fails("fput(\"x\", \"self/trebucket.json\");\n"));
        QVERIFY(fails("fput(\"x\", \"tj\");\n"));
        QVERIFY(!QFileInfo::exists(folder() + "/trebucket.json"));
        QVERIFY(fails("pack(\"state\", \"s.zip\");\n"));
        QVERIFY(fails("unpack(\"ok.txt\", \"state\");\n"));

        // An archive written through a link an earlier one left.
        const QString second = m_dir.filePath("second.tar.gz");
        writeArchive(second, {{"self/trebucket.json", "{}"}, {"state/state.json", "{}"}, {"state/lock", "x"}, {"a.txt", "a"}}, true);
        {
            init();
            FakeHost h;
            const QList<Item> both{bundle.at(0), {"s.tar.gz", slurp(second)}};
            go(package("unpack(fint(\"l.tar.gz\"), \".\");\nunpack(fint(\"s.tar.gz\"), \".\");\n", both), h);
            QVERIFY(!QFileInfo::exists(folder() + "/trebucket.json"));
            const auto state = readJsonObject(folder() + "/.projectile/state.json", nullptr);
            QVERIFY(state && !state->value("sha256").toString().isEmpty());
        }

        // Variables reach what constants cannot.
        init();
        FakeHost h;
        h.answers << Answer::Yes;
        const Report r = go(package("p = \"\";\nif (ask(\"q\")) { p = \"..\"; }\nfput(\"x\", p . \"/up\");\n"), h);
        QCOMPARE(int(r.outcome), int(Outcome::Failed));
        QVERIFY(!QFileInfo::exists(collection() + "/up"));
        init();
        FakeHost h2;
        h2.answers << Answer::Yes;
        const Report r2 = go(package("p = \"x\";\nif (ask(\"q\")) { p = \"trebucket.json\"; }\nfput(\"x\", p);\n"), h2);
        QCOMPARE(int(r2.outcome), int(Outcome::Failed));
    }

    void packing_data()
    {
        QTest::addColumn<QString>("ext");
        QTest::addColumn<QString>("level");
        for (const char *ext : {"zip", "7z"})
            for (const char *level : {"store", "fast", "normal", "max"})
                QTest::addRow("%s %s", ext, level) << QString::fromLatin1(ext) << QString::fromLatin1(level);
    }

    void packing()
    {
        QFETCH(QString, ext);
        QFETCH(QString, level);
        QByteArray data;
        for (int i = 0; i < 200000; ++i)
            data += QByteArray::number(i % 97);
        init();
        FakeHost h;
        const QByteArray name = "a." + ext.toLatin1();
        const Report r = go(package("fput(\"" + QByteArray(1, 'x') + "\", \"d/one.txt\");\nfcpy(\"d/one.txt\", \"d/sub/two.txt\");\n"
                                    "b = fint(\"big.txt\");\nfmov(b, \"d/big.txt\");\n"
                                    "pack(\"d\", \"" + name + "\", \"" + level.toLatin1() + "\");\n",
                                    {{"big.txt", data}}),
                              h);
        QCOMPARE(r.message, QString());
        QCOMPARE(int(r.outcome), int(Outcome::Done));
        QVERIFY(QFileInfo::exists(folder() + "/d/big.txt"));   // pack leaves the folder
        const QString out = folder() + "/" + QString::fromLatin1(name);
        QList<ArchiveEntryInfo> list;
        QString err;
        QVERIFY2(listArchive(out, "UTF-8", &list, &err), qPrintable(err));
        QStringList names;
        for (const ArchiveEntryInfo &e : std::as_const(list))
            if (e.type == EntryType::File)
                names << e.path;
        names.sort();
        QCOMPARE(names, (QStringList{"big.txt", "one.txt", "sub/two.txt"}));
        QTemporaryDir back;
        QVERIFY2(extractEntry(out, "UTF-8", "big.txt", back.filePath("big"), &err), qPrintable(err));
        QCOMPARE(slurp(back.filePath("big")), data);
        const qint64 size = QFileInfo(out).size();
        if (level == QLatin1String("store"))
            QVERIFY2(size >= data.size(), qPrintable(QString::number(size)));
        else
            QVERIFY2(size < data.size() / 2, qPrintable(QString::number(size)));
        sizes[ext + level] = size;
        if (level == QLatin1String("max"))
            QVERIFY2(size <= sizes.value(ext + "fast"),
                     qPrintable(QStringLiteral("%1 max %2, fast %3").arg(ext).arg(size).arg(sizes.value(ext + "fast"))));
    }

    void packingRefuses()
    {
        const auto fails = [&](const QByteArray &body) {
            init();
            FakeHost h;
            const Report r = go(package(body), h);
            if (r.outcome != Outcome::Failed)
                qWarning("expected a failure: %s", body.constData());
            return r.outcome == Outcome::Failed;
        };
        QVERIFY(fails("pack(\".\", \"a.zip\");\n"));
        QVERIFY(fails("pack(\"nothing\", \"a.zip\");\n"));
        QVERIFY(fails("fput(\"x\", \"d/a\");\npack(\"d\", \"d/in.zip\");\n"));
        QVERIFY(fails("fput(\"x\", \"d\");\npack(\"d\", \"a.zip\");\n"));
        // An unverified file cannot be slipped in by moving it into the folder first.
        init();
        FakeFetcher net;
        net.site["https://a.org/x.bin"] = "x";
        RunOptions o;
        o.network = true;
        o.fetcher = &net;
        FakeHost h;
        h.answers << Answer::No;
        const Report r = go(package("f = fget(\"https://a.org/x.bin\", \"url\");\nfmov(f, \"d/x.bin\");\npack(\"d\", \"d.zip\");\n"), h, o);
        QCOMPARE(int(r.outcome), int(Outcome::Failed));
        QCOMPARE(int(h.prompts.at(0).kind), int(Prompt::NoHash));
        QVERIFY(!QFileInfo::exists(folder() + "/d.zip"));
    }

    void installers()
    {
        setRunner(QStringLiteral("innoextract"), QString());
        const auto clear = qScopeGuard([] { setRunner(QStringLiteral("innoextract"), QString()); });
        QTemporaryDir bin;
        const QString tool = bin.filePath("innoextract");
        put(tool, "#!/bin/sh\n"
                  "PATH=/bin:/usr/bin\n"   // the runs below take PATH away
                  "if [ \"$1\" = --version ]; then echo 'innoextract 1.10'; exit 0; fi\n"
                  "while [ $# -gt 1 ]; do\n"
                  "  if [ \"$1\" = --output-dir ]; then out=$2; fi\n"
                  "  shift\n"
                  "done\n"
                  "mkdir -p \"$out/data\" \"$out/__redist/ISI\" \"$out/commonappdata/GOG.com\"\n"
                  "echo game > \"$out/data/game.dat\"\n"
                  "echo redist > \"$out/__redist/ISI/x.exe\"\n"
                  "echo hijack > \"$out/trebucket.json\"\n");
        QFile::setPermissions(tool, QFile::ReadOwner | QFile::WriteOwner | QFile::ExeOwner);
        const QString other = bin.filePath("notinno");
        put(other, "#!/bin/sh\necho hello\n");
        QFile::setPermissions(other, QFile::ReadOwner | QFile::WriteOwner | QFile::ExeOwner);
        const QByteArray path = qgetenv("PATH");
        const auto back = qScopeGuard([&] { qputenv("PATH", path); });
        qputenv("PATH", bin.path().toUtf8() + ":" + path);

        // What innoextract leaves is taken as it is, the installer's own
        // folders included, and frdr takes those away.
        FakeHost h;
        const QByteArray exe = "MZ this is no real installer";
        const Report r = go(package("unpack(fint(\"setup.exe\"), \".\");\nfrdr(\"__redist\");\nfrdr(\"commonappdata/\");\n",
                                    {{"setup.exe", exe}}),
                            h);
        QCOMPARE(r.message, QString());
        QCOMPARE(int(r.outcome), int(Outcome::Done));
        QCOMPARE(slurp(folder() + "/data/game.dat"), QByteArray("game\n"));
        QVERIFY(!QFileInfo::exists(folder() + "/__redist"));
        QVERIFY(!QFileInfo::exists(folder() + "/commonappdata"));
        QVERIFY(!QFileInfo::exists(folder() + "/trebucket.json"));
        QVERIFY(QDir(folder() + "/.projectile").entryList({"tmp.*"}, QDir::AllEntries | QDir::Hidden).isEmpty());
        QCOMPARE(runner(QStringLiteral("innoextract")), QString());   // PATH had it

        // Anything else unreadable is simply refused.
        init();
        FakeHost h2;
        const Report r2 = go(package("unpack(fint(\"junk.bin\"), \".\");\n", {{"junk.bin", "not an archive"}}), h2);
        QCOMPARE(int(r2.outcome), int(Outcome::Failed));

        // Not on PATH, and nobody to ask: the run waits for a path.
        init();
        qputenv("PATH", "/nonexistent");
        FakeHost h3;
        const Report r3 = go(package("unpack(fint(\"setup.exe\"), \".\");\n", {{"setup.exe", exe}}), h3);
        QCOMPARE(int(r3.outcome), int(Outcome::NeedsAnswer));
        QCOMPARE(r3.needKind, QStringLiteral("runner"));
        QVERIFY2(r3.message.contains(QLatin1String("innoextract")), qPrintable(r3.message));

        // A program that is not innoextract is not saved.
        init();
        FakeHost h4;
        h4.files << other;
        const Report r4 = go(package("unpack(fint(\"setup.exe\"), \".\");\n", {{"setup.exe", exe}}), h4);
        QCOMPARE(int(r4.outcome), int(Outcome::Failed));
        QCOMPARE(runner(QStringLiteral("innoextract")), QString());
        init();
        FakeHost h4b;
        h4b.files << QStringLiteral("innoextract");
        const Report r4b = go(package("unpack(fint(\"setup.exe\"), \".\");\n", {{"setup.exe", exe}}), h4b);
        QVERIFY2(r4b.message.contains(QLatin1String("absolute")), qPrintable(r4b.message));

        // The path given becomes the runner, and the next run needs no one.
        init();
        FakeHost h5;
        h5.files << tool;
        const Report r5 = go(package("unpack(fint(\"setup.exe\"), \".\");\n", {{"setup.exe", exe}}), h5);
        QCOMPARE(r5.message, QString());
        QCOMPARE(runner(QStringLiteral("innoextract")), QFileInfo(tool).absoluteFilePath());
        init();
        FakeHost h6;
        const Report r6 = go(package("unpack(fint(\"setup.exe\"), \".\");\n", {{"setup.exe", exe}}), h6);
        QCOMPARE(r6.message, QString());
        QCOMPARE(slurp(folder() + "/data/game.dat"), QByteArray("game\n"));

        // --file answers the prompt as it does a fask.
        setRunner(QStringLiteral("innoextract"), QString());
        init();
        FakeHost h7;
        RunOptions o7;
        o7.files.insert(r3.needText, tool);
        const Report r7 = go(package("unpack(fint(\"setup.exe\"), \".\");\n", {{"setup.exe", exe}}), h7, o7);
        QCOMPARE(r7.message, QString());

        // A runner that went away is an error, not a fresh prompt.
        setRunner(QStringLiteral("innoextract"), bin.filePath("gone"));
        init();
        FakeHost h8;
        const Report r8 = go(package("unpack(fint(\"setup.exe\"), \".\");\n", {{"setup.exe", exe}}), h8);
        QCOMPARE(int(r8.outcome), int(Outcome::Failed));
        QVERIFY2(r8.message.contains(QLatin1String("config runner")), qPrintable(r8.message));
    }

    void installerSlicesNeedTrust()
    {
        QTemporaryDir bin;
        const QString tool = bin.filePath("innoextract");
        put(tool, "#!/bin/sh\nwhile [ $# -gt 1 ]; do\n  if [ \"$1\" = --output-dir ]; then out=$2; fi\n  shift\ndone\n"
                  "echo game > \"$out/game.dat\"\n");
        QFile::setPermissions(tool, QFile::ReadOwner | QFile::WriteOwner | QFile::ExeOwner);
        const QByteArray path = qgetenv("PATH");
        const auto back = qScopeGuard([&] { qputenv("PATH", path); });
        qputenv("PATH", bin.path().toUtf8() + ":" + path);
        QTemporaryDir src;
        put(src.filePath("setup_game.exe"), "MZ installer");
        put(src.filePath("setup_game-1.bin"), "slice");
        const QByteArray body = "e = fask(\"installer\");\nb = fask(\"its .bin\");\nverify(e, \"sha256:"
                                + QCryptographicHash::hash("MZ installer", QCryptographicHash::Sha256).toHex() + "\");\nunpack(e, \".\");\n";

        // The .bin is never verified: declining it stops the unpack.
        FakeHost h;
        h.files << src.filePath("setup_game.exe") << src.filePath("setup_game-1.bin");
        h.answers << Answer::No;
        const Report r = go(package(body), h);
        QCOMPARE(int(r.outcome), int(Outcome::Failed));
        QCOMPARE(h.prompts.size(), 1);
        QVERIFY(h.prompts.at(0).file.endsWith(QLatin1String("/setup_game-1.bin")));
        QVERIFY(!QFileInfo::exists(folder() + "/game.dat"));

        init();
        FakeHost h2;
        h2.files << src.filePath("setup_game.exe") << src.filePath("setup_game-1.bin");
        h2.answers << Answer::Yes;
        const Report r2 = go(package(body), h2);
        QCOMPARE(r2.message, QString());
        QCOMPARE(slurp(folder() + "/game.dat"), QByteArray("game\n"));

        // Asked for by itself, the .exe brings its slices along, not files
        // that only start like them; the slice still needs trust.
        init();
        put(src.filePath("setup_game-2.BIN"), "slice two");
        put(src.filePath("setup_game-x.bin"), "not a slice");
        put(src.filePath("setup_game.txt"), "readme");
        FakeHost h3;
        h3.files << src.filePath("setup_game.exe");
        h3.answers << Answer::Yes << Answer::Yes;
        const QByteArray one = "e = fask(\"installer\");\nverify(e, \"sha256:"
                               + QCryptographicHash::hash("MZ installer", QCryptographicHash::Sha256).toHex() + "\");\nunpack(e, \".\");\n";
        const Report r3 = go(package(one), h3);
        QCOMPARE(r3.message, QString());
        QCOMPARE(h3.prompts.size(), 2);
        QCOMPARE(slurp(folder() + "/setup_game-1.bin"), QByteArray("slice"));
        QCOMPARE(slurp(folder() + "/setup_game-2.BIN"), QByteArray("slice two"));
        QVERIFY(!QFileInfo::exists(folder() + "/setup_game-x.bin"));
        QVERIFY(!QFileInfo::exists(folder() + "/setup_game.txt"));
        QCOMPARE(slurp(folder() + "/game.dat"), QByteArray("game\n"));

        // The .bin asked for first is kept as it was given.
        init();
        FakeHost h4;
        h4.files << src.filePath("setup_game-1.bin") << src.filePath("setup_game.exe");
        h4.answers << Answer::Yes << Answer::Yes;
        const QByteArray binFirst = "b = fask(\"its .bin\");\ne = fask(\"installer\");\nverify(e, \"sha256:"
                                    + QCryptographicHash::hash("MZ installer", QCryptographicHash::Sha256).toHex() + "\");\nunpack(e, \".\");\n";
        const Report r4 = go(package(binFirst), h4);
        QCOMPARE(r4.message, QString());
        QCOMPARE(slurp(folder() + "/game.dat"), QByteArray("game\n"));
    }

    void discImages()
    {
        const QByteArray iso = isoOf({{"SETUP.EXE", "MZ setup"}, {"DATA/GAME.DAT", "level one"}});
        QVERIFY(iso.size() > 16 * 2048);
        const QByteArray audio(2352 * 30, '\x55');
        // Joliet's escape sequence in the primary descriptor's reserved
        // bytes, as some mastering tools leave it.
        QByteArray quirk = iso;
        QCOMPARE(quirk.mid(16 * 2048, 7), QByteArray("\x01" "CD001\x01"));
        quirk.replace(16 * 2048 + 88, 3, "%/@");
        // A root directory record named \x01 (the parent entry's name)
        // instead of \x00, in both descriptors.
        QByteArray rootOne = iso;
        int fixed = 0;
        for (int sector = 16; sector < 32; ++sector) {
            const int at = sector * 2048;
            if (rootOne.at(at) == '\xff')
                break;
            if ((rootOne.at(at) == 1 || rootOne.at(at) == 2) && rootOne.mid(at + 1, 5) == "CD001") {
                QCOMPARE(int(rootOne.at(at + 156 + 33)), 0);
                rootOne[at + 156 + 33] = 1;
                ++fixed;
            }
        }
        QCOMPARE(fixed, 2);
        struct Case {
            const char *name;
            QByteArray image;
            QList<Item> files;
        };
        const QList<Case> cases{
            {"game.iso", "", {{"game.iso", iso}}},
            {"quirk.iso", "", {{"quirk.iso", quirk}}},
            {"root.iso", "", {{"root.iso", rootOne}}},
            {"quirk.cue", "", {{"quirk.cue", "FILE \"quirk.bin\" BINARY\nTRACK 01 MODE1/2352\nINDEX 01 00:00:00\n"},
                               {"quirk.bin", rawOf(quirk, 2352, 16)}}},
            {"game.cue", "",
             {{"game.cue", "REM made by hand\r\nFILE \"C:\\Games\\game.bin\" BINARY\r\n  TRACK 01 MODE1/2352\r\n    INDEX 01 00:00:00\r\n"
                           "  TRACK 02 AUDIO\r\n    INDEX 00 "
                               + QByteArray::number(iso.size() / 2048 / 75 / 60).rightJustified(2, '0') + ":"
                               + QByteArray::number(iso.size() / 2048 / 75 % 60).rightJustified(2, '0') + ":"
                               + QByteArray::number(iso.size() / 2048 % 75).rightJustified(2, '0') + "\r\n"},
              {"GAME.BIN", rawOf(iso, 2352, 16) + audio}}},
            {"game.img", "", {{"game.img", rawOf(iso, 2352, 24)}}},
            {"game.mds", "",
             {{"game.mds", mdsOf({{false, 2448, iso.size() / 2048, 150}, {true, 2448, 30, 150}})},
              {"game.mdf", rawOf(iso, 2448, 16) + QByteArray(2448 * 30, '\x55')}}},
            {"game.bin", "", {{"game.bin", rawOf(iso, 2336, 8)}}},
        };
        for (const Case &k : cases) {
            init();
            QByteArray body;
            for (const Item &f : k.files)
                body += "fint(\"" + f.name.toUtf8() + "\");\n";
            body += "unpack(\"" + QByteArray(k.name) + "\", \"cd\");\n";
            FakeHost h;
            const Report r = go(package(body, k.files), h);
            QVERIFY2(r.message.isEmpty(), qPrintable(QString::fromUtf8(k.name) + ": " + r.message));
            QCOMPARE(slurp(folder() + "/cd/DATA/GAME.DAT"), QByteArray("level one"));
            QCOMPARE(slurp(folder() + "/cd/SETUP.EXE"), QByteArray("MZ setup"));
        }

        // A .cue or .mds is small beside what its disc holds: the ratio
        // check weighs the data track, not the descriptor.
        const QByteArray big(1 << 20, '\0');
        const QByteArray bigIso = isoOf({{"MOVIE.VID", big}});
        const QList<Case> small{
            {"big.cue", "", {{"big.cue", "FILE \"big.bin\" BINARY\nTRACK 01 MODE1/2352\nINDEX 01 00:00:00\n"},
                             {"big.bin", rawOf(bigIso, 2352, 16)}}},
            {"big.mds", "", {{"big.mds", mdsOf({{false, 2352, bigIso.size() / 2048, 150}})},
                             {"big.mdf", rawOf(bigIso, 2352, 16)}}},
        };
        for (const Case &k : small) {
            init();
            QByteArray body;
            for (const Item &f : k.files)
                body += "fint(\"" + f.name.toUtf8() + "\");\n";
            body += "unpack(\"" + QByteArray(k.name) + "\", \"cd\");\n";
            FakeHost h;
            const Report r = go(package(body, k.files), h);
            QVERIFY2(r.message.isEmpty(), qPrintable(QString::fromUtf8(k.name) + ": " + r.message));
            QCOMPARE(slurp(folder() + "/cd/MOVIE.VID"), big);
            QVERIFY2(!h.lines.join(u'\n').contains(QLatin1String("zip bomb")), qPrintable(h.lines.join(u'\n')));
        }
    }

    void discImagesRefused()
    {
        const QByteArray iso = isoOf({{"A.TXT", "a"}});
        struct Case {
            const char *why;
            QList<Item> files;
        };
        const QList<Case> cases{
            {"needs other.bin", {{"game.cue", "FILE \"../other.bin\" BINARY\nTRACK 01 MODE1/2048\nINDEX 01 00:00:00\n"}}},
            {"no data track", {{"game.cue", "FILE \"a.bin\" BINARY\nTRACK 01 AUDIO\nINDEX 01 00:00:00\n"}, {"a.bin", "x"}}},
            {"not a time", {{"game.cue", "FILE \"a.bin\" BINARY\nTRACK 01 MODE1/2048\nINDEX 01 00:61:00\n"}, {"a.bin", iso}}},
            {"no ISO 9660", {{"game.bin", QByteArray(64 * 2352, 'x')}}},
            {"Media Descriptor", {{"game.mds", "not one"}, {"game.mdf", iso}}},
            {"needs game.mdf", {{"game.mds", mdsOf({{false, 2048, 20, 150}})}}},
            {"only version 1", {{"game.mds", "MEDIA DESCRIPTOR\x02\x00"}, {"game.mdf", iso}}},
            {"cut short", {{"game.mds", mdsOf({{false, 2048, 20, 150}}).left(0x60)}, {"game.mdf", iso}}},
        };
        for (const Case &k : cases) {
            init();
            QByteArray body;
            for (const Item &f : k.files)
                body += "fint(\"" + f.name.toUtf8() + "\");\n";
            body += "unpack(\"" + k.files.at(0).name.toUtf8() + "\", \"cd\");\n";
            FakeHost h;
            const Report r = go(package(body, k.files), h);
            QCOMPARE(int(r.outcome), int(Outcome::Failed));
            QVERIFY2(r.message.contains(QLatin1String(k.why)), qPrintable(r.message));
        }
        // other.bin one folder up is not beside the .cue.
        init();
        put(collection() + "/other.bin", iso);
        FakeHost h;
        const Report r = go(package("fint(\"game.cue\");\nunpack(\"game.cue\", \"cd\");\n",
                                    {{"game.cue", "FILE \"../other.bin\" BINARY\nTRACK 01 MODE1/2048\nINDEX 01 00:00:00\n"}}),
                            h);
        QCOMPARE(int(r.outcome), int(Outcome::Failed));
    }

    void discDataNeedsTrust()
    {
        const QByteArray iso = isoOf({{"A.TXT", "a"}});
        QTemporaryDir src;
        put(src.filePath("game.cue"), "FILE \"game.bin\" BINARY\nTRACK 01 MODE1/2048\nINDEX 01 00:00:00\n");
        put(src.filePath("game.bin"), iso);
        const QByteArray body = "c = fask(\"the .cue\");\nb = fask(\"the .bin\");\nverify(c, \"sha256:"
                                + QCryptographicHash::hash(slurp(src.filePath("game.cue")), QCryptographicHash::Sha256).toHex()
                                + "\");\nunpack(c, \"cd\");\n";
        FakeHost h;
        h.files << src.filePath("game.cue") << src.filePath("game.bin");
        h.answers << Answer::No;
        const Report r = go(package(body), h);
        QCOMPARE(int(r.outcome), int(Outcome::Failed));
        QCOMPARE(h.prompts.size(), 1);
        QVERIFY(h.prompts.at(0).file.endsWith(QLatin1String("/game.bin")));
        QVERIFY(!QFileInfo::exists(folder() + "/cd/A.TXT"));
    }

    void isCab5()
    {
        const QList<CabFile> files = cabFiles5();
        QTemporaryDir src;
        putAll(src.path(), cabSet(5, files, kCabNames5));
        put(src.filePath("data4.txt"), "not a volume");
        const QString hdr = src.filePath("DATA1.HDR");
        QVERIFY(isIsCab(hdr));
        QVERIFY(isIsCab(src.filePath("Data2.CAB")));
        QVERIFY(!isIsCab(src.filePath("data4.txt")));
        // Any file of the set finds all of it, whatever the case.
        QStringList set;
        for (const QString &n : kCabNames5)
            set << src.filePath(n);
        QCOMPARE(isCabSet(src.filePath("Data2.CAB")), set);
        QCOMPARE(isCabSet(hdr), set);

        IsCab c;
        QString err;
        QVERIFY2(c.open(src.filePath("data3.CAB"), &err), qPrintable(err));
        QCOMPARE(c.majorVersion(), 5);
        QStringList paths;
        for (const IsCabEntry &e : c.entries())
            paths << e.path;
        QCOMPARE(paths, (QStringList{"Program Files/DATA/a.txt", QString::fromUtf8("Program Files/café.txt"),
                                     "Support/DATA/SUB/big.bin", "Support/raw.bin", "Support/tail.dat"}));
        for (const IsCabEntry &e : c.entries()) {
            QBuffer b;
            b.open(QIODevice::WriteOnly);
            QVERIFY2(c.extract(e.index, &b, &err), qPrintable(e.path + ": " + err));
            QCOMPARE(b.data(), files.at(e.index).data);
            QCOMPARE(e.size, files.at(e.index).data.size());
        }

        QTemporaryDir out;
        qint64 last = 0;
        const ExtractResult r = extractIsCab(hdr, out.path(), {}, [&](qint64 done, qint64) { last = done; });
        QVERIFY2(r.ok, qPrintable(r.error));
        QCOMPARE(r.files, 5);
        QVERIFY(last > 0);
        QCOMPARE(slurp(out.filePath("Support/DATA/SUB/big.bin")), files.at(3).data);
        QCOMPARE(slurp(out.filePath(QString::fromUtf8("Program Files/café.txt"))), QByteArray("plain\n"));
        QVERIFY(!QFileInfo::exists(out.filePath("Program Files/DATA/gone.txt")));
        ArchiveLimits few;
        few.maxFiles = 4;
        QTemporaryDir out2;
        QVERIFY(!extractIsCab(hdr, out2.path(), few).ok);
    }

    void isCab6()
    {
        QByteArray huge;
        for (int i = 0; i < 4000; ++i)
            huge += QByteArray::number(i * i % 9973);
        const QList<CabFile> files{{"Main", "BIN", "game.exe", QByteArray(2000, 'g') + "MZ", true, true},
                                   {"Main", "BIN", "copy.exe", {}, true, false, 1, -1, 0},
                                   {"Data", "", "huge.dat", huge, true, false, 1, 500},
                                   {"Data", "", "notes.txt", "notes", false, true, 2}};
        QTemporaryDir src;
        putAll(src.path(), cabSet(6, files, {"data1.hdr", "data1.cab", "data2.cab"}));
        IsCab c;
        QString err;
        QVERIFY2(c.open(src.filePath("data1.cab"), &err), qPrintable(err));
        QCOMPARE(c.majorVersion(), 6);
        QCOMPARE(c.entries().size(), 4);
        const QList<QByteArray> want{files.at(0).data, files.at(0).data, huge, "notes"};
        for (const IsCabEntry &e : c.entries()) {
            QBuffer b;
            b.open(QIODevice::WriteOnly);
            QVERIFY2(c.extract(e.index, &b, &err), qPrintable(e.path + ": " + err));
            QCOMPARE(b.data(), want.at(e.index));
        }
        QCOMPARE(c.entries().at(1).path, QStringLiteral("Main/BIN/copy.exe"));

        // InstallShield 6 keeps an MD5 of each file.
        QList<CabFile> bad = files;
        bad[2].badMd5 = true;
        QTemporaryDir src2;
        putAll(src2.path(), cabSet(6, bad, {"data1.hdr", "data1.cab", "data2.cab"}));
        QTemporaryDir out;
        const ExtractResult r = extractIsCab(src2.filePath("data1.hdr"), out.path(), {});
        QVERIFY(!r.ok);
        QVERIFY2(r.error.contains(QLatin1String("huge.dat: file 2 fails its MD5 check")), qPrintable(r.error));
    }

    void isCabRefused()
    {
        const QList<Item> good = cabSet(5, cabFiles5(), kCabNames5);
        struct Case {
            const char *why;
            int item;           // the file of `good` to change
            QByteArray data;    // its new bytes; null removes it
        };
        const QList<Case> cases{
            {"DATA3.cab is shorter than the cabinet says", 3, good.at(3).data.chopped(2)},
            {"damaged cabinet header (descriptor)", 0, good.at(0).data.left(0x340)},
            {"a Microsoft cabinet, not an InstallShield one", 0, "MSCF" + good.at(0).data.mid(4)},
            {"volume 2 (DATA2.cab) is missing", 2, {}},
            {"Data2.CAB is not an InstallShield cabinet volume", 2, QByteArray(0x200, 'x')},
            {"file 3 does not decompress", 1, good.at(1).data.chopped(40) + QByteArray(40, '\x7f')},
        };
        for (const Case &k : cases) {
            QTemporaryDir src;
            QList<Item> set = good;
            if (k.data.isNull())
                set.removeAt(k.item);
            else
                set[k.item].data = k.data;
            putAll(src.path(), set);
            QTemporaryDir out;
            const ExtractResult r = extractIsCab(src.filePath("DATA1.HDR"), out.path(), {});
            QVERIFY(!r.ok);
            QVERIFY2(r.error.contains(QLatin1String(k.why)), qPrintable(k.why + QStringLiteral(" / ") + r.error));
        }
        QTemporaryDir src;
        put(src.filePath("data2.cab"), good.at(2).data);
        QVERIFY(isCabSet(src.filePath("data2.cab")).isEmpty());
        IsCab c;
        QString err;
        QVERIFY(!c.open(src.filePath("data2.cab"), &err));
        QCOMPARE(err, QStringLiteral("no data1.hdr or data1.cab beside data2.cab"));
    }

    void unpacksIsCab()
    {
        const QList<CabFile> files = cabFiles5();
        QList<Item> set = cabSet(5, files, kCabNames5);
        QByteArray body;
        for (const Item &i : std::as_const(set))
            body += "fint(\"" + i.name.toUtf8() + "\");\n";
        body += "unpack(\"DATA1.HDR\", \"cab\", \"Support/**\");\n";
        FakeHost h;
        const Report r = go(package(body, set), h);
        QCOMPARE(r.message, QString());
        QCOMPARE(slurp(folder() + "/cab/Support/DATA/SUB/big.bin"), files.at(3).data);
        QCOMPARE(slurp(folder() + "/cab/Support/tail.dat"), QByteArray("tail\n"));
        QVERIFY(!QFileInfo::exists(folder() + "/cab/Program Files"));
        QCOMPARE(QDir(folder() + "/.projectile").entryList({"tmp*"}, QDir::AllEntries | QDir::Hidden), QStringList());
    }

    // A Buka .dat: u32 BE count and directory offset, the files, then
    // name[32] + u32 BE offset + u32 BE size per file, to the end.
    static QByteArray bukaDat(const QList<QPair<QByteArray, QByteArray>> &files)
    {
        auto be = [](quint32 v) {
            QByteArray b(4, '\0');
            for (int i = 0; i < 4; ++i)
                b[i] = char(v >> (24 - 8 * i));
            return b;
        };
        QByteArray data, dir;
        for (const auto &f : files) {
            QByteArray name = f.first;
            name.resize(32, '\0');
            dir += name + be(quint32(8 + data.size())) + be(quint32(f.second.size()));
            data += f.second;
        }
        return be(quint32(files.size())) + be(quint32(8 + data.size())) + data + dir;
    }

    static QList<QPair<QByteArray, QByteArray>> bukaFiles()
    {
        return {{"License.txt", "license\n"},
                {"DATA\\events.lod", QByteArray(3000, 'e')},
                {"DATA\\new.lod", {}},
                {"SOUNDS\\Audio.snd", QByteArray(70000, 's')},
                // "Звук.txt" in Windows-1251
                {"\xc7\xe2\xf3\xea.txt", "zvuk"}};
    }

    void bukaDatReads()
    {
        QTemporaryDir src;
        put(src.filePath("game.dat"), bukaDat(bukaFiles()));
        const auto e = bukaDatEntries(src.filePath("game.dat"));
        QVERIFY(e);
        QCOMPARE(e->size(), 5);
        QCOMPARE(e->at(1).path, QStringLiteral("DATA/events.lod"));
        QCOMPARE(e->at(4).path, QString::fromUtf8("Звук.txt"));
        QTemporaryDir out;
        qint64 last = 0;
        const ExtractResult r = extractBukaDat(src.filePath("game.dat"), out.path(), {}, [&](qint64 done, qint64) { last = done; });
        QVERIFY2(r.ok, qPrintable(r.error));
        QCOMPARE(r.files, 5);
        QCOMPARE(last, 3000 + 70000 + 8 + 4);
        QCOMPARE(slurp(out.filePath("SOUNDS/Audio.snd")), QByteArray(70000, 's'));
        QCOMPARE(slurp(out.filePath("DATA/new.lod")), QByteArray());
        QCOMPARE(slurp(out.filePath(QString::fromUtf8("Звук.txt"))), QByteArray("zvuk"));
        ArchiveLimits few;
        few.maxFiles = 4;
        QTemporaryDir out2;
        QVERIFY(!extractBukaDat(src.filePath("game.dat"), out2.path(), few).ok);
    }

    void bukaDatRefused()
    {
        const QByteArray good = bukaDat(bukaFiles());
        const QList<QPair<const char *, QByteArray>> cases{
            {"one byte past the directory", good + "x"},
            {"one byte short", good.chopped(1)},
            {"no files", bukaDat({})},
            {"an entry past the directory", [&] {
                 QByteArray b = good;
                 b[good.size() - 1] = char(0x7f);
                 return b;
             }()},
            {"an empty name", [&] {
                 QByteArray b = good;
                 b[good.size() - 40] = '\0';
                 return b;
             }()},
            {"a zip", "PK\x03\x04" + good.mid(4)},
        };
        for (const auto &k : cases) {
            QTemporaryDir src;
            put(src.filePath("x.dat"), k.second);
            QVERIFY2(!isBukaDat(src.filePath("x.dat")), k.first);
        }
        QTemporaryDir src;
        put(src.filePath("x.dat"), bukaDat({{"..\\evil.txt", "x"}}));
        QTemporaryDir out;
        const ExtractResult r = extractBukaDat(src.filePath("x.dat"), out.path(), {});
        QVERIFY(!r.ok);
        QVERIFY2(r.error.startsWith(QLatin1String("unsafe name")), qPrintable(r.error));
    }

    void unpacksBukaDat()
    {
        const QList<Item> set{{"GAME.DAT", bukaDat(bukaFiles())}};
        const QByteArray body = "fint(\"GAME.DAT\");\nunpack(\"GAME.DAT\", \"game\", \"DATA/** SOUNDS/**\");\n";
        FakeHost h;
        const Report r = go(package(body, set), h);
        QCOMPARE(r.message, QString());
        QCOMPARE(slurp(folder() + "/game/DATA/events.lod"), QByteArray(3000, 'e'));
        QVERIFY(QFileInfo::exists(folder() + "/game/SOUNDS/Audio.snd"));
        QVERIFY(!QFileInfo::exists(folder() + "/game/License.txt"));
        QCOMPARE(QDir(folder() + "/.projectile").entryList({"tmp*"}, QDir::AllEntries | QDir::Hidden), QStringList());
    }

    void isCabVolumesNeedTrust()
    {
        QTemporaryDir src;
        const QList<Item> set = cabSet(5, cabFiles5(), kCabNames5);
        putAll(src.path(), set);
        // The header is verified; the volumes are not.
        const QByteArray body = "a = fask(\"header\");\nfask(\"volume 1\");\nfask(\"volume 2\");\nfask(\"volume 3\");\n"
                                "verify(a, \"sha256:"
                                + QCryptographicHash::hash(set.at(0).data, QCryptographicHash::Sha256).toHex()
                                + "\");\nunpack(a, \"cab\");\n";
        FakeHost h;
        for (const QString &n : kCabNames5)
            h.files << src.filePath(n);
        h.answers << Answer::No;
        const Report r = go(package(body), h);
        QCOMPARE(int(r.outcome), int(Outcome::Failed));
        QCOMPARE(h.prompts.size(), 1);
        QVERIFY(h.prompts.at(0).file.endsWith(QLatin1String("/data1.cab")));
        QVERIFY(!QFileInfo::exists(folder() + "/cab/Support"));

        init();
        FakeHost h2;
        for (const QString &n : kCabNames5)
            h2.files << src.filePath(n);
        h2.answers << Answer::Yes << Answer::Yes << Answer::Yes;
        const Report r2 = go(package(body), h2);
        QCOMPARE(r2.message, QString());
        QCOMPARE(h2.prompts.size(), 3);
        QCOMPARE(slurp(folder() + "/cab/Support/tail.dat"), QByteArray("tail\n"));
    }

    void fdscTakesImages()
    {
        const QByteArray env = qgetenv("XDG_CONFIG_HOME");
        const auto back = qScopeGuard([&] { qputenv("XDG_CONFIG_HOME", env); });
        useWhipperConf({});
        FakeDrives fd;
        RunOptions o;
        o.drives = &fd;
        QTemporaryDir src;
        const QByteArray iso = isoOf({{"A.TXT", "a"}}, "GAME");
        put(src.filePath("game.iso"), iso);
        put(src.filePath("Game.cue"), "FILE \"GAME.BIN\" BINARY\r\n  TRACK 01 MODE1/2352\r\n    INDEX 01 00:00:00\r\n");
        put(src.filePath("game.bin"), rawOf(iso, 2352, 16));

        // Nobody to ask: the run waits for a disc, and says which drives
        // could give one.
        {
            FakeHost h;
            const Report r = go(package(fdscScript()), h, o);
            QCOMPARE(int(r.outcome), int(Outcome::NeedsAnswer));
            QCOMPARE(r.needKind, QStringLiteral("disc"));
            QCOMPARE(r.needText, QStringLiteral("Insert CD 1"));
            QCOMPARE(r.needDrives.size(), 1);
            QCOMPARE(r.needDrives.at(0).device, QStringLiteral("/dev/sr0"));
            QCOMPARE(r.needDrives.at(0).name, QStringLiteral("MATSHITA DVD-RAM UJ890AS (/dev/sr0)"));
            QVERIFY2(r.needDrives.at(0).note.contains(QLatin1String("cdrdao alone")), qPrintable(r.needDrives.at(0).note));
            const QJsonObject need = r.json().value("need").toObject();
            QCOMPARE(need.value("kind").toString(), QStringLiteral("disc"));
            QCOMPARE(need.value("drives").toArray().at(0).toObject().value("device").toString(), QStringLiteral("/dev/sr0"));
        }
        // An .iso is copied in under its own name; a resumed run reuses it
        // without asking.
        put(src.filePath("more.txt"), "more");
        RunOptions more = o;
        more.files.insert("more", src.filePath("more.txt"));
        const Package resumable = package(fdscScript() + "fask(\"more\");\n");
        {
            init();
            FakeHost h;
            h.files << src.filePath("game.iso");
            const Report r = go(resumable, h, o);
            QCOMPARE(r.needKind, QStringLiteral("file"));
            QCOMPARE(h.scriptLines, QStringList{"game.iso"});
            QCOMPARE(slurp(folder() + "/game.iso"), iso);
            FakeHost again;
            const Report r2 = go(resumable, again, more);
            QCOMPARE(r2.message, QString());
            QCOMPARE(again.scriptLines, QStringList{"game.iso"});
        }
        // A .cue brings the files it names, found whatever their case, and
        // they come back with it on the next run.
        {
            init();
            FakeHost h;
            RunOptions o2 = o;
            o2.files.insert("Insert CD 1", src.filePath("Game.cue"));
            const Report r = go(resumable, h, o2);
            QCOMPARE(r.needKind, QStringLiteral("file"));
            QCOMPARE(h.scriptLines, QStringList{"Game.cue"});
            QCOMPARE(slurp(folder() + "/game.bin"), rawOf(iso, 2352, 16));
            QVERIFY(QFileInfo::exists(folder() + "/Game.cue"));
            FakeHost whole;
            QCOMPARE(go(resumable, whole, more).message, QString());
            QCOMPARE(whole.scriptLines, QStringList{"Game.cue"});
            init();
            QCOMPARE(go(resumable, h, o2).needKind, QStringLiteral("file"));
            QFile::remove(folder() + "/game.bin");
            FakeHost again;
            const Report r2 = go(resumable, again, more);
            QCOMPARE(int(r2.outcome), int(Outcome::NeedsAnswer));   // the .bin went: the disc is asked for again
            QCOMPARE(r2.needKind, QStringLiteral("disc"));
        }
        // A format the script does not take, a drive that is not one, and
        // a cancelled prompt are soft failures.
        const QList<std::pair<QString, QString>> soft{
            {src.filePath("Game.cue"), "not an image this takes (.iso)"},
            {QStringLiteral("/dev/sr7"), "not a CD drive"},
            {src.filePath("gone.iso"), "gone.iso"},
            {QString(), "no disc given"},
        };
        for (const auto &k : soft) {
            init();
            FakeHost h;
            h.files << k.first;
            const Report r = go(package(fdscScript("iso")), h, o);
            QCOMPARE(int(r.outcome), int(Outcome::Done));
            QCOMPARE(h.scriptLines, QStringList{"none"});
            QCOMPARE(r.soft.size(), 1);
            QVERIFY2(r.soft.at(0).contains(k.second), qPrintable(r.soft.at(0)));
        }
    }

    void fdscRipsAnIso()
    {
        const QByteArray env = qgetenv("XDG_CONFIG_HOME");
        const auto back = qScopeGuard([&] { qputenv("XDG_CONFIG_HOME", env); });
        useWhipperConf({});
        FakeDrives fd;
        fd.iso = isoOf({{"SETUP.EXE", "MZ"}}, "GAME_CD1");
        const qint64 n = fd.iso.size() / 2048;
        fd.disc = DriveToc{{{1, false, 0}}, n, false};
        RunOptions o;
        o.drives = &fd;

        // Two discs with one label: the second is -2.
        FakeHost h;
        h.files << QStringLiteral("/dev/sr0") << QStringLiteral("/dev/sr0");
        const Report r = go(package("a = fdsc(\"CD 1\", \"iso,cue\");\nb = fdsc(\"CD 2\", \"iso\");\necho(a);\necho(b);\n"), h, o);
        QCOMPARE(r.message, QString());
        QCOMPARE(h.scriptLines, (QStringList{"GAME_CD1.iso", "GAME_CD1-2.iso"}));
        QCOMPARE(slurp(folder() + "/GAME_CD1.iso"), fd.iso);
        QCOMPARE(slurp(folder() + "/GAME_CD1-2.iso"), fd.iso);
        QCOMPARE(QFileInfo(folder() + "/GAME_CD1.iso").permissions() & QFile::WriteOther, QFile::Permissions());
        QVERIFY(QDir(folder() + "/.projectile").entryList({"rip.*"}, QDir::AllEntries | QDir::Hidden).isEmpty());
        QCOMPARE(fd.isoReads, 2);

        // A resumed run reads nothing again.
        init();
        QTemporaryDir src;
        put(src.filePath("more.txt"), "more");
        const Package resumable = package("a = fdsc(\"CD 1\", \"iso,cue\");\nfask(\"more\");\n");
        FakeHost first;
        first.files << QStringLiteral("/dev/sr0");
        QCOMPARE(go(resumable, first, o).needKind, QStringLiteral("file"));
        QCOMPARE(fd.isoReads, 3);
        FakeHost again;
        RunOptions more = o;
        more.files.insert("more", src.filePath("more.txt"));
        QCOMPARE(go(resumable, again, more).message, QString());
        QCOMPARE(fd.isoReads, 3);

        // Audio on the disc and only .iso taken: the data track, with a word.
        init();
        fd.disc->tracks.append({2, true, n + 150});
        fd.disc->leadout = n + 1000;
        FakeHost h2;
        h2.files << QStringLiteral("/dev/sr0");
        const Report r2 = go(package(fdscScript("iso")), h2, o);
        QCOMPARE(r2.message, QString());
        QCOMPARE(h2.scriptLines, QStringList{"GAME_CD1.iso"});
        QVERIFY2(h2.lines.join('\n').contains(QLatin1String("audio tracks are left out")), qPrintable(h2.lines.join('\n')));

        // What is not ripped here.
        struct Case {
            QByteArray formats;
            std::function<void()> setup;
            const char *why;
        };
        const QList<Case> cases{
            {"mds", [] {}, "only .mds"},
            {"iso,cue", [&] { fd.disc->multiSession = true; }, "more than one session"},
            {"iso", [&] { fd.disc->tracks = {{1, true, 0}}; }, "no data track first"},
            {"iso", [&] { fd.disc.reset(); }, "no disc in /dev/sr0"},
        };
        for (const Case &k : cases) {
            init();
            fd.disc = DriveToc{{{1, false, 0}}, n, false};
            k.setup();
            FakeHost hk;
            hk.files << QStringLiteral("/dev/sr0");
            const Report rk = go(package(fdscScript(k.formats)), hk, o);
            QCOMPARE(hk.scriptLines, QStringList{"none"});
            QCOMPARE(rk.soft.size(), 1);
            QVERIFY2(rk.soft.at(0).contains(QLatin1String(k.why)), qPrintable(rk.soft.at(0)));
        }
    }

    // A disc with audio: cdrdao (a stand-in that writes what the real one
    // does) reads it raw, whipper (another) reads the audio again.
    void fdscRipsACue()
    {
        const QByteArray env = qgetenv("XDG_CONFIG_HOME");
        const QByteArray path = qgetenv("PATH");
        const auto back = qScopeGuard([&] {
            qputenv("XDG_CONFIG_HOME", env);
            qputenv("PATH", path);
            setRunner(QStringLiteral("cdrdao"), QString());
            setRunner(QStringLiteral("whipper"), QString());
        });
        useWhipperConf({});
        QTemporaryDir src;
        const QByteArray cooked = isoOf({{"MOVIE.SMK", "frames"}}, "GAME_CD2");
        const QByteArray raw = rawOf(cooked, 2352, 16);
        put(src.filePath("bad"), "17");
        const qint64 n = raw.size() / 2352;
        QRandomGenerator g(7);
        QByteArray audio(100 * 2352, '\0');
        for (char &c : audio)
            c = char(g.bounded(256));
        QByteArray bigEndian = audio;
        for (qsizetype i = 0; i + 1 < bigEndian.size(); i += 2)
            std::swap(bigEndian[i], bigEndian[i + 1]);
        put(src.filePath("disc.bin"), raw + bigEndian);
        put(src.filePath("disc.toc"), "CD_ROM\n\n// Track 1\nTRACK MODE1_RAW\nNO COPY\nDATAFILE \"@BIN@\" "
                                          + QByteArray::number(n * 2352) + "\nZERO MODE1_RAW 00:02:00\n\n"
                                          "// Track 2\nTRACK AUDIO\nNO COPY\nSILENCE 00:02:00\nFILE \"@BIN@\" #"
                                          + QByteArray::number(n * 2352) + " 0 58800\nSTART 00:02:00\n");
        const QString cdrdao = src.filePath("cdrdao");
        put(cdrdao, "#!/bin/sh\nPATH=/bin:/usr/bin\n"
                    "if [ $# -eq 0 ]; then echo 'Cdrdao version 1.2.6 - (C) Andreas Mueller'; exit 1; fi\n"
                    "printf '%s ' \"$@\" > '" + src.filePath("cdrdao.args").toUtf8() + "'\n"
                    "while [ $# -gt 1 ]; do\n  if [ \"$1\" = --datafile ]; then data=$2; fi\n  shift\ndone\n"
                    "cp '" + src.filePath("disc.bin").toUtf8() + "' \"$data\"\n"
                    "printf 'Copying data track 1 (MODE1_RAW): start 00:00:00, length 00:10:00 to \"%s\"...\\n"
                    "00:01:00\\r00:02:00\\rFound L-EC error at sector %s - ignored.\\n' \"$data\" \"$(cat '" + src.filePath("bad").toUtf8() + "')\"\n"
                    "sed \"s|@BIN@|$data|\" '" + src.filePath("disc.toc").toUtf8() + "' > \"$1\"\n");
        QFile::setPermissions(cdrdao, QFile::ReadOwner | QFile::WriteOwner | QFile::ExeOwner);
        FakeDrives fd;
        fd.disc = DriveToc{{{1, false, 0}, {2, true, n + 300}}, n + 400, false};
        fd.iso = cooked;
        RunOptions o;
        o.drives = &fd;

        // No cdrdao anywhere: the run waits for one.
        setRunner(QStringLiteral("cdrdao"), QString());
        qputenv("PATH", "/nonexistent");
        {
            FakeHost h;
            h.files << QStringLiteral("/dev/sr0");
            const Report r = go(package(fdscScript()), h, o);
            QCOMPARE(int(r.outcome), int(Outcome::NeedsAnswer));
            QCOMPARE(r.needKind, QStringLiteral("runner"));
            QCOMPARE(r.needRunner, QStringLiteral("cdrdao"));
            QVERIFY(runnerPrompts().contains(r.needText));
        }
        qputenv("PATH", path);

        // cdrdao alone: its audio, in a .cue's byte order, named from the
        // label; the .cue reads back as the disc.
        setRunner(QStringLiteral("cdrdao"), cdrdao);
        {
            init();
            FakeHost h;
            h.files << QStringLiteral("/dev/sr0");
            const Report r = go(package(fdscScript()), h, o);
            QCOMPARE(r.message, QString());
            QCOMPARE(h.scriptLines, QStringList{"GAME_CD2.cue"});
            QCOMPARE(slurp(folder() + "/GAME_CD2.bin"), raw + audio);
            QVERIFY(slurp(folder() + "/GAME_CD2.cue").startsWith("FILE \"GAME_CD2.bin\" BINARY\r\n"));
            QString why;
            const auto toc = discToc(folder() + "/GAME_CD2.cue", &why);
            QVERIFY2(toc, qPrintable(why));
            QCOMPARE(tocMismatch(*fd.disc, *toc), QString());
            QVERIFY(slurp(src.filePath("cdrdao.args")).startsWith("read-cd --read-raw --device /dev/sr0 --datafile "));
            QVERIFY2(h.lines.join('\n').contains(QLatin1String("whipper is not set up")), qPrintable(h.lines.join('\n')));
            QVERIFY(QDir(folder() + "/.projectile").entryList({"rip.*"}, QDir::AllEntries | QDir::Hidden).isEmpty());
        }

        // A table that does not match the drive's: nothing is kept.
        {
            init();
            fd.disc->leadout += 1;
            FakeHost h;
            h.files << QStringLiteral("/dev/sr0");
            const Report r = go(package(fdscScript()), h, o);
            fd.disc->leadout -= 1;
            QCOMPARE(h.scriptLines, QStringList{"none"});
            QVERIFY2(r.soft.value(0).contains(QLatin1String("does not match the disc")), qPrintable(r.soft.value(0)));
            QVERIFY(!QFileInfo::exists(folder() + "/GAME_CD2.bin"));
        }

        // whipper set up for the drive: its track replaces cdrdao's.
        const QString flac = findExecutable(QStringLiteral("flac"));
        if (flac.isEmpty())
            QSKIP("flac is not installed");
        QByteArray offsetAudio(100 * 2352, '\0');
        for (char &c : offsetAudio)
            c = char(g.bounded(256));
        put(src.filePath("in.raw"), offsetAudio);
        QProcess encoder;
        encoder.start(flac, {"-s", "-f", "--force-raw-format", "--endian=little", "--sign=signed", "--channels=2", "--bps=16",
                         "--sample-rate=44100", "-o", src.filePath("track02.flac"), src.filePath("in.raw")});
        QVERIFY(encoder.waitForFinished(60000));
        QCOMPARE(encoder.exitCode(), 0);
        const QString whipper = src.filePath("whipper");
        put(whipper, "#!/bin/sh\nPATH=/bin:/usr/bin\n"
                     "printf '%s ' \"$@\" > '" + src.filePath("whipper.args").toUtf8() + "'\n"
                     "while [ $# -gt 1 ]; do\n  if [ \"$1\" = -O ]; then out=$2; fi\n  shift\ndone\n"
                     "echo 'INFO:whipper.command.cd:ripping track 2 of 2: track02.flac' >&2\n"
                     "printf 'Reading track (1 of 4) ...  50 %%\\r'\n"
                     "echo 'INFO:whipper.command.cd:CRCs match for track 2' >&2\n"
                     "echo 'Rip quality: 99.50%'\n"
                     "cp '" + src.filePath("track02.flac").toUtf8() + "' \"$out/track02.flac\"\n");
        QFile::setPermissions(whipper, QFile::ReadOwner | QFile::WriteOwner | QFile::ExeOwner);
        setRunner(QStringLiteral("whipper"), whipper);
        useWhipperConf("[drive:MATSHITA%3ADVD-RAM%20UJ890AS%20%3A1.00]\nread_offset = 102\n");
        {
            init();
            FakeHost h;
            h.files << QStringLiteral("/dev/sr0");
            const Report r = go(package(fdscScript()), h, o);
            QCOMPARE(r.message, QString());
            QCOMPARE(slurp(folder() + "/GAME_CD2.bin"), raw + offsetAudio);
            const QString said = h.lines.join('\n');
            QVERIFY2(said.contains(QLatin1String("track 2: whipper's audio")), qPrintable(said));
            QVERIFY2(said.contains(QLatin1String("MusicBrainz")), qPrintable(said));
            // What cdrdao and whipper say, told as it comes.
            for (const char *l : {"cdrdao: Copying data track 1 (MODE1_RAW): start 00:00:00, length 00:10:00\n",
                                  "cdrdao: the disc has read errors, the first at sector 17;",
                                  "cdrdao: 1 sector could not be read, 1 of them in files, which are damaged in the "
                                  "image: (volume descriptors).",
                                  "whipper: track 2 read twice, the reads match\n",
                                  "whipper: track 2, rip quality 99.50%: the drive read parts of it more than once"})
                QVERIFY2(said.contains(QLatin1String(l)), qPrintable(said));
            QVERIFY2(!said.contains(QLatin1String("00:02:00")), qPrintable(said));
            QVERIFY2(!said.contains(QLatin1String("SafeDisc")), qPrintable(said));
            QVERIFY(fd.retriesSet.isEmpty());
            const QByteArray args = slurp(src.filePath("whipper.args"));
            QVERIFY2(args.startsWith("-e never cd -d /dev/sr0 rip -o 102 -U --cdr -k -O "), args.constData());
        }
        // SafeDisc: said so, the drive told to try each sector once while
        // cdrdao reads, and set back; its errors are outside the files.
        put(src.filePath("bad"), "3");
        fd.iso = isoOf({{"00000001.TMP", "safedisc"}, {"MOVIE.SMK", "frames"}}, "GAME_CD2");
        {
            init();
            FakeHost h;
            h.files << QStringLiteral("/dev/sr0");
            const Report r = go(package(fdscScript()), h, o);
            QCOMPARE(r.message, QString());
            const QString said = h.lines.join('\n');
            for (const char *l : {"This disc is protected with SafeDisc technology; trebucket cannot create a redump-exact "
                                  "image of this disc, however the files on the disc image will be intact and playable",
                                  "once instead of 32 times", "cdrdao: sector 3 cannot be read, as SafeDisc made it",
                                  "cdrdao: 1 sector could not be read, none of them in a file: every file on the disc is "
                                  "whole in the image"})
                QVERIFY2(said.contains(QLatin1String(l)), qPrintable(said));
            QCOMPARE(fd.retriesSet, (QList<int>{0, 32}));
            QCOMPARE(fd.retries, 32);
        }
        // A drive that takes no setting: said, and the rip goes on.
        fd.retriesFixed = true;
        {
            init();
            FakeHost h;
            h.files << QStringLiteral("/dev/sr0");
            const Report r = go(package(fdscScript()), h, o);
            QCOMPARE(r.message, QString());
            QCOMPARE(h.scriptLines, QStringList{"GAME_CD2.cue"});
            QVERIFY2(h.lines.join('\n').contains(QLatin1String("cannot be told to try each unreadable sector only once")),
                     qPrintable(h.lines.join('\n')));
        }
        fd.retriesFixed = false;
        put(src.filePath("bad"), "17");
        fd.iso = cooked;

        // The prompt says whipper would be used.
        {
            init();
            FakeHost h;
            const Report r = go(package(fdscScript()), h, o);
            QVERIFY2(r.needDrives.value(0).note.contains(QLatin1String("whipper (read offset +102)")),
                     qPrintable(r.needDrives.value(0).note));
        }
    }

    void fdscInPreview()
    {
        const QJsonObject o = previewJson(package("if (false) { fdsc(\"Insert CD 2\", \"cue\"); }\n"));
        QCOMPARE(o.value("discs").toArray().toVariantList(), QVariantList{"Insert CD 2"});
    }

    // The DEMOMIX sampler as ImgBurn ripped it: track 2 has a PREGAP that is
    // not in the file and an INDEX 00 that is. The numbers are ImgBurn's log.
    void discTocOfImgBurnCue()
    {
        QTemporaryDir d;
        put(d.filePath("DEMOMIX.CUE"), "FILE \"DEMOMIX.BIN\" BINARY\n  TRACK 01 MODE1/2352\n    INDEX 01 00:00:00\n"
                                        "  TRACK 02 AUDIO\n    PREGAP 00:02:00\n    INDEX 00 14:01:51\n    INDEX 01 14:02:51\n"
                                        "  TRACK 03 AUDIO\n    INDEX 00 17:20:53\n    INDEX 01 17:22:53\n"
                                        "  TRACK 04 AUDIO\n    INDEX 00 19:19:55\n    INDEX 01 19:21:55\n"
                                        "  TRACK 05 AUDIO\n    INDEX 00 23:13:57\n    INDEX 01 23:15:57\n"
                                        "  TRACK 06 AUDIO\n    INDEX 00 27:42:59\n    INDEX 01 27:44:59\n");
        {
            QFile f(d.filePath("DEMOMIX.BIN"));
            QVERIFY(f.open(QIODevice::WriteOnly));
            QVERIFY(f.resize(309019872));   // sparse
        }
        QString why;
        const auto toc = discToc(d.filePath("DEMOMIX.CUE"), &why);
        QVERIFY2(toc, qPrintable(why));
        const QList<qint64> lba{0, 63351, 78353, 87280, 104832, 125009};
        const QList<qint64> pregap{0, 225, 150, 150, 150, 150};
        QCOMPARE(toc->tracks.size(), lba.size());
        for (int i = 0; i < lba.size(); ++i) {
            const DiscTrack &t = toc->tracks.at(i);
            QCOMPARE(t.number, i + 1);
            QCOMPARE(t.audio, i > 0);
            QCOMPARE(t.lba, lba.at(i));
            QCOMPARE(t.pregap, pregap.at(i));
            QCOMPARE(t.sectorSize, 2352);
            // Each track runs to where the next one starts on the disc.
            const qint64 next = i + 1 < lba.size() ? lba.at(i + 1) - pregap.at(i + 1) : 131536;
            QCOMPARE(t.lba + t.sectors, next);
        }
        QCOMPARE(toc->tracks.at(0).userOffset, 16);
        QCOMPARE(toc->tracks.at(1).offset, qint64(63201) * 2352);   // 14:02:51
        QCOMPARE(toc->leadout, qint64(131536));
    }

    void discTocLayouts()
    {
        const QByteArray iso = isoOf({{"A.TXT", "a"}});
        const qint64 n = iso.size() / 2048;
        const QByteArray audio(2352 * 300, '\x55');
        QTemporaryDir d;
        QString why;

        // Redump: a file for each track, the gap at the start of the audio file.
        put(d.filePath("r/game (Track 1).bin"), rawOf(iso, 2352, 16));
        put(d.filePath("r/game (Track 2).bin"), audio);
        put(d.filePath("r/game.cue"), "FILE \"game (Track 1).bin\" BINARY\n  TRACK 01 MODE1/2352\n    INDEX 01 00:00:00\n"
                                      "FILE \"game (Track 2).bin\" BINARY\n  TRACK 02 AUDIO\n    INDEX 00 00:00:00\n"
                                      "    INDEX 01 00:02:00\n");
        auto toc = discToc(d.filePath("r/game.cue"), &why);
        QVERIFY2(toc, qPrintable(why));
        QCOMPARE(toc->tracks.size(), 2);
        QCOMPARE(toc->tracks.at(0).sectors, n);
        QVERIFY(toc->tracks.at(1).file.endsWith(QLatin1String("game (Track 2).bin")));
        QCOMPARE(toc->tracks.at(1).lba, n + 150);
        QCOMPARE(toc->tracks.at(1).offset, qint64(150) * 2352);
        QCOMPARE(toc->tracks.at(1).sectors, qint64(150));
        QCOMPARE(toc->tracks.at(1).pregap, qint64(150));
        QCOMPARE(toc->leadout, n + 300);

        // Cooked data and raw audio in one file: each INDEX counts its own sectors.
        put(d.filePath("m/game.bin"), iso + audio);
        put(d.filePath("m/game.cue"), "FILE \"game.bin\" BINARY\nTRACK 01 MODE1/2048\nINDEX 01 00:00:00\n"
                                      "TRACK 02 AUDIO\nINDEX 00 " + msfOf(n) + "\nINDEX 01 " + msfOf(n + 150) + "\n");
        toc = discToc(d.filePath("m/game.cue"), &why);
        QVERIFY2(toc, qPrintable(why));
        QCOMPARE(toc->tracks.at(0).sectorSize, 2048);
        QCOMPARE(toc->tracks.at(0).sectors, n);
        QCOMPARE(toc->tracks.at(1).offset, iso.size() + 150 * 2352);
        QCOMPARE(toc->tracks.at(1).lba, n + 150);
        QCOMPARE(toc->tracks.at(1).sectors, qint64(150));
        QCOMPARE(toc->leadout, n + 300);

        // .mds: the table says it all.
        put(d.filePath("a/game.mds"), mdsOf({{false, 2352, n, 150}, {true, 2352, 300, 150}}));
        put(d.filePath("a/GAME.MDF"), rawOf(iso, 2352, 16) + audio);
        toc = discToc(d.filePath("a/game.mds"), &why);
        QVERIFY2(toc, qPrintable(why));
        QCOMPARE(toc->tracks.size(), 2);
        QVERIFY(toc->tracks.at(0).file.endsWith(QLatin1String("GAME.MDF")));
        QCOMPARE(toc->tracks.at(0).userOffset, 16);
        QVERIFY(toc->tracks.at(1).audio);
        QCOMPARE(toc->tracks.at(1).lba, n + 150);
        QCOMPARE(toc->tracks.at(1).offset, n * 2352);
        QCOMPARE(toc->tracks.at(1).sectors, qint64(300));
        QCOMPARE(toc->leadout, n + 450);

        // A WAVE track has no table, but the data is still there.
        put(d.filePath("w/game.bin"), iso);
        put(d.filePath("w/song.wav"), "RIFF");
        put(d.filePath("w/game.cue"), "FILE \"game.bin\" BINARY\nTRACK 01 MODE1/2048\nINDEX 01 00:00:00\n"
                                      "FILE \"song.wav\" WAVE\nTRACK 02 AUDIO\nINDEX 01 00:00:00\n");
        QVERIFY(!discToc(d.filePath("w/game.cue"), &why));
        QVERIFY2(why.contains(QLatin1String("only BINARY")), qPrintable(why));
        QVERIFY(discLayout(d.filePath("w/game.cue"), &why));

        // Track numbers go up.
        put(d.filePath("o/game.bin"), iso);
        put(d.filePath("o/game.cue"), "FILE \"game.bin\" BINARY\nTRACK 02 MODE1/2048\nINDEX 01 00:00:00\n"
                                      "TRACK 01 MODE1/2048\nINDEX 01 00:00:10\n");
        QVERIFY(!discToc(d.filePath("o/game.cue"), &why));
        QVERIFY2(why.contains(QLatin1String("comes after")), qPrintable(why));
    }

    // Every rip of a disc has the same data hash, whatever its format and
    // whatever comes after the file system.
    void discDataHashIsFormatFree()
    {
        const QByteArray iso = isoOf({{"SETUP.EXE", "MZ setup"}, {"DATA/GAME.DAT", "level one"}});
        const qint64 n = iso.size() / 2048;
        const QString want = discHashOf(iso);
        const QByteArray audio(2352 * 300, '\x55');
        QTemporaryDir d;
        put(d.filePath("game.iso"), iso);
        put(d.filePath("padded.iso"), iso + QByteArray(2048 * 150, '\0'));
        put(d.filePath("raw.bin"), rawOf(iso, 2352, 16) + audio);
        put(d.filePath("raw.cue"), "FILE \"raw.bin\" BINARY\nTRACK 01 MODE1/2352\nINDEX 01 00:00:00\n"
                                   "TRACK 02 AUDIO\nPREGAP 00:02:00\nINDEX 01 " + msfOf(n) + "\n");
        put(d.filePath("m2.img"), rawOf(iso, 2352, 24));
        put(d.filePath("x.bin"), rawOf(iso, 2336, 8));
        put(d.filePath("al/game.mds"), mdsOf({{false, 2448, n, 150}, {true, 2448, 30, 150}}));
        put(d.filePath("al/game.mdf"), rawOf(iso, 2448, 16) + QByteArray(2448 * 30, '\x55'));
        for (const char *f : {"game.iso", "padded.iso", "raw.cue", "raw.bin", "m2.img", "x.bin", "al/game.mds"}) {
            QString why;
            const auto h = discDataHash(d.filePath(QString::fromLatin1(f)), &why);
            QVERIFY2(h, qPrintable(QString::fromLatin1(f) + ": " + why));
            QCOMPARE(*h, want);
        }
        // An .iso that is exactly its file system hashes like the file.
        QCOMPARE(want.mid(5), shaOf(iso.left(n * 2048)));

        put(d.filePath("cut.iso"), iso.left(iso.size() - 2048));
        QString why;
        QVERIFY(!discDataHash(d.filePath("cut.iso"), &why));
        QVERIFY2(why.contains(QLatin1String("cut or damaged")), qPrintable(why));
        put(d.filePath("song.cue"), "FILE \"song.bin\" BINARY\nTRACK 01 AUDIO\nINDEX 01 00:00:00\n");
        put(d.filePath("song.bin"), audio);
        QVERIFY(!discDataHash(d.filePath("song.cue"), &why));
        QVERIFY2(why.contains(QLatin1String("no data track")), qPrintable(why));
    }

    void discVerifiedByDataHash()
    {
        const QByteArray iso = isoOf({{"A.TXT", "a"}});
        const qint64 n = iso.size() / 2048;
        QTemporaryDir src;
        put(src.filePath("game.cue"), "FILE \"game.bin\" BINARY\nTRACK 01 MODE1/2352\nINDEX 01 00:00:00\n"
                                      "TRACK 02 AUDIO\nPREGAP 00:02:00\nINDEX 01 " + msfOf(n) + "\n");
        put(src.filePath("game.bin"), rawOf(iso, 2352, 16) + QByteArray(2352 * 75, '\x55'));
        const auto script = [](const QString &hash) {
            return "c = fask(\"the .cue\");\nb = fask(\"the .bin\");\nif (!verify(c, \"" + hash.toUtf8()
                   + "\")) {\n  stop(\"not that disc\");\n}\nunpack(c, \"cd\");\n";
        };

        // The .cue's hash vouches for the .bin it names: no prompt at all.
        FakeHost h;
        h.files << src.filePath("game.cue") << src.filePath("game.bin");
        const Report r = go(package(script(discHashOf(iso))), h);
        QVERIFY2(r.message.isEmpty(), qPrintable(r.message));
        QCOMPARE(h.prompts.size(), 0);
        QCOMPARE(slurp(folder() + "/cd/A.TXT"), QByteArray("a"));

        // Another disc: asked about with the disc's hash.
        init();
        FakeHost h2;
        h2.files << src.filePath("game.cue") << src.filePath("game.bin");
        h2.answers << Answer::No;
        const Report r2 = go(package(script(QStringLiteral("disc-sha256:") + QString(64, QLatin1Char('0')))), h2);
        QCOMPARE(int(r2.outcome), int(Outcome::Stopped));
        QCOMPARE(h2.prompts.size(), 1);
        QCOMPARE(h2.prompts.at(0).received, discHashOf(iso));
        QVERIFY2(h2.prompts.at(0).text.contains(QLatin1String("file system on this disc")), qPrintable(h2.prompts.at(0).text));

        // A hash that is neither kind is a script error.
        QVERIFY(errors(kHead + "verify(\"x\", \"disc-md5:" + QByteArray(64, '0') + "\");\n")
                    .contains(QLatin1String("disc-sha256:")));
        QCOMPARE(errors(kHead + "verify(\"x\", \"disc-sha256:" + QByteArray(64, '0') + "\");\n"), QString());
    }

    // The same files make the same discfs hash, however the disc is laid
    // out, labelled or spelled; another file, a changed one or a missing
    // one does not, and the comparison names it.
    void discFsHashIsLayoutFree()
    {
        const QByteArray a = isoOf({{"SETUP.EXE", "MZ setup"}, {"DATA/GAME.DAT", "level one"}});
        QByteArray b = isoOf({{"data/game.dat", "level one"}, {"setup.exe", "MZ setup"}}, "OTHER");
        // A CD-R copy's junk in the reserved tail of the volume descriptor.
        b[16 * 2048 + 1395] = '5';
        b[16 * 2048 + 1396] = ')';
        const QByteArray c = isoOf({{"SETUP.EXE", "MZ setup"}, {"DATA/GAME.DAT", "level two"}, {"README.TXT", "hi"}});
        QTemporaryDir d;
        put(d.filePath("a.iso"), a);
        put(d.filePath("b.iso"), b);
        put(d.filePath("c.iso"), c);
        const qint64 n = a.size() / 2048;
        put(d.filePath("raw.bin"), rawOf(a, 2352, 16) + QByteArray(2352 * 300, '\x55'));
        put(d.filePath("raw.cue"), "FILE \"raw.bin\" BINARY\nTRACK 01 MODE1/2352\nINDEX 01 00:00:00\n"
                                   "TRACK 02 AUDIO\nPREGAP 00:02:00\nINDEX 01 " + msfOf(n) + "\n");
        QString why;
        QMap<QString, FsManifest> m;
        for (const char *f : {"a.iso", "b.iso", "c.iso", "raw.cue"}) {
            const auto got = imageFsManifest(d.filePath(QString::fromLatin1(f)), &why);
            QVERIFY2(got, qPrintable(QString::fromLatin1(f) + ": " + why));
            m.insert(QString::fromLatin1(f), *got);
        }
        QVERIFY(discDataHash(d.filePath("a.iso"), &why) != discDataHash(d.filePath("b.iso"), &why));
        QCOMPARE(fsManifestHash(m["b.iso"]), fsManifestHash(m["a.iso"]));
        QCOMPARE(fsManifestHash(m["raw.cue"]), fsManifestHash(m["a.iso"]));
        QVERIFY(fsManifestHash(m["c.iso"]) != fsManifestHash(m["a.iso"]));
        // The folder counts too: DATA, DATA/GAME.DAT, SETUP.EXE.
        QCOMPARE(m["a.iso"].size(), 3);
        QVERIFY(m["a.iso"].value("DATA").dir);

        const FsDiff diff = compareFsManifests(m["a.iso"], m["c.iso"]);
        QCOMPARE(diff.onlyA, QStringList());
        QCOMPARE(diff.onlyB, QStringList{"README.TXT"});
        QCOMPARE(diff.differ, QStringList{"DATA/GAME.DAT"});
        QCOMPARE(compareFsManifests(m["a.iso"], m["b.iso"]).differ, QStringList());

        // The hash is of a documented manifest, so it can be checked by hand.
        QByteArray manifest;
        manifest += QByteArray("D\0DATA\n", 7);
        manifest += QByteArray("F\0DATA/GAME.DAT\0" "9\0", 18) + shaOf("level one").mid(7).toLatin1() + "\n";
        manifest += QByteArray("F\0SETUP.EXE\0" "8\0", 14) + shaOf("MZ setup").mid(7).toLatin1() + "\n";
        QCOMPARE(fsManifestHash(m["a.iso"]), shaOf(manifest).mid(7));

        // Not a disc image, or not one with a file system.
        put(d.filePath("x.zip"), "PK");
        QVERIFY(!imageFsManifest(d.filePath("x.zip"), &why));
        put(d.filePath("song.cue"), "FILE \"song.bin\" BINARY\nTRACK 01 AUDIO\nINDEX 01 00:00:00\n");
        put(d.filePath("song.bin"), QByteArray(2352 * 75, '\0'));
        QVERIFY(!imageFsManifest(d.filePath("song.cue"), &why));
    }

    // Audio is measured from the first to the last sound: silence, pregaps
    // and a lone click at a track's end do not count.
    void discAudioLengthsSkipSilence()
    {
        const QByteArray iso = isoOf({{"A.TXT", "a"}});
        const qint64 n = iso.size() / 2048;
        QByteArray tone(2352, '\0'), silence(2352, '\0');
        for (int f = 0; f < 588; ++f) {
            const qint16 l = 1000, r = -1000;
            tone[f * 4] = char(l & 0xff);
            tone[f * 4 + 1] = char(l >> 8);
            tone[f * 4 + 2] = char(r & 0xff);
            tone[f * 4 + 3] = char(quint16(r) >> 8);
        }
        // Track 2: 1 s of silence, 3 s of music, 1 s of silence, a 53 ms
        // click and 1.5 s of silence. Track 3: 2 s of music.
        const QByteArray t2 = silence.repeated(75) + tone.repeated(225) + silence.repeated(75) + tone.repeated(4)
                              + silence.repeated(113);
        const QByteArray t3 = tone.repeated(150);
        QTemporaryDir d;
        put(d.filePath("g.bin"), rawOf(iso, 2352, 16) + t2 + t3);
        put(d.filePath("g.cue"), "FILE \"g.bin\" BINARY\nTRACK 01 MODE1/2352\nINDEX 01 00:00:00\n"
                                 "TRACK 02 AUDIO\nINDEX 01 " + msfOf(n) + "\nTRACK 03 AUDIO\nINDEX 01 "
                                 + msfOf(n + t2.size() / 2352) + "\n");
        QString why;
        const auto got = discAudioLengths(d.filePath("g.cue"), &why);
        QVERIFY2(got, qPrintable(why));
        QCOMPARE(*got, (QList<double>{3.0, 2.0}));
        put(d.filePath("a.iso"), iso);
        QCOMPARE(*discAudioLengths(d.filePath("a.iso"), &why), QList<double>());
    }

    // discfs-sha256 never asks: it tells releases apart. A match verifies
    // the image (and the .bin a .cue names); a miss returns false.
    void discFsVerifyIsSilent()
    {
        const QByteArray iso = isoOf({{"A.TXT", "a"}});
        const qint64 n = iso.size() / 2048;
        QByteArray tone(2352, '\0');
        for (int f = 0; f < 588 * 4; f += 2)
            tone[f + 1] = char(0x10);   // 4096 in every sample
        QTemporaryDir src;
        put(src.filePath("game.cue"), "FILE \"game.bin\" BINARY\nTRACK 01 MODE1/2352\nINDEX 01 00:00:00\n"
                                      "TRACK 02 AUDIO\nPREGAP 00:02:00\nINDEX 01 " + msfOf(n) + "\n");
        put(src.filePath("game.bin"), rawOf(iso, 2352, 16) + tone.repeated(150));
        QString why;
        const QString fs = QStringLiteral("discfs-sha256:") + fsManifestHash(*imageFsManifest(src.filePath("game.cue"), &why));
        const QString other = QStringLiteral("discfs-sha256:") + QString(64, QLatin1Char('0'));
        const auto script = [](const QString &first, const QString &second) {
            return "c = fask(\"the .cue\");\nb = fask(\"the .bin\");\n"
                   "if (verify(c, \"" + first.toUtf8() + "\")) {\n  echo(\"first\");\n}\n"
                   "if (verify(c, \"" + second.toUtf8() + "\")) {\n  echo(\"second\");\n}\n"
                   "unpack(c, \"cd\");\n";
        };
        // The second one matches, files and audio: no prompt anywhere.
        FakeHost h;
        h.files << src.filePath("game.cue") << src.filePath("game.bin");
        const Report r = go(package(script(other, fs + "+audio:2.3")), h);
        QVERIFY2(r.message.isEmpty(), qPrintable(r.message));
        QCOMPARE(h.prompts.size(), 0);
        QCOMPARE(h.scriptLines, QStringList{"second"});
        QCOMPARE(slurp(folder() + "/cd/A.TXT"), QByteArray("a"));

        // Wrong audio lengths or count, or no match at all: false, no
        // prompt, and the image is still unchecked when it is used.
        for (const QString &miss : {fs + "+audio:1.4", fs + "+audio:2.0,2.0", other}) {
            init();
            FakeHost h2;
            h2.files << src.filePath("game.cue") << src.filePath("game.bin");
            h2.answers << Answer::No;
            const Report r2 = go(package(script(miss, fs + "+audio:1.4")), h2);
            QCOMPARE(int(r2.outcome), int(Outcome::Failed));
            QCOMPARE(h2.scriptLines, QStringList());
            QCOMPARE(h2.prompts.size(), 1);
            QCOMPARE(int(h2.prompts.at(0).kind), int(Prompt::NoHash));
        }

        // Without +audio the tracks are not looked at.
        init();
        FakeHost h3;
        h3.files << src.filePath("game.cue") << src.filePath("game.bin");
        QVERIFY(go(package(script(fs, other)), h3).message.isEmpty());
        QCOMPARE(h3.scriptLines, QStringList{"first"});

        // Hashes that ask and ones that do not cannot be mixed; the audio
        // list is numbers to a tenth of a second.
        const QByteArray zeros(64, '0');
        QVERIFY(errors(kHead + "verify(\"x\", \"discfs-sha256:" + zeros + "\", \"sha256:" + zeros + "\");\n")
                    .contains(QLatin1String("not both")));
        QVERIFY(!errors(kHead + "verify(\"x\", \"discfs-sha256:" + zeros + "+audio:1.25\");\n").isEmpty());
        QVERIFY(!errors(kHead + "verify(\"x\", \"discfs-sha256:" + zeros + "+audio:,1\");\n").isEmpty());
        QCOMPARE(errors(kHead + "verify(\"x\", \"discfs-sha256:" + zeros + "+audio:1,20.5\", \"discfs-sha256:"
                        + zeros + "\");\n"),
                 QString());
    }

    // redbook: is the audio's track count and lengths alone: any data track
    // matches, and a match vouches for the audio only.
    void redbookVerifyIgnoresTheDataTrack()
    {
        QByteArray tone(2352, '\0');
        for (int f = 0; f < 588 * 4; f += 2)
            tone[f + 1] = char(0x10);
        const auto disc = [&](QTemporaryDir &d, const QByteArray &iso) {
            const qint64 n = iso.size() / 2048;
            put(d.filePath("game.cue"), "FILE \"game.bin\" BINARY\nTRACK 01 MODE1/2352\nINDEX 01 00:00:00\n"
                                        "TRACK 02 AUDIO\nINDEX 01 " + msfOf(n) + "\n");
            put(d.filePath("game.bin"), rawOf(iso, 2352, 16) + tone.repeated(150));
        };
        QTemporaryDir a, b;
        disc(a, isoOf({{"A.TXT", "a"}}));
        disc(b, isoOf({{"B.TXT", "b"}, {"C/D.TXT", "d"}}, "OTHER"));
        const auto script = [](const QByteArray &tail) {
            return "c = fask(\"the .cue\");\nb = fask(\"the .bin\");\n"
                   "if (verify(c, \"redbook:1.0\", \"redbook:2.0,2.0\")) {\n  echo(\"wrong\");\n}\n"
                   "if (verify(c, \"redbook:2.4\")) {\n  echo(\"audio\");\n}\n" + tail;
        };

        // Either data track: the audio matches, and stripping it to the
        // audio needs no prompt.
        for (QTemporaryDir *d : {&a, &b}) {
            init();
            FakeHost h;
            h.files << d->filePath("game.cue") << d->filePath("game.bin");
            const Report r = go(package(script("strip_data_track(c, \"cd2/music.cue\");\n")), h);
            QVERIFY2(r.message.isEmpty(), qPrintable(r.message));
            QCOMPARE(h.prompts.size(), 0);
            QCOMPARE(h.scriptLines, QStringList{"audio"});
            QVERIFY(QFileInfo::exists(folder() + "/cd2/music.bin"));
        }

        // A .bin per track: the audio track's file is vouched for too.
        {
            QTemporaryDir m;
            const QByteArray iso = isoOf({{"A.TXT", "a"}});
            put(m.filePath("game.cue"), "FILE \"game (Track 1).bin\" BINARY\nTRACK 01 MODE1/2352\nINDEX 01 00:00:00\n"
                                        "FILE \"game (Track 2).bin\" BINARY\nTRACK 02 AUDIO\nINDEX 01 00:00:00\n");
            put(m.filePath("game (Track 1).bin"), rawOf(iso, 2352, 16));
            put(m.filePath("game (Track 2).bin"), tone.repeated(150));
            init();
            FakeHost h;
            h.files << m.filePath("game.cue") << m.filePath("game (Track 1).bin") << m.filePath("game (Track 2).bin");
            const Report r = go(package("c = fask(\"the .cue\");\nb = fask(\"track 1\");\nt = fask(\"track 2\");\n"
                                        "if (verify(c, \"redbook:2.4\")) {\n  echo(\"audio\");\n}\n"
                                        "strip_data_track(c, \"cd2/music.cue\");\n"), h);
            QVERIFY2(r.message.isEmpty(), qPrintable(r.message));
            QCOMPARE(h.prompts.size(), 0);
            QCOMPARE(h.scriptLines, QStringList{"audio"});
            QVERIFY(QFileInfo::exists(folder() + "/cd2/music.bin"));
        }

        // Taking files off the data track still asks.
        for (const QByteArray &use : {QByteArray("unpack(c, \"cd\");\n"),
                                      QByteArray("strip_data_track(c, \"cd2/music.cue\", \"*.txt\");\n")}) {
            init();
            FakeHost h;
            h.files << a.filePath("game.cue") << a.filePath("game.bin");
            h.answers << Answer::No;
            const Report r = go(package(script(use)), h);
            QCOMPARE(int(r.outcome), int(Outcome::Failed));
            QCOMPARE(h.prompts.size(), 1);
            QCOMPARE(int(h.prompts.at(0).kind), int(Prompt::NoHash));
        }

        // A disc with no audio, or no disc, matches nothing.
        init();
        FakeHost h;
        put(a.filePath("plain.iso"), isoOf({{"A.TXT", "a"}}));
        h.files << a.filePath("plain.iso");
        QVERIFY(go(package("c = fask(\"x\");\nif (verify(c, \"redbook:2.0\")) { echo(\"yes\"); }\n"), h)
                    .message.isEmpty());
        QCOMPARE(h.scriptLines, QStringList());

        const QByteArray zeros(64, '0');
        QVERIFY(errors(kHead + "verify(\"x\", \"redbook:2.0\", \"sha256:" + zeros + "\");\n").contains(QLatin1String("not both")));
        QVERIFY(!errors(kHead + "verify(\"x\", \"redbook:\");\n").isEmpty());
        QVERIFY(!errors(kHead + "verify(\"x\", \"redbook:1.25\");\n").isEmpty());
        QCOMPARE(errors(kHead + "verify(\"x\", \"redbook:133.4,20\", \"discfs-sha256:" + zeros + "\");\n"), QString());
    }

    void floppyImagesHashAlike()
    {
        QByteArray big(1200, 'x');
        for (int i = 0; i < big.size(); ++i)
            big[i] = char(i * 7);
        const QList<FatItem> root{
            {"README  TXT", {}, "hello", {}, false, 0},
            {"LONGFI~1DAT", QStringLiteral("Long File Name.dat"), big, {}, false, 0},
            {"LOWER   TXT", {}, "lower", {}, false, 0x08 | 0x10},
            {"SUB        ", {}, {}, {{"INNER   BIN", {}, "inner", {}, false, 0}}, true, 0},
            {"EMPTY   TXT", {}, {}, {}, false, 0},
        };
        const QByteArray img = fatOf(root, "GAMEDISK1");
        QTemporaryDir d;
        put(d.filePath("a.ima"), img);
        put(d.filePath("b.img"), img);
        put(d.filePath("c.IMD"), imdOf(img));
        QString why;
        const auto h = floppyHash(d.filePath("a.ima"), &why);
        QVERIFY2(h, qPrintable(why));
        QCOMPARE(*h, QStringLiteral("floppy-sha256:")
                         + QString::fromLatin1(QCryptographicHash::hash(img, QCryptographicHash::Sha256).toHex()));
        QCOMPARE(floppyHash(d.filePath("b.img"), &why), h);
        int missing = -1;
        QCOMPARE(floppyHash(d.filePath("c.IMD"), &why, &missing), h);
        QCOMPARE(missing, 0);

        const auto v = fatVolume(img, &why);
        QVERIFY2(v, qPrintable(why));
        QCOMPARE(v->label, QStringLiteral("GAMEDISK1"));
        QStringList paths;
        for (const FatEntry &e : v->entries)
            paths << e.path + (e.dir ? "/" : "");
        QCOMPARE(paths, (QStringList{"README.TXT", "Long File Name.dat", "lower.txt", "SUB/", "SUB/INNER.BIN",
                                     "EMPTY.TXT"}));
        QCOMPARE(v->entries.at(1).data, big);
        QCOMPARE(v->entries.at(0).mtime, QDateTime(QDate(1996, 3, 7), QTime(4, 1, 0)));

        // Every form of the disk holds the same files.
        const auto m = imageFsManifest(d.filePath("a.ima"), &why);
        QVERIFY2(m, qPrintable(why));
        QCOMPARE(m->size(), 6);
        QCOMPARE(fsManifestHash(*imageFsManifest(d.filePath("b.img"), &why)), fsManifestHash(*m));
        QCOMPARE(fsManifestHash(*imageFsManifest(d.filePath("c.IMD"), &why)), fsManifestHash(*m));

        // An .img of a CD is not a floppy; an .imd with a sector it has no
        // data for reads it as zeros, and one cut short is refused.
        put(d.filePath("cd.img"), isoOf({{"A.TXT", "a"}}));
        QVERIFY(!isFloppyImage(d.filePath("cd.img")));
        QVERIFY(isFloppyImage(d.filePath("b.img")));
        put(d.filePath("gone.imd"), imdOf(img, {2000}));
        const auto s = floppySectors(d.filePath("gone.imd"), &why, &missing);
        QVERIFY(s);
        QCOMPARE(missing, 1);
        QCOMPARE(s->size(), img.size());
        put(d.filePath("cut.imd"), imdOf(img).left(5000));
        QVERIFY(!floppySectors(d.filePath("cut.imd"), &why));
        QVERIFY(!fatVolume(QByteArray(1474560, '\0'), &why));

        // A file whose cluster chain ends before its size: a damaged disk.
        QByteArray broken = img;
        broken[512 + 4] = char(0xff);          // cluster 3 (the long file's second) ends the chain
        broken[512 + 9 * 512 + 4] = char(0xff);
        QVERIFY(!fatVolume(broken, &why));
        QVERIFY2(why.contains(QLatin1String("Long File Name.dat")), qPrintable(why));

        // unpack() reads it like any archive.
        FakeHost hu;
        hu.files << d.filePath("c.IMD");
        const Report r = go(package("f = fask(\"disk\");\nunpack(f, \"d\");\n"), hu, RunOptions());
        QVERIFY(r.outcome == Outcome::NeedsAnswer || r.message.isEmpty());
        if (r.outcome == Outcome::NeedsAnswer) {
            init();
            FakeHost hu2;
            hu2.files << d.filePath("c.IMD");
            hu2.answers << Answer::Yes;
            const Report r2 = go(package("f = fask(\"disk\");\nunpack(f, \"d\");\n"), hu2, RunOptions());
            QVERIFY2(r2.message.isEmpty(), qPrintable(r2.message));
        }
        QCOMPARE(slurp(folder() + "/d/Long File Name.dat"), big);
        QCOMPARE(slurp(folder() + "/d/SUB/INNER.BIN"), QByteArray("inner"));
        QVERIFY(QFileInfo::exists(folder() + "/d/EMPTY.TXT"));
        QCOMPARE(QFileInfo(folder() + "/d/README.TXT").lastModified(), QDateTime(QDate(1996, 3, 7), QTime(4, 1, 0)));
    }

    void fflpCopiesAndRips()
    {
        const QByteArray img = fatOf({{"GAME    EXE", {}, "MZ game", {}, false, 0}}, "DISK 1");
        QTemporaryDir src;
        put(src.filePath("disk1.imd"), imdOf(img));
        QString why;
        const QString fs = QStringLiteral("floppyfs-sha256:")
                           + fsManifestHash(*imageFsManifest(src.filePath("disk1.imd"), &why));
        const QString sectors = *floppyHash(src.filePath("disk1.imd"), &why);
        const QByteArray body = "f = fflp(\"Insert disk 1\", \"ima,imd\");\n"
                                "if (verify(f, \"discfs-sha256:" + QByteArray(64, '0') + "\")) { echo(\"cd\"); }\n"
                                "if (verify(f, \"" + fs.toUtf8() + "\")) { echo(\"same files\"); }\n"
                                "verify(f, \"" + sectors.toUtf8() + "\");\n"
                                "unpack(f, \"d\");\necho(f);\n";

        // An image: copied in, matched silently by its files and then by
        // its sectors, with no prompt; a disc's hash never matches a floppy.
        FakeHost h;
        h.files << src.filePath("disk1.imd");
        FakeFloppies fl;
        RunOptions o;
        o.floppies = &fl;
        const Report r = go(package(body), h, o);
        QVERIFY2(r.message.isEmpty(), qPrintable(r.message));
        QCOMPARE(h.prompts.size(), 0);
        QCOMPARE(h.scriptLines, (QStringList{"same files", "disk1.imd"}));
        QCOMPARE(slurp(folder() + "/d/GAME.EXE"), QByteArray("MZ game"));
        QCOMPARE(fl.reads, 0);

        // A drive: read into an .ima named after the label, bad sectors
        // reported; the same sectors as the .imd.
        init();
        FakeHost h2;
        h2.files << QStringLiteral("/dev/fd0");
        FakeFloppies fl2;
        fl2.disk = img;
        o.floppies = &fl2;
        const Report r2 = go(package(body), h2, o);
        QVERIFY2(r2.message.isEmpty(), qPrintable(r2.message));
        QCOMPARE(h2.scriptLines.last(), QStringLiteral("DISK_1.ima"));
        QCOMPARE(slurp(folder() + "/DISK_1.ima"), img);
        QCOMPARE(fl2.reads, 1);

        init();
        FakeHost h4;
        h4.files << QStringLiteral("/dev/fd0");
        fl2.badSectors = {2879};
        const Report r4 = go(package("f = fflp(\"Insert disk 1\", \"ima\");\necho(f);\n"), h4, o);
        QVERIFY2(r4.message.isEmpty(), qPrintable(r4.message));
        QVERIFY(std::any_of(h4.lines.cbegin(), h4.lines.cend(),
                            [](const QString &l) { return l.startsWith(QLatin1String("1 sector(s) could not be read")); }));

        // .imd only cannot be ripped; nobody to ask is a "floppy" need; a
        // wrong format, a disc given, a wrong sector hash prompts.
        init();
        FakeHost h5;
        h5.files << QStringLiteral("/dev/fd0");
        const Report r5 = go(package("f = fflp(\"Insert disk 1\", \"imd\");\n"), h5, o);
        QVERIFY(std::any_of(r5.soft.cbegin(), r5.soft.cend(),
                            [](const QString &l) { return l.contains(QLatin1String("ImageDisk")); }));
        init();
        FakeHost h6;
        const Report r6 = go(package("f = fflp(\"Insert disk 1\", \"imd\");\n"), h6, o);
        QCOMPARE(int(r6.outcome), int(Outcome::NeedsAnswer));
        QCOMPARE(r6.needKind, QStringLiteral("floppy"));
        QCOMPARE(r6.needDrives.size(), 1);
        QCOMPARE(r6.needDrives.at(0).device, QStringLiteral("/dev/fd0"));
        init();
        FakeHost h7;
        h7.files << src.filePath("disk1.imd");
        h7.answers << Answer::No;
        const Report r7 = go(package("f = fflp(\"Insert disk 1\", \"imd\");\nverify(f, \"floppy-sha256:"
                                     + QByteArray(64, '0') + "\");\n"), h7, o);
        QCOMPARE(h7.prompts.size(), 1);
        QCOMPARE(int(h7.prompts.at(0).kind), int(Prompt::Mismatch));
        QCOMPARE(h7.prompts.at(0).received, sectors);
        QVERIFY(h7.prompts.at(0).text.contains(QLatin1String("floppy image")));
        Q_UNUSED(r7);

        QVERIFY(errors(kHead + "fflp(\"a\", \"ima,iso\");\n").contains(QLatin1String("comma list")));
        QVERIFY(errors(kHead + "verify(\"x\", \"floppyfs-sha256:" + QByteArray(64, '0')
                       + "\", \"floppy-sha256:" + QByteArray(64, '0') + "\");\n")
                    .contains(QLatin1String("not both")));
        QVERIFY(!errors(kHead + "verify(\"x\", \"floppyfs-sha256:" + QByteArray(64, '0') + "+audio:1\");\n")
                     .isEmpty());
        const Preview p = preview(package("fflp(\"Insert disk 2\", \"ima\");\n").script);
        QCOMPARE(p.floppies, QStringList{"Insert disk 2"});
    }

    void ciMatchesAnyCase()
    {
        const QByteArray h = kHead;
        const QByteArray hash = "\"sha256:" + QByteArray(64, 'a') + "\"";
        QCOMPARE(errors(h + "unpack(\"a.zip\", \"x/\", CI);\n"), QString());
        QCOMPARE(errors(h + "unpack(\"a.zip\", \"x/\", \"*.exe\", CI);\n"), QString());
        QCOMPARE(errors(h + "verify(\"a.zip\", " + hash + ", CI);\n"), QString());
        QVERIFY(errors(h + "fget(\"https://a.org/b\", \"url\", CI);\n").contains("takes no CI"));
        QVERIFY(errors(h + "unpack(\"a.zip\", CI, \"x/\");\n").contains("CI goes only last"));
        QVERIFY(errors(h + "X = CI;\n").contains("CI goes only last"));
        QVERIFY(errors(h + "CI = \"a\";\n").contains("cannot assign"));
        QVERIFY(errors(h + "verify(\"a.zip\", CI);\n").contains("takes at least 2"));

        // As one release spells it, then as the other: found either way.
        FakeHost f;
        const Report r = go(package("fput(\"x\", \"_SETUP/SETUP.EXE\");\n"
                                    "fcpy(\"_setup/setup.exe\", \"copy.exe\", CI);\n"
                                    "fput(\"y\", \"_setup/new.txt\", CI);\n"
                                    "fmov(\"_Setup/new.txt\", \"_setup/sub/moved.txt\", CI);\n"
                                    "fput(\"z\", \"_SETUP/sub/gone.txt\");\n"
                                    "frem(\"_setup/SUB/GONE.TXT\", CI);\n"
                                    "pack(\"_setup/sub\", \"S.ZIP\", CI);\n"
                                    "frdr(\"_setup/sub\", CI);\n"
                                    "unpack(\"s.zip\", \"out/\", CI);\n"
                                    "fput(\"w\", \"Gone/a\");\n"
                                    "frdr(\"GONE\", CI);\n"),
                            f);
        QCOMPARE(r.message, QString());
        QCOMPARE(slurp(folder() + "/copy.exe"), QByteArray("x"));
        QVERIFY(!QFileInfo::exists(folder() + "/_setup"));
        QVERIFY(!QFileInfo::exists(folder() + "/_SETUP/new.txt"));
        QVERIFY(!QFileInfo::exists(folder() + "/_SETUP/sub"));
        QVERIFY(QFileInfo::exists(folder() + "/S.ZIP") && !QFileInfo::exists(folder() + "/s.zip"));
        QCOMPARE(slurp(folder() + "/out/moved.txt"), QByteArray("y"));
        QVERIFY(!QFileInfo::exists(folder() + "/Gone"));

        // Without CI the case is as written.
        init();
        FakeHost f2;
        const Report r2 = go(package("fput(\"x\", \"_SETUP/SETUP.EXE\");\nfcpy(\"_setup/setup.exe\", \"copy.exe\");\n"), f2);
        QCOMPARE(int(r2.outcome), int(Outcome::Failed));

        // An exact match wins; two that differ only in case, neither exact,
        // is an error.
        init();
        FakeHost f3;
        const Report r3 = go(package("fput(\"a\", \"Ab/f\");\nfput(\"b\", \"aB/f\");\nfcpy(\"Ab/F\", \"x\", CI);\n"), f3);
        QCOMPARE(r3.message, QString());
        QCOMPARE(slurp(folder() + "/x"), QByteArray("a"));
        init();
        FakeHost f4;
        const Report r4 = go(package("fput(\"a\", \"Ab/f\");\nfput(\"b\", \"aB/f\");\nfcpy(\"ab/f\", \"x\", CI);\n"), f4);
        QCOMPARE(int(r4.outcome), int(Outcome::Failed));
        QVERIFY2(r4.message.contains("differ only in case"), qPrintable(r4.message));
    }

    void frdrRemovesFolders()
    {
        FakeHost h;
        const Report r = go(package("fput(\"a\", \"d/e/a.txt\");\nfput(\"b\", \"keep.txt\");\nfrdr(\"d\");\n"), h);
        QCOMPARE(r.message, QString());
        QVERIFY(!QFileInfo::exists(folder() + "/d"));
        QVERIFY(QFileInfo::exists(folder() + "/keep.txt"));

        // Not a folder, a link, or the way out: all refused.
        for (const QByteArray &body :
             {QByteArray("fput(\"a\", \"f.txt\");\nfrdr(\"f.txt\");\n"),
              QByteArray("fput(\"a\", \"d/a.txt\");\nfrdr(\"d/a.txt\");\n")}) {
            init();
            FakeHost h2;
            const Report r2 = go(package(body), h2);
            QVERIFY2(r2.outcome == Outcome::Failed, body.constData());
        }
        QTemporaryDir outside;
        put(outside.filePath("x/precious"), "p");
        init();
        QDir().mkpath(folder());
        QVERIFY(QFile::link(outside.filePath("x"), folder() + "/link"));
        FakeHost h3;
        const Report r3 = go(package("frdr(\"link\");\n"), h3);
        QCOMPARE(int(r3.outcome), int(Outcome::Failed));
        QVERIFY(QFileInfo::exists(outside.filePath("x/precious")));
    }

    void previewListsWhatARunTouches()
    {
        const QString hash = QStringLiteral("sha256:") + QString(64, QLatin1Char('a'));
        const Package p = package("Host = \"https://a.org/\";\nName = \"b.zip\";\nH = \"" + hash.toUtf8()
                                  + "\";\nf = fget(Host . Name, \"url\") ?: fget(\"o/r *\", \"github_release\");\n"
                                    "if (false) { verify(f, H); ask(\"hidden branch?\"); fask(\"which?\"); }\n",
                                  {{"bundled.bin", "b"}});
        const QJsonObject o = previewJson(p);
        QCOMPARE(o.value("workdir").toString(), QStringLiteral("game"));
        QCOMPARE(o.value("bundled").toArray().toVariantList(), QVariantList{"bundled.bin"});
        const QJsonArray gets = o.value("gets").toArray();
        QCOMPARE(gets.size(), 2);
        QCOMPARE(gets.at(0).toObject().value("resource").toString(), QStringLiteral("https://a.org/b.zip"));
        QCOMPARE(o.value("hashes").toArray().at(0).toString(), hash);
        QCOMPARE(o.value("questions").toArray().at(0).toString(), QStringLiteral("hidden branch?"));
        QCOMPARE(o.value("filePrompts").toArray().at(0).toString(), QStringLiteral("which?"));
    }

    void bundleRules()
    {
        const QByteArray pin = "bundle(\"sha256:" + QByteArray(64, 'a') + "\");\n";
        const QByteArray other = "bundle(\"sha256:" + QByteArray(64, 'b') + "\");\n";
        QCOMPARE(errors(kHead + pin + "f = fbnd(\"cz/a.bps\");\nif (_BUNDLE) { echo(f); }\n"), QString());
        // Pins and workdir() in any order after projectile(), several pins.
        QCOMPARE(errors("projectile(1, \"a\", \"1\");\n" + pin + "workdir(\"a\");\n" + other + "fbnd(\"x\");"), QString());
        QVERIFY(errors(kHead + "fbnd(\"x\");").contains("pins none"));
        QVERIFY(errors(kHead + "if (_BUNDLE) { echo(\"x\"); }").contains("pins none"));
        QVERIFY(errors(kHead + pin + "_BUNDLE = true;").contains("cannot assign"));
        QVERIFY(errors(kHead + pin + "_BUNDLE .= \"x\";").contains("cannot assign"));
        QVERIFY(errors(kHead + "bundle(\"sha256:ABC\");").contains("64 lowercase"));
        QVERIFY(errors(kHead + "bundle(\"sha1:" + QByteArray(64, 'a') + "\");").contains("64 lowercase"));
        QVERIFY(errors(kHead + pin + pin).contains("pinned already"));
        QVERIFY(errors(kHead + "echo(\"x\");\n" + pin).contains("only allowed at the top"));
        QVERIFY(!errors(kHead + "workdir(\"b\");").isEmpty());
        QVERIFY(errors(kHead + pin + "a = ask(\"q\");\nfbnd(a);").contains("must be a constant"));
        QVERIFY(!errors(kHead + pin + "fbnd(\"../x\");").isEmpty());
        QVERIFY(!errors(kHead + pin + "fbnd(\"a/trebucket.json\");").isEmpty());
        QByteArray many = kHead;
        for (int i = 0; i <= kMaxBundlePins; ++i)
            many += "bundle(\"sha256:" + QByteArray::number(i).rightJustified(64, '0') + "\");\n";
        QVERIFY(errors(many).contains("pins"));
        // Named bundles.
        const QByteArray gray = "bundle(\"gray\", \"sha256:" + QByteArray(64, 'c') + "\");\n";
        QCOMPARE(errors(kHead + gray + "f = fbnd(\"ru/a.bps\", \"gray\");\nif (_BUNDLE_GRAY) { echo(f); }\n"), QString());
        QCOMPARE(errors(kHead + pin + gray + "fbnd(\"a\");\nfbnd(\"b\", \"gray\");\nif (_BUNDLE && _BUNDLE_GRAY) { echo(\"x\"); }\n"),
                 QString());
        // Two pins for one name, and a name pinned beside the same hash unnamed.
        QCOMPARE(errors(kHead + gray + "bundle(\"gray\", \"sha256:" + QByteArray(64, 'd') + "\");\n" +
                        "bundle(\"sha256:" + QByteArray(64, 'c') + "\");\nfbnd(\"b\", \"gray\");"), QString());
        QVERIFY(errors(kHead + gray + gray).contains("pinned already"));
        QVERIFY(errors(kHead + gray + "fbnd(\"a\");").contains("pins none"));
        QVERIFY(errors(kHead + gray + "if (_BUNDLE) { echo(\"x\"); }").contains("pins none"));
        QVERIFY(errors(kHead + pin + "fbnd(\"a\", \"gray\");").contains("none by that name"));
        QVERIFY(errors(kHead + pin + "if (_BUNDLE_GRAY) { echo(\"x\"); }").contains("none by that name"));
        QVERIFY(errors(kHead + gray + "_BUNDLE_GRAY = true;").contains("cannot assign"));
        QVERIFY(errors(kHead + "_BUNDLE_X = true;").contains("cannot assign"));
        QVERIFY(errors(kHead + gray + "n = ask(\"q\");\nfbnd(\"a\", n);").contains("must be a constant"));
        QVERIFY(errors(kHead + gray + "fbnd(\"a\", \"gray\", \"x\");").contains("argument"));
        QVERIFY(errors(kHead + "bundle(\"Gray\", \"sha256:" + QByteArray(64, 'c') + "\");").contains("lowercase letters"));
        QVERIFY(errors(kHead + "bundle(\"gr-ay\", \"sha256:" + QByteArray(64, 'c') + "\");").contains("lowercase letters"));
        QVERIFY(errors(kHead + "bundle(\"\", \"sha256:" + QByteArray(64, 'c') + "\");").contains("lowercase letters"));
        QVERIFY(errors(kHead + "bundle(\"gray\", \"sha256:ABC\");").contains("64 lowercase"));
        QByteArray mixed = kHead;
        for (int i = 0; i <= kMaxBundlePins; ++i)
            mixed += "bundle(" + QByteArray(i % 2 ? "\"n\", " : "") + "\"sha256:" +
                     QByteArray::number(i).rightJustified(64, '0') + "\");\n";
        QVERIFY(errors(mixed).contains("pins"));
        QCOMPARE(bundleVar(QString()), QByteArray("_BUNDLE"));
        QCOMPARE(bundleVar(QStringLiteral("gray")), QByteArray("_BUNDLE_GRAY"));
        QCOMPARE(bundleFileFor("/x/y/Archive.projectile", QStringLiteral("gray")), QStringLiteral("/x/y/Archive-gray.bundle"));
        QCOMPARE(bundleFileFor("/x/y/Archive.projectile"), QStringLiteral("/x/y/Archive.bundle"));
        QCOMPARE(bundleFileFor("/x/game.v2.projectile"), QStringLiteral("/x/game.v2.bundle"));
    }

    void bundleSuppliesFiles()
    {
        const QList<Item> bundle{{"cz/icons.bps", "czech"}, {"GAME.Patch.exe", "fanpatch"}, {"x-linux.tar.xz", "gh"},
                                 {"docs/net.bin", "not at the root"}};
        const QByteArray body = "if (_BUNDLE) { echo(\"bundle\"); }\n"
                                "echo(fbnd(\"cz/icons.bps\") ?: \"no icons\");\n"
                                "echo(fbnd(\"absent.bin\") ?: \"absent\");\n"
                                "echo(fget(\"https://a.org/GAME.Patch.exe\", \"url\") ?: \"no patch\");\n"
                                "echo(fget(\"o/r *linux*\", \"github_release\") ?: \"no release\");\n"
                                "echo(fget(\"o/r *\", \"github_release\") ?: \"several\");\n"
                                "echo(fget(\"https://a.org/net.bin\", \"url\") ?: \"no net\");\n";
        FakeFetcher net;
        net.site["https://a.org/net.bin"] = "net";
        net.site["https://a.org/GAME.Patch.exe"] = "from the net";
        RunOptions o;
        o.network = true;
        o.fetcher = &net;

        // Pinned: what the bundle has is never fetched.
        {
            const Package p = bundledPackage(body, bundle);
            QVERIFY(p.bundle().trusted);
            FakeHost h;
            const Report r = go(p, h, o);
            QCOMPARE(r.message, QString());
            QCOMPARE(h.scriptLines, (QStringList{"bundle", "icons.bps", "absent", "GAME.Patch.exe", "x-linux.tar.xz",
                                                 "several", "net.bin"}));
            QCOMPARE(slurp(folder() + "/icons.bps"), QByteArray("czech"));
            QCOMPARE(slurp(folder() + "/GAME.Patch.exe"), QByteArray("fanpatch"));
            QCOMPARE(slurp(folder() + "/x-linux.tar.xz"), QByteArray("gh"));
            QCOMPARE(slurp(folder() + "/net.bin"), QByteArray("net"));
            // Only what the bundle cannot settle: the glob matching two of its files, and net.bin.
            QCOMPARE(net.asked.size(), 2);
            QVERIFY(net.asked.at(0).startsWith("https://api.github.com/repos/o/r/releases/"));
            QCOMPARE(net.asked.at(1), QStringLiteral("https://a.org/net.bin"));
            QCOMPARE(r.soft.size(), 2);   // absent.bin, and "o/r *" matching two
            for (const auto &n : r.unverified)
                QVERIFY2(n.path == "net.bin", qPrintable(n.path));
            QVERIFY(h.lines.join('\n').contains("pinned by the projectile"));
        }
        // Offline, the bundle still supplies its files.
        {
            QDir(folder()).removeRecursively();
            const Package p = bundledPackage(body, bundle);
            FakeHost h;
            const Report r = go(p, h, RunOptions());
            QCOMPARE(r.message, QString());
            QCOMPARE(h.scriptLines, (QStringList{"bundle", "icons.bps", "absent", "GAME.Patch.exe", "x-linux.tar.xz",
                                                 "several", "no net"}));
            QCOMPARE(slurp(folder() + "/GAME.Patch.exe"), QByteArray("fanpatch"));
        }
        // Another bundle than the pinned one is left out, whole.
        {
            QDir(folder()).removeRecursively();
            net.asked.clear();
            const Package p = bundledPackage(body, bundle, false);
            QVERIFY(p.bundle().found && !p.bundle().trusted);
            FakeHost h;
            const Report r = go(p, h, o);
            QCOMPARE(r.message, QString());
            QCOMPARE(h.scriptLines, (QStringList{"no icons", "absent", "GAME.Patch.exe", "no release", "several", "net.bin"}));
            QCOMPARE(slurp(folder() + "/GAME.Patch.exe"), QByteArray("from the net"));
            QVERIFY(h.lines.join('\n').contains("not the bundle the projectile pins"));
        }
        // No bundle at all: fbnd() is a soft failure, fget() as ever.
        {
            QDir(folder()).removeRecursively();
            const Package p = packageOf(kHead + "bundle(\"sha256:" + QByteArray(64, 'c') + "\");\n" + body, {});
            QVERIFY(!p.bundle().found);
            FakeHost h;
            const Report r = go(p, h, RunOptions());
            QCOMPARE(h.scriptLines, (QStringList{"no icons", "absent", "no patch", "no release", "several", "no net"}));
            QVERIFY(r.soft.join('\n').contains("there is no bundle"));
        }
    }

    void namedBundles()
    {
        const QList<Item> main{{"cz/icons.bps", "czech"}, {"p.exe", "main exe"}};
        const QList<Item> gray{{"ru/dub.bps", "dub"}, {"p.exe", "gray exe"}, {"cz/icons.bps", "gray icons"}};
        const QByteArray body = "if (_BUNDLE) { echo(\"main\"); }\n"
                                "if (_BUNDLE_GRAY) { echo(\"gray\"); }\n"
                                "echo(fbnd(\"ru/dub.bps\", \"gray\") ?: \"no dub\");\n"
                                "echo(fbnd(\"ru/dub.bps\") ?: \"not in main\");\n"
                                "echo(fget(\"https://a.org/p.exe\", \"url\") ?: \"no exe\");\n";
        // Both pinned: each read comes from its own bundle, fget only from the main one.
        {
            const Package p = grayPackage(body, main, gray);
            QVERIFY(p.bundle().trusted);
            QVERIFY(p.bundle(QStringLiteral("gray")).trusted);
            QCOMPARE(p.bundle(QStringLiteral("gray")).path, bundleFileFor(p.path, QStringLiteral("gray")));
            FakeHost h;
            const Report r = go(p, h);
            QCOMPARE(r.message, QString());
            QCOMPARE(h.scriptLines, (QStringList{"main", "gray", "dub.bps", "not in main", "p.exe"}));
            QCOMPARE(slurp(folder() + "/dub.bps"), QByteArray("dub"));
            QCOMPARE(slurp(folder() + "/p.exe"), QByteArray("main exe"));
            QVERIFY(h.lines.join('\n').contains("Bundle \"gray\":"));

            const QJsonObject o = previewJson(p);
            const QJsonArray bs = o.value("bundles").toArray();
            QCOMPARE(bs.size(), 2);
            QCOMPARE(bs.at(0).toObject().value("name").toString(), QString());
            QCOMPARE(bs.at(1).toObject().value("name").toString(), QStringLiteral("gray"));
            QCOMPARE(bs.at(1).toObject().value("reads").toArray().toVariantList(), QVariantList{"ru/dub.bps"});
            QCOMPARE(bs.at(0).toObject().value("reads").toArray().toVariantList(), QVariantList{"ru/dub.bps"});
            QVERIFY(bs.at(1).toObject().value("trusted").toBool());
        }
        // Only the gray one: no main bundle, fget never looks in gray.
        {
            QDir(folder()).removeRecursively();
            const QByteArray grayOnly = "if (_BUNDLE_GRAY) { echo(\"gray\"); }\n"
                                        "echo(fbnd(\"ru/dub.bps\", \"gray\") ?: \"no dub\");\n"
                                        "echo(fget(\"https://a.org/p.exe\", \"url\") ?: \"no exe\");\n";
            const Package p = grayPackage(grayOnly, {}, gray);
            QVERIFY(!p.bundle().found);
            QCOMPARE(p.bundles.size(), 2);
            FakeHost h;
            const Report r = go(p, h);
            QCOMPARE(r.message, QString());
            QCOMPARE(h.scriptLines, (QStringList{"gray", "dub.bps", "no exe"}));
        }
        // The gray file is not the pinned one: left out whole, the main one still used.
        {
            QDir(folder()).removeRecursively();
            const Package p = grayPackage(body, main, gray, false);
            QVERIFY(p.bundle().trusted);
            QVERIFY(p.bundle(QStringLiteral("gray")).found && !p.bundle(QStringLiteral("gray")).trusted);
            FakeHost h;
            const Report r = go(p, h);
            QCOMPARE(h.scriptLines, (QStringList{"main", "no dub", "not in main", "p.exe"}));
            QVERIFY(r.soft.join('\n').contains("the bundle \"gray\" is left out"));
        }
        // No gray file at all.
        {
            QDir(folder()).removeRecursively();
            const Package p = grayPackage(body, main, gray, true, false);
            QVERIFY(!p.bundle(QStringLiteral("gray")).found);
            FakeHost h;
            const Report r = go(p, h);
            QCOMPARE(h.scriptLines, (QStringList{"main", "no dub", "not in main", "p.exe"}));
            QVERIFY(r.soft.join('\n').contains("there is no bundle \"gray\""));
        }
    }

    void bundleInPreview()
    {
        const QByteArray body = "fbnd(\"cz/icons.bps\");\nfget(\"https://a.org/p.exe\", \"url\");\n"
                                "fget(\"https://a.org/q.exe\", \"url\");\n";
        const QList<Item> bundle{{"cz/icons.bps", "czech"}, {"p.exe", "p"}};
        const QJsonObject o = previewJson(bundledPackage(body, bundle));
        QCOMPARE(o.value("bundles").toArray().size(), 1);
        const QJsonObject b = o.value("bundles").toArray().at(0).toObject();
        QCOMPARE(b.value("name").toString(), QString());
        QVERIFY(b.value("trusted").toBool());
        QCOMPARE(b.value("pins").toArray().size(), 1);
        QCOMPARE(b.value("pins").toArray().at(0).toString(), b.value("sha256").toString());
        QCOMPARE(b.value("files").toArray().toVariantList(), (QVariantList{"cz/icons.bps", "p.exe"}));
        QCOMPARE(b.value("reads").toArray().toVariantList(), QVariantList{"cz/icons.bps"});
        const QJsonArray gets = o.value("gets").toArray();
        QCOMPARE(gets.at(0).toObject().value("inBundle").toString(), QStringLiteral("p.exe"));
        QVERIFY(!gets.at(1).toObject().contains("inBundle"));

        const QJsonObject left =
            previewJson(bundledPackage(body, bundle, false)).value("bundles").toArray().at(0).toObject();
        QVERIFY(left.value("found").toBool() && !left.value("trusted").toBool());
        QVERIFY(left.value("files").toArray().isEmpty());
        QVERIFY(left.value("note").toString().contains("not the bundle"));
        // No pins and no bundle: nothing to say.
        QVERIFY(previewJson(package("echo(\"x\");\n")).value("bundles").toArray().at(0).toObject().value("note").isUndefined());
    }

    void packagesThatDoNotOpen()
    {
        Package p;
        QList<Issue> issues;
        QString err;
        QVERIFY(!openPackage(m_dir.filePath("missing"), &p, &issues, &err));
        const QString noScript = m_dir.filePath("noscript.projectile");
        writeArchive(noScript, {{"a.txt", "a"}});
        QVERIFY(!openPackage(noScript, &p, &issues, &err));
        QVERIFY2(err.contains("projectile.txt"), qPrintable(err));
        const QString broken = m_dir.filePath("broken.projectile");
        writeArchive(broken, {{"projectile.txt", kHead + "fgte();\n"}});
        QVERIFY(!openPackage(broken, &p, &issues, &err));
        QVERIFY(!issues.isEmpty());
        QVERIFY2(issues.at(0).text().contains("3:"), qPrintable(issues.at(0).text()));
    }

    void reportJson()
    {
        FakeHost h;
        const Report r = go(package("ask(\"anyone?\");\n"), h);
        const QJsonObject o = r.json();
        QCOMPARE(o.value("outcome").toString(), QStringLiteral("needs_answer"));
        QCOMPARE(o.value("need").toObject().value("kind").toString(), QStringLiteral("ask"));
        QCOMPARE(o.value("need").toObject().value("text").toString(), QStringLiteral("anyone?"));
    }

    void fremRemoves()
    {
        FakeHost h;
        const Report r = go(package("fput(\"keep\", \"keep.txt\");\n"
                                    "fput(\"away\", \"sub/gone.txt\");\n"
                                    "frem(\"sub/gone.txt\");\n"),
                            h);
        QVERIFY(done(r));
        QVERIFY(QFileInfo::exists(folder() + "/keep.txt"));
        QVERIFY(!QFileInfo::exists(folder() + "/sub/gone.txt"));
        QVERIFY(QFileInfo(folder() + "/sub").isDir());
        const auto state = readJsonObject(folder() + "/.projectile/state.json", nullptr);
        QVERIFY(!QJsonDocument(*state).toJson().contains("gone.txt"));
    }

    void trackFilesGoWithTheirImage()
    {
        const QByteArray cue = "FILE \"C:\\GAMES\\game.bin\" BINARY\n  TRACK 01 MODE1/2352\n    INDEX 01 00:00:00\n"
                               "FILE \"Track2.bin\" BINARY\n  TRACK 02 AUDIO\n    INDEX 01 00:00:00\n";
        const QList<Item> files{{"Game.cue", cue},
                                {"GAME.BIN", "data"},
                                {"track2.bin", "audio"},
                                {"disc.mds", mdsOf({{false, 2048, 1, 150}})},
                                {"disc.mdf", "mdf"},
                                {"lone.cue", "FILE \"missing.bin\" BINARY\n  TRACK 01 MODE1/2048\n    INDEX 01 00:00:00\n"}};
        FakeHost h;
        const Report r = go(package("fint(\"Game.cue\");\nfint(\"GAME.BIN\");\nfint(\"track2.bin\");\n"
                                    "fint(\"disc.mds\");\nfint(\"disc.mdf\");\nfint(\"lone.cue\");\n"
                                    "fcpy(\"Game.cue\", \"copy/renamed.cue\");\n"
                                    "fmov(\"Game.cue\", \"moved/Game.cue\");\n"
                                    "fmov(\"disc.mds\", \"m/new.mds\");\n"
                                    "fmov(\"lone.cue\", \"l/lone.cue\");\n",
                                    files),
                            h);
        QCOMPARE(r.message, QString());
        // A .cue names its files, so they keep their names, as found on disk.
        QCOMPARE(slurp(folder() + "/copy/GAME.BIN"), QByteArray("data"));
        QCOMPARE(slurp(folder() + "/copy/track2.bin"), QByteArray("audio"));
        QCOMPARE(slurp(folder() + "/moved/GAME.BIN"), QByteArray("data"));
        QCOMPARE(slurp(folder() + "/moved/track2.bin"), QByteArray("audio"));
        QVERIFY(!QFileInfo::exists(folder() + "/GAME.BIN"));
        QVERIFY(!QFileInfo::exists(folder() + "/track2.bin"));
        // "*.mdf" follows the .mds's new name.
        QCOMPARE(slurp(folder() + "/m/new.mdf"), QByteArray("mdf"));
        QVERIFY(!QFileInfo::exists(folder() + "/disc.mdf"));
        QVERIFY(QFileInfo::exists(folder() + "/l/lone.cue"));
    }

    // A disc of data and audio, the data track with junk after its file
    // system as a protected disc has, made small: only the kept files stay,
    // the audio tracks are the same bytes under the same numbers, and the
    // label and serial number are as they were.
    void stripDataTrackKeepsAudio_data()
    {
        QTest::addColumn<bool>("joliet");
        QTest::newRow("joliet") << true;
        QTest::newRow("iso 9660 only") << false;
    }

    void stripDataTrackKeepsAudio()
    {
        QFETCH(bool, joliet);
        const QByteArray game(100 * 1024, 'g');
        const QByteArray iso = isoOf({{"SETUP.EXE", "MZ setup"},
                                      {"DATA/GAME.DAT", game},
                                      {"DATA/EMPTY.DAT", ""},
                                      {"DATA/MOVIE.SMK", "frames"},
                                      {"JUNK.TMP", QByteArray(600 * 1024, 'j')}},
                                     "GAME_CD2", joliet);
        const qint64 n = iso.size() / 2048 + 150;
        QByteArray a2(550 * 2352, '\0'), a3(375 * 2352, '\0');
        for (qsizetype i = 0; i < a2.size(); ++i)
            a2[i] = char(i * 7);
        for (qsizetype i = 0; i < a3.size(); ++i)
            a3[i] = char(i * 13 + 1);
        QTemporaryDir d;
        put(d.filePath("game.bin"), rawOf(iso, 2352, 16) + QByteArray(150 * 2352, '\x55') + a2 + a3);
        put(d.filePath("Game.cue"), "REM COMMENT \"rip\"\r\nCATALOG 0000000000000\r\nFILE \"game.bin\" BINARY\r\n"
                                    "  TRACK 01 MODE1/2352\r\n    INDEX 01 00:00:00\r\n"
                                    "  TRACK 02 AUDIO\r\n    FLAGS DCP\r\n    INDEX 00 " + msfOf(n) + "\r\n    INDEX 01 "
                                    + msfOf(n + 150) + "\r\n  TRACK 03 AUDIO\r\n    INDEX 00 " + msfOf(n + 550)
                                    + "\r\n    INDEX 01 " + msfOf(n + 625) + "\r\n    POSTGAP 00:02:00\r\n");
        QString why;
        const auto r = stripDataTrack(d.filePath("Game.cue"), d.filePath("out.cue"), d.filePath("out.bin"), "out.bin",
                                      {"data/*.dat", "nothing.*"}, {}, {}, &why);
        QVERIFY2(r, qPrintable(why));
        QCOMPARE(r->unmatched, QStringList{"nothing.*"});
        QCOMPARE(r->kept.size(), 2);
        QCOMPARE(r->audioTracks, 2);
        QCOMPARE(r->dataSectors, qint64(300));

        // The file system holds the kept files and nothing else.
        const auto m = imageFsManifest(d.filePath("out.cue"), &why);
        QVERIFY2(m, qPrintable(why));
        QCOMPARE(m->keys(), (QStringList{"DATA", "DATA/EMPTY.DAT", "DATA/GAME.DAT"}));
        QCOMPARE(m->value("DATA/GAME.DAT").sha256, QCryptographicHash::hash(game, QCryptographicHash::Sha256).toHex());
        QCOMPARE(m->value("DATA/EMPTY.DAT").size, qint64(0));
        const auto before = discVolume(d.filePath("Game.cue"), &why), after = discVolume(d.filePath("out.cue"), &why);
        QVERIFY2(before && after, qPrintable(why));
        QCOMPARE(after->label, QStringLiteral("GAME_CD2"));
        QCOMPARE(after->serial, before->serial);

        // The audio is the same bytes, pregaps too, after a 300-sector track.
        const QByteArray bin = slurp(d.filePath("out.bin"));
        QCOMPARE(bin.size(), 300 * 2352 + a2.size() + a3.size());
        QVERIFY(bin.mid(300 * 2352) == a2 + a3);
        const auto toc = discToc(d.filePath("out.cue"), &why);
        QVERIFY2(toc, qPrintable(why));
        QCOMPARE(toc->tracks.size(), 3);
        QCOMPARE(toc->tracks.at(1).offset, qint64(450 * 2352));
        QCOMPARE(toc->tracks.at(2).offset, qint64(925 * 2352));
        QCOMPARE(slurp(d.filePath("out.cue")),
                 QByteArray("REM COMMENT \"rip\"\r\nCATALOG 0000000000000\r\nFILE \"out.bin\" BINARY\r\n"
                            "  TRACK 01 MODE1/2352\r\n    INDEX 01 00:00:00\r\n"
                            "  TRACK 02 AUDIO\r\n    FLAGS DCP\r\n    INDEX 00 00:04:00\r\n    INDEX 01 00:06:00\r\n"
                            "  TRACK 03 AUDIO\r\n    INDEX 00 00:11:25\r\n    INDEX 01 00:12:25\r\n"
                            "    POSTGAP 00:02:00\r\n"));

        // Sector 0 is raw mode 1 with its address, EDC and parity.
        QCOMPARE(bin.left(16), QByteArray("\x00\xff\xff\xff\xff\xff\xff\xff\xff\xff\xff\x00\x00\x02\x00\x01", 16));
        QCOMPARE(QCryptographicHash::hash(bin.mid(2064, 2352 - 2064), QCryptographicHash::Sha256).toHex().left(16),
                 QByteArray("affcee8d35a3c48d"));

        // Nothing kept is an empty file system, the audio still in place.
        const auto e = stripDataTrack(d.filePath("Game.cue"), d.filePath("empty.cue"), d.filePath("empty.bin"),
                                      "empty.bin", {}, {}, {}, &why);
        QVERIFY2(e, qPrintable(why));
        QVERIFY(e->kept.isEmpty());
        const auto em = imageFsManifest(d.filePath("empty.cue"), &why);
        QVERIFY2(em, qPrintable(why));
        QVERIFY(em->isEmpty());
        QCOMPARE(discVolume(d.filePath("empty.cue"), &why)->serial, before->serial);
        QVERIFY(slurp(d.filePath("empty.bin")).mid(300 * 2352) == a2 + a3);

        // Stubs: empty files under the same names, kept files win, and an
        // already empty file is simply kept; the junk and movie data go.
        const auto s = stripDataTrack(d.filePath("Game.cue"), d.filePath("stub.cue"), d.filePath("stub.bin"), "stub.bin",
                                      {"setup.exe"}, {"data/*", "setup.exe", "none.*"}, {}, &why);
        QVERIFY2(s, qPrintable(why));
        QCOMPARE(s->kept, (QStringList{"SETUP.EXE", "DATA/EMPTY.DAT"}));
        QCOMPARE(s->stubbed, (QStringList{"DATA/GAME.DAT", "DATA/MOVIE.SMK"}));
        QCOMPARE(s->unmatched, QStringList{"none.*"});
        const auto sm = imageFsManifest(d.filePath("stub.cue"), &why);
        QVERIFY2(sm, qPrintable(why));
        QCOMPARE(sm->keys(), (QStringList{"DATA", "DATA/EMPTY.DAT", "DATA/GAME.DAT", "DATA/MOVIE.SMK", "SETUP.EXE"}));
        QCOMPARE(sm->value("DATA/GAME.DAT").size, qint64(0));
        QCOMPARE(sm->value("DATA/MOVIE.SMK").size, qint64(0));
        QCOMPARE(sm->value("SETUP.EXE").sha256, QCryptographicHash::hash("MZ setup", QCryptographicHash::Sha256).toHex());
        QCOMPARE(s->dataSectors, qint64(300));
        QCOMPARE(discVolume(d.filePath("stub.cue"), &why)->serial, before->serial);
        QVERIFY(slurp(d.filePath("stub.bin")).mid(300 * 2352) == a2 + a3);
    }

    // From a script: the paths in any case, the .bin named after the .cue,
    // a glob that matches nothing a soft failure.
    void stripDataTrackFromAScript()
    {
        QVERIFY(errors(kHead + QByteArray("strip_data_track(\"a.iso\", \"b.cue\");\n")).contains("takes a .cue"));
        QVERIFY(errors(kHead + QByteArray("strip_data_track(\"a.cue\");\n")).contains("takes 2 to 4"));
        QVERIFY(errors(kHead + QByteArray("strip_data_track(\"a.cue\", \"b.cue\", \"[\");\n")).size());
        QCOMPARE(errors(kHead + QByteArray("strip_data_track(\"a.cue\", \"b.cue\", \"*.smk\", CI);\n")), QString());
        QVERIFY(errors(kHead + QByteArray("strip_data_track(\"a.cue\", \"b.cue\", \"\", \"[\");\n")).size());
        QCOMPARE(errors(kHead + QByteArray("strip_data_track(\"a.cue\", \"b.cue\", \"\", \"anims/*.vid\", CI);\n")), QString());

        const QByteArray iso = isoOf({{"SETUP.EXE", "MZ setup"}, {"MOVIE.SMK", "frames"}}, "GAME_CD2");
        const qint64 n = iso.size() / 2048;
        const QByteArray cue = "FILE \"GAME.BIN\" BINARY\n  TRACK 01 MODE1/2352\n    INDEX 01 00:00:00\n"
                               "  TRACK 02 AUDIO\n    INDEX 01 " + msfOf(n) + "\n";
        FakeHost h;
        const Report r = go(package("fint(\"GAME.CUE\");\nfint(\"GAME.BIN\");\n"
                                    "ok = strip_data_track(\"game.cue\", \"cd2/small.cue\", \"*.smk nothing\", CI);\n"
                                    "if (ok === false) { fput(\"1\", \"soft.txt\"); }\n",
                                    {{"GAME.CUE", cue}, {"GAME.BIN", rawOf(iso, 2352, 16) + QByteArray(2352 * 75, '\x11')}}),
                            h);
        QCOMPARE(r.message, QString());
        QCOMPARE(r.soft.size(), 1);
        QVERIFY2(r.soft.at(0).contains("'nothing' matches no file"), qPrintable(r.soft.at(0)));
        QVERIFY(QFileInfo::exists(folder() + "/soft.txt"));
        QVERIFY(slurp(folder() + "/cd2/small.cue").startsWith("FILE \"small.bin\" BINARY\n"));
        QString why;
        const auto m = imageFsManifest(folder() + "/cd2/small.cue", &why);
        QVERIFY2(m, qPrintable(why));
        QCOMPARE(m->keys(), QStringList{"MOVIE.SMK"});
        QCOMPARE(slurp(folder() + "/cd2/small.bin").mid(300 * 2352), QByteArray(2352 * 75, '\x11'));

        // It never writes over what it reads.
        QDir(folder()).removeRecursively();
        FakeHost h2;
        const Report r2 = go(package("fint(\"GAME.CUE\");\nfint(\"GAME.BIN\");\n"
                                     "strip_data_track(\"GAME.CUE\", \"GAME.CUE\");\n",
                                     {{"GAME.CUE", cue}, {"GAME.BIN", rawOf(iso, 2352, 16)}}),
                             h2);
        QVERIFY2(r2.message.contains("write over"), qPrintable(r2.message));
    }

    void fpchPatchesFilesAndFolders()
    {
        QVERIFY(errors(kHead + QByteArray("fpch(\"a.exe\", \"p.zip\");\n")).contains(".bps, .patch"));
        QVERIFY(errors(kHead + QByteArray("fpch(\"app\", \"p.patch\", \"b\");\n")).contains("only a .bps"));
        QVERIFY(errors(kHead + QByteArray("fpch(\"a\");\n")).contains("takes 2 to 3"));
        QVERIFY(errors(kHead + QByteArray("fpch(\"../a\", \"p.bps\");\n")).size());
        QCOMPARE(errors(kHead + QByteArray("fpch(\"a.exe\", \"p.bps\", \"b.exe\", CI);\n")), QString());
        QCOMPARE(errors(kHead + QByteArray("fpch(\"app\", \"p.RTP\", CI);\n")), QString());

        const QByteArray orig("the original executable, as pressed"), mod("the original executable, as pressed, unprotected");
        const QByteArray other("somebody else's executable");
        QTemporaryDir t;
        put(t.filePath("orig/text.txt"), "line one\nline two\nline three\n");
        put(t.filePath("mod/text.txt"), "line one\nline 2\nline three\n");
        int files = 0;
        QString why;
        const auto text = makePatch(t.filePath("orig"), t.filePath("mod"), {}, &files, &why);
        QVERIFY2(text, qPrintable(why));
        FakeHost h;
        const Report r = go(package("fint(\"GAME.EXE\");\nfint(\"OTHER.EXE\");\nfint(\"FIX.BPS\");\nfint(\"WRONG.BPS\");\n"
                                    "fint(\"FIX.PATCH\");\nfint(\"TEXT.TXT\");\n"
                                    "fcpy(\"GAME.EXE\", \"copy.exe\");\n"
                                    "A = fpch(\"game.exe\", \"fix.bps\", \"out/new.exe\", CI);\n"
                                    "B = fpch(\"OTHER.EXE\", \"FIX.BPS\");\n"
                                    "C = false;\n"
                                    "if (!fpch(\"copy.exe\", \"WRONG.BPS\")) { C = fpch(\"copy.exe\", \"FIX.BPS\"); }\n"
                                    "fmov(\"TEXT.TXT\", \"app/TEXT.TXT\");\n"
                                    "D = fpch(\"app\", \"FIX.PATCH\");\n"
                                    "E = fpch(\"app\", \"FIX.PATCH\");\n"
                                    "if (A && B === false && C && D && E === false) { fput(\"1\", \"ok.txt\"); }\n",
                                    {{"GAME.EXE", orig}, {"OTHER.EXE", other}, {"FIX.BPS", bpsMake(orig, mod)},
                                     {"WRONG.BPS", bpsMake(other, mod)}, {"FIX.PATCH", *text},
                                     {"TEXT.TXT", "line one\nline two\nline three\n"}}),
                            h);
        QCOMPARE(r.message, QString());
        QVERIFY(QFileInfo::exists(folder() + "/ok.txt"));
        QCOMPARE(r.soft.size(), 3);
        QVERIFY2(r.soft.at(0).contains("OTHER.EXE is not the file FIX.BPS was made from"), qPrintable(r.soft.at(0)));
        QVERIFY2(r.soft.at(2).contains("FIX.PATCH does not fit app"), qPrintable(r.soft.at(2)));
        QCOMPARE(slurp(folder() + "/out/new.exe"), mod);
        QCOMPARE(slurp(folder() + "/GAME.EXE"), orig);
        QCOMPARE(slurp(folder() + "/OTHER.EXE"), other);
        QCOMPARE(slurp(folder() + "/copy.exe"), mod);
        QCOMPARE(slurp(folder() + "/app/TEXT.TXT"), QByteArray("line one\nline 2\nline three\n"));

        // A damaged patch, or a text patch on a file, stops the run.
        QByteArray bad = bpsMake(orig, mod);
        bad[bad.size() / 2] = char(bad[bad.size() / 2] ^ 0x55);
        QDir(folder()).removeRecursively();
        FakeHost h2;
        const Report r2 = go(package("fint(\"GAME.EXE\");\nfint(\"FIX.BPS\");\nfpch(\"GAME.EXE\", \"FIX.BPS\");\n",
                                     {{"GAME.EXE", orig}, {"FIX.BPS", bad}}),
                             h2);
        QVERIFY2(r2.message.contains("not a usable .bps"), qPrintable(r2.message));
        QCOMPARE(slurp(folder() + "/GAME.EXE"), orig);
        QDir(folder()).removeRecursively();
        FakeHost h3;
        const Report r3 = go(package("fint(\"GAME.EXE\");\nfint(\"FIX.PATCH\");\nfpch(\"GAME.EXE\", \"FIX.PATCH\");\n",
                                     {{"GAME.EXE", orig}, {"FIX.PATCH", *text}}),
                             h3);
        QVERIFY2(r3.message.contains("is not a folder"), qPrintable(r3.message));
    }

    void missingIsSoftAndFexsTells()
    {
        QVERIFY(errors(kHead + QByteArray("fexs(\"a\", \"b\");\n")).contains("takes 1 argument"));
        QCOMPARE(errors(kHead + QByteArray("X = fexs(\"a\", CI);\n")), QString());
        FakeHost h;
        const Report r = go(package("fput(\"x\", \"_SETUP/a.txt\");\n"
                                    "A = frem(\"nope.txt\");\n"
                                    "B = frdr(\"nodir/deeper\");\n"
                                    "if (A === false && B === false) { fput(\"1\", \"soft.txt\"); }\n"
                                    "if (fexs(\"_setup/A.TXT\", CI) && fexs(\"_SETUP\") && !fexs(\"_setup\") "
                                    "&& !fexs(\"nope\", CI)) { fput(\"1\", \"fexs.txt\"); }\n"
                                    "if (fexs(\"_setup/a.txt\", CI)) { frem(\"_setup/a.txt\", CI); }\n"
                                    "if (!fexs(\"_SETUP/a.txt\")) { fput(\"1\", \"gone.txt\"); }\n"),
                            h);
        QCOMPARE(r.message, QString());
        QCOMPARE(r.soft.size(), 2);
        QVERIFY2(r.soft.at(0).contains("not there"), qPrintable(r.soft.at(0)));
        QVERIFY(QFileInfo::exists(folder() + "/soft.txt"));
        QVERIFY(QFileInfo::exists(folder() + "/fexs.txt"));
        QVERIFY(QFileInfo::exists(folder() + "/gone.txt"));
    }

    void fremRefuses_data()
    {
        QTest::addColumn<QByteArray>("body");
        QTest::addColumn<QString>("needle");
        QTest::newRow("folder") << QByteArray("fput(\"x\", \"d/a\");\nfrem(\"d\");\n") << QStringLiteral("folder");
    }

    void fremRefuses()
    {
        QFETCH(QByteArray, body);
        QFETCH(QString, needle);
        FakeHost h;
        const Report r = go(package(body), h);
        QCOMPARE(int(r.outcome), int(Outcome::Failed));
        QVERIFY2(r.message.contains(needle), qPrintable(r.message));
    }

    // Stages links once the folder exists: no script can make one.
    void foldersCopyAndMove()
    {
        // fcpy copies the tree; fmov merges into a folder that is there,
        // replacing files of the same name, and removes the source.
        {
            init();
            FakeHost h;
            const Report r = go(package("fput(\"1\", \"src/a.txt\");\n"
                                        "fput(\"2\", \"src/sub/b.txt\");\n"
                                        "fput(\"old\", \"dst/a.txt\");\n"
                                        "fput(\"keep\", \"dst/c.txt\");\n"
                                        "fcpy(\"src\", \"copy/\");\n"
                                        "fmov(\"src/\", \"dst\");\n"
                                        "fmov(\"copy\", \".\");\n"),
                                h);
            QVERIFY(done(r));
            QCOMPARE(slurp(folder() + "/dst/a.txt"), QByteArray("1"));
            QCOMPARE(slurp(folder() + "/dst/sub/b.txt"), QByteArray("2"));
            QCOMPARE(slurp(folder() + "/dst/c.txt"), QByteArray("keep"));
            QVERIFY(!QFileInfo::exists(folder() + "/src"));
            QVERIFY(!QFileInfo::exists(folder() + "/copy"));
            QCOMPARE(slurp(folder() + "/a.txt"), QByteArray("1"));
            QCOMPARE(slurp(folder() + "/sub/b.txt"), QByteArray("2"));
        }

        // With CI the merge finds the folders as they are spelled on disk.
        {
            init();
            FakeHost h;
            QVERIFY(done(go(package("fput(\"1\", \"in/data/x.txt\");\n"
                                    "fput(\"0\", \"OUT/DATA/X.TXT\");\n"
                                    "fmov(\"in\", \"out\", CI);\n"),
                            h)));
            QCOMPARE(slurp(folder() + "/OUT/DATA/X.TXT"), QByteArray("1"));
            QVERIFY(!QFileInfo::exists(folder() + "/out"));
        }

        // A verified file stays verified where it goes.
        {
            init();
            FakeHost h;
            QVERIFY(done(go(package("f = fint(\"x.bin\");\nfmov(f, \"d/x.bin\");\n"
                                    "verify(\"d/x.bin\", \"sha256:" + QCryptographicHash::hash("x", QCryptographicHash::Sha256).toHex() + "\");\n"
                                    "fmov(\"d\", \"e\");\nfcpy(\"e\", \"f\");\npack(\"f\", \"f.zip\");\n",
                                    {{"x.bin", "x"}}),
                            h)));
            QVERIFY(QFileInfo::exists(folder() + "/f.zip"));
            QVERIFY(h.prompts.isEmpty());
        }

        const auto fails = [&](const QByteArray &body, const char *want) {
            init();
            FakeHost h;
            const Report r = go(package(body), h);
            if (r.outcome != Outcome::Failed || !r.message.contains(QLatin1String(want)))
                qWarning("%s -> %s", body.constData(), qPrintable(r.message));
            return r.outcome == Outcome::Failed && r.message.contains(QLatin1String(want));
        };
        QVERIFY(fails("fput(\"1\", \"d/a\");\nfcpy(\"d\", \"d/in\");\n", "is inside"));
        QVERIFY(fails("fput(\"1\", \"d/a\");\nfmov(\"d\", \"d\");\nfmov(\".\", \"x\");\n", "working folder"));
        QVERIFY(fails("fput(\"1\", \"d/a\");\nfput(\"2\", \"x\");\nfmov(\"d\", \"x\");\n", "is a file"));
        QVERIFY(fails("fput(\"1\", \"d/a\");\nfput(\"2\", \"x/a/b\");\nfcpy(\"d\", \"x\");\n", "is a folder"));
        QVERIFY(fails("fput(\"1\", \"d/a/b\");\nfput(\"2\", \"x/a\");\nfcpy(\"d\", \"x\");\n", "is a file"));
        QVERIFY(fails("fput(\"1\", \"d/trebucket.json\");\nfcpy(\"d\", \".\");\n", "trebucket.json"));
        QVERIFY(fails("fput(\"1\", \"d/.projectile/x\");\nfmov(\"d\", \".\");\n", "reserved"));
        QVERIFY(QFileInfo::exists(folder() + "/d/.projectile/x"));

        // Links go as links, unless they would then lead out.
        struct Staging : FakeHost {
            QString at, target;
            void say(const QString &l, bool fromScript) override
            {
                if (fromScript && !at.isEmpty()) {
                    QFile::link(target, at);
                    at.clear();
                }
                FakeHost::say(l, fromScript);
            }
        };
        {
            init();
            Staging h;
            h.at = folder() + "/d/sub/l";
            h.target = "../a.txt";
            QVERIFY(done(go(package("fput(\"1\", \"d/a.txt\");\nfput(\"\", \"d/sub/x\");\necho(\"now\");\n"
                                    "fcpy(\"d\", \"c\");\nfmov(\"d\", \"m\");\n"),
                            h)));
            QCOMPARE(QFileInfo(folder() + "/c/sub/l").symLinkTarget(), QFileInfo(folder() + "/c/a.txt").absoluteFilePath());
            QCOMPARE(slurp(folder() + "/m/sub/l"), QByteArray("1"));
            QVERIFY(QFileInfo(folder() + "/m/sub/l").isSymLink());
        }
        {
            init();
            Staging h;
            h.at = folder() + "/d/l";
            h.target = "../x.txt";
            const Report r = go(package("fput(\"1\", \"x.txt\");\nfput(\"\", \"d/y\");\necho(\"now\");\nfcpy(\"d\", \".\");\n"), h);
            QCOMPARE(int(r.outcome), int(Outcome::Failed));
            QVERIFY2(r.message.contains("outside"), qPrintable(r.message));
            QVERIFY(!QFileInfo(folder() + "/l").isSymLink());
        }
    }

    void fremAndLinks()
    {
        struct Staging : FakeHost {
            QString at, target;
            void say(const QString &l, bool fromScript) override
            {
                if (fromScript)
                    QFile::link(target, at);
                FakeHost::say(l, fromScript);
            }
        };
        QTemporaryDir outside;
        put(outside.filePath("x.txt"), "safe");
        {
            Staging h;
            h.at = folder() + QStringLiteral("/link");
            h.target = outside.filePath("x.txt");
            QVERIFY(done(go(package("echo(\"now\");\nfrem(\"link\");\n"), h)));
            QVERIFY(!QFileInfo(h.at).isSymLink());
            QCOMPARE(slurp(h.target), QByteArray("safe"));
        }
        {
            init();
            Staging h;
            h.at = folder() + QStringLiteral("/d");
            h.target = outside.path();
            const Report r = go(package("echo(\"now\");\nfrem(\"d/x.txt\");\n"), h);
            QCOMPARE(int(r.outcome), int(Outcome::Failed));
            QCOMPARE(slurp(outside.filePath("x.txt")), QByteArray("safe"));
        }
    }

    void gameEntry()
    {
        FakeHost h;
        h.answers << Answer::Yes;
        const Report r = go(package(game("json['year'] = 1999;\n"
                                         "json['isMultiplayer'] = false;\n"
                                         "json['gamepad']['rightStick']['mode'] = \"mouse\";\n"
                                         "json['gamepad']['rightStick']['deadzone'] = 0.25;\n"
                                         "json['versions'][1]['arguments'][] = \"--a b\";\n"
                                         "json['versions'][1]['arguments'][] = \"{gamedir}\";\n"
                                         "json['versions'][1]['env']['X'] = \"1\";\n")),
                            h);
        QVERIFY(done(r));
        QCOMPARE(r.gameId, QStringLiteral("t"));
        QCOMPARE(r.gameTitle, QStringLiteral("Test"));
        QCOMPARE(r.json().value("game").toObject().value("id").toString(), QStringLiteral("t"));
        const QJsonObject e = entry(folder());
        QCOMPARE(e.value("schema").toInt(), 1);
        QCOMPARE(e.value("year").toInt(), 1999);
        QCOMPARE(e.value("isMultiplayer").toBool(true), false);
        QCOMPARE(e.value("gamepad")["rightStick"]["deadzone"].toDouble(), 0.25);
        QCOMPARE(e.value("versions")[0]["arguments"].toArray().size(), 2);
        QCOMPARE(libraryFolders(), QStringList{canonicalFolder(folder())});

        QCOMPARE(h.prompts.size(), 1);
        const Prompt &p = h.prompts.at(0);
        QCOMPARE(int(p.kind), int(Prompt::Config));
        QVERIFY2(p.text.contains("main (native): ./run.sh \"--a b\" {gamedir}"), qPrintable(p.text));
        QVERIFY2(p.text.contains("env: X=1"), qPrintable(p.text));
        QVERIFY(p.text.endsWith("(Y/N)?"));
        QVERIFY(p.received.startsWith("sha256:"));
    }

    void noBuildConfigMeansJustAFolder()
    {
        FakeHost h;
        const Report r = go(package("fput(\"a\", \"a.txt\");\n"), h);
        QVERIFY(done(r));
        QVERIFY(r.gameId.isEmpty());
        QVERIFY(!r.json().contains("game"));
        QVERIFY(!QFileInfo::exists(folder() + "/trebucket.json"));
        QVERIFY(libraryFolders().isEmpty());
    }

    void numbersSortAndCloseUp()
    {
        FakeHost h;
        h.answers << Answer::No << Answer::Yes;
        const Report r = go(package("more = ask(\"middle?\");\n"
                                    + game("json['versions'][30]['id'] = \"late\";\n"
                                           "json['versions'][30]['executable'] = \"./run.sh\";\n"
                                           "if (more) {\n"
                                           "    json['versions'][20]['id'] = \"skipped\";\n"
                                           "    json['versions'][20]['executable'] = \"./run.sh\";\n"
                                           "}\n"
                                           "json['versions'][0]['id'] = \"early\";\n"
                                           "json['versions'][0]['executable'] = \"./run.sh\";\n")),
                            h);
        QVERIFY(done(r));
        QStringList ids;
        for (const QJsonValue &v : entry(folder()).value("versions").toArray())
            ids << v.toObject().value("id").toString();
        QCOMPARE(ids, (QStringList{"early", "main", "late"}));
    }

    void blocksAreShorthand()
    {
        FakeHost h;
        h.answers << Answer::Yes;
        const Report r = go(package(game("x = true;\n"
                                         "if (x) {\n"
                                         "    json['versions'][1]['gamepad']['buttons'] {\n"
                                         "        ['south'] = \"space\";\n"
                                         "        ['east'] = \"esc\";\n"
                                         "    }\n"
                                         "    json['versions'][1] {\n"
                                         "        ['label'] = \"Main\";\n"
                                         "        ['arguments'][] = \"-a\";\n"
                                         "        ['arguments'][] = \"-b\";\n"
                                         "    }\n"
                                         "}\n")),
                            h);
        QVERIFY(done(r));
        const QJsonObject v = entry(folder()).value("versions")[0].toObject();
        QCOMPARE(v.value("label").toString(), QStringLiteral("Main"));
        QCOMPARE(v.value("gamepad")["buttons"]["east"].toString(), QStringLiteral("esc"));
        QCOMPARE(v.value("arguments")[1].toString(), QStringLiteral("-b"));
    }

    void assignmentsMeetInOneTree()
    {
        {
            FakeHost h;
            h.answers << Answer::Yes;
            QVERIFY(done(go(package(game("json['genre'] = \"first\";\njson['genre'] = \"last\";\n")), h)));
            QCOMPARE(entry(folder()).value("genre").toString(), QStringLiteral("last"));
        }
        {
            init();
            FakeHost h;
            const Report r = go(package(game("json['gamepad']['buttons']['l1'] = \"a\";\n"
                                             "json['gamepad']['buttons']['l1']['layer'] = \"more\";\n")),
                                h);
            QCOMPARE(int(r.outcome), int(Outcome::Failed));
            QVERIFY2(r.message.contains("already holds"), qPrintable(r.message));
        }
    }

    void entryFaults_data()
    {
        QTest::addColumn<QByteArray>("body");
        QTest::addColumn<QString>("needle");
        const QByteArray two = "fput(\"#!/bin/sh\\n\", \"run.sh\");\n"
                               "json['id'] = \"t\";\njson['title'] = \"T\";\n"
                               "json['versions'][7]['id'] = \"a\";\n";
        QTest::newRow("no title") << QByteArray("json['id'] = \"t\";\nbuild_config();\n") << QStringLiteral("no 'title'");
        QTest::newRow("no versions") << QByteArray("json['id'] = \"t\";\njson['title'] = \"T\";\nbuild_config();\n")
                                     << QStringLiteral("no 'versions'");
        QTest::newRow("the script's number") << two + "build_config();\n" << QStringLiteral("json['versions'][7] has no 'executable'");
        QTest::newRow("no such file") << QByteArray("json['id'] = \"t\";\njson['title'] = \"T\";\n"
                                                    "json['versions'][1]['id'] = \"a\";\n"
                                                    "json['versions'][1]['executable'] = \"./a\";\n"
                                                    "json['versions'][1]['source']['type'] = \"archive\";\n"
                                                    "json['versions'][1]['source']['path'] = \"gone.7z\";\n"
                                                    "build_config();\n")
                                      << QStringLiteral("gone.7z");
        QTest::newRow("same version twice") << two + "json['versions'][7]['executable'] = \"./run.sh\";\n"
                                                     "json['versions'][8]['id'] = \"a\";\n"
                                                     "json['versions'][8]['executable'] = \"./run.sh\";\n"
                                                     "build_config();\n"
                                            << QStringLiteral("duplicate");
    }

    void entryFaults()
    {
        QFETCH(QByteArray, body);
        QFETCH(QString, needle);
        FakeHost h;
        const Report r = go(package(body), h);
        QCOMPARE(int(r.outcome), int(Outcome::Failed));
        QVERIFY2(r.message.contains(needle), qPrintable(r.message));
        QVERIFY(h.prompts.isEmpty());
        QVERIFY(!QFileInfo::exists(folder() + "/trebucket.json"));
        QVERIFY(libraryFolders().isEmpty());
    }

    void nonTextNeverEntersTheEntry()
    {
        FakeHost h;
        const Report r = go(package(game("a = \"x\";\na .= \"\\xff\";\njson['genre'] = a;\n")), h);
        QCOMPARE(int(r.outcome), int(Outcome::Failed));
        QVERIFY2(r.message.contains("UTF-8"), qPrintable(r.message));
        QVERIFY(!QFileInfo::exists(folder() + "/trebucket.json"));
    }

    void approval()
    {
        const Package p = package(game());
        QString sha;
        {
            FakeHost h;
            const Report r = go(p, h);
            QCOMPARE(int(r.outcome), int(Outcome::NeedsAnswer));
            QCOMPARE(r.needKind, QStringLiteral("config"));
            QVERIFY(r.needText.contains("./run.sh"));
            const QJsonObject need = r.json().value("need").toObject();
            QCOMPARE(need.value("kind").toString(), QStringLiteral("config"));
            sha = need.value("sha256").toString();
            QVERIFY(sha.startsWith("sha256:"));
            QVERIFY(!QFileInfo::exists(folder() + "/trebucket.json"));
            QVERIFY(libraryFolders().isEmpty());
        }
        {
            FakeHost h;
            h.answers << Answer::No;
            const Report r = go(p, h);
            QCOMPARE(int(r.outcome), int(Outcome::Stopped));
            QVERIFY(!QFileInfo::exists(folder() + "/trebucket.json"));
        }
        {
            FakeHost h;
            RunOptions o;
            o.accept << QStringLiteral("sha256:%1").arg(QString(64, QLatin1Char('0')));
            const Report r = go(p, h, o);
            QCOMPARE(int(r.outcome), int(Outcome::NeedsAnswer));
        }
        {
            FakeHost h;
            RunOptions o;
            o.accept << sha;
            QVERIFY(done(go(p, h, o)));
            QVERIFY(h.prompts.isEmpty());
            QVERIFY(QFileInfo::exists(folder() + "/trebucket.json"));
            QCOMPARE(libraryFolders().size(), 1);
        }
    }

    void promptCannotBeForged()
    {
        FakeHost h;
        const Report r = go(package("fput(\"#!/bin/sh\\n\", \"run.sh\");\n"
                                    "json['id'] = \"t\";\n"
                                    "json['title'] = \"Nice\\n  main (native): ./safe.sh\";\n"
                                    "json['versions'][1]['id'] = \"main\";\n"
                                    "json['versions'][1]['executable'] = \"./run.sh\";\n"
                                    "build_config();\n"),
                            h);
        QCOMPARE(int(r.outcome), int(Outcome::NeedsAnswer));
        const QStringList lines = r.needText.split(QLatin1Char('\n'));
        for (const QString &l : lines)
            QVERIFY2(!l.startsWith("  main (native): ./safe.sh"), qPrintable(r.needText));
    }

    void leftoverFilesAreAskedAbout()
    {
        const QString zip = m_dir.filePath("left.zip");
        writeArchive(zip, {{"a.txt", "a"}});
        FakeFetcher net;
        net.site["https://a.org/tool.exe"] = "tool";
        RunOptions o;
        o.network = true;
        o.fetcher = &net;
        const QByteArray fetch = "f = fget(\"https://a.org/tool.exe\", \"url\");\n";
        {
            FakeHost h;
            h.answers << Answer::Yes << Answer::Yes;
            QVERIFY(done(go(package(fetch + game()), h, o)));
            QCOMPARE(h.prompts.size(), 2);
            QCOMPARE(int(h.prompts.at(0).kind), int(Prompt::NoHash));
            QCOMPARE(int(h.prompts.at(1).kind), int(Prompt::Config));
        }
        // Refused and not named by the entry: the game goes on without it.
        {
            init();
            FakeHost h;
            h.answers << Answer::No << Answer::Yes;
            QVERIFY(done(go(package(fetch + game()), h, o)));
        }
        // Refused, and the game would run it.
        {
            init();
            FakeHost h;
            h.answers << Answer::No;
            const Report r = go(package(fetch + "json['id'] = \"t\";\njson['title'] = \"T\";\n"
                                                "json['versions'][1]['id'] = \"a\";\n"
                                                "json['versions'][1]['executable'] = \"./tool.exe\";\n"
                                                "build_config();\n"),
                                h, o);
            QCOMPARE(int(r.outcome), int(Outcome::Failed));
            QVERIFY2(r.message.contains("tool.exe"), qPrintable(r.message));
            QVERIFY(!QFileInfo::exists(folder() + "/trebucket.json"));
        }
    }

    void layersArePinned()
    {
        FakeHost h;
        h.answers << Answer::Yes;
        const Report r = go(package("fput(\"#!/bin/sh\\n\", \"src/run.sh\");\n"
                                    "pack(\"src/\", \"base.zip\", \"store\");\n"
                                    "fput(\"more\", \"over/more.txt\");\n"
                                    "json['id'] = \"t\";\n"
                                    "json['title'] = \"T\";\n"
                                    "json['versions'][1] {\n"
                                    "    ['id'] = \"a\";\n"
                                    "    ['executable'] = \"./run.sh\";\n"
                                    "    ['source']['type'] = \"layers\";\n"
                                    "    ['source']['layers'][1]['path'] = \"base.zip\";\n"
                                    "    ['source']['layers'][2]['path'] = \"over\";\n"
                                    "}\n"
                                    "json['versions'][2] {\n"
                                    "    ['id'] = \"b\";\n"
                                    "    ['executable'] = \"./run.sh\";\n"
                                    "    ['source']['type'] = \"archive\";\n"
                                    "    ['source']['path'] = \"base.zip\";\n"
                                    "}\n"
                                    "build_config();\n"),
                            h);
        QVERIFY(done(r));
        const QJsonArray versions = entry(folder()).value("versions").toArray();
        const QJsonArray layers = versions[0]["source"]["layers"].toArray();
        QString why;
        QCOMPARE(layers[0]["sha256"].toString(), QString::fromLatin1(sha256File(folder() + "/base.zip", &why)));
        QVERIFY(!layers[0]["contentHash"].toString().isEmpty());
        QVERIFY(!layers[1].toObject().contains("sha256"));
        QVERIFY(!layers[1]["contentHash"].toString().isEmpty());
        QCOMPARE(versions[1]["source"]["sha256"].toString(), layers[0]["sha256"].toString());
        QCOMPARE(versions[1]["source"]["contentHash"].toString(), layers[0]["contentHash"].toString());
    }

    void idsStayUnique()
    {
        QDir().mkpath(m_dir.filePath("taken"));
        put(m_dir.filePath("taken/trebucket.json"),
            "{\"schema\":1,\"id\":\"t\",\"title\":\"Other\",\"versions\":[{\"id\":\"a\",\"executable\":\"./a\"}]}");
        QString err;
        QVERIFY(Library::modify(
            [&](QStringList &f) {
                f << m_dir.filePath("taken");
                return true;
            },
            &err));
        FakeHost h;
        h.answers << Answer::Yes;
        const Report r = go(package(game()), h);
        QVERIFY(done(r));
        QVERIFY(r.gameId != QStringLiteral("t"));
        QCOMPARE(entry(folder()).value("id").toString(), r.gameId);
        QCOMPARE(libraryFolders().size(), 2);
    }

    // ---- shared libraries --------------------------------------------------

    static QByteArray demoLib(const QByteArray &dll = "dll")
    {
        return "fput(\"{\\\"version\\\": \\\"2.0\\\", \\\"wine\\\": {\\\"dllOverrides\\\": [\\\"ddraw=n,b\\\"]}}\", \"d/lib.json\");\n"
               "fput(\"" + dll + "\", \"d/ddraw.dll\");\n"
               "ok = flib(\"d/\", \"demo\");\n"
               "if (ok) {\n    echo(\"yes\");\n} else {\n    echo(\"no\");\n}\n";
    }

    void flibAsksInAScratchFolder()
    {
        const Package p = scratchPackage(demoLib());
        QCOMPARE(previewJson(p).value("workdir").toString(), QString());
        QCOMPARE(preview(p.script).libs, QStringList{"demo"});
        // Nobody to answer: the run stops with what --accept takes.
        {
            FakeHost h;
            const Report r = go(p, h);
            QCOMPARE(int(r.outcome), int(Outcome::NeedsAnswer));
            QCOMPARE(r.needKind, QStringLiteral("library"));
            QVERIFY(r.needHash.startsWith("sha256:"));
            QVERIFY2(r.needText.contains("DLL override: ddraw=n,b"), qPrintable(r.needText));
            QVERIFY2(r.needText.endsWith("Install it (Y/N)?"), qPrintable(r.needText));
            QCOMPARE(h.prompts.size(), 1);
            QCOMPARE(int(h.prompts.at(0).kind), int(Prompt::Library));
            QCOMPARE(h.prompts.at(0).received, r.needHash);
            QVERIFY(installedLibs().isEmpty());
            QVERIFY(!QFileInfo::exists(scratchParent()));
            QVERIFY(!QFileInfo::exists(collection()));
        }
        // No: a soft failure, the script goes on.
        {
            FakeHost h;
            h.answers << Answer::No;
            QVERIFY(done(go(p, h)));
            QCOMPARE(h.scriptLines, QStringList{"no"});
            QVERIFY(installedLibs().isEmpty());
        }
        // Accepted ahead of time: installed with its provenance.
        QString key;
        {
            FakeHost h;
            RunOptions o;
            key = go(p, h).needHash;
            o.accept.insert(key);
            FakeHost h2;
            QVERIFY(done(go(p, h2, o)));
            QVERIFY(h2.prompts.isEmpty());
            QCOMPARE(h2.scriptLines, QStringList{"yes"});
            QString err;
            const auto l = findLib("demo", QString(), &err);
            QVERIFY2(l, qPrintable(err));
            QCOMPARE(l->version, QStringLiteral("2.0"));
            QCOMPARE(l->dllOverrides, QStringList{"ddraw=n,b"});
            QCOMPARE(slurp(l->filesDir() + "/ddraw.dll"), QByteArray("dll"));
            QCOMPARE(l->provenance.value("projectile").toString(), QStringLiteral("lib"));
            QCOMPARE(l->provenance.value("key").toString(), key);
            QCOMPARE(l->provenance.value("sha256").toString(), p.sha256);
            QVERIFY(!QFileInfo::exists(scratchParent()));
        }
        // The same again: nothing to ask.
        {
            FakeHost h;
            QVERIFY(done(go(p, h)));
            QVERIFY(h.prompts.isEmpty());
            QVERIFY2(h.lines.contains("Library demo 2.0 is already installed"), qPrintable(h.lines.join('\n')));
        }
        // Other files under the same version: asked again, and said so.
        {
            FakeHost h;
            h.answers << Answer::Yes;
            QVERIFY(done(go(scratchPackage(demoLib("new")), h)));
            QCOMPARE(h.prompts.size(), 1);
            QVERIFY2(h.prompts.at(0).text.contains("REPLACES the installed demo 2.0"), qPrintable(h.prompts.at(0).text));
            QString err;
            QCOMPARE(slurp(findLib("demo", QString(), &err)->filesDir() + "/ddraw.dll"), QByteArray("new"));
        }
    }

    void flibRefusesBadInput()
    {
        // A name that is not a constant, or not a library name; a game
        // entry without a folder.
        QVERIFY(errors(kHead + "n = \"a\";\nif (ask(\"b?\")) {\n    n = \"b\";\n}\nflib(\"d/\", n);\n").contains("constant"));
        QVERIFY(errors(kHead + "flib(\"d/\", \"Demo\");\n").contains("library name"));
        QVERIFY(errors(kHead + "flib(\".\", \"demo\");\n").contains("inside the working folder"));
        QVERIFY(errors("projectile(1, \"t\", \"1\");\njson['id'] = \"t\";\n").contains("needs a folder"));
        QVERIFY(errors("projectile(1, \"t\", \"1\");\nbuild_config();\n").contains("needs a folder"));
        QCOMPARE(errors("projectile(1, \"t\", \"1\");\nflib(\"d/\", \"demo\");\n"), QString());

        // Not a folder, a broken manifest: the run fails, nothing installed.
        FakeHost h;
        QCOMPARE(int(go(scratchPackage("fput(\"x\", \"d\");\nflib(\"d\", \"demo\");\n"), h).outcome), int(Outcome::Failed));
        const Report r = go(scratchPackage("fput(\"{\", \"d/lib.json\");\nfput(\"x\", \"d/a.dll\");\nflib(\"d/\", \"demo\");\n"), h);
        QCOMPARE(int(r.outcome), int(Outcome::Failed));
        QVERIFY2(r.message.contains("flib()"), qPrintable(r.message));
        QVERIFY(installedLibs().isEmpty());
        QVERIFY(!QFileInfo::exists(scratchParent()));
    }

    void libraryLayersArePinned()
    {
        FakeHost h0;
        RunOptions o;
        const Package lib = scratchPackage(demoLib());
        o.accept.insert(go(lib, h0).needHash);
        FakeHost h1;
        QVERIFY(done(go(lib, h1, o)));

        FakeHost h;
        h.answers << Answer::Yes;
        const Report r = go(package("fput(\"#!/bin/sh\\n\", \"base/run.sh\");\n"
                                    "json['id'] = \"t\";\n"
                                    "json['title'] = \"T\";\n"
                                    "json['versions'][1] {\n"
                                    "    ['id'] = \"a\";\n"
                                    "    ['executable'] = \"./run.sh\";\n"
                                    "    ['source']['type'] = \"layers\";\n"
                                    "    ['source']['layers'][1]['path'] = \"base\";\n"
                                    "    ['source']['layers'][2]['lib'] = \"demo\";\n"
                                    "}\n"
                                    "build_config();\n"),
                            h);
        QVERIFY(done(r));
        const QJsonArray layers = entry(folder()).value("versions")[0]["source"]["layers"].toArray();
        QCOMPARE(layers[1]["lib"].toString(), QStringLiteral("demo"));
        QCOMPARE(layers[1]["version"].toString(), QStringLiteral("2.0"));
        QVERIFY(!layers[1].toObject().contains("path"));
        QVERIFY2(h.prompts.at(0).text.contains("\n    library: demo 2.0\n"), qPrintable(h.prompts.at(0).text));
    }

    void previewShowsEveryBranch()
    {
        const Package p = package("a = ask(\"a?\");\n"
                                  "fput(\"#!/bin/sh\\n\", \"run.sh\");\n"
                                  "json['id'] = \"t\";\njson['title'] = \"T\";\n"
                                  "json['versions'][1]['id'] = \"main\";\n"
                                  "if (a) {\n"
                                  "    json['versions'][1]['executable'] = \"./one\";\n"
                                  "} else {\n"
                                  "    json['versions'][1]['executable'] = \"./two\";\n"
                                  "}\n"
                                  "json['versions'][1]['arguments'][] = \"-x\";\n"
                                  "json['versions'][1]['arguments'][] = \"-y\";\n"
                                  "json['versions'][2]['executable'] = \"./other\";\n"
                                  "json['versions'][2]['wine']['binary'] = \"/opt/w\";\n"
                                  "json['versions'][2]['pre'][1][] = \"./before\";\n"
                                  "json['versions'][2]['pre'][1][] = \"now\";\n"
                                  "json['versions'][2]['env']['K'] = \"V\";\n"
                                  "json['title'] = \"Not run\";\n"
                                  "build_config();\n");
        const QStringList runs = preview(p.script).runs;
        QVERIFY2(runs.contains("main: executable: ./one"), qPrintable(runs.join('\n')));
        QVERIFY2(runs.contains("main: executable: ./two"), qPrintable(runs.join('\n')));
        QVERIFY2(runs.contains("main: arguments: -x -y"), qPrintable(runs.join('\n')));
        QVERIFY2(runs.contains("version 2: executable: ./other"), qPrintable(runs.join('\n')));
        QVERIFY2(runs.contains("version 2: wine.binary: /opt/w"), qPrintable(runs.join('\n')));
        QVERIFY2(runs.contains("version 2: pre.1: ./before now"), qPrintable(runs.join('\n')));
        QVERIFY2(runs.contains("version 2: env.K: V"), qPrintable(runs.join('\n')));
        QVERIFY(previewJson(p).value("runs").toArray().size() == runs.size());
    }

private:
    QHash<QString, qint64> sizes;
};

QTEST_GUILESS_MAIN(TestProjectile)
#include "test_projectile.moc"
