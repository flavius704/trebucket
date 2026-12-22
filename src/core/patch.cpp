// SPDX-License-Identifier: EUPL-1.2
#include "patch.h"
#include "archive.h"
#include "bps.h"

#include <QCryptographicHash>
#include <QDir>
#include <QDirIterator>
#include <QFile>
#include <QFileInfo>
#include <QMap>
#include <QRegularExpression>
#include <QSet>

#include <algorithm>
#include <array>
#include <cstring>
#include <memory>
#include <vector>
#include <zlib.h>

namespace tb {

namespace {

// ---- parsed form ------------------------------------------------------------

struct HunkLine {
    char op;          // ' ', '-', '+'
    QByteArray text;  // with its '\n', unless "\ No newline at end of file"
};

struct Hunk {
    qint64 oldStart = 0, oldCount = 1, newStart = 0, newCount = 1;
    QList<HunkLine> lines;
    int at = 0;  // line of the patch, for messages
};

struct BinaryHunk {
    bool delta = false;
    QByteArray data;  // inflated
};

struct FilePatch {
    QString oldPath, newPath;  // after strip; oldPath empty for a new file
    bool isNew = false, isDelete = false, isRename = false, isCopy = false;
    bool binary = false, binaryNoData = false;
    int oldMode = 0, newMode = 0;
    QByteArray oldHash, newHash;  // hex from the index line
    BinaryHunk forward;
    QList<Hunk> hunks;
    QString name() const { return isDelete ? oldPath : newPath; }
};

QByteArray chompCR(QByteArray l)
{
    if (l.endsWith('\r'))
        l.chop(1);
    return l;
}

// git quotes a path with special characters as a C string.
QString unquote(const QByteArray &s, bool *ok = nullptr)
{
    if (ok)
        *ok = true;
    if (s.size() < 2 || !s.startsWith('"') || !s.endsWith('"'))
        return QString::fromUtf8(s);
    QByteArray b;
    const QByteArray in = s.mid(1, s.size() - 2);
    for (qsizetype i = 0; i < in.size(); ++i) {
        if (in[i] != '\\' || i + 1 >= in.size()) {
            b += in[i];
            continue;
        }
        const char c = in[++i];
        if (c >= '0' && c <= '7' && i + 2 < in.size()) {
            b += char(((c - '0') << 6) | ((in[i + 1] - '0') << 3) | (in[i + 2] - '0'));
            i += 2;
        } else {
            switch (c) {
            case 'n': b += '\n'; break;
            case 't': b += '\t'; break;
            case 'a': b += '\a'; break;
            case 'b': b += '\b'; break;
            case 'f': b += '\f'; break;
            case 'r': b += '\r'; break;
            case 'v': b += '\v'; break;
            default: b += c;
            }
        }
    }
    return QString::fromUtf8(b);
}

// Splits off a leading C-quoted string; `rest` is what follows it.
bool takeQuoted(const QByteArray &s, QByteArray *quoted, QByteArray *rest)
{
    if (!s.startsWith('"'))
        return false;
    for (qsizetype i = 1; i < s.size(); ++i) {
        if (s[i] == '\\') {
            ++i;
            continue;
        }
        if (s[i] == '"') {
            *quoted = s.left(i + 1);
            *rest = s.mid(i + 1);
            return true;
        }
    }
    return false;
}

QString stripComponents(QString s, int p)
{
    for (int k = 0; k < p; ++k) {
        const qsizetype i = s.indexOf(QLatin1Char('/'));
        if (i < 0)
            return {};
        s = s.mid(i + 1);
        while (s.startsWith(QLatin1Char('/')))
            s.remove(0, 1);
    }
    return s;
}

// "a/x b/x" → "x" (strip 1). Unquoted names may hold spaces, so the split
// is where both halves name the same path; for a rename they differ and the
// names come from the rename lines instead.
QString gitHeaderName(const QByteArray &h, int strip)
{
    QByteArray q, rest;
    if (takeQuoted(h, &q, &rest)) {
        const QString a = stripComponents(unquote(q), strip);
        QByteArray r = rest.trimmed(), q2, rest2;
        const QString b = stripComponents(takeQuoted(r, &q2, &rest2) ? unquote(q2) : QString::fromUtf8(r), strip);
        return a == b ? a : QString();
    }
    for (qsizetype sp = h.indexOf(' '); sp > 0; sp = h.indexOf(' ', sp + 1)) {
        const QString a = stripComponents(QString::fromUtf8(h.left(sp)), strip);
        const QByteArray r = h.mid(sp + 1);
        QByteArray q2, rest2;
        const QString b = stripComponents(takeQuoted(r, &q2, &rest2) ? unquote(q2) : QString::fromUtf8(r), strip);
        if (!a.isEmpty() && a == b)
            return a;
    }
    return {};
}

// "--- path<TAB>timestamp"
QString traditionalName(QByteArray s)
{
    s = chompCR(s);
    while (s.startsWith(' '))
        s.remove(0, 1);
    QByteArray q, rest;
    if (takeQuoted(s, &q, &rest))
        return unquote(q);
    const qsizetype tab = s.indexOf('\t');
    if (tab >= 0)
        s.truncate(tab);
    return QString::fromUtf8(s.trimmed());
}

// ---- base85 and zlib --------------------------------------------------------

const char kB85[] = "0123456789ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz!#$%&()*+-;<=>?@^_`{|}~";

int b85Value(char c)
{
    static const auto table = [] {
        std::array<signed char, 256> t;
        t.fill(-1);
        for (int i = 0; i < 85; ++i)
            t[uchar(kB85[i])] = static_cast<signed char>(i);
        return t;
    }();
    return table[uchar(c)];
}

bool b85Decode(const QByteArray &in, qsizetype len, QByteArray *out)
{
    if (in.size() != (len + 3) / 4 * 5)
        return false;
    for (qsizetype i = 0; i < in.size(); i += 5) {
        quint64 acc = 0;
        for (int j = 0; j < 5; ++j) {
            const int v = b85Value(in[i + j]);
            if (v < 0)
                return false;
            acc = acc * 85 + quint64(v);
        }
        if (acc > 0xffffffffull)
            return false;
        for (int j = 3; j >= 0 && len > 0; --j, --len)
            out->append(char((acc >> (8 * j)) & 0xff));
    }
    return true;
}

QByteArray b85Lines(const QByteArray &data)
{
    QByteArray out;
    for (qsizetype i = 0; i < data.size(); i += 52) {
        const qsizetype n = qMin<qsizetype>(52, data.size() - i);
        out += char(n <= 26 ? 'A' + n - 1 : 'a' + n - 27);
        for (qsizetype g = 0; g < n; g += 4) {
            quint32 acc = 0;
            for (int j = 0; j < 4; ++j)
                acc = (acc << 8) | (g + j < n ? uchar(data[i + g + j]) : 0);
            char buf[5];
            for (int j = 4; j >= 0; --j) {
                buf[j] = kB85[acc % 85];
                acc /= 85;
            }
            out.append(buf, 5);
        }
        out += '\n';
    }
    return out;
}

std::optional<QByteArray> inflate(const QByteArray &in, qint64 size)
{
    // Deflate packs at most 1032 to 1: a size beyond that is not this
    // data's, and is not allocated for.
    if (size < 0 || size > (qint64(1) << 31) || size / 1040 > in.size())
        return std::nullopt;
    QByteArray out(qsizetype(size), Qt::Uninitialized);
    z_stream z{};
    if (inflateInit(&z) != Z_OK)
        return std::nullopt;
    z.next_in = reinterpret_cast<Bytef *>(const_cast<char *>(in.constData()));
    z.avail_in = uInt(in.size());
    z.next_out = reinterpret_cast<Bytef *>(out.data());
    z.avail_out = uInt(out.size());
    const int r = ::inflate(&z, Z_FINISH);
    const bool ok = r == Z_STREAM_END && z.total_out == uLong(size);
    inflateEnd(&z);
    if (!ok)
        return std::nullopt;
    return out;
}

QByteArray deflate(const QByteArray &in)
{
    uLongf n = compressBound(uLong(in.size()));
    QByteArray out(qsizetype(n), Qt::Uninitialized);
    if (compress2(reinterpret_cast<Bytef *>(out.data()), &n, reinterpret_cast<const Bytef *>(in.constData()),
                  uLong(in.size()), Z_BEST_COMPRESSION) != Z_OK)
        return {};
    out.truncate(qsizetype(n));
    return out;
}

// ---- git delta ------------------------------------------------------------

bool deltaVar(const uchar *&p, const uchar *end, quint64 *out)
{
    quint64 v = 0;
    int shift = 0;
    uchar c;
    do {
        if (p >= end || shift > 63)
            return false;
        c = *p++;
        v |= quint64(c & 0x7f) << shift;
        shift += 7;
    } while (c & 0x80);
    *out = v;
    return true;
}

std::optional<QByteArray> applyDelta(const QByteArray &src, const QByteArray &delta, QString *err)
{
    const auto *p = reinterpret_cast<const uchar *>(delta.constData());
    const uchar *end = p + delta.size();
    quint64 srcSize, dstSize;
    if (!deltaVar(p, end, &srcSize) || !deltaVar(p, end, &dstSize)) {
        *err = QStringLiteral("damaged binary delta");
        return std::nullopt;
    }
    if (srcSize != quint64(src.size())) {
        *err = QStringLiteral("the binary delta is for a file of %1 bytes, not %2").arg(srcSize).arg(src.size());
        return std::nullopt;
    }
    if (dstSize > (quint64(1) << 31)) {
        *err = QStringLiteral("damaged binary delta");
        return std::nullopt;
    }
    QByteArray out;
    out.reserve(qsizetype(dstSize));
    while (p < end) {
        const uchar cmd = *p++;
        if (cmd & 0x80) {
            quint64 off = 0, size = 0;
            for (int i = 0; i < 4; ++i)
                if (cmd & (1 << i)) {
                    if (p >= end)
                        return *err = QStringLiteral("damaged binary delta"), std::nullopt;
                    off |= quint64(*p++) << (8 * i);
                }
            for (int i = 0; i < 3; ++i)
                if (cmd & (0x10 << i)) {
                    if (p >= end)
                        return *err = QStringLiteral("damaged binary delta"), std::nullopt;
                    size |= quint64(*p++) << (8 * i);
                }
            if (size == 0)
                size = 0x10000;
            if (off + size > srcSize || quint64(out.size()) + size > dstSize)
                return *err = QStringLiteral("damaged binary delta"), std::nullopt;
            out.append(src.constData() + off, qsizetype(size));
        } else if (cmd) {
            if (end - p < cmd || quint64(out.size()) + cmd > dstSize)
                return *err = QStringLiteral("damaged binary delta"), std::nullopt;
            out.append(reinterpret_cast<const char *>(p), cmd);
            p += cmd;
        } else {
            return *err = QStringLiteral("damaged binary delta"), std::nullopt;
        }
    }
    if (quint64(out.size()) != dstSize)
        return *err = QStringLiteral("damaged binary delta"), std::nullopt;
    return out;
}

void putDeltaVar(QByteArray &o, quint64 v)
{
    while (v >= 0x80) {
        o += char((v & 0x7f) | 0x80);
        v >>= 7;
    }
    o += char(v);
}

// Greedy: copies from the source found through a hash of 8-byte runs,
// everything else inserted.
QByteArray makeDelta(const QByteArray &source, const QByteArray &target)
{
    constexpr int K = 8, kChain = 32;
    constexpr qsizetype kMaxCopy = 0x10000;
    const auto *s = reinterpret_cast<const uchar *>(source.constData());
    const auto *t = reinterpret_cast<const uchar *>(target.constData());
    const qsizetype S = source.size(), T = target.size();
    QByteArray out;
    putDeltaVar(out, quint64(S));
    putDeltaVar(out, quint64(T));

    int bits = 12;
    while (bits < 22 && (qsizetype(1) << bits) < S)
        ++bits;
    const auto hash = [bits](const uchar *q) {
        quint64 v;
        std::memcpy(&v, q, 8);
        return size_t((v * 0x9E3779B97F4A7C15ull) >> (64 - bits));
    };
    std::vector<qint32> head(size_t(1) << bits, -1), prev(size_t(qMax<qsizetype>(S, 0)));
    for (qsizetype i = 0; i + K <= S; ++i) {
        const size_t h = hash(s + i);
        prev[size_t(i)] = head[h];
        head[h] = qint32(i);
    }
    qsizetype pos = 0, litStart = -1;
    const auto flush = [&] {
        while (litStart >= 0 && litStart < pos) {
            const qsizetype n = qMin<qsizetype>(127, pos - litStart);
            out += char(n);
            out.append(target.constData() + litStart, n);
            litStart += n;
        }
        litStart = -1;
    };
    while (pos < T) {
        qsizetype best = 0, bestAt = 0;
        if (pos + K <= T && S >= K) {
            int n = 0;
            for (qint32 c = head[hash(t + pos)]; c >= 0 && n < kChain; c = prev[size_t(c)], ++n) {
                qsizetype l = 0;
                while (pos + l < T && c + l < S && s[c + l] == t[pos + l])
                    ++l;
                if (l > best) {
                    best = l;
                    bestAt = c;
                }
            }
        }
        if (best < K) {
            if (litStart < 0)
                litStart = pos;
            ++pos;
            continue;
        }
        flush();
        while (best > 0) {
            const qsizetype n = qMin(best, kMaxCopy);
            uchar cmd = 0x80;
            QByteArray args;
            for (int i = 0; i < 4; ++i)
                if (const uchar b = uchar(quint64(bestAt) >> (8 * i)); b) {
                    cmd |= uchar(1 << i);
                    args += char(b);
                }
            for (int i = 0; i < 3; ++i)
                if (const uchar b = uchar(quint64(n) >> (8 * i)); b) {
                    cmd |= uchar(0x10 << i);
                    args += char(b);
                }
            out += char(cmd);
            out += args;
            bestAt += n;
            pos += n;
            best -= n;
        }
    }
    flush();
    return out;
}

QByteArray blobHash(const QByteArray &data)
{
    QCryptographicHash h(QCryptographicHash::Sha1);
    h.addData(QByteArray("blob ") + QByteArray::number(data.size()) + '\0');
    h.addData(data);
    return h.result().toHex();
}

bool hashMatches(const QByteArray &want, const QByteArray &data)
{
    if (want.isEmpty() || want.count('0') == want.size())
        return true;  // nothing to check
    return blobHash(data).startsWith(want.toLower());
}

// ---- parser -----------------------------------------------------------------

class Parser {
public:
    Parser(const QByteArray &text, int strip) : m_strip(strip)
    {
        m_lines = text.split('\n');
        if (!m_lines.isEmpty() && m_lines.last().isEmpty())
            m_lines.removeLast();
    }

