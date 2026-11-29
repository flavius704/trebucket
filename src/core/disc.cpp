// SPDX-License-Identifier: EUPL-1.2
#include "disc.h"
#include "util.h"

#include <QCryptographicHash>
#include <QDir>
#include <QFile>
#include <QFileInfo>

#include <cerrno>
#include <cstring>
#include <fcntl.h>
#include <sys/stat.h>
#include <unistd.h>

#include <vector>

namespace tb {

namespace {

constexpr qint64 kMaxCue = 64 * 1024;
constexpr qint64 kMaxMds = 1024 * 1024;
constexpr int kMaxTracks = 99;
constexpr int kBatch = 64;   // sectors read at once

QString suffixOf(const QString &path)
{
    return QFileInfo(path).suffix().toLower();
}

QString nameOf(const QString &path)
{
    return QFileInfo(path).fileName();
}

// A plain file, never a link: an image only reads what is really there.
bool isPlainFile(const QString &path, QString *why)
{
    struct stat st;
    if (lstat(enc(path).constData(), &st) != 0) {
        *why = QStringLiteral("%1 is not there").arg(nameOf(path));
        return false;
    }
    if (!S_ISREG(st.st_mode)) {
        *why = QStringLiteral("%1 is not a plain file").arg(nameOf(path));
        return false;
    }
    return true;
}

qint64 sizeOf(const QString &path)
{
    struct stat st;
    return lstat(enc(path).constData(), &st) == 0 ? qint64(st.st_size) : 0;
}

// Whatever path a .cue or .mds wrote a file name with, only its last part
// counts; empty if that is no name.
QString lastPart(QString name)
{
    name.replace(QLatin1Char('\\'), QLatin1Char('/'));
    name = name.section(QLatin1Char('/'), -1);
    return name == QLatin1String(".") || name == QLatin1String("..") ? QString() : name;
}

// The file a .cue or .mds means: whatever path it was written with, only its
// last part counts, and it is looked for beside the image, in any case.
std::optional<QString> beside(const QString &image, QString name, QString *why)
{
    name = lastPart(name);
    if (name.isEmpty()) {
        *why = QStringLiteral("%1 names no data file").arg(nameOf(image));
        return std::nullopt;
    }
    const QDir dir = QFileInfo(image).absoluteDir();
    QString found = dir.filePath(name);
    if (!QFileInfo::exists(found) && !QFileInfo(found).isSymLink()) {
        found.clear();
        const QStringList all = dir.entryList(QDir::Files | QDir::Hidden | QDir::System | QDir::NoDotAndDotDot);
        for (const QString &n : all)
            if (n.compare(name, Qt::CaseInsensitive) == 0) {
                found = dir.filePath(n);
                break;
            }
        if (found.isEmpty()) {
            *why = QStringLiteral("%1 needs %2 beside it").arg(nameOf(image), name);
            return std::nullopt;
        }
    }
    if (!isPlainFile(found, why))
        return std::nullopt;
    return found;
}

// ---- .cue --------------------------------------------------------------------

// "mm:ss:ff" in frames (sectors), 75 to a second.
qint64 msf(const QByteArray &t)
{
    const QList<QByteArray> p = t.split(':');
    if (p.size() != 3)
        return -1;
    bool a, b, c;
    const int m = p[0].toInt(&a), s = p[1].toInt(&b), f = p[2].toInt(&c);
    if (!a || !b || !c || m < 0 || m > 999 || s < 0 || s > 59 || f < 0 || f > 74)
        return -1;
    return (qint64(m) * 60 + s) * 75 + f;
}

QList<QByteArray> words(const QByteArray &line)
{
    QList<QByteArray> out;
    qsizetype i = 0;
    while (i < line.size()) {
        while (i < line.size() && (line[i] == ' ' || line[i] == '\t'))
            ++i;
        if (i >= line.size())
            break;
        QByteArray w;
        if (line[i] == '"') {
            const qsizetype end = line.indexOf('"', i + 1);
            w = line.mid(i + 1, end < 0 ? -1 : end - i - 1);
            i = end < 0 ? line.size() : end + 1;
        } else {
            while (i < line.size() && line[i] != ' ' && line[i] != '\t')
                w += line[i++];
        }
        out << w;
    }
    return out;
}

int sectorSizeOf(const QByteArray &mode)
{
    if (mode == "AUDIO")
        return 2352;
    if (mode == "MODE1/2048" || mode == "MODE2/2048")
        return 2048;
    if (mode == "MODE2/2336")
        return 2336;
    if (mode == "MODE1/2352" || mode == "MODE2/2352" || mode == "CDI/2352")
        return 2352;
    return 0;   // CDG and the like: not read
}

// Where the 2048 bytes are: after the sync and header of mode 1, after the
// subheader too in mode 2 form 1. Reading checks it against the volume
// descriptor; this is for tracks nothing else tells.
int userOffsetOf(int size, bool mode1)
{
    if (size == 2048)
        return 0;
    if (size == 2336)
        return 8;
    return mode1 ? 16 : 24;
}

struct CueFile {
    QString name;
    QByteArray type;
};

struct CueTrack {
    int number = 0;
    int file = -1;
    QByteArray mode;
    qint64 index0 = -1, index1 = -1, pregap = 0, postgap = 0;
};

struct Cue {
    QList<CueFile> files;
    QList<CueTrack> tracks;
};

std::optional<Cue> parseCue(const QString &cue, QString *why)
{
    const QString name = nameOf(cue);
    QFile f(cue);
    if (f.size() > kMaxCue) {
        *why = QStringLiteral("%1 is too large for a .cue").arg(name);
        return std::nullopt;
    }
    if (!f.open(QIODevice::ReadOnly)) {
        *why = QStringLiteral("cannot read %1").arg(name);
        return std::nullopt;
    }
    Cue out;
    const auto time = [&](const QByteArray &t) {
        const qint64 at = msf(t);
        if (at < 0)
            *why = QStringLiteral("%1: '%2' is not a time").arg(name, QString::fromUtf8(t));
        return at;
    };
    for (QByteArray line : f.readAll().split('\n')) {
        line = line.trimmed();
        const QList<QByteArray> w = words(line);
        if (w.isEmpty())
            continue;
        const QByteArray cmd = w[0].toUpper();
        if (cmd == "FILE" && w.size() >= 2) {
            // Only BINARY is sectors as they are; WAVE, MP3 and the rest are audio.
            out.files.append({QString::fromUtf8(w[1]), w.size() >= 3 ? w[2].toUpper() : QByteArray("BINARY")});
        } else if (cmd == "TRACK" && w.size() >= 3) {
            if (out.tracks.size() == kMaxTracks) {
                *why = QStringLiteral("%1 has more than %2 tracks").arg(name).arg(kMaxTracks);
                return std::nullopt;
            }
            bool ok;
            const int n = w[1].toInt(&ok);
            if (!ok || n < 1 || n > kMaxTracks) {
                *why = QStringLiteral("%1: '%2' is not a track number").arg(name, QString::fromUtf8(w[1]));
                return std::nullopt;
            }
            if (out.files.isEmpty()) {
                *why = QStringLiteral("%1: track %2 comes before any FILE").arg(name).arg(n);
                return std::nullopt;
            }
            CueTrack t;
            t.number = n;
            t.file = int(out.files.size()) - 1;
            t.mode = w[2].toUpper();
            out.tracks.append(t);
        } else if (cmd == "INDEX" && w.size() >= 3 && !out.tracks.isEmpty()) {
            const qint64 at = time(w[2]);
            if (at < 0)
                return std::nullopt;
            if (w[1].toInt() == 0)
                out.tracks.last().index0 = at;
            else if (w[1].toInt() == 1)
                out.tracks.last().index1 = at;
        } else if ((cmd == "PREGAP" || cmd == "POSTGAP") && w.size() >= 2 && !out.tracks.isEmpty()) {
            const qint64 at = time(w[1]);
            if (at < 0)
                return std::nullopt;
            (cmd == "PREGAP" ? out.tracks.last().pregap : out.tracks.last().postgap) = at;
        }
    }
    return out;
}

// The tracks of a .cue. With `strict`, every file must be raw sectors and
// the disc positions are right; without, files of WAVE and the like are
// passed over, and only positions inside files mean anything.
std::optional<DiscToc> cueToc(const QString &cuePath, bool strict, QString *why)
{
    const auto cue = parseCue(cuePath, why);
    if (!cue)
        return std::nullopt;
    const QString name = nameOf(cuePath);
    DiscToc toc;
    qint64 fileBase = 0, shift = 0;
    int lastNumber = 0;
    for (int fi = 0; fi < cue->files.size(); ++fi) {
        QList<const CueTrack *> group;
        for (const CueTrack &t : cue->tracks)
            if (t.file == fi)
                group.append(&t);
        if (group.isEmpty())
            continue;
        const CueFile &cf = cue->files.at(fi);
        if (cf.type != "BINARY") {
            if (strict) {
                *why = QStringLiteral("%1: %2 is a %3 file; only BINARY files of raw sectors are read")
                           .arg(name, cf.name, QString::fromUtf8(cf.type));
                return std::nullopt;
            }
            continue;
        }
        const auto path = beside(cuePath, cf.name, why);
        if (!path)
            return std::nullopt;
        const qint64 size = sizeOf(*path);

        // INDEX times count sectors of each track's own size, so a file of
        // 2048-byte data and 2352-byte audio is walked track by track.
        QList<qint64> firsts, bytes;
        QList<int> sizes;
        qint64 prevIndex1 = 0;
        const qsizetype from = toc.tracks.size();
        for (const CueTrack *t : std::as_const(group)) {
            const int ss = sectorSizeOf(t->mode);
            if (!ss) {
                *why = QStringLiteral("%1: track %2 is %3, which is not read")
                           .arg(name).arg(t->number).arg(QString::fromUtf8(t->mode));
                return std::nullopt;
            }
            // A lax reading takes a lone INDEX 00 for the start, as players do.
            const qint64 index1 = t->index1 >= 0 || strict ? t->index1 : t->index0;
            if (index1 < 0) {
                *why = QStringLiteral("%1: track %2 has no INDEX 01").arg(name).arg(t->number);
                return std::nullopt;
            }
            if (strict && t->number <= lastNumber) {
                *why = QStringLiteral("%1: track %2 comes after track %3").arg(name).arg(t->number).arg(lastNumber);
                return std::nullopt;
            }
            lastNumber = t->number;
            const qint64 first = t->index0 >= 0 ? t->index0 : index1;
            if (first > index1 || (!firsts.isEmpty() && first < prevIndex1)) {
                *why = QStringLiteral("%1: the indexes of track %2 are out of order").arg(name).arg(t->number);
                return std::nullopt;
            }
            const qint64 byte = firsts.isEmpty() ? first * ss : bytes.last() + (first - firsts.last()) * sizes.last();
            shift += t->pregap;
            DiscTrack d;
            d.number = t->number;
            d.audio = t->mode == "AUDIO";
            d.file = *path;
            d.sectorSize = ss;
            d.userOffset = d.audio ? 0 : userOffsetOf(ss, t->mode.startsWith("MODE1"));
            d.offset = byte + (index1 - first) * ss;
            d.lba = fileBase + index1 + shift;
            d.pregap = index1 - first + t->pregap;
            if (d.offset > size) {
                *why = QStringLiteral("%1: track %2 starts past the end of %3").arg(name).arg(t->number).arg(nameOf(*path));
                return std::nullopt;
            }
            toc.tracks.append(d);
            shift += t->postgap;
            prevIndex1 = index1;
            firsts << first;
            bytes << byte;
            sizes << ss;
        }
        // A track ends where the next one in its file starts (its INDEX 00
        // if it has one), the last one at the end of the file.
        for (qsizetype k = from; k < toc.tracks.size(); ++k) {
            DiscTrack &d = toc.tracks[k];
            const qint64 end = k + 1 < toc.tracks.size() ? bytes.at(k - from + 1) : size;
            d.sectors = qMax(qint64(0), (end - d.offset) / d.sectorSize);
        }
        fileBase += firsts.last() + (size - bytes.last()) / sizes.last();
    }
    if (toc.tracks.isEmpty()) {
        *why = QStringLiteral("%1 has no tracks").arg(name);
        return std::nullopt;
    }
    toc.leadout = fileBase + shift;
    return toc;
}

// ---- .mds --------------------------------------------------------------------

// Little-endian fields at offsets the file gives, every one checked.
struct Fields {
    const QByteArray &d;
    bool ok = true;
    quint64 get(qint64 at, int n)
    {
        if (at < 0 || at + n > d.size()) {
            ok = false;
            return 0;
        }
        quint64 v = 0;
        for (int i = 0; i < n; ++i)
            v |= quint64(uchar(d[at + i])) << (8 * i);
        return v;
    }
    quint64 u8(qint64 at) { return get(at, 1); }
    quint64 u16(qint64 at) { return get(at, 2); }
    quint64 u32(qint64 at) { return get(at, 4); }
    quint64 u64(qint64 at) { return get(at, 8); }
};

QString mdsFileName(Fields &f, qint64 footer, const QString &mds)
{
    const qint64 at = qint64(f.u32(footer));
    const bool wide = f.u32(footer + 4) != 0;
    QString out;
    for (qint64 i = at; f.ok && out.size() < 512; i += wide ? 2 : 1) {
        const quint64 c = wide ? f.u16(i) : f.u8(i);
        if (!f.ok || c == 0)
            break;
        out += QChar(char16_t(c));
    }
    // "*.mdf" means the .mds's own name.
    if (out.startsWith(QLatin1Char('*')))
        out = QFileInfo(mds).completeBaseName() + out.mid(1);
    return out.isEmpty() ? QFileInfo(mds).completeBaseName() + QStringLiteral(".mdf") : out;
}

// The track table of an Alcohol 120% Media Descriptor, version 1: sessions
// at 0x50, 24 bytes each, pointing at blocks of 80 bytes, one for each TOC
// entry; entries 1 to 99 are tracks, A2 is the lead-out.
std::optional<DiscToc> mdsToc(const QString &mds, QString *why, QStringList *namesOnly = nullptr)
{
    const QString name = nameOf(mds);
    QFile file(mds);
    if (file.size() > kMaxMds) {
        *why = QStringLiteral("%1 is too large for a .mds").arg(name);
        return std::nullopt;
    }
    if (!file.open(QIODevice::ReadOnly)) {
        *why = QStringLiteral("cannot read %1").arg(name);
        return std::nullopt;
    }
    const QByteArray d = file.readAll();
    if (!d.startsWith("MEDIA DESCRIPTOR")) {
        *why = QStringLiteral("%1 is not a Media Descriptor file").arg(name);
        return std::nullopt;
    }
    Fields f{d};
    if (f.u8(16) != 1) {
        *why = QStringLiteral("%1 is a version %2 Media Descriptor file; only version 1 is read")
                   .arg(name).arg(f.u8(16));
        return std::nullopt;
    }
    const auto damaged = [&] {
        *why = QStringLiteral("%1 is cut short or damaged").arg(name);
        return std::nullopt;
    };
    const quint64 sessions = f.u16(0x14);
    const qint64 sessionsAt = qint64(f.u32(0x50));
    if (!f.ok || sessions < 1 || sessions > 99)
        return damaged();
    DiscToc toc;
    qint64 leadout = -1;
    for (quint64 s = 0; s < sessions; ++s) {
        const qint64 sb = sessionsAt + qint64(s) * 24;
        const qint64 sessionEnd = qint64(qint32(f.u32(sb + 4)));
        const quint64 blocks = f.u8(sb + 10);
        const qint64 blocksAt = qint64(f.u32(sb + 20));
        if (!f.ok)
            return damaged();
        for (quint64 b = 0; b < blocks; ++b) {
            const qint64 tb = blocksAt + qint64(b) * 80;
            const quint64 mode = f.u8(tb), point = f.u8(tb + 4);
            if (!f.ok)
                return damaged();
            if (point == 0xA2) {
                leadout = qint64(f.u8(tb + 9) * 4500 + f.u8(tb + 10) * 75 + f.u8(tb + 11)) - 150;
                continue;
            }
            if (point < 1 || point > 99)
                continue;
            DiscTrack t;
            t.number = int(point);
            t.audio = (mode & 0x0F) == 0x09;
            t.sectorSize = int(f.u16(tb + 16));
            const qint64 extraAt = qint64(f.u32(tb + 12));
            t.lba = qint64(f.u32(tb + 36));
            t.offset = qint64(f.u64(tb + 40));
            const quint64 files = f.u32(tb + 48);
            const qint64 footerAt = qint64(f.u32(tb + 52));
            if (extraAt) {
                t.pregap = qint64(f.u32(extraAt));
                t.sectors = qint64(f.u32(extraAt + 4));
            }
            if (!t.sectors)
                t.sectors = sessionEnd - t.lba;
            if (!f.ok)
                return damaged();
            static const QList<int> sizes{2048, 2336, 2352, 2448};
            if (!sizes.contains(t.sectorSize) || (t.audio && t.sectorSize < 2352) || t.sectors < 0
                || t.offset < 0) {
                *why = QStringLiteral("%1: track %2 is not laid out in a way that is read").arg(name).arg(t.number);
                return std::nullopt;
            }
            t.userOffset = t.audio ? 0 : userOffsetOf(t.sectorSize, (mode & 0x0F) == 0x0A);
            const QString dataName = files && footerAt ? mdsFileName(f, footerAt, mds)
                                                       : QFileInfo(mds).completeBaseName() + QStringLiteral(".mdf");
            if (!f.ok)
                return damaged();
            if (namesOnly) {
                if (!namesOnly->contains(dataName, Qt::CaseInsensitive))
                    namesOnly->append(dataName);
                continue;
            }
            const auto path = beside(mds, dataName, why);
            if (!path)
                return std::nullopt;
            // Compared this way round: the offset is the file's own 64 bits,
            // and adding to it could wrap.
            const qint64 dataSize = sizeOf(*path);
            if (t.offset > dataSize || t.sectors > (dataSize - t.offset) / t.sectorSize) {
                *why = QStringLiteral("%1: track %2 runs past the end of %3").arg(name).arg(t.number).arg(nameOf(*path));
                return std::nullopt;
            }
            t.file = *path;
            toc.tracks.append(t);
        }
    }
    if (namesOnly)
        return toc;
    if (toc.tracks.isEmpty()) {
        *why = QStringLiteral("%1 has no tracks").arg(name);
        return std::nullopt;
    }
    toc.leadout = leadout >= 0 ? leadout : toc.tracks.last().lba + toc.tracks.last().sectors;
    return toc;
}

// ---- reading ---------------------------------------------------------------

bool isPvdAt(int fd, qint64 off)
{
    char b[6];
    return pread(fd, b, sizeof b, off) == qint64(sizeof b) && std::memcmp(b, "\x01" "CD001", 6) == 0;
}

struct Found {
    QString data;
    qint64 start = 0, end = -1;   // end -1: the end of the file
    int sectorSize = 0;           // 0: find it out
};

std::optional<Found> firstData(const std::optional<DiscToc> &toc, const QString &image, QString *why)
{
    if (!toc)
        return std::nullopt;
    for (const DiscTrack &t : toc->tracks)
        if (!t.audio)
            return Found{t.file, t.offset, t.offset + t.sectors * t.sectorSize, t.sectorSize};
    *why = QStringLiteral("%1 has no data track (an audio CD?)").arg(nameOf(image));
    return std::nullopt;
}

int openData(const QString &path, QString *why)
{
    const int fd = ::open(enc(path).constData(), O_RDONLY | O_CLOEXEC | O_NOFOLLOW);
    if (fd < 0)
        *why = QStringLiteral("cannot open %1: %2").arg(nameOf(path), dec(strerror(errno)));
    return fd;
}

quint32 le32(const char *p)
{
    return quint32(uchar(p[0])) | quint32(uchar(p[1])) << 8 | quint32(uchar(p[2])) << 16 | quint32(uchar(p[3])) << 24;
}

quint32 be32(const char *p)
{
    return quint32(uchar(p[3])) | quint32(uchar(p[2])) << 8 | quint32(uchar(p[1])) << 16 | quint32(uchar(p[0])) << 24;
}

} // namespace

bool isDiscImageName(const QString &path)
{
    static const QStringList kinds{QStringLiteral("iso"), QStringLiteral("cue"), QStringLiteral("bin"),
                                   QStringLiteral("img"), QStringLiteral("mdf"), QStringLiteral("mds")};
    return kinds.contains(suffixOf(path));
}

std::optional<DiscLayout> discLayout(const QString &pathIn, QString *why)
{
    QString dummy;
    if (!why)
        why = &dummy;
    const QString path = QFileInfo(pathIn).absoluteFilePath();
    if (!isPlainFile(path, why))
        return std::nullopt;
    const QString kind = suffixOf(path);
    std::optional<Found> f;
    if (kind == QLatin1String("cue"))
        f = firstData(cueToc(path, false, why), path, why);
    else if (kind == QLatin1String("mds"))
        f = firstData(mdsToc(path, why), path, why);
    else
        f = Found{path, 0, -1, 0};
    if (!f)
        return std::nullopt;

    const int fd = openData(f->data, why);
    if (fd < 0)
        return std::nullopt;
    struct stat st;
    const qint64 size = fstat(fd, &st) == 0 ? qint64(st.st_size) : 0;
    const qint64 end = f->end >= 0 ? qMin(f->end, size) : size;
    // Sector 16 holds the volume descriptor; where its "CD001" is gives the
    // layout: cooked 2048, raw mode 1 or mode 2 form 1, with subchannel or not.
    static const int layouts[][2] = {{2048, 0}, {2352, 16}, {2352, 24}, {2336, 8}, {2448, 16}, {2448, 24}};
    std::optional<DiscLayout> out;
    for (const auto &l : layouts) {
        if (f->sectorSize && l[0] != f->sectorSize)
            continue;
        if (isPvdAt(fd, f->start + 16LL * l[0] + l[1])) {
            out = DiscLayout{f->data, f->start, l[0], l[1], (end - f->start) / l[0]};
            break;
        }
    }
    ::close(fd);
    if (!out || out->sectors <= 16) {
        *why = QStringLiteral("%1 holds no ISO 9660 file system (an audio CD, or a UDF-only DVD?)").arg(nameOf(f->data));
        return std::nullopt;
    }
    return out;
}

std::optional<DiscToc> discToc(const QString &pathIn, QString *why)
{
    QString dummy;
    if (!why)
        why = &dummy;
    const QString path = QFileInfo(pathIn).absoluteFilePath();
    if (!isPlainFile(path, why))
        return std::nullopt;
    const QString kind = suffixOf(path);
    if (kind == QLatin1String("cue"))
        return cueToc(path, true, why);
    if (kind == QLatin1String("mds"))
        return mdsToc(path, why);
    // A bare image is one data track.
    const auto l = discLayout(path, why);
    if (!l)
        return std::nullopt;
    DiscTrack t;
    t.number = 1;
    t.file = l->data;
    t.offset = l->start;
    t.sectors = l->sectors;
    t.sectorSize = l->sectorSize;
    t.userOffset = l->userOffset;
    return DiscToc{{t}, l->sectors};
}

std::optional<QString> discDataHash(const QString &path, QString *why,
                                    const std::function<void(qint64, qint64)> &progress)
{
    QString dummy;
    if (!why)
        why = &dummy;
    const auto l = discLayout(path, why);
    if (!l)
        return std::nullopt;
    const int fd = openData(l->data, why);
    if (fd < 0)
        return std::nullopt;
    const qint64 ss = l->sectorSize;
    QByteArray buf(kBatch * ss, Qt::Uninitialized);
    const auto fail = [&](const QString &w) {
        ::close(fd);
        *why = w;
        return std::nullopt;
    };
    if (pread(fd, buf.data(), size_t(ss), l->start + 16 * ss) != ss)
        return fail(QStringLiteral("cannot read %1").arg(nameOf(l->data)));
    const char *pvd = buf.constData() + l->userOffset;
    // Volume space size, both ways round, and a logical block of 2048.
    const qint64 blocks = le32(pvd + 80);
    if (blocks != be32(pvd + 84) || (uchar(pvd[128]) | uchar(pvd[129]) << 8) != 2048 || blocks <= 16)
        return fail(QStringLiteral("the volume descriptor of %1 is damaged").arg(nameOf(l->data)));
    if (blocks > l->sectors)
        return fail(QStringLiteral("%1 ends before its file system does (%2 of %3 sectors): a cut or damaged rip")
                        .arg(nameOf(l->data)).arg(l->sectors).arg(blocks));
    QCryptographicHash h(QCryptographicHash::Sha256);
    for (qint64 i = 0; i < blocks; i += kBatch) {
        const qint64 n = qMin(qint64(kBatch), blocks - i);
        if (pread(fd, buf.data(), size_t(n * ss), l->start + i * ss) != n * ss)
            return fail(QStringLiteral("cannot read %1").arg(nameOf(l->data)));
        for (qint64 k = 0; k < n; ++k)
            h.addData(QByteArrayView(buf.constData() + k * ss + l->userOffset, 2048));
        if (progress && (i / kBatch) % 256 == 0)
            progress(i, blocks);
    }
    if (progress)
        progress(blocks, blocks);
    ::close(fd);
    return QStringLiteral("disc-sha256:") + QString::fromLatin1(h.result().toHex());
}

std::optional<QList<double>> discAudioLengths(const QString &path, QString *why,
                                              const std::function<void(qint64, qint64)> &progress)
{
    QString dummy;
    if (!why)
        why = &dummy;
    const auto toc = discToc(path, why);
    if (!toc)
        return std::nullopt;
    qint64 total = 0, done = 0;
    for (const DiscTrack &t : toc->tracks)
        if (t.audio)
            total += t.sectors;
    QList<double> out;
    constexpr int kLoud = 16;          // of 32767: -66 dBFS
    constexpr qint64 kBig = 1 << 9;    // sectors read at once
    for (const DiscTrack &t : toc->tracks) {
        if (!t.audio)
            continue;
        if (t.sectorSize < 2352) {
            *why = QStringLiteral("track %1 of %2 is not raw audio").arg(t.number).arg(nameOf(path));
            return std::nullopt;
        }
        const int fd = openData(t.file, why);
        if (fd < 0)
            return std::nullopt;
        QByteArray buf(kBig * t.sectorSize, Qt::Uninitialized);
        std::vector<bool> loud;   // per 10 ms (441 stereo frames) from INDEX 01
        loud.reserve(size_t(t.sectors * 588 / 441 + 1));
        int inBlock = 0;
        bool blockLoud = false;
        for (qint64 s = 0; s < t.sectors; s += kBig) {
            const qint64 n = qMin(kBig, t.sectors - s);
            const qint64 got = pread(fd, buf.data(), size_t(n * t.sectorSize), t.offset + s * t.sectorSize);
            if (got < 0) {
                ::close(fd);
                *why = QStringLiteral("cannot read %1").arg(nameOf(t.file));
                return std::nullopt;
            }
            const qint64 whole = got / t.sectorSize;
            for (qint64 i = 0; i < whole; ++i) {
                const uchar *p = reinterpret_cast<const uchar *>(buf.constData()) + i * t.sectorSize;
                for (int f = 0; f < 588; ++f) {
                    const qint16 l = qint16(p[f * 4] | p[f * 4 + 1] << 8);
                    const qint16 r = qint16(p[f * 4 + 2] | p[f * 4 + 3] << 8);
                    blockLoud = blockLoud || qAbs(int(l)) > kLoud || qAbs(int(r)) > kLoud;
                    if (++inBlock == 441) {
                        loud.push_back(blockLoud);
                        inBlock = 0;
                        blockLoud = false;
                    }
                }
            }
            done += n;
            if (progress)
                progress(done, total);
            if (whole < n)
                break;   // a short file just ends the track there
        }
        ::close(fd);
        if (inBlock)
            loud.push_back(blockLoud);
        // Runs of sound; a run shorter than 0.2 s at either end, with 0.5 s
        // of silence or more between it and the rest, is a click (a CD-R
        // copy has one at every track boundary), not part of the track.
        QList<QPair<qint64, qint64>> runs;   // [from, to) in blocks
        for (qint64 b = 0; b < qint64(loud.size()); ++b) {
            if (!loud[size_t(b)])
                continue;
            if (!runs.isEmpty() && b - runs.last().second < 50)
                runs.last().second = b + 1;
            else
                runs.append({b, b + 1});
        }
        while (runs.size() > 1 && runs.first().second - runs.first().first < 20)
            runs.removeFirst();
        while (runs.size() > 1 && runs.last().second - runs.last().first < 20)
            runs.removeLast();
        out << (runs.isEmpty() ? 0.0 : double(runs.last().second - runs.first().first) / 100.0);
    }
    return out;
}

std::optional<QStringList> discFileNames(const QString &pathIn, QString *why)
{
    QString dummy;
    if (!why)
        why = &dummy;
    const QString path = QFileInfo(pathIn).absoluteFilePath();
    if (!isPlainFile(path, why))
        return std::nullopt;
    const QString kind = suffixOf(path);
    QStringList out;
    if (kind == QLatin1String("cue")) {
        const auto cue = parseCue(path, why);
        if (!cue)
            return std::nullopt;
        for (const CueFile &f : cue->files) {
            const QString n = lastPart(f.name);
            if (n.isEmpty()) {
                *why = QStringLiteral("%1 names no data file").arg(nameOf(path));
                return std::nullopt;
            }
            if (!out.contains(n, Qt::CaseInsensitive))
                out.append(n);
        }
    } else if (kind == QLatin1String("mds")) {
        QStringList raw;
        if (!mdsToc(path, why, &raw))
            return std::nullopt;
        for (const QString &r : std::as_const(raw)) {
            const QString n = lastPart(r);
            if (n.isEmpty()) {
                *why = QStringLiteral("%1 names no data file").arg(nameOf(path));
                return std::nullopt;
            }
            if (!out.contains(n, Qt::CaseInsensitive))
                out.append(n);
        }
    }
    return out;
}

std::optional<DiscVolume> discVolume(const QString &path, QString *why)
{
    QString dummy;
    if (!why)
        why = &dummy;
    const auto l = discLayout(path, why);
    if (!l)
        return std::nullopt;
    const int fd = openData(l->data, why);
    if (fd < 0)
        return std::nullopt;
    // The volume descriptors from sector 16 on, up to the terminator: the
    // primary one, and a Joliet one that Windows (and Wine) take over it.
    QByteArray pvd, joliet, d(2048, Qt::Uninitialized);
    for (qint64 k = 16; k < qMin(l->sectors, qint64(16 + 32)); ++k) {
        if (pread(fd, d.data(), 2048, l->start + k * l->sectorSize + l->userOffset) != 2048)
            break;
        if (d.mid(1, 5) != "CD001")
            break;
        const uchar type = uchar(d[0]);
        if (type == 0xFF)
            break;
        if (type == 1 && pvd.isEmpty())
            pvd = d;
        else if (type == 2 && joliet.isEmpty() && d[88] == '%' && d[89] == '/'
                 && (d[90] == '@' || d[90] == 'C' || d[90] == 'E'))
            joliet = d;
    }
    ::close(fd);
    if (pvd.isEmpty()) {
        *why = QStringLiteral("%1 has no primary volume descriptor").arg(nameOf(l->data));
        return std::nullopt;
    }
    const QByteArray &vd = joliet.isEmpty() ? pvd : joliet;
    DiscVolume v;
    if (joliet.isEmpty()) {
        v.label = QString::fromLatin1(vd.constData() + 40, 32);
    } else {
        for (int i = 0; i < 32; i += 2)
            v.label += QChar(char16_t(uchar(vd[40 + i]) << 8 | uchar(vd[41 + i])));
    }
    while (!v.label.isEmpty() && (v.label.back() == QLatin1Char(' ') || v.label.back() == QChar(0)))
        v.label.chop(1);
    // What Windows reports: the bytes of the descriptor summed four ways,
    // each sum a byte.
    uchar sum[4] = {0, 0, 0, 0};
    for (int i = 0; i < 2048; ++i)
        sum[i % 4] = uchar(sum[i % 4] + uchar(vd[i]));
    v.serial = quint32(sum[0]) << 24 | quint32(sum[1]) << 16 | quint32(sum[2]) << 8 | sum[3];
    return v;
}

QList<QByteArray> cueWords(const QByteArray &line)
{
    return words(line);
}

qint64 cueTime(const QByteArray &t)
{
    return msf(t);
}

} // namespace tb
