// SPDX-License-Identifier: EUPL-1.2
#include "bps.h"
#include "archive.h"

#include <QDir>
#include <QFile>
#include <QFileInfo>
#include <QTemporaryFile>

#include <zlib.h>

#include <cerrno>
#include <cstdio>
#include <cstring>
#include <fcntl.h>
#include <unistd.h>
#include <new>
#include <vector>

namespace tb {

namespace {

quint32 readLE32(const uchar *p) { return quint32(p[0]) | quint32(p[1]) << 8 | quint32(p[2]) << 16 | quint32(p[3]) << 24; }

void putLE32(QByteArray &o, quint32 v)
{
    for (int i = 0; i < 4; ++i)
        o.append(char((v >> (8 * i)) & 0xff));
}

// BPS numbers: 7 bits per byte, the high bit ends the number, and every
// continuation adds one so that each value has exactly one encoding.
bool getVar(const uchar *p, qsizetype end, qsizetype *pos, quint64 *out)
{
    quint64 data = 0, shift = 1;
    for (;;) {
        if (*pos >= end || shift > (quint64(1) << 56))
            return false;
        const uchar x = p[(*pos)++];
        data += quint64(x & 0x7f) * shift;
        if (x & 0x80)
            break;
        shift <<= 7;
        data += shift;
    }
    *out = data;
    return true;
}

void putVar(QByteArray &o, quint64 d)
{
    for (;;) {
        const uchar x = d & 0x7f;
        d >>= 7;
        if (d == 0) {
            o.append(char(0x80 | x));
            break;
        }
        o.append(char(x));
        --d;
    }
}

int varLen(quint64 d)
{
    int n = 1;
    while ((d >>= 7) != 0) {
        --d;
        ++n;
    }
    return n;
}

QString hex32(quint32 v) { return QStringLiteral("%1").arg(v, 8, 16, QLatin1Char('0')); }

// Header and trailer; `*body` is where the commands start.
std::optional<BpsInfo> parse(const QByteArray &patch, qsizetype *body, QString *err)
{
    const auto *p = reinterpret_cast<const uchar *>(patch.constData());
    const qsizetype n = patch.size();
    if (n < 4 + 3 + 12 || std::memcmp(p, "BPS1", 4) != 0) {
        *err = QStringLiteral("not a BPS patch");
        return std::nullopt;
    }
    const quint32 want = readLE32(p + n - 4);
    const quint32 got = crc32(patch.constData(), n - 4);
    if (want != got) {
        *err = QStringLiteral("the patch is damaged (its CRC32 is %1, it should be %2)").arg(hex32(got), hex32(want));
        return std::nullopt;
    }
    const qsizetype end = n - 12;
    qsizetype pos = 4;
    quint64 ss, ts, ms;
    if (!getVar(p, end, &pos, &ss) || !getVar(p, end, &pos, &ts) || !getVar(p, end, &pos, &ms)
        || ss > quint64(kBpsMaxFile) || ts > quint64(kBpsMaxFile) || ms > quint64(end - pos)) {
        *err = QStringLiteral("the patch's header is invalid");
        return std::nullopt;
    }
    BpsInfo i;
    i.sourceSize = qint64(ss);
    i.targetSize = qint64(ts);
    i.metadata = patch.mid(pos, qsizetype(ms));
    i.sourceCrc = readLE32(p + n - 12);
    i.targetCrc = readLE32(p + n - 8);
    *body = pos + qsizetype(ms);
    return i;
}

} // namespace

quint32 crc32(const char *data, qsizetype len, quint32 crc)
{
    return quint32(::crc32_z(crc, reinterpret_cast<const Bytef *>(data), size_t(len)));
}

bool isBpsPath(const QString &path) { return path.endsWith(QLatin1String(".bps"), Qt::CaseInsensitive); }

std::optional<BpsInfo> bpsInfo(const QByteArray &patch, QString *err)
{
    qsizetype body;
    return parse(patch, &body, err);
}

std::optional<BpsInfo> bpsInfoFile(const QString &path, QString *err)
{
    QFile f(path);
    if (!f.open(QIODevice::ReadOnly)) {
        *err = QStringLiteral("cannot read %1: %2").arg(path, f.errorString());
        return std::nullopt;
    }
    return bpsInfo(f.readAll(), err);
}

namespace {

// Where the commands' output goes: written into a buffer (or a mapped
// file), or compared with the file the patch should make.
struct WriteOut {
    uchar *o;
    bool put(qint64 at, const uchar *src, qint64 l)
    {
        std::memcpy(o + at, src, size_t(l));
        return true;
    }
    bool copy(qint64 at, qint64 from, qint64 l)
    {
        // Byte by byte: the ranges may overlap (a repeated run).
        for (qint64 k = 0; k < l; ++k)
            o[at + k] = o[from + k];
        return true;
    }
};
struct CompareOut {
    const uchar *want;
    bool put(qint64 at, const uchar *src, qint64 l) { return std::memcmp(want + at, src, size_t(l)) == 0; }
    bool copy(qint64 at, qint64 from, qint64 l)
    {
        // What came before matched, so it is `want` itself.
        for (qint64 k = 0; k < l; ++k)
            if (want[at + k] != want[from + k])
                return false;
        return true;
    }
};

bool checkSource(const BpsInfo &info, const uchar *s, qint64 S, QString *err)
{
    if (S != info.sourceSize) {
        *err = QStringLiteral("the file is %1 bytes; the patch is for a file of %2 bytes").arg(S).arg(info.sourceSize);
        return false;
    }
    const quint32 sc = crc32(reinterpret_cast<const char *>(s), S);
    if (sc != info.sourceCrc) {
        *err = QStringLiteral("the file is not the one the patch was made for (CRC32 %1, the patch wants %2)")
                   .arg(hex32(sc), hex32(info.sourceCrc));
        return false;
    }
    return true;
}

// Runs the commands into `out` (T bytes); the source is checked already.
template <typename Out>
bool run(const QByteArray &patch, const BpsInfo &info, qsizetype pos, const uchar *s, qint64 S, Out &out, QString *err)
{
    const auto *p = reinterpret_cast<const uchar *>(patch.constData());
    const qsizetype end = patch.size() - 12;
    const qint64 T = info.targetSize;
    qint64 o = 0, srcRel = 0, tgtRel = 0;
    const auto bad = [err](const char *what) {
        *err = QStringLiteral("the patch is invalid (%1)").arg(QLatin1String(what));
        return false;
    };
    const auto differs = [err] {
        *err = QStringLiteral("the result differs");
        return false;
    };
    while (pos < end) {
        quint64 data;
        if (!getVar(p, end, &pos, &data))
            return bad("truncated command");
        const quint64 len = (data >> 2) + 1;
        if (len > quint64(T - o))
            return bad("writes past the end of the file");
        const qint64 l = qint64(len);
        switch (data & 3) {
        case 0:  // SourceRead
            if (o + l > S)
                return bad("reads past the end of the source");
            if (!out.put(o, s + o, l))
                return differs();
            break;
        case 1:  // TargetRead
            if (l > end - pos)
                return bad("truncated data");
            if (!out.put(o, p + pos, l))
                return differs();
            pos += l;
            break;
        default: {  // SourceCopy, TargetCopy
            quint64 d;
            if (!getVar(p, end, &pos, &d) || (d >> 1) > (quint64(1) << 41))
                return bad("bad copy offset");
            const qint64 off = (d & 1) ? -qint64(d >> 1) : qint64(d >> 1);
            if ((data & 3) == 2) {
                srcRel += off;
                if (srcRel < 0 || srcRel + l > S)
                    return bad("copies from outside the source");
                if (!out.put(o, s + srcRel, l))
                    return differs();
                srcRel += l;
            } else {
                tgtRel += off;
                if (tgtRel < 0 || tgtRel >= o)
                    return bad("copies from outside the written output");
                if (!out.copy(o, tgtRel, l))
                    return differs();
                tgtRel += l;
            }
        }
        }
        o += l;
    }
    if (o != T)
        return bad("the result is too short");
    return true;
}

bool checkTarget(const BpsInfo &info, const uchar *t, QString *err)
{
    const quint32 tc = crc32(reinterpret_cast<const char *>(t), info.targetSize);
    if (tc == info.targetCrc)
        return true;
    *err = QStringLiteral("the patched file's CRC32 is %1, the patch says %2 (damaged patch)")
               .arg(hex32(tc), hex32(info.targetCrc));
    return false;
}

const uchar *bytes(const QByteArray &b) { return reinterpret_cast<const uchar *>(b.constData()); }

} // namespace

std::optional<QByteArray> bpsApply(const QByteArray &patch, const QByteArray &source, QString *err)
{
    qsizetype pos;
    const auto info = parse(patch, &pos, err);
    if (!info)
        return std::nullopt;
    // The size comes from the patch, and the patch can be anyone's; the
    // source is checked first, so a patch for another file allocates nothing.
    if (!checkSource(*info, bytes(source), source.size(), err))
        return std::nullopt;
    QByteArray target;
    try {
        target = QByteArray(qsizetype(info->targetSize), Qt::Uninitialized);
    } catch (const std::bad_alloc &) {
        *err = QStringLiteral("the patch makes a file of %1 bytes, which does not fit in memory").arg(info->targetSize);
        return std::nullopt;
    }
    WriteOut out{reinterpret_cast<uchar *>(target.data())};
    if (!run(patch, *info, pos, bytes(source), source.size(), out, err) || !checkTarget(*info, bytes(target), err))
        return std::nullopt;
    return target;
}

bool bpsReproduces(const QByteArray &patch, const uchar *source, qint64 sourceSize, const uchar *target,
                   qint64 targetSize, QString *err)
{
    qsizetype pos;
    const auto info = parse(patch, &pos, err);
    if (!info)
        return false;
    if (info->targetSize != targetSize) {
        *err = QStringLiteral("the patch makes %1 bytes, not %2").arg(info->targetSize).arg(targetSize);
        return false;
    }
    CompareOut out{target};
    return checkSource(*info, source, sourceSize, err) && run(patch, *info, pos, source, sourceSize, out, err) && checkTarget(*info, target, err);
}

QByteArray bpsMake(const QByteArray &source, const QByteArray &target, BpsMethod method)
{
    return bpsMake(bytes(source), source.size(), bytes(target), target.size(), method);
}

namespace {

void header(QByteArray &out, qint64 S, qint64 T)
{
    out = QByteArray("BPS1");
    putVar(out, quint64(S));
    putVar(out, quint64(T));
    putVar(out, 0);
}

void trailer(QByteArray &out, const uchar *s, qint64 S, const uchar *t, qint64 T)
{
    putLE32(out, crc32(reinterpret_cast<const char *>(s), S));
    putLE32(out, crc32(reinterpret_cast<const char *>(t), T));
    putLE32(out, crc32(out));
}

// Same offsets only: SourceRead where the bytes match, TargetRead where
// they do not. Linear, and needs no memory beyond the patch.
QByteArray makeLinear(const uchar *s, qint64 S, const uchar *t, qint64 T)
{
    QByteArray out;
    header(out, S, T);
    const qint64 common = qMin(S, T);
    // A run of equal bytes shorter than this is cheaper sent as data.
    constexpr qint64 kMinRead = 4;
    qint64 pos = 0, lit = -1;
    const auto flush = [&](qint64 upTo) {
        if (lit < 0)
            return;
        putVar(out, (quint64(upTo - lit - 1) << 2) | 1);
        out.append(reinterpret_cast<const char *>(t + lit), qsizetype(upTo - lit));
        lit = -1;
    };
    while (pos < common) {
        qint64 n = 0;
        // Eight bytes at a time through the long equal stretches.
        while (pos + n + 8 <= common && std::memcmp(s + pos + n, t + pos + n, 8) == 0)
            n += 8;
        while (pos + n < common && s[pos + n] == t[pos + n])
            ++n;
        if (n >= kMinRead || (n > 0 && pos + n == T)) {
            flush(pos);
            putVar(out, quint64(n - 1) << 2);
            pos += n;
        } else {
            if (lit < 0)
                lit = pos;
            pos += qMax<qint64>(n, 1);
        }
    }
    if (pos < T && lit < 0)
        lit = pos;
    flush(T);
    trailer(out, s, S, t, T);
    return out;
}

} // namespace

bool bpsLinearFor(qint64 S, qint64 T) { return qMax(S, T) > kBpsSearchMax || (S == T && S > kBpsSearchMax / 8); }

QByteArray bpsMake(const uchar *s, qint64 S, const uchar *t, qint64 T, BpsMethod method)
{
    if (method == BpsMethod::Auto)
        method = bpsLinearFor(S, T) ? BpsMethod::Linear : BpsMethod::Search;
    if (method == BpsMethod::Linear || qMax(S, T) >= qint64(INT32_MAX))   // the search indexes with qint32
        return makeLinear(s, S, t, T);
    constexpr int K = 8;           // bytes hashed per position
    constexpr int kChain = 32;     // candidates tried per position

    QByteArray out;
    header(out, S, T);
    int bits = 12;
    while (bits < 22 && (qsizetype(1) << bits) < qMax(S, T))
        ++bits;
    const auto hash = [bits](const uchar *q) {
        quint64 v;
        std::memcpy(&v, q, 8);
        return size_t((v * 0x9E3779B97F4A7C15ull) >> (64 - bits));
    };
    std::vector<qint32> sHead(size_t(1) << bits, -1), tHead(size_t(1) << bits, -1);
    std::vector<qint32> sPrev(size_t(qMax<qsizetype>(S, 0))), tPrev(size_t(qMax<qsizetype>(T, 0)));
    for (qsizetype i = 0; i + K <= S; ++i) {
        const size_t h = hash(s + i);
        sPrev[size_t(i)] = sHead[h];
        sHead[h] = qint32(i);
    }
    qsizetype tIndexed = 0;

    qsizetype pos = 0, litStart = -1;
    qint64 srcRel = 0, tgtRel = 0;
    const auto flush = [&] {
        if (litStart < 0)
            return;
        const qsizetype n = pos - litStart;
        putVar(out, (quint64(n - 1) << 2) | 1);
        out.append(reinterpret_cast<const char *>(t + litStart), n);
        litStart = -1;
    };
    const auto offsetCode = [](qint64 off) { return off < 0 ? (quint64(-off) << 1) | 1 : quint64(off) << 1; };

    while (pos < T) {
        qsizetype sr = 0;
        while (pos + sr < T && pos + sr < S && s[pos + sr] == t[pos + sr])
            ++sr;
        qsizetype best = 0, bestAt = 0;
        int kind = 0;
        if (sr < 64 && pos + K <= T) {
            const size_t h = hash(t + pos);
            int n = 0;
            for (qint32 c = sHead[h]; c >= 0 && n < kChain; c = sPrev[size_t(c)], ++n) {
                qsizetype l = 0;
                while (pos + l < T && c + l < S && s[c + l] == t[pos + l])
                    ++l;
                if (l > best) {
                    best = l;
                    bestAt = c;
                    kind = 2;
                }
            }
            for (; tIndexed < pos && tIndexed + K <= T; ++tIndexed) {
                const size_t th = hash(t + tIndexed);
                tPrev[size_t(tIndexed)] = tHead[th];
                tHead[th] = qint32(tIndexed);
            }
            n = 0;
            for (qint32 c = tHead[h]; c >= 0 && n < kChain; c = tPrev[size_t(c)], ++n) {
                qsizetype l = 0;
                while (pos + l < T && t[c + l] == t[pos + l])
                    ++l;
                if (l > best) {
                    best = l;
                    bestAt = c;
                    kind = 3;
                }
            }
        }
        // Bytes saved over sending them as literals.
        const qint64 readGain = qint64(sr) - varLen(quint64(qMax<qsizetype>(sr, 1) - 1) << 2);
        qint64 copyGain = 0;
        if (kind) {
            const qint64 off = bestAt - (kind == 2 ? srcRel : tgtRel);
            copyGain = qint64(best) - varLen(quint64(best - 1) << 2) - varLen(offsetCode(off));
        }
        if (readGain < 2 && copyGain < 2) {
            if (litStart < 0)
                litStart = pos;
            ++pos;
            continue;
        }
        flush();
        if (readGain >= copyGain) {
            putVar(out, quint64(sr - 1) << 2);
            pos += sr;
        } else {
            qint64 &rel = kind == 2 ? srcRel : tgtRel;
            putVar(out, (quint64(best - 1) << 2) | quint64(kind));
            putVar(out, offsetCode(bestAt - rel));
            rel = bestAt + best;
            pos += best;
        }
    }
    flush();
    trailer(out, s, S, t, T);
    return out;
}

QString foldCase(const QString &dir, const QString &rel)
{
    QString cur = dir, done;
    const QStringList parts = rel.split(QLatin1Char('/'), Qt::SkipEmptyParts);
    for (int i = 0; i < parts.size(); ++i) {
        QString name = parts[i];
        if (!QFileInfo::exists(cur + QLatin1Char('/') + name)) {
            const QStringList entries = QDir(cur).entryList(QDir::AllEntries | QDir::Hidden | QDir::System | QDir::NoDotAndDotDot);
            bool found = false;
            for (const QString &e : entries)
                if (e.compare(name, Qt::CaseInsensitive) == 0) {
                    name = e;
                    found = true;
                    break;
                }
            if (!found) {
                const QStringList rest = parts.mid(i);
                return done + (done.isEmpty() ? QString() : QStringLiteral("/")) + rest.join(QLatin1Char('/'));
            }
        }
        cur += QLatin1Char('/') + name;
        done += (done.isEmpty() ? QString() : QStringLiteral("/")) + name;
    }
    return done;
}

bool MappedFile::open(const QString &path, QString *err)
{
    m_file.setFileName(path);
    if (!m_file.open(QIODevice::ReadOnly)) {
        *err = QStringLiteral("cannot read %1: %2").arg(path, m_file.errorString());
        return false;
    }
    m_size = m_file.size();
    if (m_size == 0)
        return true;
    m_data = m_file.map(0, m_size);
    if (!m_data) {
        *err = QStringLiteral("cannot map %1: %2").arg(path, m_file.errorString());
        return false;
    }
    return true;
}

bool bpsApplyFile(const QString &patch, const QString &dir, const QString &rel, QString *written, QString *err)
{
    QFile pf(patch);
    if (!pf.open(QIODevice::ReadOnly)) {
        *err = QStringLiteral("cannot read %1: %2").arg(patch, pf.errorString());
        return false;
    }
    const QByteArray pb = pf.readAll();
    QString why;
    const auto safe = safeEntryPath(rel, &why);
    if (!safe || safe->isEmpty()) {
        *err = QStringLiteral("file '%1' is not a valid path (%2)").arg(rel, why.isEmpty() ? QStringLiteral("empty") : why);
        return false;
    }
    const QString r = foldCase(dir, *safe);
    if (!resolvesInside(dir, r)) {
        *err = QStringLiteral("%1 leads outside the work dir").arg(r);
        return false;
    }
    qsizetype pos;
    QString e;
    const auto info = parse(pb, &pos, &e);
    if (!info) {
        *err = QStringLiteral("%1: %2").arg(r, e);
        return false;
    }
    const QString path = dir + QLatin1Char('/') + r;
    const QFileInfo fi(path);
    const bool exists = fi.exists() || fi.isSymLink();
    MappedFile src;
    QFileDevice::Permissions perms = QFile::ReadOwner | QFile::WriteOwner | QFile::ReadGroup | QFile::ReadOther;
    if (exists) {
        if (fi.isSymLink() || !fi.isFile()) {
            *err = QStringLiteral("%1 is not a regular file").arg(r);
            return false;
        }
        if (!src.open(path, &e)) {
            *err = e;
            return false;
        }
        perms = fi.permissions();
    } else if (info->sourceSize != 0) {
        *err = QStringLiteral("%1 is not in the work dir").arg(r);
        return false;
    }
    if (!checkSource(*info, src.data(), src.size(), &e)) {
        *err = QStringLiteral("%1: %2").arg(r, e);
        return false;
    }
    if (!exists && !QDir().mkpath(fi.absolutePath())) {
        *err = QStringLiteral("cannot create the folder for %1").arg(r);
        return false;
    }
    // The result goes straight into a new file beside it, mapped; the
    // file is replaced only once that is complete and checked.
    QTemporaryFile tf(fi.absolutePath() + QStringLiteral("/.") + fi.fileName() + QStringLiteral(".XXXXXX"));
    const auto writeFail = [&](const QString &what) {
        *err = QStringLiteral("cannot write %1: %2").arg(r, what);
        return false;
    };
    if (!tf.open())
        return writeFail(tf.errorString());
    const qint64 T = info->targetSize;
    if (T > 0) {
        // Reserved first: a mapped write to a full disk would end the process.
        if (const int rc = ::posix_fallocate(tf.handle(), 0, off_t(T)); rc != 0 && rc != EOPNOTSUPP && rc != EINVAL)
            return writeFail(QString::fromLocal8Bit(std::strerror(rc)));
        if (!tf.resize(T))
            return writeFail(tf.errorString());
        uchar *o = tf.map(0, T);
        if (!o)
            return writeFail(tf.errorString());
        WriteOut out{o};
        const bool ok = run(pb, *info, pos, src.data(), src.size(), out, &e) && checkTarget(*info, o, &e);
        tf.unmap(o);
        if (!ok) {
            *err = QStringLiteral("%1: %2").arg(r, e);
            return false;
        }
    } else if (WriteOut none{nullptr}; !run(pb, *info, pos, src.data(), src.size(), none, &e) || !checkTarget(*info, nullptr, &e)) {
        *err = QStringLiteral("%1: %2").arg(r, e);
        return false;
    }
    if (!tf.flush() || ::fsync(tf.handle()) != 0)
        return writeFail(tf.errorString());
    tf.setPermissions(perms);
    if (::rename(QFile::encodeName(tf.fileName()).constData(), QFile::encodeName(path).constData()) != 0)
        return writeFail(QString::fromLocal8Bit(std::strerror(errno)));
    tf.setAutoRemove(false);
    *written = r;
    return true;
}

} // namespace tb