    std::optional<QList<FilePatch>> run(QString *err)
    {
        QList<FilePatch> out;
        while (m_i < m_lines.size()) {
            const QByteArray &l = m_lines[m_i];
            std::optional<FilePatch> fp;
            if (l.startsWith("diff --git ")) {
                fp = git(err);
            } else if (l.startsWith("--- ") && m_i + 2 < m_lines.size() && m_lines[m_i + 1].startsWith("+++ ")
                       && m_lines[m_i + 2].startsWith("@@ ")) {
                fp = traditional(err);
            } else {
                ++m_i;  // anything else (mail headers, "Index:", "Only in") is not part of a patch
                continue;
            }
            if (!fp)
                return std::nullopt;
            out << *fp;
        }
        if (out.isEmpty()) {
            *err = QStringLiteral("no patch found (not a unified diff or git diff)");
            return std::nullopt;
        }
        return out;
    }

private:
    QString fail(QString *err, const QString &msg)
    {
        *err = QStringLiteral("line %1: %2").arg(m_i + 1).arg(msg);
        return *err;
    }

    QString path(const QString &p, int strip, QString *err, bool *ok)
    {
        const QString s = stripComponents(p, strip);
        if (s.isEmpty()) {
            *ok = false;
            fail(err, QStringLiteral("'%1' has fewer than %2 leading folders to strip").arg(p).arg(strip));
        }
        return s;
    }

