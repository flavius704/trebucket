// SPDX-License-Identifier: EUPL-1.2
#include "rip.h"
#include "projectile.h"

#include <QDir>
#include <QFile>
#include <QFileInfo>
#include <QHash>
#include <QProcess>
#include <QRegularExpression>
#include <QSet>
#include <QUrl>
#include <algorithm>

#include <cerrno>
#include <cstring>
#include <fcntl.h>
#include <linux/cdrom.h>
#include <scsi/sg.h>
#include <sys/ioctl.h>
#include <unistd.h>

namespace tb {

namespace {

constexpr qint64 kRaw = 2352;

QString readSys(const QString &path)
{
    QFile f(path);
    if (!f.open(QIODevice::ReadOnly))
        return QString();
    return QString::fromLatin1(f.read(256)).trimmed();
}

QString errnoText()
{
    return QString::fromLocal8Bit(std::strerror(errno));
}

// ---- the .toc file ------------------------------------------------------

struct Token {
    enum Kind { Word, String, Open, Close } kind = Word;
    QByteArray text;
    int line = 0;
};

std::optional<QList<Token>> tokens(const QByteArray &text, QString *why)
{
    QList<Token> out;
    int line = 1;
    for (qsizetype i = 0; i < text.size();) {
        const char c = text.at(i);
        if (c == '\n') {
            ++line;
            ++i;
        } else if (c == ' ' || c == '\t' || c == '\r') {
            ++i;
        } else if (c == '/' && i + 1 < text.size() && text.at(i + 1) == '/') {
            while (i < text.size() && text.at(i) != '\n')
                ++i;
        } else if (c == '{' || c == '}') {
            out.append({c == '{' ? Token::Open : Token::Close, QByteArray(1, c), line});
            ++i;
        } else if (c == '"') {
            QByteArray s;
            ++i;
            for (;;) {
                if (i >= text.size() || text.at(i) == '\n') {
                    *why = QStringLiteral("line %1: a string does not end").arg(line);
                    return std::nullopt;
                }
                if (text.at(i) == '"')
                    break;
                if (text.at(i) == '\\' && i + 1 < text.size() && text.at(i + 1) != '\n')
                    ++i;
                s += text.at(i++);
            }
            ++i;
            out.append({Token::String, s, line});
        } else {
            const qsizetype from = i;
            while (i < text.size() && !std::memchr(" \t\r\n{}\"", text.at(i), 7))
                ++i;
            out.append({Token::Word, text.mid(from, i - from), line});
        }
    }
    return out;
}

bool isLength(const QByteArray &w)
{
    return !w.isEmpty() && w.at(0) >= '0' && w.at(0) <= '9';
}

// More than any disc holds; lengths past it are refused before they are
// multiplied and added up.
constexpr qint64 kMaxMinutes = 100000;

// Sectors in a length: MM:SS:FF is sectors, a plain number samples (audio)
// or bytes (data). -1 if it is not a whole number of sectors.
qint64 sectorsOf(const QByteArray &w, bool audio)
{
    const QList<QByteArray> p = w.split(':');
    bool ok = true;
    if (p.size() == 3) {
        const qint64 m = p[0].toLongLong(&ok);
        bool ok2, ok3;
        const qint64 s = p[1].toLongLong(&ok2), f = p[2].toLongLong(&ok3);
        if (!ok || !ok2 || !ok3 || m < 0 || m > kMaxMinutes || s < 0 || s > 59 || f < 0 || f > 74)
            return -1;
        return (m * 60 + s) * 75 + f;
    }
    if (p.size() != 1)
        return -1;
    const qint64 n = w.toLongLong(&ok);
    if (!ok || n < 0 || n > kMaxMinutes * 60 * 75 * kRaw)
        return -1;
    const qint64 bytes = audio ? n * 4 : n;
    return bytes % kRaw ? -1 : bytes / kRaw;
}

struct Segment {
    bool zero = true;
    qint64 sectors = 0;
    QString file;
    qint64 byte = 0;
};

} // namespace

QString OpticalDrive::name() const
{
    QStringList parts;
    for (const QString &p : {vendor, model})
        if (!p.isEmpty())
            parts << p;
    return parts.isEmpty() ? device : QStringLiteral("%1 (%2)").arg(parts.join(QLatin1Char(' ')), device);
}

bool DriveToc::hasAudio() const
{
    return std::any_of(tracks.cbegin(), tracks.cend(), [](const Track &t) { return t.audio; });
}

DriveAccess::~DriveAccess() = default;

QList<OpticalDrive> DriveAccess::drives()
{
    static const QRegularExpression re(QStringLiteral("\\Asr([0-9]{1,3})\\z"));
    QList<std::pair<int, OpticalDrive>> found;
    const QDir sys(QStringLiteral("/sys/class/block"));
    for (const QString &n : sys.entryList(QDir::AllEntries | QDir::NoDotAndDotDot | QDir::System)) {
        const auto m = re.match(n);
        if (!m.hasMatch())
            continue;
        OpticalDrive d;
        d.device = QStringLiteral("/dev/") + n;
        const QString dev = sys.filePath(n) + QStringLiteral("/device/");
        d.vendor = readSys(dev + QStringLiteral("vendor"));
        d.model = readSys(dev + QStringLiteral("model"));
        d.revision = readSys(dev + QStringLiteral("rev"));
        found.append({m.captured(1).toInt(), d});
    }
    std::sort(found.begin(), found.end(), [](const auto &a, const auto &b) { return a.first < b.first; });
    QList<OpticalDrive> out;
    for (const auto &f : std::as_const(found))
        out << f.second;
    return out;
}

std::optional<DriveToc> DriveAccess::toc(const QString &device, QString *why)
{
    const int fd = ::open(QFile::encodeName(device).constData(), O_RDONLY | O_NONBLOCK | O_CLOEXEC);
    if (fd < 0) {
        *why = QStringLiteral("cannot open %1: %2").arg(device, errnoText());
        return std::nullopt;
    }
    struct Closer {
        int fd;
        ~Closer() { ::close(fd); }
    } closer{fd};
    switch (ioctl(fd, CDROM_DRIVE_STATUS, CDSL_CURRENT)) {
    case CDS_NO_DISC:
        *why = QStringLiteral("there is no disc in %1").arg(device);
        return std::nullopt;
    case CDS_TRAY_OPEN:
        *why = QStringLiteral("the tray of %1 is open").arg(device);
        return std::nullopt;
    case CDS_DRIVE_NOT_READY:
        *why = QStringLiteral("%1 is not ready yet; try again in a moment").arg(device);
        return std::nullopt;
    default:
        break;
    }
    cdrom_tochdr hdr{};
    if (ioctl(fd, CDROMREADTOCHDR, &hdr) != 0) {
        *why = QStringLiteral("cannot read the table of contents in %1: %2").arg(device, errnoText());
        return std::nullopt;
    }
    DriveToc toc;
    const auto entry = [&](int track, cdrom_tocentry *e) {
        *e = cdrom_tocentry{};
        e->cdte_track = quint8(track);
        e->cdte_format = CDROM_LBA;
        if (ioctl(fd, CDROMREADTOCENTRY, e) == 0)
            return true;
        *why = QStringLiteral("cannot read track %1 of the disc in %2: %3").arg(track).arg(device, errnoText());
        return false;
    };
    for (int t = hdr.cdth_trk0; t <= hdr.cdth_trk1 && t >= 1 && t <= 99; ++t) {
        cdrom_tocentry e;
        if (!entry(t, &e))
            return std::nullopt;
        toc.tracks.append({t, !(e.cdte_ctrl & CDROM_DATA_TRACK), qint64(e.cdte_addr.lba)});
    }
    cdrom_tocentry lo;
    if (!entry(CDROM_LEADOUT, &lo))
        return std::nullopt;
    toc.leadout = lo.cdte_addr.lba;
    cdrom_multisession ms{};
    ms.addr_format = CDROM_LBA;
    if (ioctl(fd, CDROMMULTISESSION, &ms) == 0)
        toc.multiSession = ms.addr.lba > 0;
    if (toc.tracks.isEmpty()) {
        *why = QStringLiteral("the disc in %1 has no tracks").arg(device);
        return std::nullopt;
    }
    return toc;
}

bool DriveAccess::readIso(const QString &device, const QString &dest,
                          const std::function<void(qint64, qint64)> &progress, QString *why)
{
    QFile in(device);
    if (!in.open(QIODevice::ReadOnly | QIODevice::Unbuffered)) {
        *why = QStringLiteral("cannot open %1: %2").arg(device, in.errorString());
        return false;
    }
    // The primary volume descriptor says how many sectors the file system has.
    QByteArray pvd;
    if (in.seek(16 * 2048))
        pvd = in.read(2048);
    if (pvd.size() != 2048 || pvd.at(0) != 1 || pvd.mid(1, 5) != "CD001") {
        *why = QStringLiteral("the first track of the disc in %1 holds no ISO 9660 file system").arg(device);
        return false;
    }
    const auto *b = reinterpret_cast<const uchar *>(pvd.constData()) + 80;
    const qint64 sectors = qint64(b[0]) | qint64(b[1]) << 8 | qint64(b[2]) << 16 | qint64(b[3]) << 24;
    QFile out(dest);
    if (sectors < 17 || !in.seek(0) || !out.open(QIODevice::WriteOnly | QIODevice::Truncate)) {
        *why = sectors < 17 ? QStringLiteral("the file system in %1 is too small to be one").arg(device)
                            : QStringLiteral("cannot write %1: %2").arg(dest, out.errorString());
        return false;
    }
    constexpr qint64 kChunk = 64;
    for (qint64 at = 0; at < sectors; at += kChunk) {
        const qint64 n = qMin(kChunk, sectors - at);
        const QByteArray buf = in.read(n * 2048);
        if (buf.size() != n * 2048) {
            *why = QStringLiteral("%1 could not be read at sector %2: %3").arg(device).arg(at + buf.size() / 2048).arg(in.errorString());
            return false;
        }
        if (out.write(buf) != buf.size()) {
            *why = QStringLiteral("cannot write %1: %2").arg(dest, out.errorString());
            return false;
        }
        if (progress)
            progress((at + n) * 2048, sectors * 2048);
    }
    if (!out.flush()) {
        *why = QStringLiteral("cannot write %1: %2").arg(dest, out.errorString());
        return false;
    }
    return true;
}

// ---- ISO 9660 extents -----------------------------------------------------

namespace {

quint32 le32(const QByteArray &b, int at)
{
    const auto *p = reinterpret_cast<const uchar *>(b.constData()) + at;
    return quint32(p[0]) | quint32(p[1]) << 8 | quint32(p[2]) << 16 | quint32(p[3]) << 24;
}

quint32 be32(const QByteArray &b, int at)
{
    const auto *p = reinterpret_cast<const uchar *>(b.constData()) + at;
    return quint32(p[3]) | quint32(p[2]) << 8 | quint32(p[1]) << 16 | quint32(p[0]) << 24;
}

qint64 sectorsOf(quint32 bytes)
{
    return (qint64(bytes) + 2047) / 2048;
}

} // namespace

std::optional<QList<IsoExtent>> isoExtents(const std::function<bool(qint64, QByteArray *)> &sector, QString *why)
{
    constexpr int kMaxDepth = 32;
    constexpr int kMaxEntries = 200000;
    constexpr qint64 kMaxDirSectors = 8192;   // 16 MB of records in one folder
    QList<IsoExtent> out;
    QByteArray pvd, d;
    qint64 k = 16;
    for (; k < 16 + 64; ++k) {
        if (!sector(k, &d) || d.size() != 2048) {
            *why = QStringLiteral("sector %1 of the file system could not be read").arg(k);
            return std::nullopt;
        }
        if (d.mid(1, 5) != "CD001")
            break;
        if (uchar(d[0]) == 1 && pvd.isEmpty())
            pvd = d;
        if (uchar(d[0]) == 0xFF) {
            ++k;
            break;
        }
    }
    if (pvd.isEmpty()) {
        *why = QStringLiteral("the first track holds no ISO 9660 file system");
        return std::nullopt;
    }
    if ((uchar(pvd[128]) | uchar(pvd[129]) << 8) != 2048) {
        *why = QStringLiteral("the file system's blocks are not 2048 bytes");
        return std::nullopt;
    }
    out.append({QStringLiteral("(volume descriptors)"), 16, k - 16});
    const qint64 tableSectors = sectorsOf(le32(pvd, 132));
    for (const quint32 at : {le32(pvd, 140), le32(pvd, 144), be32(pvd, 148), be32(pvd, 152)})
        if (at != 0)
            out.append({QStringLiteral("(path tables)"), qint64(at), tableSectors});

    struct Dir {
        QString path;
        qint64 lba;
        qint64 sectors;
        int depth;
    };
    QList<Dir> todo{{QStringLiteral("/"), qint64(le32(pvd, 156 + 2)), sectorsOf(le32(pvd, 156 + 10)), 0}};
    QSet<qint64> seen;
    int entries = 0;
    while (!todo.isEmpty()) {
        const Dir dir = todo.takeLast();
        if (seen.contains(dir.lba))
            continue;
        seen.insert(dir.lba);
        out.append({dir.path, dir.lba, dir.sectors});
        if (dir.depth > kMaxDepth || dir.sectors > kMaxDirSectors) {
            *why = QStringLiteral("the folder %1 is too deep or too big to be read").arg(dir.path);
            return std::nullopt;
        }
        for (qint64 s = 0; s < dir.sectors; ++s) {
            if (!sector(dir.lba + s, &d) || d.size() != 2048) {
                *why = QStringLiteral("sector %1 of the file system could not be read").arg(dir.lba + s);
                return std::nullopt;
            }
            for (int at = 0; at < 2048;) {
                const int len = uchar(d[at]);
                if (len == 0)
                    break;   // the rest of the sector is padding
                if (len < 34 || at + len > 2048) {
                    *why = QStringLiteral("the folder %1 has a broken record").arg(dir.path);
                    return std::nullopt;
                }
                const int nameLen = uchar(d[at + 32]);
                if (33 + nameLen > len) {
                    *why = QStringLiteral("the folder %1 has a broken record").arg(dir.path);
                    return std::nullopt;
                }
                const QByteArray raw = d.mid(at + 33, nameLen);
                const qint64 lba = le32(d, at + 2);
                const qint64 sectors = sectorsOf(le32(d, at + 10));
                const bool isDir = uchar(d[at + 25]) & 2;
                at += len;
                if (raw == QByteArray(1, '\0') || raw == QByteArray(1, '\1'))
                    continue;   // the folder itself and its parent
                if (++entries > kMaxEntries) {
                    *why = QStringLiteral("the file system has too many entries to be read");
                    return std::nullopt;
                }
                QString name = QString::fromLatin1(raw);
                if (const qsizetype semi = name.indexOf(QLatin1Char(';')); semi >= 0)
                    name.truncate(semi);
                if (name.endsWith(QLatin1Char('.')))
                    name.chop(1);
                name = projectile::cleanText(name.toUtf8());
                if (isDir)
                    todo.append({dir.path + name + QLatin1Char('/'), lba, sectors, dir.depth + 1});
                else
                    out.append({dir.path + name, lba, sectors});
            }
        }
    }
    return out;
}

bool hasSafeDisc(const QList<IsoExtent> &extents)
{
    for (const IsoExtent &e : extents)
        if (e.path.compare(QLatin1String("/00000001.TMP"), Qt::CaseInsensitive) == 0)
            return true;
    return false;
}

ErrorPlaces errorPlaces(const QList<IsoExtent> &extents, QList<qint64> lbas)
{
    std::sort(lbas.begin(), lbas.end());
    lbas.erase(std::unique(lbas.begin(), lbas.end()), lbas.end());
    QList<bool> hit(lbas.size(), false);
    ErrorPlaces p;
    for (const IsoExtent &e : extents) {
        auto it = std::lower_bound(lbas.cbegin(), lbas.cend(), e.lba);
        bool any = false;
        for (; it != lbas.cend() && *it < e.lba + e.sectors; ++it) {
            hit[it - lbas.cbegin()] = true;
            any = true;
        }
        if (any && !p.paths.contains(e.path))
            p.paths << e.path;
    }
    p.inExtents = int(std::count(hit.cbegin(), hit.cend(), true));
    return p;
}

std::optional<QList<IsoExtent>> DriveAccess::files(const QString &device, QString *why)
{
    QFile in(device);
    if (!in.open(QIODevice::ReadOnly | QIODevice::Unbuffered)) {
        *why = QStringLiteral("cannot open %1: %2").arg(device, in.errorString());
        return std::nullopt;
    }
    return isoExtents([&](qint64 lba, QByteArray *b) {
        if (!in.seek(lba * 2048))
            return false;
        *b = in.read(2048);
        return b->size() == 2048;
    }, why);
}

namespace {

// One SCSI command through SG_IO; `data` goes to the drive if `out`.
bool scsi(const QString &device, const QByteArray &cdb, QByteArray *data, bool out, QString *why)
{
    const int fd = ::open(QFile::encodeName(device).constData(), O_RDWR | O_NONBLOCK | O_CLOEXEC);
    if (fd < 0) {
        *why = QStringLiteral("cannot open %1: %2").arg(device, errnoText());
        return false;
    }
    uchar sense[32] = {};
    sg_io_hdr_t h{};
    h.interface_id = 'S';
    h.dxfer_direction = data->isEmpty() ? SG_DXFER_NONE : out ? SG_DXFER_TO_DEV : SG_DXFER_FROM_DEV;
    h.cmd_len = uchar(cdb.size());
    h.cmdp = reinterpret_cast<uchar *>(const_cast<char *>(cdb.constData()));
    h.dxfer_len = uint(data->size());
    h.dxferp = data->data();
    h.mx_sb_len = sizeof sense;
    h.sbp = sense;
    h.timeout = 10000;
    const int rc = ioctl(fd, SG_IO, &h);
    const QString err = errnoText();
    ::close(fd);
    if (rc != 0) {
        *why = QStringLiteral("%1 did not take the command: %2").arg(device, err);
        return false;
    }
    if (h.status != 0 || h.host_status != 0 || (h.driver_status & ~0x08) != 0) {
        *why = h.sb_len_wr >= 14
                   ? QStringLiteral("%1 refused the command (sense %2/%3/%4)").arg(device)
                         .arg(sense[2] & 15, 0, 16).arg(sense[12], 2, 16, QLatin1Char('0')).arg(sense[13], 2, 16, QLatin1Char('0'))
                   : QStringLiteral("%1 refused the command").arg(device);
        return false;
    }
    return true;
}

// The current read-write error recovery page (01h), header stripped.
std::optional<QByteArray> recoveryPage(const QString &device, QString *why)
{
    QByteArray cdb("\x5a\x00\x01\x00\x00\x00\x00\x00\x40\x00", 10);
    QByteArray data(64, '\0');
    if (!scsi(device, cdb, &data, false, why))
        return std::nullopt;
    const int blockDescs = uchar(data[6]) << 8 | uchar(data[7]);
    const int at = 8 + blockDescs;
    // The page has its retry count in its fourth byte.
    if (at + 4 > data.size() || (uchar(data[at]) & 0x3f) != 1 || uchar(data[at + 1]) < 2
        || at + 2 + uchar(data[at + 1]) > data.size()) {
        *why = QStringLiteral("%1 has no error recovery settings").arg(device);
        return std::nullopt;
    }
    return data.mid(at, 2 + uchar(data[at + 1]));
}

} // namespace

std::optional<int> DriveAccess::readRetries(const QString &device, QString *why)
{
    const auto page = recoveryPage(device, why);
    if (!page)
        return std::nullopt;
    return int(uchar(page->at(3)));
}

bool DriveAccess::setReadRetries(const QString &device, int count, QString *why)
{
    auto page = recoveryPage(device, why);
    if (!page)
        return false;
    (*page)[0] = char(uchar(page->at(0)) & 0x3f);   // PS is not to be sent back
    (*page)[3] = char(qBound(0, count, 255));
    QByteArray data = QByteArray(8, '\0') + *page;
    QByteArray cdb("\x55\x10\x00\x00\x00\x00\x00\x00\x00\x00", 10);   // PF, not saved
    cdb[7] = char(data.size() >> 8);
    cdb[8] = char(data.size());
    return scsi(device, cdb, &data, true, why);
}

DriveAccess &systemDrives()
{
    static DriveAccess d;
    return d;
}

std::optional<OpticalDrive> driveFor(const QString &path, const QList<OpticalDrive> &drives)
{
    const QFileInfo fi(path);
    const QString real = fi.exists() ? fi.canonicalFilePath() : QDir::cleanPath(path);
    for (const OpticalDrive &d : drives)
        if (d.device == real || d.device == QDir::cleanPath(path))
            return d;
    return std::nullopt;
}

QString whipperConfPath()
{
    QString base = qEnvironmentVariable("XDG_CONFIG_HOME");
    if (base.isEmpty() || QDir::isRelativePath(base))
        base = QDir::homePath() + QStringLiteral("/.config");
    return base + QStringLiteral("/whipper/whipper.conf");
}

std::optional<int> whipperReadOffset(const OpticalDrive &d, const QString &confPath)
{
    QFile f(confPath);
    if (!f.open(QIODevice::ReadOnly))
        return std::nullopt;
    bool inDrive = false;
    for (const QByteArray &raw : f.read(1 << 20).split('\n')) {
        const QByteArray line = raw.trimmed();
        if (line.startsWith('[') && line.endsWith(']')) {
            inDrive = false;
            const QByteArray name = line.mid(1, line.size() - 2).trimmed();
            if (!name.startsWith("drive:"))
                continue;
            // whipper quotes vendor:model:release as a whole.
            const QStringList p = QUrl::fromPercentEncoding(name.mid(6)).split(QLatin1Char(':'));
            inDrive = p.size() == 3 && p[0].trimmed() == d.vendor.trimmed() && p[1].trimmed() == d.model.trimmed()
                      && p[2].trimmed() == d.revision.trimmed();
        } else if (inDrive) {
            const qsizetype eq = line.indexOf('=');
            if (eq > 0 && line.left(eq).trimmed() == "read_offset") {
                bool ok;
                const int v = line.mid(eq + 1).trimmed().toInt(&ok);
                if (ok && v > -10000 && v < 10000)
                    return v;
            }
        }
    }
    return std::nullopt;
}

std::optional<CdrdaoToc> parseCdrdaoToc(const QByteArray &text, QString *why)
{
    const auto toks = tokens(text, why);
    if (!toks)
        return std::nullopt;
    const QList<Token> &t = *toks;
    qsizetype i = 0;
    const auto fail = [&](const QString &what) {
        const int line = i < t.size() ? t.at(i).line : (t.isEmpty() ? 1 : t.last().line);
        *why = QStringLiteral("cdrdao's table, line %1: %2").arg(line).arg(what);
        return std::nullopt;
    };
    const auto skipBlock = [&]() {
        // At the {; to past its }.
        int depth = 0;
        for (; i < t.size(); ++i) {
            if (t.at(i).kind == Token::Open)
                ++depth;
            else if (t.at(i).kind == Token::Close && --depth == 0) {
                ++i;
                return true;
            }
        }
        return false;
    };
    const auto word = [&](qsizetype k) { return k < t.size() && t.at(k).kind == Token::Word ? t.at(k).text : QByteArray(); };

    CdrdaoToc out;
    struct Raw {
        QByteArray mode;
        QList<Segment> segs;
        qint64 start = -1;
        QList<qint64> indexes;
    };
    QList<Raw> raws;
    while (i < t.size()) {
        const QByteArray w = word(i);
        if (t.at(i).kind != Token::Word)
            return fail(QStringLiteral("'%1' was not expected").arg(QString::fromUtf8(t.at(i).text)));
        if (w == "CD_TEXT") {
            ++i;
            if (i >= t.size() || t.at(i).kind != Token::Open || !skipBlock())
                return fail(QStringLiteral("a CD_TEXT block does not end"));
            continue;
        }
        if (w == "CD_DA" || w == "CD_ROM" || w == "CD_ROM_XA" || w == "CD_I" || w == "NO" || w == "COPY"
            || w == "PRE_EMPHASIS" || w == "TWO_CHANNEL_AUDIO" || w == "FOUR_CHANNEL_AUDIO") {
            ++i;
            continue;
        }
        if (w == "CATALOG" || w == "ISRC") {
            i += 2;
            continue;
        }
        if (w == "TRACK") {
            const QByteArray mode = word(i + 1);
            if (mode != "AUDIO" && mode != "MODE1_RAW" && mode != "MODE2_RAW")
                return fail(QStringLiteral("a track of mode '%1'; only AUDIO, MODE1_RAW and MODE2_RAW are taken")
                                .arg(QString::fromUtf8(mode)));
            if (raws.size() == 99)
                return fail(QStringLiteral("more than 99 tracks"));
            i += 2;
            if (word(i) == "RW" || word(i) == "RW_RAW")
                return fail(QStringLiteral("a track with sub-channel data"));
            raws.append({mode, {}, -1, {}});
            continue;
        }
        if (raws.isEmpty())
            return fail(QStringLiteral("'%1' before the first TRACK").arg(QString::fromUtf8(w)));
        Raw &r = raws.last();
        const bool audio = r.mode == "AUDIO";
        const auto length = [&](qsizetype k) {
            return isLength(word(k)) ? sectorsOf(word(k), audio) : qint64(-1);
        };
        const qint64 sofar = [&] {
            qint64 n = 0;
            for (const Segment &s : std::as_const(r.segs))
                n += s.sectors;
            return n;
        }();
        if (w == "SILENCE" || w == "ZERO") {
            ++i;
            // ZERO may name a mode (and a sub-channel mode) before the length.
            while (i < t.size() && t.at(i).kind == Token::Word && !isLength(word(i)) && w == "ZERO"
                   && (word(i).startsWith("MODE") || word(i) == "AUDIO" || word(i) == "RW" || word(i) == "RW_RAW"))
                ++i;
            const qint64 n = length(i);
            if (n < 0)
                return fail(QStringLiteral("%1 without a length in whole sectors").arg(QString::fromUtf8(w)));
            r.segs.append({true, n, {}, 0});
            ++i;
        } else if (w == "FILE" || w == "AUDIOFILE" || w == "DATAFILE") {
            ++i;
            if (i >= t.size() || t.at(i).kind != Token::String)
                return fail(QStringLiteral("%1 without a file name").arg(QString::fromUtf8(w)));
            Segment s{false, 0, QString::fromUtf8(t.at(i).text), 0};
            ++i;
            if (word(i).startsWith('#')) {
                bool ok;
                s.byte = word(i).mid(1).toLongLong(&ok);
                if (!ok || s.byte < 0)
                    return fail(QStringLiteral("'%1' is not a byte offset").arg(QString::fromUtf8(word(i))));
                ++i;
            }
            if (w != "DATAFILE") {
                const qint64 start = length(i);
                if (start < 0)
                    return fail(QStringLiteral("%1 without a start in whole sectors").arg(QString::fromUtf8(w)));
                s.byte += start * kRaw;
                ++i;
            }
            s.sectors = length(i);
            if (s.sectors <= 0)
                return fail(QStringLiteral("%1 without a length in whole sectors").arg(QString::fromUtf8(w)));
            ++i;
            r.segs.append(s);
        } else if (w == "START") {
            ++i;
            if (r.start >= 0)
                return fail(QStringLiteral("two STARTs in one track"));
            if (isLength(word(i))) {
                r.start = sectorsOf(word(i), true);
                if (r.start < 0 || word(i).count(':') != 2)
                    return fail(QStringLiteral("START takes MM:SS:FF"));
                ++i;
            } else {
                r.start = sofar;
            }
        } else if (w == "PREGAP") {
            ++i;
            const qint64 n = word(i).count(':') == 2 ? sectorsOf(word(i), true) : -1;
            if (n < 0 || r.start >= 0 || !r.segs.isEmpty())
                return fail(QStringLiteral("PREGAP takes MM:SS:FF and comes first in a track"));
            r.segs.append({true, n, {}, 0});
            r.start = n;
            ++i;
        } else if (w == "INDEX") {
            ++i;
            const qint64 n = word(i).count(':') == 2 ? sectorsOf(word(i), true) : -1;
            if (n <= 0)
                return fail(QStringLiteral("INDEX takes MM:SS:FF"));
            r.indexes << n;
            ++i;
        } else {
            return fail(QStringLiteral("'%1' is not understood").arg(QString::fromUtf8(w)));
        }
    }
    if (raws.isEmpty()) {
        *why = QStringLiteral("cdrdao's table has no tracks");
        return std::nullopt;
    }

    qint64 cursor = 0, fileEnd = -1;
    for (int k = 0; k < raws.size(); ++k) {
        const Raw &r = raws.at(k);
        CdrdaoTrack c;
        c.number = k + 1;
        c.mode = QString::fromLatin1(r.mode);
        c.audio = r.mode == "AUDIO";
        const QString where = QStringLiteral("cdrdao's table, track %1: ").arg(c.number);
        // Zeros, then the file's sectors, then zeros: anything else has no .cue.
        qsizetype s = 0;
        for (; s < r.segs.size() && r.segs.at(s).zero; ++s)
            c.zeroPregap += r.segs.at(s).sectors;
        for (; s < r.segs.size() && !r.segs.at(s).zero; ++s) {
            const Segment &g = r.segs.at(s);
            if (out.dataFile.isEmpty())
                out.dataFile = g.file;
            if (g.file != out.dataFile) {
                *why = where + QStringLiteral("its data is in a second file");
                return std::nullopt;
            }
            if (fileEnd < 0)
                fileEnd = g.byte;
            if (g.byte != fileEnd) {
                *why = where + QStringLiteral("its data does not follow on from the track before");
                return std::nullopt;
            }
            if (c.fileSectors == 0)
                c.fileOffset = g.byte;
            c.fileSectors += g.sectors;
            fileEnd = g.byte + g.sectors * kRaw;
        }
        for (; s < r.segs.size() && r.segs.at(s).zero; ++s)
            c.zeroPostgap += r.segs.at(s).sectors;
        if (s != r.segs.size()) {
            *why = where + QStringLiteral("zero data between parts of its file");
            return std::nullopt;
        }
        if (c.fileSectors == 0) {
            *why = where + QStringLiteral("none of its data is in the file");
            return std::nullopt;
        }
        const qint64 start = qMax(r.start, qint64(0));
        if (start < c.zeroPregap) {
            *why = where + QStringLiteral("zero data after its INDEX 01, before its file data");
            return std::nullopt;
        }
        c.filePregap = start - c.zeroPregap;
        if (c.filePregap >= c.fileSectors) {
            *why = where + QStringLiteral("its INDEX 01 is past its file data");
            return std::nullopt;
        }
        qint64 last = 0;
        for (const qint64 x : r.indexes) {
            if (x <= last || x >= c.fileSectors - c.filePregap) {
                *why = where + QStringLiteral("its INDEX marks are out of order");
                return std::nullopt;
            }
            last = x;
        }
        c.indexes = r.indexes;
        c.lba = cursor + start;
        cursor += c.zeroPregap + c.fileSectors + c.zeroPostgap;
        out.tracks.append(c);
    }
    out.leadout = cursor;
    return out;
}

bool swapAudioBytes(const QString &bin, const CdrdaoToc &toc, QString *why)
{
    QFile f(bin);
    if (!f.open(QIODevice::ReadWrite)) {
        *why = QStringLiteral("cannot open %1: %2").arg(bin, f.errorString());
        return false;
    }
    constexpr qint64 kChunk = 256 * kRaw;
    for (const CdrdaoTrack &t : toc.tracks) {
        if (!t.audio)
            continue;
        const qint64 end = t.fileOffset + t.fileSectors * kRaw;
        for (qint64 at = t.fileOffset; at < end; at += kChunk) {
            const qint64 n = qMin(kChunk, end - at);
            QByteArray buf;
            if (f.seek(at))
                buf = f.read(n);
            if (buf.size() != n) {
                *why = QStringLiteral("%1 is shorter than cdrdao's table says").arg(QFileInfo(bin).fileName());
                return false;
            }
            char *p = buf.data();
            for (qint64 k = 0; k + 1 < n; k += 2)
                std::swap(p[k], p[k + 1]);
            if (!f.seek(at) || f.write(buf) != n) {
                *why = QStringLiteral("cannot write %1: %2").arg(bin, f.errorString());
                return false;
            }
        }
    }
    if (!f.flush()) {
        *why = QStringLiteral("cannot write %1: %2").arg(bin, f.errorString());
        return false;
    }
    return true;
}

QByteArray ripCueText(const CdrdaoToc &toc, const QString &binName)
{
    const auto msf = [](qint64 s) {
        return QStringLiteral("%1:%2:%3")
            .arg(s / 4500, 2, 10, QLatin1Char('0'))
            .arg(s / 75 % 60, 2, 10, QLatin1Char('0'))
            .arg(s % 75, 2, 10, QLatin1Char('0'));
    };
    QString out = QStringLiteral("FILE \"%1\" BINARY\r\n").arg(binName);
    for (const CdrdaoTrack &t : toc.tracks) {
        const QString mode = t.audio ? QStringLiteral("AUDIO")
                             : t.mode == QLatin1String("MODE1_RAW") ? QStringLiteral("MODE1/2352")
                                                                     : QStringLiteral("MODE2/2352");
        const qint64 first = t.fileOffset / kRaw;
        out += QStringLiteral("  TRACK %1 %2\r\n").arg(t.number, 2, 10, QLatin1Char('0')).arg(mode);
        if (t.zeroPregap)
            out += QStringLiteral("    PREGAP %1\r\n").arg(msf(t.zeroPregap));
        if (t.filePregap)
            out += QStringLiteral("    INDEX 00 %1\r\n").arg(msf(first));
        out += QStringLiteral("    INDEX 01 %1\r\n").arg(msf(first + t.filePregap));
        for (int k = 0; k < t.indexes.size(); ++k)
            out += QStringLiteral("    INDEX %1 %2\r\n").arg(k + 2, 2, 10, QLatin1Char('0')).arg(msf(first + t.filePregap + t.indexes.at(k)));
        if (t.zeroPostgap)
            out += QStringLiteral("    POSTGAP %1\r\n").arg(msf(t.zeroPostgap));
    }
    return out.toUtf8();
}

QString tocMismatch(const DriveToc &drive, const DiscToc &image)
{
    if (drive.tracks.size() != image.tracks.size())
        return QStringLiteral("the disc has %1 tracks, the image %2").arg(drive.tracks.size()).arg(image.tracks.size());
    for (int k = 0; k < drive.tracks.size(); ++k) {
        const DriveToc::Track &d = drive.tracks.at(k);
        const DiscTrack &i = image.tracks.at(k);
        if (d.number != i.number || d.audio != i.audio)
            return QStringLiteral("track %1 is %2 on the disc, track %3 %4 in the image")
                .arg(d.number)
                .arg(d.audio ? QStringLiteral("audio") : QStringLiteral("data"))
                .arg(i.number)
                .arg(i.audio ? QStringLiteral("audio") : QStringLiteral("data"));
        if (d.lba != i.lba)
            return QStringLiteral("track %1 starts at sector %2 on the disc, %3 in the image").arg(d.number).arg(d.lba).arg(i.lba);
    }
    if (drive.leadout != image.leadout)
        return QStringLiteral("the disc ends at sector %1, the image at %2").arg(drive.leadout).arg(image.leadout);
    return QString();
}

bool spliceWhipperAudio(const QString &bin, const CdrdaoToc &toc, const DriveToc &drive,
                        const QString &dir, const QString &flac, QStringList *notes, QString *why)
{
    QFile out(bin);
    if (!out.open(QIODevice::ReadWrite)) {
        *why = QStringLiteral("cannot open %1: %2").arg(bin, out.errorString());
        return false;
    }
    // Where an LBA is in the .bin, if its sectors are audio there.
    const auto byteOf = [&](qint64 lba) -> qint64 {
        for (const CdrdaoTrack &t : toc.tracks) {
            const qint64 first = t.lba - t.filePregap;
            if (t.audio && lba >= first && lba < first + t.fileSectors)
                return t.fileOffset + (lba - first) * kRaw;
        }
        return -1;
    };
    for (int k = 0; k < drive.tracks.size(); ++k) {
        const DriveToc::Track &d = drive.tracks.at(k);
        if (!d.audio)
            continue;
        QString file;
        for (const QString &n : {QStringLiteral("track%1.flac").arg(d.number, 2, 10, QLatin1Char('0')),
                                 QStringLiteral("track%1.flac").arg(d.number)})
            if (QFileInfo(dir + QLatin1Char('/') + n).isFile()) {
                file = dir + QLatin1Char('/') + n;
                break;
            }
        if (file.isEmpty()) {
            *notes << QStringLiteral("track %1: whipper wrote no file; cdrdao's audio kept").arg(d.number);
            continue;
        }
        const qint64 end = k + 1 < drive.tracks.size() ? drive.tracks.at(k + 1).lba : drive.leadout;
        const qint64 want = (end - d.lba) * kRaw;
        const QString raw = dir + QStringLiteral("/splice.raw");
        QFile::remove(raw);
        QProcess p;
        p.setProgram(flac);
        p.setArguments({QStringLiteral("-d"), QStringLiteral("-s"), QStringLiteral("-f"),
                        QStringLiteral("--force-raw-format"), QStringLiteral("--endian=little"),
                        QStringLiteral("--sign=signed"), QStringLiteral("-o"), raw, file});
        p.setStandardInputFile(QProcess::nullDevice());
        p.setProcessChannelMode(QProcess::MergedChannels);
        p.start();
        const bool ran = p.waitForStarted() && p.waitForFinished(600000);
        if (!ran) {
            p.kill();
            p.waitForFinished();
        }
        const QByteArray said = p.readAll().trimmed();
        const qint64 got = QFileInfo(raw).size();
        if (!ran || p.exitStatus() != QProcess::NormalExit || p.exitCode() != 0) {
            *notes << QStringLiteral("track %1: flac could not decode whipper's file (%2); cdrdao's audio kept")
                          .arg(d.number)
                          .arg(QString::fromUtf8(said.left(200)).simplified());
            QFile::remove(raw);
            continue;
        }
        if (got != want) {
            *notes << QStringLiteral("track %1: whipper's audio is %2 sectors, the disc's %3; cdrdao's audio kept")
                          .arg(d.number)
                          .arg(double(got) / kRaw)
                          .arg(want / kRaw);
            QFile::remove(raw);
            continue;
        }
        QFile in(raw);
        if (!in.open(QIODevice::ReadOnly)) {
            *notes << QStringLiteral("track %1: cannot read the decoded audio; cdrdao's audio kept").arg(d.number);
            continue;
        }
        // Sector by sector runs: gaps cdrdao did not read stay out.
        qint64 lba = d.lba;
        while (lba < end) {
            const qint64 at = byteOf(lba);
            if (at < 0) {
                ++lba;
                continue;
            }
            qint64 run = 1;
            while (lba + run < end && run < 256 && byteOf(lba + run) == at + run * kRaw)
                ++run;
            QByteArray buf;
            if (in.seek((lba - d.lba) * kRaw))
                buf = in.read(run * kRaw);
            if (buf.size() != run * kRaw || !out.seek(at) || out.write(buf) != buf.size()) {
                *why = QStringLiteral("cannot write %1: %2").arg(bin, out.errorString());
                in.close();
                QFile::remove(raw);
                return false;
            }
            lba += run;
        }
        in.close();
        QFile::remove(raw);
        *notes << QStringLiteral("track %1: whipper's audio").arg(d.number);
    }
    if (!out.flush()) {
        *why = QStringLiteral("cannot write %1: %2").arg(bin, out.errorString());
        return false;
    }
    return true;
}

QStringList OutputLines::take(const QByteArray &chunk)
{
    m_rest += chunk;
    QStringList out;
    qsizetype from = 0;
    for (qsizetype i = 0; i < m_rest.size(); ++i) {
        if (m_rest.at(i) != '\n' && m_rest.at(i) != '\r')
            continue;
        const QString l = projectile::cleanText(m_rest.mid(from, i - from)).trimmed();
        if (!l.isEmpty())
            out << l;
        from = i + 1;
    }
    m_rest.remove(0, from);
    if (m_rest.size() > 65536)   // a line that never ends
        m_rest = m_rest.right(4096);
    return out;
}

QStringList OutputLines::finish()
{
    const QString l = projectile::cleanText(m_rest).trimmed();
    m_rest.clear();
    return l.isEmpty() ? QStringList() : QStringList{l};
}

QString CdrdaoWatch::feed(const QString &line)
{
    static const QRegularExpression position(QStringLiteral("^\\d+:\\d\\d:\\d\\d$"));
    static const QRegularExpression lec(QStringLiteral("^Found L-EC error at sector (\\d+)"));
    if (position.match(line).hasMatch())
        return QString();
    if (const auto m = lec.match(line); m.hasMatch()) {
        ++m_errors;
        if (m_sectors.size() < 100000)
            m_sectors << m.captured(1).toLongLong();
        if (m_errors == 1)
            return m_safeDisc ? QStringLiteral("cdrdao: sector %1 cannot be read, as SafeDisc made it; such sectors are "
                                               "counted as they come").arg(m.captured(1))
                              : QStringLiteral("cdrdao: the disc has read errors, the first at sector %1; the drive "
                                               "tries each again, which is slow").arg(m.captured(1));
        if (m_errors % 500 == 0)
            return QStringLiteral("cdrdao: %1 sectors could not be read so far, the last at sector %2")
                .arg(m_errors).arg(m.captured(1));
        return QString();
    }
    static const QRegularExpression badQ(QStringLiteral("^Found (\\d+) Q sub-channels? with CRC errors"));
    if (const auto m = badQ.match(line); m.hasMatch())
        return QStringLiteral("cdrdao: %1 of the disc's position marks (Q subchannel) failed their checksum and were "
                              "passed over; they only mark indexes within tracks, the sectors read are not affected")
            .arg(m.captured(1));
    if (line.startsWith(QLatin1String("Copying "))) {
        const qsizetype to = line.indexOf(QLatin1String(" to \""));
        return QStringLiteral("cdrdao: ") + (to > 0 ? line.left(to) : line);
    }
    if (line.contains(QLatin1String("error"), Qt::CaseInsensitive) || line.contains(QLatin1String("warning"), Qt::CaseInsensitive))
        return QStringLiteral("cdrdao: ") + line;
    return QString();
}

QString CdrdaoWatch::summary(const std::optional<QList<IsoExtent>> &files) const
{
    if (m_errors == 0)
        return QString();
    const QString n = m_errors == 1 ? QStringLiteral("1 sector") : QStringLiteral("%1 sectors").arg(m_errors);
    if (!files || m_sectors.size() < m_errors)
        return QStringLiteral("cdrdao: %1 could not be read and hold stand-ins in the image, which may be damaged there")
            .arg(n);
    const ErrorPlaces p = errorPlaces(*files, m_sectors);
    if (p.inExtents == 0)
        return QStringLiteral("cdrdao: %1 could not be read, none of them in a file: every file on the disc is whole in "
                              "the image").arg(n);
    QStringList shown = p.paths.mid(0, 5);
    if (p.paths.size() > shown.size())
        shown << QStringLiteral("%1 more").arg(p.paths.size() - shown.size());
    return QStringLiteral("cdrdao: %1 could not be read, %2 of them in files, which are damaged in the image: %3. A "
                          "clean disc or another drive may read them")
        .arg(n).arg(p.inExtents).arg(shown.join(QStringLiteral(", ")));
}

QString WhipperWatch::feed(const QString &line)
{
    static const QRegularExpression logged(QStringLiteral("^(DEBUG|INFO|WARNING|ERROR|CRITICAL):[^:]*:\\s*(.*)$"));
    static const QRegularExpression progress(QStringLiteral("^(.*?)\\s+(\\d{1,3}) %$"));
    static const QRegularExpression ripping(QStringLiteral("^ripping track (\\d+) of (\\d+)( \\(try \\d+\\))?"));
    static const QRegularExpression accurate(QStringLiteral("^track\\s+\\d+: "));
    static const QRegularExpression quality(QStringLiteral("^Rip quality: (.*)$"));
    static const QRegularExpression checked(QStringLiteral("^(CRCs match|Skipping CRC comparison) for track (\\d+)"));
    // AccurateRip not knowing the disc, which whipper says in several ways
    // and then once per track as an error.
    static const QRegularExpression arMissing(
        QStringLiteral("^(AccurateRip entry not found|entry not found in AccurateRip database|error retrieving "
                       "AccurateRip entry: HTTP Error 404|0 AccurateRip response)"));
    static const QRegularExpression arNone(
        QStringLiteral("^(no track AR CRC on non-HTOA track \\d+|track\\s+\\d+: unknown\\s+\\(error\\))"));
    // What does not bear on the audio: closing the tray, the data track,
    // names from MusicBrainz or CDDB.
    static const QRegularExpression beside(
        QStringLiteral("^(command 'eject|skipping data track|release not found|network error|musicbrainz exception|"
                       "continuing without metadata|CDDB )"));
    if (const auto m = progress.match(line); m.hasMatch()) {
        const QString what = m.captured(1);
        const double pct = std::min(100, m.captured(2).toInt()) / 100.0;
        if (what.startsWith(QLatin1String("Reading track")))
            m_part = pct / 2;
        else if (what.startsWith(QLatin1String("Verifying track")))
            m_part = 0.5 + pct / 2;
        return QString();
    }
    QString level, msg = line;
    if (const auto m = logged.match(line); m.hasMatch()) {
        level = m.captured(1);
        msg = m.captured(2);
    }
    if (level == QLatin1String("DEBUG"))
        return QString();
    if (const auto m = ripping.match(msg); m.hasMatch()) {
        const int n = m.captured(1).toInt();
        if (!m_started.contains(n))
            m_started << n;
        m_part = 0;
        // The progress shows the first try; another try is news.
        return m.captured(3).isEmpty()
                   ? QString()
                   : QStringLiteral("whipper: ripping track %1 of %2%3").arg(m.captured(1), m.captured(2), m.captured(3));
    }
    if (const auto m = checked.match(msg); m.hasMatch()) {
        m_checked = m.captured(2).toInt();
        return m.captured(1).startsWith(QLatin1String("CRCs"))
                   ? QStringLiteral("whipper: track %1 read twice, the reads match").arg(m_checked)
                   : QStringLiteral("whipper: ") + msg;
    }
    // whipper prints the quality after the track's CRCs, but through a
    // buffered stdout, so it can come after the next track has started:
    // it belongs to the track last checked.
    if (const auto m = quality.match(msg); m.hasMatch()) {
        const int track = m_checked > 0 ? m_checked : m_started.isEmpty() ? 0 : m_started.last();
        if (track == 0 || m.captured(1).startsWith(QLatin1String("100")))
            return QString();
        return QStringLiteral("whipper: track %1, rip quality %2: the drive read parts of it more than once")
            .arg(track).arg(m.captured(1));
    }
    if (arMissing.match(msg).hasMatch()) {
        if (m_arMissing)
            return QString();
        m_arMissing = true;
        return QStringLiteral("whipper: AccurateRip does not know this disc, so each track is checked only by reading "
                              "it twice");
    }
    if ((m_arMissing && arNone.match(msg).hasMatch()) || beside.match(msg).hasMatch())
        return QString();
    if (level == QLatin1String("WARNING") || level == QLatin1String("ERROR") || level == QLatin1String("CRITICAL")
        || accurate.match(msg).hasMatch() || msg.contains(QLatin1String("AccurateRip"))
        || msg.startsWith(QLatin1String("CRCs match")) || msg.startsWith(QLatin1String("Skipping CRC")))
        return QStringLiteral("whipper: ") + msg;
    return QString();
}

double WhipperWatch::fraction() const
{
    if (m_audio <= 0 || m_started.isEmpty())
        return 0;
    return std::min(1.0, (m_started.size() - 1 + m_part) / m_audio);
}

QString ripBaseName(const QString &label)
{
    QString out;
    for (const QChar c : label.trimmed()) {
        const ushort u = c.unicode();
        if ((u >= 'a' && u <= 'z') || (u >= 'A' && u <= 'Z') || (u >= '0' && u <= '9') || u == '.' || u == '-' || u == '_')
            out += c;
        else if (c.isSpace() && !out.endsWith(QLatin1Char('_')))
            out += QLatin1Char('_');
    }
    while (!out.isEmpty() && QStringLiteral("._-").contains(out.front()))
        out.remove(0, 1);
    out.truncate(64);
    while (!out.isEmpty() && QStringLiteral("._-").contains(out.back()))
        out.chop(1);
    return out.isEmpty() ? QStringLiteral("disc") : out;
}

} // namespace tb
