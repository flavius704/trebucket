// SPDX-License-Identifier: EUPL-1.2
#include "discstrip.h"
#include "disc.h"
#include "glob.h"
#include "util.h"

#include <QFile>
#include <QFileInfo>
#include <QMap>
#include <QSet>

#include <cerrno>
#include <cstring>
#include <fcntl.h>
#include <sys/stat.h>
#include <unistd.h>

namespace tb {

namespace {

constexpr qint64 kMaxCue = 64 * 1024;
constexpr int kMaxNodes = 1 << 18;        // files and folders in one tree
constexpr int kMaxDepth = 64;
constexpr qint64 kMaxDir = 16 << 20;      // bytes of one folder
constexpr qint64 kMinTrack = 300;         // sectors: a track is 4 s or more
constexpr int kRaw = 2352;
constexpr qint64 kChunk = 256;            // sectors read at once

QString nameOf(const QString &path)
{
    return QFileInfo(path).fileName();
}

// ---- raw sectors -------------------------------------------------------------

// The EDC and the Reed-Solomon P and Q parity of a mode 1 sector, as the
// CD-ROM standard (ECMA-130) has them.
struct EccTables {
    uchar f[256], b[256];
    quint32 edc[256];
    EccTables()
    {
        for (int i = 0; i < 256; ++i) {
            const int j = (i << 1) ^ (i & 0x80 ? 0x11D : 0);
            f[i] = uchar(j);
            b[i ^ j] = uchar(i);
            quint32 e = quint32(i);
            for (int k = 0; k < 8; ++k)
                e = (e >> 1) ^ (e & 1 ? 0xD8018001u : 0u);
            edc[i] = e;
        }
    }
};

const EccTables &ecc()
{
    static const EccTables t;
    return t;
}

void eccBlock(const uchar *src, int majorCount, int minorCount, int majorMult, int minorInc, uchar *dest)
{
    const EccTables &t = ecc();
    const int size = majorCount * minorCount;
    for (int major = 0; major < majorCount; ++major) {
        int index = (major >> 1) * majorMult + (major & 1);
        uchar a = 0, b = 0;
        for (int minor = 0; minor < minorCount; ++minor) {
            const uchar v = src[index];
            index += minorInc;
            if (index >= size)
                index -= size;
            a ^= v;
            b ^= v;
            a = t.f[a];
        }
        a = t.b[t.f[a] ^ b];
        dest[major] = a;
        dest[major + majorCount] = uchar(a ^ b);
    }
}

uchar bcd(qint64 v)
{
    return uchar((v / 10) << 4 | v % 10);
}

// Sector `lba` of a mode 1 track that starts the disc: sync, header,
// the 2048 bytes, EDC, and the parity.
void mode1Sector(uchar *s, qint64 lba, const char *data)
{
    std::memset(s, 0, kRaw);
    std::memset(s + 1, 0xFF, 10);
    const qint64 a = lba + 150;
    s[12] = bcd(a / 4500);
    s[13] = bcd(a / 75 % 60);
    s[14] = bcd(a % 75);
    s[15] = 1;
    std::memcpy(s + 16, data, 2048);
    const EccTables &t = ecc();
    quint32 edc = 0;
    for (int i = 0; i < 2064; ++i)
        edc = (edc >> 8) ^ t.edc[(edc ^ s[i]) & 0xFF];
    for (int i = 0; i < 4; ++i)
        s[2064 + i] = uchar(edc >> (8 * i));
    eccBlock(s + 12, 86, 24, 2, 86, s + 2076);
    eccBlock(s + 12, 52, 43, 86, 88, s + 2248);
}

bool preadAll(int fd, char *to, qint64 n, qint64 at)
{
    while (n > 0) {
        const ssize_t got = pread(fd, to, size_t(n), at);
        if (got < 0 && errno == EINTR)
            continue;
        if (got <= 0)
            return false;
        to += got;
        n -= got;
        at += got;
    }
    return true;
}

bool writeAll(int fd, const char *from, qint64 n)
{
    while (n > 0) {
        const ssize_t put = ::write(fd, from, size_t(n));
        if (put < 0 && errno == EINTR)
            continue;
        if (put <= 0)
            return false;
        from += put;
        n -= put;
    }
    return true;
}

// The 2048 bytes of the data track's sectors, wherever its layout has them.
class Track {
public:
    explicit Track(const DiscLayout &l) : m_l(l) {}
    ~Track()
    {
        if (m_fd >= 0)
            ::close(m_fd);
    }
    bool open(QString *why)
    {
        m_fd = ::open(enc(m_l.data).constData(), O_RDONLY | O_CLOEXEC | O_NOFOLLOW);
        if (m_fd < 0)
            *why = QStringLiteral("cannot open %1: %2").arg(nameOf(m_l.data), dec(strerror(errno)));
        return m_fd >= 0;
    }
    qint64 sectors() const { return m_l.sectors; }
    bool read(qint64 lba, qint64 n, char *to)
    {
        if (lba < 0 || n < 0 || lba + n > m_l.sectors)
            return false;
        const qint64 ss = m_l.sectorSize;
        while (n > 0) {
            const qint64 k = qMin(n, kChunk);
            if (ss == 2048) {
                if (!preadAll(m_fd, to, k * 2048, m_l.start + lba * 2048))
                    return false;
            } else {
                m_buf.resize(k * ss);
                if (!preadAll(m_fd, m_buf.data(), k * ss, m_l.start + lba * ss))
                    return false;
                for (qint64 i = 0; i < k; ++i)
                    std::memcpy(to + i * 2048, m_buf.constData() + i * ss + m_l.userOffset, 2048);
            }
            lba += k;
            n -= k;
            to += k * 2048;
        }
        return true;
    }

private:
    DiscLayout m_l;
    int m_fd = -1;
    QByteArray m_buf;
};

// ---- ISO 9660 ----------------------------------------------------------------

quint32 le32(const char *p)
{
    return quint32(uchar(p[0])) | quint32(uchar(p[1])) << 8 | quint32(uchar(p[2])) << 16 | quint32(uchar(p[3])) << 24;
}

void put32(QByteArray &d, int at, quint32 v, bool msb)
{
    for (int i = 0; i < 4; ++i)
        d[at + i] = char(v >> (msb ? 8 * (3 - i) : 8 * i));
}

void put16(QByteArray &d, int at, quint16 v, bool msb)
{
    d[at] = char(msb ? v >> 8 : v);
    d[at + 1] = char(msb ? v : v >> 8);
}

// Both ways round, as the standard writes most numbers.
void both32(QByteArray &d, int at, quint32 v)
{
    put32(d, at, v, false);
    put32(d, at + 4, v, true);
}

qint64 blocksOf(qint64 bytes)
{
    return (bytes + 2047) / 2048;
}

struct Node {
    QByteArray rec;              // its record, without the system use area
    QByteArray dot, dotdot;      // a folder's own first two records, if it has them
    QString name, path;
    bool dir = false, multi = false, interleaved = false, keep = false;
    bool stub = false;           // kept, but as an empty file
    quint32 extent = 0, size = 0;
    int parent = -1;
    QList<int> kids;
    quint32 out = 0, outSize = 0;   // the new place, and a folder's new size
    int number = 0;              // a folder's place in the path table, from 1
};

struct Tree {
    QByteArray vd;               // the volume descriptor as it was
    bool joliet = false, rockRidge = false;
    QList<Node> nodes;           // [0] is the root; a folder before what it holds
    QList<int> order;            // kept folders, level by level
    quint32 ptSize = 0, lTable = 0, mTable = 0;
};

QString isoName(const char *p, int n, bool dir)
{
    QString s = QString::fromLatin1(p, n);
    if (!dir) {
        if (const qsizetype semi = s.lastIndexOf(QLatin1Char(';')); semi > 0)
            s.truncate(semi);
        while (s.endsWith(QLatin1Char('.')))
            s.chop(1);
    }
    return s;
}

QString jolietName(const char *p, int n)
{
    QString s;
    for (int i = 0; i + 1 < n; i += 2)
        s += QChar(char16_t(uchar(p[i]) << 8 | uchar(p[i + 1])));
    if (const qsizetype semi = s.lastIndexOf(QLatin1Char(';')); semi > 0)
        s.truncate(semi);
    return s;
}

bool readTree(Track &src, Tree &t, QString *why)
{
    const QString what = t.joliet ? QStringLiteral("its Joliet tree") : QStringLiteral("its file system");
    const auto damaged = [&](const QString &m) {
        *why = QStringLiteral("the data track is damaged in %1: %2").arg(what, m);
        return false;
    };
    Node root;
    root.rec = t.vd.mid(156, 34);
    root.dir = true;
    root.extent = le32(root.rec.constData() + 2);
    root.size = le32(root.rec.constData() + 10);
    t.nodes.append(root);
    QSet<quint32> seen{root.extent};
    QList<int> depth{0};
    for (int i = 0; i < t.nodes.size(); ++i) {
        if (!t.nodes.at(i).dir)
            continue;
        const QString here = t.nodes.at(i).path.isEmpty() ? QStringLiteral("/") : t.nodes.at(i).path;
        const qint64 size = t.nodes.at(i).size;
        if (size > kMaxDir)
            return damaged(QStringLiteral("folder %1 is %2 bytes").arg(here).arg(size));
        if (depth.at(i) > kMaxDepth)
            return damaged(QStringLiteral("folders more than %1 deep").arg(kMaxDepth));
        QByteArray d(blocksOf(size) * 2048, '\0');
        if (!src.read(t.nodes.at(i).extent, blocksOf(size), d.data()))
            return damaged(QStringLiteral("folder %1 lies outside the track").arg(here));
        bool prevMulti = false;
        QString prevName;
        for (qint64 pos = 0; pos < size;) {
            const int len = uchar(d[pos]);
            if (len == 0) {
                pos = (pos / 2048 + 1) * 2048;
                continue;
            }
            const char *r = d.constData() + pos;
            const int nameLen = len >= 33 ? uchar(r[32]) : 0;
            if (len < 34 || pos % 2048 + len > 2048 || 33 + nameLen > len)
                return damaged(QStringLiteral("a record of folder %1").arg(here));
            pos += len;
            if (nameLen == 1 && (r[33] == 0 || r[33] == 1)) {
                if (r[33] == 0) {
                    t.nodes[i].dot = QByteArray(r, 34);
                    if (i == 0 && len >= 41 && r[34] == 'S' && r[35] == 'P')
                        t.rockRidge = true;
                } else {
                    t.nodes[i].dotdot = QByteArray(r, 34);
                }
                continue;
            }
            Node n;
            n.rec = QByteArray(r, 33 + nameLen + (nameLen % 2 ? 0 : 1));
            if (nameLen % 2 == 0)
                n.rec[33 + nameLen] = '\0';
            n.dir = r[25] & 2;
            n.extent = le32(r + 2);
            n.size = le32(r + 10);
            n.name = t.joliet ? jolietName(r + 33, nameLen) : isoName(r + 33, nameLen, n.dir);
            n.multi = (r[25] & 0x80) || (prevMulti && n.name == prevName);
            prevMulti = r[25] & 0x80;
            prevName = n.name;
            n.interleaved = r[26] || r[27];
            n.parent = i;
            n.path = t.nodes.at(i).path.isEmpty() ? n.name : t.nodes.at(i).path + QLatin1Char('/') + n.name;
            if (n.dir) {
                if (seen.contains(n.extent))
                    return damaged(QStringLiteral("folder %1 is inside itself").arg(n.path));
                seen.insert(n.extent);
            }
            if (t.nodes.size() >= kMaxNodes) {
                *why = QStringLiteral("the data track has more than %1 files and folders").arg(kMaxNodes);
                return false;
            }
            t.nodes[i].kids.append(int(t.nodes.size()));
            depth.append(depth.at(i) + 1);
            t.nodes.append(n);
        }
    }
    return true;
}

// A folder holding anything kept is kept; so is the root.
void closeUp(Tree &t)
{
    for (qsizetype k = t.nodes.size() - 1; k > 0; --k)
        if (t.nodes.at(k).keep)
            t.nodes[t.nodes.at(k).parent].keep = true;
    t.nodes[0].keep = true;
}

// The other tree keeps what the matched one keeps: files by where their
// data is, and empty files and folders by their names. A file stubbed in
// one is stubbed in the other.
void follow(Tree &t, const Tree &m)
{
    QSet<quint32> extents, stubs;
    QSet<QString> paths;
    const auto key = [](const Node &n) { return (n.dir ? QStringLiteral("d:") : QStringLiteral("f:")) + n.path.toUpper(); };
    for (qsizetype k = 1; k < m.nodes.size(); ++k) {
        const Node &n = m.nodes.at(k);
        if (!n.keep)
            continue;
        if (!n.dir && n.size)
            (n.stub ? stubs : extents).insert(n.extent);
        paths.insert(key(n));
    }
    for (qsizetype k = 1; k < t.nodes.size(); ++k) {
        Node &n = t.nodes[k];
        n.stub = !n.dir && n.size && stubs.contains(n.extent) && !extents.contains(n.extent);
        n.keep = n.stub || (!n.dir && n.size && extents.contains(n.extent)) || paths.contains(key(n));
    }
    closeUp(t);
}

// A record as it goes into a folder, at its new place.
QByteArray recordOf(const Node &n)
{
    QByteArray r = n.rec;
    r[0] = char(r.size());
    both32(r, 2, n.out);
    both32(r, 10, n.dir ? n.outSize : n.size);
    r[25] = char(uchar(r[25]) & ~0x80);
    r[26] = r[27] = '\0';
    return r;
}

// "." or "..": the folder's own record if it had one, else one made from
// its entry in the folder above.
QByteArray selfRecord(const QByteArray &had, const Node &n, char id, quint32 extent, quint32 size)
{
    QByteArray r = had.size() == 34 ? had : n.rec.left(33) + QByteArray(1, '\0');
    r[0] = char(34);
    r[25] = char((uchar(r[25]) | 2) & ~0x80);
    r[26] = r[27] = '\0';
    r[32] = char(1);
    r[33] = id;
    both32(r, 2, extent);
    both32(r, 10, size);
    return r;
}

// Records never cross a sector: one that would starts the next.
qint64 dirLength(const Tree &t, int d)
{
    qint64 len = 68;
    for (int k : t.nodes.at(d).kids) {
        const Node &n = t.nodes.at(k);
        if (!n.keep)
            continue;
        const qint64 r = n.rec.size();
        if (len % 2048 + r > 2048)
            len = blocksOf(len) * 2048;
        len += r;
    }
    return blocksOf(len) * 2048;
}

QByteArray dirBytes(const Tree &t, int d)
{
    const Node &n = t.nodes.at(d);
    const Node &up = n.parent < 0 ? n : t.nodes.at(n.parent);
    QByteArray out;
    const auto add = [&](const QByteArray &r) {
        if (out.size() % 2048 + r.size() > 2048)
            out.append(QByteArray(2048 - out.size() % 2048, '\0'));
        out.append(r);
    };
    add(selfRecord(n.dot, n, '\0', n.out, n.outSize));
    add(selfRecord(n.dotdot, up, '\1', up.out, up.outSize));
    for (int k : n.kids)
        if (t.nodes.at(k).keep)
            add(recordOf(t.nodes.at(k)));
    out.append(QByteArray(qint64(n.outSize) - out.size(), '\0'));
    return out;
}

QByteArray pathTable(const Tree &t, bool msb)
{
    QByteArray out;
    for (int i = 0; i < t.order.size(); ++i) {
        const Node &n = t.nodes.at(t.order.at(i));
        const QByteArray id = i == 0 ? QByteArray(1, '\0') : n.rec.mid(33, uchar(n.rec[32]));
        QByteArray e(8, '\0');
        e[0] = char(id.size());
        e[1] = n.rec[1];
        put32(e, 2, n.out, msb);
        put16(e, 6, quint16(i == 0 ? 1 : t.nodes.at(n.parent).number), msb);
        out += e + id;
        if (id.size() % 2)
            out += '\0';
    }
    return out;
}

void sums(const QByteArray &vd, uchar s[4])
{
    s[0] = s[1] = s[2] = s[3] = 0;
    for (int i = 0; i < 2048; ++i)
        s[i % 4] = uchar(s[i % 4] + uchar(vd[i]));
}

// The descriptor with the new places and sizes, and four bytes at the end
// of its application use area set so that it sums as it did: Windows makes
// the serial number from those sums.
QByteArray vdOf(const Tree &t, quint32 total)
{
    QByteArray v = t.vd;
    both32(v, 80, total);
    both32(v, 132, t.ptSize);
    put32(v, 140, t.lTable, false);
    put32(v, 144, 0, false);
    put32(v, 148, t.mTable, true);
    put32(v, 152, 0, true);
    QByteArray root = v.mid(156, 34);
    both32(root, 2, t.nodes.at(0).out);
    both32(root, 10, t.nodes.at(0).outSize);
    v.replace(156, 34, root);
    uchar want[4], got[4];
    sums(t.vd, want);
    sums(v, got);
    for (int i = 0; i < 4; ++i)
        v[1388 + i] = char(uchar(v[1388 + i]) + uchar(want[i] - got[i]));
    return v;
}

// ---- the .cue ----------------------------------------------------------------

struct CueTrackLines {
    int number = 0;
    QByteArray mode;
    QList<QPair<int, qint64>> indexes;   // number, time
    QList<QByteArray> other;
    bool closed = false;                 // a FILE came after it: what follows is not its
};

struct CueLines {
    QList<QByteArray> global;
    QList<CueTrackLines> tracks;
    bool crlf = false;
};

std::optional<CueLines> readCueLines(const QString &cue, QString *why)
{
    QFile f(cue);
    if (f.size() > kMaxCue || !f.open(QIODevice::ReadOnly)) {
        *why = QStringLiteral("cannot read %1").arg(nameOf(cue));
        return std::nullopt;
    }
    const QByteArray all = f.readAll();
    CueLines out;
    out.crlf = all.contains("\r\n");
    bool sawFile = false;
    for (QByteArray line : all.split('\n')) {
        line = line.trimmed();
        const QList<QByteArray> w = cueWords(line);
        if (w.isEmpty())
            continue;
        const QByteArray cmd = w.at(0).toUpper();
        if (cmd == "FILE") {
            sawFile = true;
            if (!out.tracks.isEmpty())
                out.tracks.last().closed = true;
            continue;
        }
        if (cmd == "TRACK" && w.size() >= 3) {
            CueTrackLines t;
            t.number = w.at(1).toInt();
            t.mode = w.at(2).toUpper();
            out.tracks.append(t);
            continue;
        }
        if (cmd == "INDEX" && w.size() >= 3 && !out.tracks.isEmpty()) {
            const qint64 at = cueTime(w.at(2));
            if (at < 0) {
                *why = QStringLiteral("%1: '%2' is not a time").arg(nameOf(cue), QString::fromUtf8(w.at(2)));
                return std::nullopt;
            }
            out.tracks.last().indexes.append({w.at(1).toInt(), at});
            continue;
        }
        if (!out.tracks.isEmpty()) {
            if (!out.tracks.last().closed)
                out.tracks.last().other.append(line);
        } else if (!sawFile) {
            out.global.append(line);
        }
    }
    return out;
}

QByteArray msfText(qint64 sectors)
{
    return QByteArray::number(sectors / 4500).rightJustified(2, '0') + ':'
           + QByteArray::number(sectors / 75 % 60).rightJustified(2, '0') + ':'
           + QByteArray::number(sectors % 75).rightJustified(2, '0');
}

QByteArray twoDigits(int n)
{
    return QByteArray::number(n).rightJustified(2, '0');
}

} // namespace

std::optional<StripResult> stripDataTrack(const QString &cue, const QString &cueOut, const QString &binOut,
                                          const QString &binName, const QStringList &keep, const QStringList &stub,
                                          const std::function<void(qint64, qint64)> &progress, QString *why)
{
    QString dummy;
    if (!why)
        why = &dummy;
    const QString name = nameOf(cue);
    if (binName.isEmpty() || binName.contains(QLatin1Char('"')) || binName.contains(QLatin1Char('\n'))
        || binName.contains(QLatin1Char('\r'))) {
        *why = QStringLiteral("'%1' cannot be named in a .cue").arg(binName);
        return std::nullopt;
    }

    // ---- what the image is
    const auto toc = discToc(cue, why);
    if (!toc)
        return std::nullopt;
    const auto layout = discLayout(cue, why);
    if (!layout)
        return std::nullopt;
    const auto lines = readCueLines(cue, why);
    if (!lines)
        return std::nullopt;
    if (lines->tracks.size() != toc->tracks.size()) {
        *why = QStringLiteral("cannot follow the tracks of %1").arg(name);
        return std::nullopt;
    }
    const DiscTrack &first = toc->tracks.at(0);
    if (first.audio || first.file != layout->data || first.offset != layout->start) {
        *why = QStringLiteral("%1 does not start with its data track").arg(name);
        return std::nullopt;
    }
    for (qsizetype i = 1; i < toc->tracks.size(); ++i)
        if (!toc->tracks.at(i).audio) {
            *why = QStringLiteral("%1 has a second data track (track %2); only one, the first, is rebuilt")
                       .arg(name).arg(toc->tracks.at(i).number);
            return std::nullopt;
        }

    StripResult res;
    {
        QSet<QString> files;
        for (const DiscTrack &t : toc->tracks)
            files.insert(t.file);
        res.before = QFileInfo(cue).size();
        for (const QString &f : std::as_const(files))
            res.before += QFileInfo(f).size();
    }

    // ---- the file system
    Track src(*layout);
    if (!src.open(why))
        return std::nullopt;
    QList<Tree> trees;   // the primary one, then Joliet if there is one
    {
        QByteArray d(2048, '\0');
        QByteArray joliet;
        for (qint64 k = 16; k < qMin(src.sectors(), qint64(16 + 64)); ++k) {
            if (!src.read(k, 1, d.data()) || d.mid(1, 5) != "CD001")
                break;
            const uchar type = uchar(d[0]);
            if (type == 0xFF)
                break;
            if (type == 1 && trees.isEmpty()) {
                trees.append(Tree());
                trees.last().vd = d;
            } else if (type == 2 && joliet.isEmpty() && d[88] == '%' && d[89] == '/'
                       && (d[90] == '@' || d[90] == 'C' || d[90] == 'E')) {
                joliet = d;
            } else if (type == 0) {
                res.notes << QStringLiteral("the El Torito boot record is left out");
            } else if (type == 1) {
                res.notes << QStringLiteral("a second primary volume descriptor is left out");
            } else if (type == 2) {
                res.notes << QStringLiteral("a supplementary volume descriptor (not the first Joliet one) is left out");
            } else {
                res.notes << QStringLiteral("a volume descriptor of type %1 is left out").arg(type);
            }
        }
        if (trees.isEmpty()) {
            *why = QStringLiteral("%1 has no primary volume descriptor").arg(nameOf(layout->data));
            return std::nullopt;
        }
        if (!joliet.isEmpty()) {
            Tree j;
            j.vd = joliet;
            j.joliet = true;
            trees.append(j);
        }
    }
    for (Tree &t : trees) {
        if ((uchar(t.vd[128]) | uchar(t.vd[129]) << 8) != 2048) {
            *why = QStringLiteral("the data track of %1 has blocks other than 2048 bytes").arg(name);
            return std::nullopt;
        }
        if (!readTree(src, t, why))
            return std::nullopt;
    }
    if (trees.at(0).rockRidge)
        res.notes << QStringLiteral("Rock Ridge names are left out; the ISO 9660 and Joliet names stay");

    // ---- what is kept: `keep` whole, `stub` as empty files (`keep` wins)
    Tree &matched = trees.last();
    QList<bool> hit(keep.size(), false), stubHit(stub.size(), false);
    for (qsizetype k = 1; k < matched.nodes.size(); ++k) {
        Node &n = matched.nodes[k];
        for (qsizetype p = 0; p < keep.size(); ++p)
            if (globMatch(keep.at(p), n.path)) {
                hit[p] = true;
                n.keep = true;
            }
        for (qsizetype p = 0; p < stub.size(); ++p)
            if (!n.dir && globMatch(stub.at(p), n.path)) {
                stubHit[p] = true;
                if (!n.keep)
                    n.stub = true;
            }
        // an empty file needs no stub: it is kept as it is
        if (n.stub && !n.size && !n.rec[1]) {
            n.stub = false;
            n.keep = true;
        }
        if (n.stub)
            n.keep = true;
    }
    closeUp(matched);
    if (trees.size() == 2)
        follow(trees[0], matched);
    for (qsizetype p = 0; p < keep.size(); ++p)
        if (!hit.at(p))
            res.unmatched << keep.at(p);
    for (qsizetype p = 0; p < stub.size(); ++p)
        if (!stubHit.at(p))
            res.unmatched << stub.at(p);
    for (const Node &n : std::as_const(matched.nodes))
        if (n.keep && !n.dir)
            (n.stub ? res.stubbed : res.kept) << n.path;

    for (const Tree &t : std::as_const(trees))
        for (const Node &n : t.nodes) {
            if (!n.keep || n.dir)
                continue;
            if (n.multi) {
                *why = QStringLiteral("%1 is in several extents (over 4 GiB), which is not rebuilt").arg(n.path);
                return std::nullopt;
            }
            if (n.stub)
                continue;
            if (n.interleaved) {
                *why = QStringLiteral("%1 is interleaved, which is not rebuilt").arg(n.path);
                return std::nullopt;
            }
            const qint64 len = qint64(uchar(n.rec[1])) * 2048 + n.size;
            // an empty file's extent means nothing (libarchive points it past the end)
            if (len && qint64(n.extent) + blocksOf(len) > src.sectors()) {
                *why = QStringLiteral("the data track is damaged: %1 lies outside it").arg(n.path);
                return std::nullopt;
            }
        }

    // a stub has no data and no extended attributes: it is an empty file
    for (Tree &t : trees)
        for (Node &n : t.nodes)
            if (n.stub) {
                n.size = 0;
                n.rec[1] = '\0';
            }

    // ---- where everything goes: descriptors and terminator, path tables,
    // folders, then the files in the order they were on the disc
    qint64 at = 16 + trees.size() + 1;
    for (Tree &t : trees) {
        t.order = {0};
        for (int i = 0; i < t.order.size(); ++i)
            for (int k : t.nodes.at(t.order.at(i)).kids)
                if (t.nodes.at(k).dir && t.nodes.at(k).keep)
                    t.order.append(k);
        if (t.order.size() > 65535) {
            *why = QStringLiteral("the data track keeps more than 65535 folders");
            return std::nullopt;
        }
        for (int i = 0; i < t.order.size(); ++i)
            t.nodes[t.order.at(i)].number = i + 1;
        t.ptSize = quint32(pathTable(t, false).size());
        t.lTable = quint32(at);
        at += blocksOf(t.ptSize);
        t.mTable = quint32(at);
        at += blocksOf(t.ptSize);
    }
    for (Tree &t : trees)
        for (int d : std::as_const(t.order)) {
            t.nodes[d].outSize = quint32(dirLength(t, d));
            t.nodes[d].out = quint32(at);
            at += t.nodes.at(d).outSize / 2048;
        }
    const qint64 fileStart = at;
    QMap<quint32, qint64> lengths;   // by where the data was, the most any file there takes
    for (const Tree &t : std::as_const(trees))
        for (const Node &n : t.nodes)
            if (n.keep && !n.dir && (n.size || n.rec[1])) {
                const qint64 len = qint64(uchar(n.rec[1])) * 2048 + n.size;
                lengths[n.extent] = qMax(lengths.value(n.extent), len);
            }
    QMap<quint32, quint32> moved;
    for (auto it = lengths.cbegin(); it != lengths.cend(); ++it) {
        moved.insert(it.key(), quint32(at));
        at += blocksOf(it.value());
    }
    for (Tree &t : trees)
        for (Node &n : t.nodes)
            if (n.keep && !n.dir)
                n.out = n.size || n.rec[1] ? moved.value(n.extent) : quint32(fileStart);
    const qint64 total = qMax(at, kMinTrack);
    // Files that overlap each other on a damaged disc are each written out
    // in full: together they can come to far more than the track had, and
    // past what a block number holds.
    if (total > src.sectors() + fileStart + kMinTrack) {
        *why = QStringLiteral("the data track is damaged: its files overlap each other");
        return std::nullopt;
    }
    res.dataSectors = total;

    // ---- the sectors before the files
    QByteArray meta(fileStart * 2048, '\0');
    if (!src.read(0, 16, meta.data())) {
        *why = QStringLiteral("cannot read %1").arg(nameOf(layout->data));
        return std::nullopt;
    }
    for (int i = 0; i < trees.size(); ++i)
        meta.replace((16 + i) * 2048, 2048, vdOf(trees.at(i), quint32(total)));
    meta.replace((16 + trees.size()) * 2048, 7, QByteArray("\xFF" "CD001" "\x01", 7));
    for (const Tree &t : std::as_const(trees)) {
        const QByteArray l = pathTable(t, false), m = pathTable(t, true);
        meta.replace(qint64(t.lTable) * 2048, l.size(), l);
        meta.replace(qint64(t.mTable) * 2048, m.size(), m);
        for (int d : t.order) {
            const QByteArray b = dirBytes(t, d);
            meta.replace(qint64(t.nodes.at(d).out) * 2048, b.size(), b);
        }
    }

    // ---- the audio tracks: where each one's bytes are, from its first index
    struct Piece {
        QString file;
        qint64 from, sectors, first;
    };
    QList<Piece> audio;
    qint64 audioSectors = 0;
    for (qsizetype i = 1; i < toc->tracks.size(); ++i) {
        const DiscTrack &d = toc->tracks.at(i);
        const CueTrackLines &l = lines->tracks.at(i);
        qint64 i0 = -1, i1 = -1;
        for (const auto &x : l.indexes) {
            if (x.first == 0)
                i0 = x.second;
            else if (x.first == 1)
                i1 = x.second;
        }
        const qint64 firstIndex = i0 >= 0 ? i0 : i1;
        const qint64 from = d.offset - (i1 - firstIndex) * kRaw;
        bool ordered = i1 >= 0 && from >= 0 && l.number == d.number;
        for (const auto &x : l.indexes)
            ordered = ordered && x.second >= firstIndex;
        if (!ordered) {
            *why = QStringLiteral("%1: cannot follow the indexes of track %2").arg(name).arg(d.number);
            return std::nullopt;
        }
        const qint64 sectors = (d.offset + d.sectors * kRaw - from) / kRaw;
        audio.append({d.file, from, sectors, firstIndex});
        audioSectors += sectors;
    }
    res.audioTracks = int(audio.size());

    // ---- writing
    const int out = ::open(enc(binOut).constData(), O_WRONLY | O_CREAT | O_TRUNC | O_CLOEXEC | O_NOFOLLOW, 0600);
    if (out < 0) {
        *why = QStringLiteral("cannot write %1: %2").arg(binOut, dec(strerror(errno)));
        return std::nullopt;
    }
    const auto fail = [&](const QString &w) {
        ::close(out);
        ::unlink(enc(binOut).constData());
        *why = w;
        return std::nullopt;
    };
    const qint64 all = total + audioSectors;
    qint64 lba = 0;
    QByteArray buf;
    const auto flush = [&] {
        const bool ok = writeAll(out, buf.constData(), buf.size());
        buf.clear();
        if (progress)
            progress(lba, all);
        return ok;
    };
    const auto sector = [&](const char *data) {
        const qsizetype was = buf.size();
        buf.resize(was + kRaw);
        mode1Sector(reinterpret_cast<uchar *>(buf.data() + was), lba++, data);
        return buf.size() < kChunk * kRaw || flush();
    };
    const QString cannotWrite = QStringLiteral("cannot write %1").arg(binOut);
    for (qint64 i = 0; i < fileStart; ++i)
        if (!sector(meta.constData() + i * 2048))
            return fail(cannotWrite);
    QByteArray chunk(kChunk * 2048, '\0');
    for (auto it = lengths.cbegin(); it != lengths.cend(); ++it) {
        const qint64 blocks = blocksOf(it.value());
        for (qint64 done = 0; done < blocks; done += kChunk) {
            const qint64 n = qMin(kChunk, blocks - done);
            if (!src.read(qint64(it.key()) + done, n, chunk.data()))
                return fail(QStringLiteral("cannot read %1").arg(nameOf(layout->data)));
            // What is past the end of the file in its last sector is not its.
            const qint64 used = it.value() - done * 2048;
            if (used < n * 2048)
                std::memset(chunk.data() + used, 0, size_t(n * 2048 - used));
            for (qint64 k = 0; k < n; ++k)
                if (!sector(chunk.constData() + k * 2048))
                    return fail(cannotWrite);
        }
    }
    const QByteArray zeros(2048, '\0');
    while (lba < total)
        if (!sector(zeros.constData()))
            return fail(cannotWrite);
    if (!flush())
        return fail(cannotWrite);

    QByteArray cueText;
    const QByteArray nl = lines->crlf ? "\r\n" : "\n";
    for (const QByteArray &g : lines->global)
        cueText += g + nl;
    cueText += "FILE \"" + binName.toUtf8() + "\" BINARY" + nl;
    qint64 place = total;
    buf.reserve(int(kChunk * kRaw));
    for (qsizetype i = 0; i < lines->tracks.size(); ++i) {
        const CueTrackLines &l = lines->tracks.at(i);
        const auto postgap = [](const QByteArray &o) { return o.toUpper().startsWith("POSTGAP"); };
        cueText += "  TRACK " + twoDigits(l.number) + (i == 0 ? " MODE1/2352" : " AUDIO") + nl;
        for (const QByteArray &o : l.other)
            if (!postgap(o))
                cueText += "    " + o + nl;
        if (i == 0) {
            cueText += "    INDEX 01 00:00:00" + nl;
        } else {
            const Piece &p = audio.at(i - 1);
            for (const auto &x : l.indexes)
                cueText += "    INDEX " + twoDigits(x.first) + ' ' + msfText(place + x.second - p.first) + nl;
            const int in = ::open(enc(p.file).constData(), O_RDONLY | O_CLOEXEC | O_NOFOLLOW);
            if (in < 0)
                return fail(QStringLiteral("cannot open %1: %2").arg(nameOf(p.file), dec(strerror(errno))));
            for (qint64 done = 0; done < p.sectors; done += kChunk) {
                const qint64 n = qMin(kChunk, p.sectors - done);
                buf.resize(n * kRaw);
                if (!preadAll(in, buf.data(), n * kRaw, p.from + done * kRaw)) {
                    ::close(in);
                    return fail(QStringLiteral("cannot read %1").arg(nameOf(p.file)));
                }
                lba += n;
                if (!flush()) {
                    ::close(in);
                    return fail(cannotWrite);
                }
            }
            ::close(in);
            place += p.sectors;
        }
        for (const QByteArray &o : l.other)
            if (postgap(o))
                cueText += "    " + o + nl;
    }
    if (::fsync(out) != 0 || ::close(out) != 0) {
        ::unlink(enc(binOut).constData());
        *why = cannotWrite;
        return std::nullopt;
    }
    QFile c(cueOut);
    if (!c.open(QIODevice::WriteOnly | QIODevice::Truncate) || c.write(cueText) != cueText.size() || !c.flush()) {
        ::unlink(enc(binOut).constData());
        *why = QStringLiteral("cannot write %1").arg(cueOut);
        return std::nullopt;
    }
    c.close();
    res.after = QFileInfo(binOut).size() + cueText.size();
    return res;
}

} // namespace tb