    std::optional<FilePatch> traditional(QString *err)
    {
        FilePatch fp;
        const QString a = traditionalName(m_lines[m_i].mid(4)), b = traditionalName(m_lines[m_i + 1].mid(4));
        m_i += 2;
        fp.isNew = a == QLatin1String("/dev/null");
        fp.isDelete = b == QLatin1String("/dev/null");
        bool ok = true;
        const QString sa = fp.isNew ? QString() : path(a, m_strip, err, &ok);
        const QString sb = fp.isDelete ? QString() : path(b, m_strip, err, &ok);
        if (!ok)
            return std::nullopt;
        // Like git: the old name, unless the new one is a shorter form of it
        // ("file.orig" → "file").
        QString name = sa.isEmpty() ? sb : sb.isEmpty() ? sa : (sb.size() < sa.size() && sa.startsWith(sb)) ? sb : sa;
        fp.oldPath = fp.isNew ? QString() : name;
        fp.newPath = fp.isDelete ? QString() : name;
        while (m_i < m_lines.size() && m_lines[m_i].startsWith("@@ ")) {
            if (!hunk(&fp, err))
                return std::nullopt;
        }
        return fp;
    }

    std::optional<FilePatch> git(QString *err)
    {
        FilePatch fp;
        const QString headerName = gitHeaderName(chompCR(m_lines[m_i].mid(11)), m_strip);
        QString minusName, plusName;
        bool ok = true, body = false;
        ++m_i;
        while (m_i < m_lines.size()) {
            const QByteArray l = chompCR(m_lines[m_i]);
            const auto arg = [&](const char *prefix) { return l.mid(qsizetype(std::strlen(prefix))); };
            const auto mode = [&](const char *prefix) { return arg(prefix).trimmed().toInt(nullptr, 8); };
            if (l.startsWith("diff --git ")) {
                break;
            } else if (l.startsWith("@@ ")) {
                if (!hunk(&fp, err))
                    return std::nullopt;
                body = true;
                continue;
            } else if (body) {
                break;  // a mail signature or other trailing text
            } else if (l.startsWith("old mode ")) {
                fp.oldMode = mode("old mode ");
            } else if (l.startsWith("new mode ")) {
                fp.newMode = mode("new mode ");
            } else if (l.startsWith("deleted file mode ")) {
                fp.isDelete = true;
                fp.oldMode = mode("deleted file mode ");
            } else if (l.startsWith("new file mode ")) {
                fp.isNew = true;
                fp.newMode = mode("new file mode ");
            } else if (l.startsWith("rename from ") || l.startsWith("copy from ")) {
                (l.startsWith("rename") ? fp.isRename : fp.isCopy) = true;
                fp.oldPath = path(unquote(arg(l.startsWith("rename") ? "rename from " : "copy from ")),
                                  qMax(0, m_strip - 1), err, &ok);
            } else if (l.startsWith("rename to ") || l.startsWith("copy to ")) {
                (l.startsWith("rename") ? fp.isRename : fp.isCopy) = true;
                fp.newPath = path(unquote(arg(l.startsWith("rename") ? "rename to " : "copy to ")),
                                  qMax(0, m_strip - 1), err, &ok);
            } else if (l.startsWith("index ")) {
                const QList<QByteArray> parts = arg("index ").split(' ');
                const QList<QByteArray> h = parts.value(0).split('.');
                if (h.size() == 3 && h[1].isEmpty()) {  // "a..b"
                    fp.oldHash = h[0];
                    fp.newHash = h[2];
                }
                if (parts.size() > 1 && !fp.oldMode && !fp.newMode)
                    fp.oldMode = fp.newMode = parts[1].toInt(nullptr, 8);
            } else if (l.startsWith("--- ")) {
                const QString n = traditionalName(arg("--- "));
                if (n != QLatin1String("/dev/null"))
                    minusName = stripComponents(n, m_strip);
            } else if (l.startsWith("+++ ")) {
                const QString n = traditionalName(arg("+++ "));
                if (n != QLatin1String("/dev/null"))
                    plusName = stripComponents(n, m_strip);
            } else if (l == "GIT binary patch") {
                fp.binary = true;
                ++m_i;
                if (!binaryHunk(&fp.forward, err)) {
                    if (err->isEmpty())
                        fail(err, QStringLiteral("binary patch without data"));
                    return std::nullopt;
                }
                BinaryHunk reverse;  // optional; only for `git apply -R`
                if (!binaryHunk(&reverse, err) && !err->isEmpty())
                    return std::nullopt;
                body = true;
                continue;
            } else if (l.startsWith("Binary files ")) {
                fp.binary = fp.binaryNoData = true;
                body = true;
            }
            if (!ok)
                return std::nullopt;
            ++m_i;
        }
        if (!ok)
            return std::nullopt;
        if (!fp.isRename && !fp.isCopy) {
            QString name = headerName;
            if (name.isEmpty())
                name = fp.isDelete ? minusName : plusName.isEmpty() ? minusName : plusName;
            if (name.isEmpty()) {
                fail(err, QStringLiteral("cannot tell the file name from the diff --git line"));
                return std::nullopt;
            }
            fp.oldPath = fp.newPath = name;
        } else if (fp.oldPath.isEmpty() || fp.newPath.isEmpty()) {
            fail(err, QStringLiteral("rename or copy without both names"));
            return std::nullopt;
        }
        if (fp.isNew)
            fp.oldPath.clear();
        // As git: the ---/+++ names must agree with the header.
        if ((!minusName.isEmpty() && minusName != fp.oldPath) || (!plusName.isEmpty() && plusName != fp.newPath)) {
            fail(err, QStringLiteral("the ---/+++ names do not match the diff --git line"));
            return std::nullopt;
        }
        return fp;
    }

    bool binaryHunk(BinaryHunk *out, QString *err)
    {
        err->clear();
        if (m_i >= m_lines.size())
            return false;
        const QByteArray head = chompCR(m_lines[m_i]);
        static const QRegularExpression re(QStringLiteral("^(literal|delta) (\\d+)$"));
        const auto m = re.match(QString::fromLatin1(head));
        if (!m.hasMatch())
            return false;
        out->delta = m.captured(1) == QLatin1String("delta");
        const qint64 size = m.captured(2).toLongLong();
        ++m_i;
        QByteArray z;
        while (m_i < m_lines.size()) {
            const QByteArray l = chompCR(m_lines[m_i]);
            if (l.isEmpty()) {
                ++m_i;
                break;
            }
            const char c = l[0];
            const qsizetype n = c >= 'A' && c <= 'Z' ? c - 'A' + 1 : c >= 'a' && c <= 'z' ? c - 'a' + 27 : 0;
            if (!n || !b85Decode(l.mid(1), n, &z)) {
                fail(err, QStringLiteral("damaged binary patch data"));
                return false;
            }
            ++m_i;
        }
        const auto data = inflate(z, size);
        if (!data) {
            fail(err, QStringLiteral("damaged binary patch data (does not inflate to %1 bytes)").arg(size));
            return false;
        }
        out->data = *data;
        return true;
    }

    bool hunk(FilePatch *fp, QString *err)
    {
        static const QRegularExpression re(QStringLiteral("^@@ -(\\d+)(?:,(\\d+))? \\+(\\d+)(?:,(\\d+))? @@"));
        const auto m = re.match(QString::fromUtf8(chompCR(m_lines[m_i])));
        if (!m.hasMatch()) {
            fail(err, QStringLiteral("not a hunk header"));
            return false;
        }
        Hunk h;
        h.at = int(m_i + 1);
        h.oldStart = m.captured(1).toLongLong();
        h.oldCount = m.captured(2).isEmpty() ? 1 : m.captured(2).toLongLong();
        h.newStart = m.captured(3).toLongLong();
        h.newCount = m.captured(4).isEmpty() ? 1 : m.captured(4).toLongLong();
        ++m_i;
        qint64 oldLeft = h.oldCount, newLeft = h.newCount;
        const auto noEol = [&] {
            if (!h.lines.isEmpty() && h.lines.last().text.endsWith('\n'))
                h.lines.last().text.chop(1);
            ++m_i;
        };
        while ((oldLeft > 0 || newLeft > 0) && m_i < m_lines.size()) {
            const QByteArray &l = m_lines[m_i];
            const char op = l.isEmpty() ? ' ' : l[0];  // an empty line: context whose space was trimmed
            if (op == '\\') {
                noEol();
                continue;
            }
            if (op != ' ' && op != '-' && op != '+') {
                fail(err, QStringLiteral("unexpected line in a hunk (the patch is damaged or the counts in @@ are wrong)"));
                return false;
            }
            if (op != '+')
                --oldLeft;
            if (op != '-')
                --newLeft;
            if (oldLeft < 0 || newLeft < 0) {
                fail(err, QStringLiteral("hunk longer than its @@ counts"));
                return false;
            }
            h.lines.append({op, l.mid(1) + '\n'});
            ++m_i;
        }
        if (oldLeft > 0 || newLeft > 0) {
            fail(err, QStringLiteral("hunk cut short"));
            return false;
        }
        if (m_i < m_lines.size() && m_lines[m_i].startsWith('\\'))
            noEol();
        fp->hunks << h;
        return true;
    }

    QList<QByteArray> m_lines;
    qsizetype m_i = 0;
    int m_strip;
};

std::optional<QList<FilePatch>> parseText(const QByteArray &text, int strip, QString *err)
{
    if (strip < 0) {
        *err = QStringLiteral("strip must be 0 or more");
        return std::nullopt;
    }
    Parser p(text, strip);
    auto out = p.run(err);
    if (!out)
        return std::nullopt;
    // Every name must stay inside the work dir.
    for (FilePatch &fp : *out)
        for (QString *n : {&fp.oldPath, &fp.newPath}) {
            if (n->isEmpty())
                continue;
            QString why;
            const auto safe = safeEntryPath(*n, &why);
            if (!safe || safe->isEmpty()) {
                *err = QStringLiteral("'%1' is not a valid path (%2)").arg(*n, why.isEmpty() ? QStringLiteral("empty") : why);
                return std::nullopt;
            }
            *n = *safe;
        }
    return out;
}

std::optional<QList<FilePatch>> parseFile(const QString &patch, int strip, QString *err)
{
    QFile f(patch);
    if (!f.open(QIODevice::ReadOnly)) {
        *err = QStringLiteral("cannot read %1: %2").arg(patch, f.errorString());
        return std::nullopt;
    }
    return parseText(f.readAll(), strip, err);
}

// ---- applying ---------------------------------------------------------------

QList<QByteArray> splitLines(const QByteArray &data)
{
    QList<QByteArray> out;
    qsizetype start = 0;
    while (start < data.size()) {
        qsizetype nl = data.indexOf('\n', start);
        if (nl < 0)
            nl = data.size() - 1;
        out << data.mid(start, nl - start + 1);
        start = nl + 1;
    }
    return out;
}

bool applyHunks(const QString &name, const QList<Hunk> &hunks, QByteArray *data, QString *err)
{
    QList<QByteArray> img = splitLines(*data);
    for (int n = 0; n < hunks.size(); ++n) {
        const Hunk &h = hunks[n];
        QList<QByteArray> pre, post;
        int leading = 0, trailing = 0;
        bool seenChange = false;
        for (const HunkLine &l : h.lines) {
            if (l.op != '+')
                pre << l.text;
            if (l.op != '-')
                post << l.text;
            if (l.op == ' ') {
                (seenChange ? trailing : leading)++;
            } else {
                seenChange = true;
                trailing = 0;
            }
        }
        const qsizetype span = pre.size();
        const qsizetype maxPos = img.size() - span;
        const auto matchesAt = [&](qsizetype pos) {
            if (pos < 0 || pos > maxPos)
                return false;
            for (qsizetype i = 0; i < span; ++i)
                if (img[pos + i] != pre[i])
                    return false;
            return true;
        };
        // As git: a hunk at line 1 (or 0) must match at the top, one without
        // trailing context at the end; otherwise the nearest match wins.
        // A hunk with no context at all (diff -U0) is placed by its line
        // number alone, like git apply --unidiff-zero.
        const bool zero = leading == 0 && trailing == 0;
        const bool atStart = zero ? h.oldStart == 0 : h.oldStart <= 1;
        const bool atEnd = !zero && trailing == 0;
        const qsizetype want = qBound<qsizetype>(0, h.newStart > 0 ? h.newStart - 1 : 0, qMax<qsizetype>(maxPos, 0));
        qsizetype found = -1;
        if (atStart || atEnd) {
            const qsizetype p = atStart ? 0 : maxPos;
            if (matchesAt(p) && (!atStart || !atEnd || p == maxPos))
                found = p;
        } else {
            for (qsizetype d = 0; d <= qMax(want, maxPos - want) && found < 0; ++d) {
                if (matchesAt(want - d))
                    found = want - d;
                else if (d && matchesAt(want + d))
                    found = want + d;
            }
        }
        if (found < 0) {
            *err = QStringLiteral("%1: hunk %2 (@@ -%3,%4 at patch line %5) does not match")
                       .arg(name).arg(n + 1).arg(h.oldStart).arg(h.oldCount).arg(h.at);
            return false;
        }
        // In place where the counts match; the rest moves once, not per line.
        const qsizetype same = qMin(span, post.size());
        std::copy(post.cbegin(), post.cbegin() + same, img.begin() + found);
        if (span > same) {
            img.remove(found + same, span - same);
        } else if (post.size() > same) {
            img.insert(found + same, post.size() - same, QByteArray());
            std::copy(post.cbegin() + same, post.cend(), img.begin() + found + same);
        }
    }
    QByteArray out;
    for (const QByteArray &l : img)
        out += l;
    *data = out;
    return true;
}

// A folder (or one virtual file) a patch is applied to.
class Tree {
public:
    virtual ~Tree() = default;
    // `rel` with the existing parts spelled as they are (any case).
    virtual std::optional<QString> resolve(const QString &rel, QString *err) = 0;
    // The file's bytes, or nullopt with an empty `err` if it does not exist.
    virtual std::optional<QByteArray> read(const QString &rel, bool *exec, QFileDevice::Permissions *perms,
                                           QString *err) = 0;
};

class DiskTree : public Tree {
public:
    explicit DiskTree(QString dir) : m_dir(std::move(dir)) {}
    std::optional<QString> resolve(const QString &rel, QString *err) override
    {
        const QString r = foldCase(m_dir, rel);
        if (!resolvesInside(m_dir, r)) {
            *err = QStringLiteral("%1 leads outside the work dir").arg(r);
            failed = true;
            return std::nullopt;
        }
        return r;
    }
    std::optional<QByteArray> read(const QString &rel, bool *exec, QFileDevice::Permissions *perms, QString *err) override
    {
        const QFileInfo fi(m_dir + QLatin1Char('/') + rel);
        if (!fi.exists() && !fi.isSymLink())
            return std::nullopt;
        if (fi.isSymLink() || !fi.isFile()) {
            *err = QStringLiteral("%1 is not a regular file").arg(rel);
            failed = true;
            return std::nullopt;
        }
        QFile f(fi.filePath());
        if (!f.open(QIODevice::ReadOnly)) {
            *err = QStringLiteral("cannot read %1: %2").arg(rel, f.errorString());
            failed = true;
            return std::nullopt;
        }
        *perms = f.permissions();
        *exec = *perms & QFileDevice::ExeOwner;
        return f.readAll();
    }
    QString dir() const { return m_dir; }
    bool failed = false;  // a path or read error, not a mismatch
private:
    QString m_dir;
};

// One file at `path` (for checking a patch made from two files).
class OneFileTree : public Tree {
public:
    OneFileTree(QString path, QByteArray data, bool exec) : m_path(std::move(path)), m_data(std::move(data)), m_exec(exec) {}
    std::optional<QString> resolve(const QString &rel, QString *) override { return rel; }
    std::optional<QByteArray> read(const QString &rel, bool *exec, QFileDevice::Permissions *, QString *) override
    {
        if (rel.compare(m_path, Qt::CaseInsensitive) != 0)
            return std::nullopt;
        *exec = m_exec;
        return m_data;
    }
private:
    QString m_path;
    QByteArray m_data;
    bool m_exec;
};

struct PEntry {
    QString rel;
    QByteArray data;
    bool exec = false, exists = false, wasThere = false, dirty = false;
    QFileDevice::Permissions perms;
};
using State = QMap<QString, PEntry>;  // key: lower-case path

PEntry *entryFor(State &st, Tree &tree, const QString &path, QString *err)
{
    const QString key = path.toLower();
    if (auto it = st.find(key); it != st.end())
        return &*it;
    const auto rel = tree.resolve(path, err);
    if (!rel)
        return nullptr;
    PEntry e;
    e.rel = *rel;
    err->clear();
    const auto data = tree.read(*rel, &e.exec, &e.perms, err);
    if (!data && !err->isEmpty())
        return nullptr;
    e.exists = e.wasThere = data.has_value();
    e.data = data.value_or(QByteArray());
    return &*st.insert(key, e);
}

bool applyAll(const QList<FilePatch> &patches, Tree &tree, State *st, QString *err)
{
    for (const FilePatch &fp : patches) {
        const QString name = fp.name();
        if (fp.binaryNoData) {
            *err = QStringLiteral("%1: a binary change without its data (make the patch with git diff --binary)").arg(name);
            return false;
        }
        for (int m : {fp.oldMode, fp.newMode})
            if ((m & 0170000) == 0120000 || (m & 0170000) == 0160000) {
                *err = QStringLiteral("%1: symlinks and submodules are not supported").arg(name);
                return false;
            }
        PEntry *src = nullptr;
        if (!fp.isNew) {
            src = entryFor(*st, tree, fp.oldPath, err);
            if (!src)
                return false;
            if (!src->exists) {
                *err = QStringLiteral("%1 is not in the work dir").arg(src->rel);
                return false;
            }
        }
        QByteArray data = src ? src->data : QByteArray();
        bool exec = src && src->exec;
        if (fp.binary) {
            if (!hashMatches(fp.oldHash, data)) {
                *err = QStringLiteral("%1 is not the file the binary patch was made for").arg(src ? src->rel : name);
                return false;
            }
            if (fp.forward.delta) {
                QString e;
                const auto out = applyDelta(data, fp.forward.data, &e);
                if (!out) {
                    *err = QStringLiteral("%1: %2").arg(name, e);
                    return false;
                }
                data = *out;
            } else {
                data = fp.forward.data;
            }
            if (!hashMatches(fp.newHash, data)) {
                *err = QStringLiteral("%1: the patched file does not match the hash in the patch").arg(name);
                return false;
            }
        } else if (!applyHunks(src ? src->rel : name, fp.hunks, &data, err)) {
            return false;
        }
        if (fp.newMode)
            exec = fp.newMode & 0111;
        if (fp.isDelete) {
            if (!data.isEmpty()) {
                *err = QStringLiteral("%1 is not empty after the patch, which deletes it (it differs from the "
                                      "file the patch was made for)").arg(src->rel);
                return false;
            }
            src->exists = false;
            src->dirty = true;
            continue;
        }
        PEntry *dst = src;
        if (fp.isNew || fp.isRename || fp.isCopy) {
            dst = entryFor(*st, tree, fp.newPath, err);
            if (!dst)
                return false;
            if (dst != src && dst->exists) {
                *err = QStringLiteral("%1 already exists").arg(dst->rel);
                return false;
            }
        }
        if (fp.isRename && dst != src) {
            src->exists = false;
            src->dirty = true;
        }
        dst->data = data;
        dst->exec = exec;
        dst->exists = true;
        dst->dirty = true;
    }
    return true;
}

QFileDevice::Permissions withExec(QFileDevice::Permissions p, bool exec, bool fresh)
{
    if (fresh)
        p = QFileDevice::ReadOwner | QFileDevice::WriteOwner | QFileDevice::ReadGroup | QFileDevice::ReadOther;
    const auto x = QFileDevice::ExeOwner | QFileDevice::ExeGroup | QFileDevice::ExeOther;
    if (!exec)
        return p & ~x;
    if (fresh || !(p & x))
        p |= QFileDevice::ExeOwner | (p & QFileDevice::ReadGroup ? QFileDevice::ExeGroup : QFileDevice::Permissions())
            | (p & QFileDevice::ReadOther ? QFileDevice::ExeOther : QFileDevice::Permissions());
    return p;
}

// Writes every changed file next to its target first, then renames them
// all in place, then removes deleted files: a failure while writing leaves
// the work dir as it was.
bool commit(const QString &dir, State &st, QStringList *changed, QString *err)
{
    QList<QPair<QString, QString>> moves;  // temp, final
    const auto cleanup = [&] {
        for (const auto &m : moves)
            QFile::remove(m.first);
    };
    for (PEntry &e : st) {
        if (!e.dirty || !e.exists)
            continue;
        const QString path = dir + QLatin1Char('/') + e.rel;
        if (!QDir().mkpath(QFileInfo(path).absolutePath())) {
            cleanup();
            *err = QStringLiteral("cannot create the folder for %1").arg(e.rel);
            return false;
        }
        const QString tmp = path + QStringLiteral(".tb-patch~");
        QFile f(tmp);
        if (!f.open(QIODevice::WriteOnly | QIODevice::Truncate) || f.write(e.data) != e.data.size() || !f.flush()) {
            const QString why = f.errorString();
            f.close();
            QFile::remove(tmp);
            cleanup();
            *err = QStringLiteral("cannot write %1: %2").arg(e.rel, why);
            return false;
        }
        f.close();
        QFile::setPermissions(tmp, withExec(e.perms, e.exec, !e.wasThere));
        moves.append({tmp, path});
    }
    for (const auto &m : moves)
        if (::rename(QFile::encodeName(m.first).constData(), QFile::encodeName(m.second).constData()) != 0) {
            cleanup();
            *err = QStringLiteral("cannot replace %1").arg(m.second);
            return false;
        }
    for (PEntry &e : st) {
        if (!e.dirty)
            continue;
        if (!e.exists && e.wasThere && !QFile::remove(dir + QLatin1Char('/') + e.rel)) {
            *err = QStringLiteral("cannot delete %1").arg(e.rel);
            return false;
        }
        if (e.exists || e.wasThere)
            *changed << e.rel;
    }
    return true;
}

// ---- making -----------------------------------------------------------------

// Myers' O(ND) diff, split at the middle snake (linear space), on line ids.
class Differ {
public:
    Differ(const std::vector<int> &a, const std::vector<int> &b) : A(a), B(b), delA(a.size()), insB(b.size()) {}
    void run() { diff(0, qsizetype(A.size()), 0, qsizetype(B.size())); }
    const std::vector<int> &A, &B;
    std::vector<char> delA, insB;

private:
    // Work done so far; past the budget, what is left is replaced whole
    // (still a correct patch, only a longer one).
    qint64 m_budget = 400'000'000;

    void diff(qsizetype a0, qsizetype a1, qsizetype b0, qsizetype b1)
    {
        while (a0 < a1 && b0 < b1 && A[size_t(a0)] == B[size_t(b0)]) {
            ++a0;
            ++b0;
        }
        while (a0 < a1 && b0 < b1 && A[size_t(a1 - 1)] == B[size_t(b1 - 1)]) {
            --a1;
            --b1;
        }
        if (a0 == a1 || b0 == b1 || m_budget <= 0) {
            for (qsizetype i = a0; i < a1; ++i)
                delA[size_t(i)] = 1;
            for (qsizetype j = b0; j < b1; ++j)
                insB[size_t(j)] = 1;
            return;
        }
        qsizetype x, y;
        if (!bisect(a0, a1, b0, b1, &x, &y)) {
            for (qsizetype i = a0; i < a1; ++i)
                delA[size_t(i)] = 1;
            for (qsizetype j = b0; j < b1; ++j)
                insB[size_t(j)] = 1;
            return;
        }
        diff(a0, x, b0, y);
        diff(x, a1, y, b1);
    }

    // After diff-match-patch's diff_bisect.
    bool bisect(qsizetype a0, qsizetype a1, qsizetype b0, qsizetype b1, qsizetype *sx, qsizetype *sy)
    {
        const qsizetype n = a1 - a0, m = b1 - b0;
        const qsizetype maxD = (n + m + 1) / 2;
        const qsizetype off = maxD, len = 2 * maxD + 2;
        std::vector<qsizetype> v1(size_t(len), -1), v2(size_t(len), -1);
        v1[size_t(off + 1)] = 0;
        v2[size_t(off + 1)] = 0;
        const qsizetype delta = n - m;
        const bool front = delta % 2 != 0;
        qsizetype k1start = 0, k1end = 0, k2start = 0, k2end = 0;
        const auto a = [&](qsizetype i) { return A[size_t(a0 + i)]; };
        const auto b = [&](qsizetype j) { return B[size_t(b0 + j)]; };
        for (qsizetype d = 0; d < maxD; ++d) {
            for (qsizetype k1 = -d + k1start; k1 <= d - k1end; k1 += 2) {
                const qsizetype k1o = off + k1;
                qsizetype x1 = (k1 == -d || (k1 != d && v1[size_t(k1o - 1)] < v1[size_t(k1o + 1)])) ? v1[size_t(k1o + 1)]
                                                                                                  : v1[size_t(k1o - 1)] + 1;
                qsizetype y1 = x1 - k1;
                while (x1 < n && y1 < m && a(x1) == b(y1)) {
                    ++x1;
                    ++y1;
                }
                m_budget -= x1 - v1[size_t(k1o)] + 1;
                v1[size_t(k1o)] = x1;
                if (x1 > n) {
                    k1end += 2;
                } else if (y1 > m) {
                    k1start += 2;
                } else if (front) {
                    const qsizetype k2o = off + delta - k1;
                    if (k2o >= 0 && k2o < len && v2[size_t(k2o)] != -1 && x1 >= n - v2[size_t(k2o)]) {
                        *sx = a0 + x1;
                        *sy = b0 + y1;
                        return true;
                    }
                }
            }
            for (qsizetype k2 = -d + k2start; k2 <= d - k2end; k2 += 2) {
                const qsizetype k2o = off + k2;
                qsizetype x2 = (k2 == -d || (k2 != d && v2[size_t(k2o - 1)] < v2[size_t(k2o + 1)])) ? v2[size_t(k2o + 1)]
                                                                                                  : v2[size_t(k2o - 1)] + 1;
                qsizetype y2 = x2 - k2;
                while (x2 < n && y2 < m && a(n - x2 - 1) == b(m - y2 - 1)) {
                    ++x2;
                    ++y2;
                }
                m_budget -= x2 - v2[size_t(k2o)] + 1;
                v2[size_t(k2o)] = x2;
                if (x2 > n) {
                    k2end += 2;
                } else if (y2 > m) {
                    k2start += 2;
                } else if (!front) {
                    const qsizetype k1o = off + delta - k2;
                    if (k1o >= 0 && k1o < len && v1[size_t(k1o)] != -1) {
                        const qsizetype x1 = v1[size_t(k1o)];
                        const qsizetype y1 = off + x1 - k1o;
                        if (x1 >= n - x2) {
                            *sx = a0 + x1;
                            *sy = b0 + y1;
                            return true;
                        }
                    }
                }
            }
            if (m_budget <= 0)
                return false;
        }
        return false;
    }
};

bool isBinary(const QByteArray &d) { return std::memchr(d.constData(), 0, size_t(qMin<qsizetype>(d.size(), 8000))) != nullptr; }

QByteArray quotePath(const QString &p)
{
    const QByteArray u = p.toUtf8();
    bool need = false;
    for (char c : u)
        need = need || c == '"' || c == '\\' || uchar(c) < 0x20 || c == 0x7f;
    if (!need)
        return u;
    QByteArray o = "\"";
    for (char c : u) {
        if (c == '"' || c == '\\')
            o += '\\', o += c;
        else if (c == '\n')
            o += "\\n";
        else if (c == '\t')
            o += "\\t";
        else if (uchar(c) < 0x20 || c == 0x7f)
            o += QByteArray("\\") + QByteArray::number(uchar(c), 8).rightJustified(3, '0');
        else
            o += c;
    }
    return o + '"';
}

QByteArray unifiedHunks(const QByteArray &oldData, const QByteArray &newData)
{
    const QList<QByteArray> a = splitLines(oldData), b = splitLines(newData);
    QHash<QByteArray, int> ids;
    std::vector<int> ia, ib;
    const auto id = [&ids](const QByteArray &l) {
        auto it = ids.constFind(l);
        if (it == ids.cend())
            it = ids.insert(l, int(ids.size()));
        return *it;
    };
    for (const QByteArray &l : a)
        ia.push_back(id(l));
    for (const QByteArray &l : b)
        ib.push_back(id(l));
    Differ d(ia, ib);
    d.run();

    struct Op { char op; qsizetype ai, bi; };
    std::vector<Op> ops;
    for (qsizetype i = 0, j = 0; i < a.size() || j < b.size();) {
        if (i < a.size() && d.delA[size_t(i)])
            ops.push_back({'-', i++, j});
        else if (j < b.size() && d.insB[size_t(j)])
            ops.push_back({'+', i, j++});
        else
            ops.push_back({' ', i++, j++});
    }
    constexpr qsizetype C = 3;
    QByteArray out;
    const auto line = [&](char op, const QByteArray &l) {
        out += op;
        out += l;
        if (!l.endsWith('\n'))
            out += "\n\\ No newline at end of file\n";
    };
    for (size_t k = 0; k < ops.size();) {
        if (ops[k].op == ' ') {
            ++k;
            continue;
        }
        size_t start = k >= size_t(C) ? k - size_t(C) : 0, end = k;
        // Extend while the next change is within 2*C context lines.
        for (;;) {
            while (end < ops.size() && ops[end].op != ' ')
                ++end;
            size_t next = end;
            while (next < ops.size() && ops[next].op == ' ')
                ++next;
            if (next < ops.size() && next - end <= size_t(2 * C)) {
                end = next;
                continue;
            }
            end = qMin(ops.size(), end + size_t(C));
            break;
        }
        qsizetype oldN = 0, newN = 0;
        for (size_t q = start; q < end; ++q) {
            oldN += ops[q].op != '+';
            newN += ops[q].op != '-';
        }
        const qsizetype oldS = oldN ? ops[start].ai + 1 : ops[start].ai;
        const qsizetype newS = newN ? ops[start].bi + 1 : ops[start].bi;
        const auto range = [](qsizetype s, qsizetype n) {
            return n == 1 ? QByteArray::number(s) : QByteArray::number(s) + ',' + QByteArray::number(n);
        };
        out += "@@ -" + range(oldS, oldN) + " +" + range(newS, newN) + " @@\n";
        for (size_t q = start; q < end; ++q)
            line(ops[q].op, ops[q].op == '+' ? b[ops[q].bi] : a[ops[q].ai]);
        k = end;
    }
    return out;
}

QByteArray binaryHunk(const QByteArray &from, const QByteArray &to)
{
    QByteArray lit = to.isEmpty() ? QByteArray("\x78\x9c\x03\x00\x00\x00\x00\x01", 8) : deflate(to);
    if (!from.isEmpty()) {
        const QByteArray delta = makeDelta(from, to);
        const QByteArray dz = deflate(delta);
        if (!dz.isEmpty() && dz.size() < lit.size())
            return "delta " + QByteArray::number(delta.size()) + '\n' + b85Lines(dz) + '\n';
    }
    return "literal " + QByteArray::number(to.size()) + '\n' + b85Lines(lit) + '\n';
}

struct Side {
    bool exists = false;
    QByteArray data;
    bool exec = false;
};

QByteArray filePatch(const QString &path, const Side &o, const Side &n)
{
    const QByteArray q = quotePath(path);
    const QByteArray an = o.exists ? "a/" + q : "/dev/null", bn = n.exists ? "b/" + q : "/dev/null";
    const auto modeOf = [](bool exec) { return exec ? QByteArray("100755") : QByteArray("100644"); };
    QByteArray out = "diff --git a/" + q + " b/" + q + '\n';
    const bool binary = isBinary(o.data) || isBinary(n.data);
    const QByteArray oh = o.exists ? blobHash(o.data) : QByteArray(40, '0');
    const QByteArray nh = n.exists ? blobHash(n.data) : QByteArray(40, '0');
    const QByteArray ohs = binary ? oh : oh.left(7), nhs = binary ? nh : nh.left(7);
    if (!o.exists) {
        out += "new file mode " + modeOf(n.exec) + '\n';
        out += "index " + ohs + ".." + nhs + '\n';
    } else if (!n.exists) {
        out += "deleted file mode " + modeOf(o.exec) + '\n';
        out += "index " + ohs + ".." + nhs + '\n';
    } else if (o.exec != n.exec) {
        out += "old mode " + modeOf(o.exec) + "\nnew mode " + modeOf(n.exec) + '\n';
        if (o.data != n.data)
            out += "index " + ohs + ".." + nhs + '\n';
    } else {
        out += "index " + ohs + ".." + nhs + ' ' + modeOf(n.exec) + '\n';
    }
    if (o.data == n.data && o.exists == n.exists)
        return out;  // mode only
    if (binary) {
        out += "GIT binary patch\n" + binaryHunk(o.data, n.data) + binaryHunk(n.data, o.data);
    } else if (!o.data.isEmpty() || !n.data.isEmpty()) {
        out += "--- " + an + "\n+++ " + bn + '\n' + unifiedHunks(o.data, n.data);
    }
    return out;
}

bool readSide(const QString &path, Side *s, QString *err)
{
    const QFileInfo fi(path);
    if (fi.isSymLink()) {
        *err = QStringLiteral("%1 is a symlink; patches cover regular files only").arg(path);
        return false;
    }
    QFile f(path);
    if (!f.open(QIODevice::ReadOnly)) {
        *err = QStringLiteral("cannot read %1: %2").arg(path, f.errorString());
        return false;
    }
    if (f.size() > (qint64(1) << 30)) {
        *err = QStringLiteral("%1 is over 1 GiB").arg(path);
        return false;
    }
    s->exists = true;
    s->data = f.readAll();
    s->exec = f.permissions() & QFileDevice::ExeOwner;
    return true;
}

std::optional<QStringList> listFiles(const QString &folder, QString *err)
{
    QStringList out;
    const QString dir = QDir(folder).absolutePath();
    QDirIterator it(dir, QDir::Files | QDir::Hidden | QDir::System | QDir::NoDotAndDotDot, QDirIterator::Subdirectories);
    while (it.hasNext()) {
        const QString p = it.next();
        if (QFileInfo(p).isSymLink()) {
            *err = QStringLiteral("%1 is a symlink; patches cover regular files only").arg(p);
            return std::nullopt;
        }
        out << QDir(dir).relativeFilePath(p);
    }
    out.sort();
    return out;
}

} // namespace

// ---- public -----------------------------------------------------------------

std::optional<PatchFiles> patchFiles(const QString &patch, int strip, QString *err)
{
    const auto ps = parseFile(patch, strip, err);
    if (!ps)
        return std::nullopt;
    PatchFiles out;
    for (const FilePatch &fp : *ps) {
        if (!fp.oldPath.isEmpty())
            out.files << fp.oldPath;
        if (!fp.newPath.isEmpty())
            out.files << fp.newPath;
        if (fp.isNew || fp.isRename || fp.isCopy)
            out.created.insert(fp.newPath);
        if (fp.isDelete)
            out.deleted.insert(fp.oldPath);
        if (fp.isRename)
            out.deleted.insert(fp.oldPath);
    }
    out.files.removeDuplicates();
    return out;
}

bool applyPatch(const QString &patch, int strip, const QString &dir, QStringList *changed, QString *err,
                bool *mismatch)
{
    if (mismatch)
        *mismatch = false;
    const auto ps = parseFile(patch, strip, err);
    if (!ps)
        return false;
    DiskTree tree(dir);
    State st;
    if (!applyAll(*ps, tree, &st, err)) {
        if (mismatch)
            *mismatch = !tree.failed;
        return false;
    }
    return commit(dir, st, changed, err);
}

std::optional<QByteArray> makePatch(const QString &orig, const QString &mod, const QString &path, int *files,
                                    QString *err)
{
    *files = 0;
    const QFileInfo oi(orig), mi(mod);
    if (oi.isDir() != mi.isDir()) {
        *err = QStringLiteral("give two files or two folders");
        return std::nullopt;
    }
    QByteArray out;
    if (!oi.isDir()) {
        Side o, n;
        if (!readSide(orig, &o, err) || !readSide(mod, &n, err))
            return std::nullopt;
        if (o.data == n.data && o.exec == n.exec)
            return out;
        *files = 1;
        return filePatch(path, o, n);
    }
    const auto a = listFiles(orig, err);
    if (!a)
        return std::nullopt;
    const auto b = listFiles(mod, err);
    if (!b)
        return std::nullopt;
    QStringList all = *a + *b;
    all.removeDuplicates();
    all.sort();
    const QSet<QString> inA(a->cbegin(), a->cend()), inB(b->cbegin(), b->cend());
    for (const QString &rel : all) {
        Side o, n;
        if (inA.contains(rel) && !readSide(orig + QLatin1Char('/') + rel, &o, err))
            return std::nullopt;
        if (inB.contains(rel) && !readSide(mod + QLatin1Char('/') + rel, &n, err))
            return std::nullopt;
        if (o.exists == n.exists && o.data == n.data && o.exec == n.exec)
            continue;
        ++*files;
        out += filePatch(rel, o, n);
    }
    return out;
}

bool checkPatch(const QByteArray &patch, const QString &orig, const QString &mod, const QString &path, QString *err)
{
    const auto ps = parseText(patch, 1, err);
    if (!ps)
        return false;
    State st;
    const bool dirs = QFileInfo(orig).isDir();
    std::unique_ptr<Tree> tree;
    if (dirs) {
        tree = std::make_unique<DiskTree>(orig);
    } else {
        Side o;
        if (!readSide(orig, &o, err))
            return false;
        tree = std::make_unique<OneFileTree>(path, o.data, o.exec);
    }
    if (!applyAll(*ps, *tree, &st, err))
        return false;
    for (const PEntry &e : st) {
        const QString want = dirs ? mod + QLatin1Char('/') + e.rel : mod;
        Side n;
        const bool there = QFileInfo::exists(want);
        if (there && !readSide(want, &n, err))
            return false;
        if (e.exists != there || (there && (e.data != n.data || e.exec != n.exec))) {
            *err = QStringLiteral("the patch does not reproduce %1").arg(e.rel);
            return false;
        }
    }
    return true;
}

} // namespace tb
