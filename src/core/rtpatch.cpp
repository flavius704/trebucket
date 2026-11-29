// SPDX-License-Identifier: EUPL-1.2 AND MIT
//
// The RTPatch container parser, diff codec and opcode runner are a port of
// rtptool (https://github.com/bwrsandman/rtptool), which carries this notice:
//
//   MIT License
//
//   Copyright (c) 2026 Sandy Carter
//
//   Permission is hereby granted, free of charge, to any person obtaining a copy
//   of this software and associated documentation files (the "Software"), to deal
//   in the Software without restriction, including without limitation the rights
//   to use, copy, modify, merge, publish, distribute, sublicense, and/or sell
//   copies of the Software, and to permit persons to whom the Software is
//   furnished to do so, subject to the following conditions:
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
// Unlike rtptool, everything here is bounds-checked and fails rather than
// clamping: the result must match the target's size and checksum anyway.

#include "rtpatch.h"

#include "archive.h"
#include "bps.h"

#include <QDir>
#include <QFile>
#include <QFileInfo>
#include <QHash>
#include <QSaveFile>
#include <QSet>

#include <algorithm>
#include <cstring>
#include <utility>
#include <vector>

namespace tb {

namespace {

constexpr qint64 MaxTarget = qint64(512) << 20;

// ---- the container --------------------------------------------------------

struct Reader {
    const QByteArray &d;
    qint64 pos;
    bool bad = false;

    bool need(qint64 n)
    {
        if (bad || n < 0 || pos + n > d.size()) {
            bad = true;
            return false;
        }
        return true;
    }
    quint8 u8()
    {
        if (!need(1))
            return 0;
        return quint8(d[pos++]);
    }
    quint16 u16()
    {
        if (!need(2))
            return 0;
        const quint16 v = quint16(quint8(d[pos]) | (quint8(d[pos + 1]) << 8));
        pos += 2;
        return v;
    }
    quint32 u32()
    {
        if (!need(4))
            return 0;
        const quint32 v = quint32(quint8(d[pos])) | (quint32(quint8(d[pos + 1])) << 8)
            | (quint32(quint8(d[pos + 2])) << 16) | (quint32(quint8(d[pos + 3])) << 24);
        pos += 4;
        return v;
    }
    QByteArray bytes(qint64 n)
    {
        if (!need(n))
            return {};
        const QByteArray b = d.mid(pos, n);
        pos += n;
        return b;
    }
    void skip(qint64 n)
    {
        if (need(n))
            pos += n;
    }
    // A length-prefixed string: one byte, or 0xFF and a u16. The length
    // counts a trailing NUL.
    QString lp()
    {
        qint64 n = u8();
        if (n == 0xff)
            n = u16();
        QByteArray b = bytes(n);
        if (b.endsWith('\0'))
            b.chop(1);
        return QString::fromLatin1(b);
    }
    // Sign in bit 7; the run of 1-bits from bit 6 down counts the
    // little-endian bytes that follow; the bits left are the top of the value.
    qint64 vli()
    {
        const quint8 b = u8();
        int c = 0;
        for (int m = 0x40; m && (b & m); m >>= 1)
            ++c;
        if (c > 6) {
            bad = true;
            return 0;
        }
        qint64 v;
        if (c == 0) {
            v = b & 0x3f;
        } else {
            const qint64 hi = b & ((0x40 >> c) - 1);
            qint64 t = 0;
            for (int i = 0; i < c; ++i)
                t |= qint64(u8()) << (8 * i);
            v = (hi << (8 * c)) | t;
        }
        return (b & 0x80) ? -v : v;
    }
};

RtpEntry readEntry(Reader &r, bool extra)
{
    RtpEntry e;
    const QByteArray b24 = r.bytes(24);
    const QByteArray b10 = r.bytes(10);
    if (r.bad)
        return e;
    QByteArray name = b24.left(16);
    const qsizetype nul = name.indexOf('\0');
    if (nul >= 0)
        name.truncate(nul);
    e.name = QString::fromLatin1(name);
    auto le32 = [](const QByteArray &b, int o) {
        return quint32(quint8(b[o])) | (quint32(quint8(b[o + 1])) << 8) | (quint32(quint8(b[o + 2])) << 16)
            | (quint32(quint8(b[o + 3])) << 24);
    };
    e.size = le32(b24, 16);
    e.sum = le32(b10, 6) & 0x3fffffff;
    if (extra) {
        r.skip(8);
        e.altName = r.lp();
    }
    return e;
}

// Where the patch starts: 0 for a .rtp, the end of the PE image (the
// furthest section's raw data) for a self-applying .exe.
qint64 patchStart(const QByteArray &f, QString *err)
{
    if (f.startsWith("K*"))
        return 0;
    if (!f.startsWith("MZ")) {
        *err = QStringLiteral("not an RTPatch file");
        return -1;
    }
    Reader r{f, 0x3c};
    const qint64 pe = r.u32();
    r.pos = pe;
    if (r.bytes(4) != QByteArray("PE\0\0", 4)) {
        *err = QStringLiteral("not an RTPatch file (a DOS executable)");
        return -1;
    }
    r.pos = pe + 6;
    const int sections = r.u16();
    r.pos = pe + 20;
    const qint64 optSize = r.u16();
    qint64 end = 0;
    for (int i = 0; i < sections && !r.bad; ++i) {
        r.pos = pe + 24 + optSize + qint64(i) * 40 + 16;
        const qint64 rawSize = r.u32();
        const qint64 rawOff = r.u32();
        if (rawSize)
            end = std::max(end, rawOff + rawSize);
    }
    if (r.bad || end <= 0 || end + 2 > f.size() || f[end] != 'K' || f[end + 1] != '*') {
        *err = QStringLiteral("this executable has no RTPatch data after its image");
        return -1;
    }
    return end;
}

// ---- the diff codec --------------------------------------------------------

struct BitIn {
    const quint8 *buf;
    qint64 pos, end;
    int bl = 8;
    bool bad = false;

    int bit()
    {
        if (pos >= end) {
            bad = true;
            return 0;
        }
        const int v = (buf[pos] >> (bl - 1)) & 1;
        if (--bl == 0) {
            ++pos;
            bl = 8;
        }
        return v;
    }
    qint64 bits(int n)
    {
        qint64 v = 0;
        for (int i = 0; i < n; ++i)
            v = (v << 1) | bit();
        return v;
    }
};

// The adaptive Huffman model of patchw32.dll, kept as the DLL keeps it: one
// block of memory holding counters and tables that point into each other by
// offset. Offsets: 0x00 countdown, 0x02 period, 0x04 levels, 0x06 escape
// bits, 0x08 slots, 0x0a groups, 0x0c group counts, 0x10/0x14 limits,
// 0x18 weights, 0x1c slots, 0x20 symbol table, 0x24 escape symbol,
// 0x2c-0x32 periods.
class Huff
{
public:
    bool bad = false;

    Huff(int escBits, int numLevels, int initP, int updP)
    {
        const qint64 alpha = qint64(1) << escBits;
        const qint64 gcnt = 0x34, symt = numLevels * 2 + 0x34, slot = numLevels * 6 + 0x38;
        const qint64 wt = numLevels * 6 + 0x40 + alpha * 4, lim = wt + 4 + alpha * 2;
        m.assign(size_t(lim + 0xc0 + 0x100), 0);
        w16(0x32, initP);
        w16(0x02, initP);
        w16(0x00, initP);
        w16(0x30, updP);
        w16(0x2e, updP);
        w16(0x2c, updP);
        w16(0x06, escBits);
        w16(0x04, numLevels);
        w32(0x0c, gcnt);
        w32(0x20, symt);
        w32(0x1c, slot);
        w32(0x18, wt);
        w32(0x14, lim);
        w32(0x10, lim);
        w16(0x0a, 1);
        w16(0x08, 1);
        w16(gcnt, 2);
        for (int i = 1; i < numLevels; ++i)
            w16(gcnt + i * 2, 0);
        w32(symt, slot);
        for (int i = 1; i <= numLevels; ++i)
            w32(symt + i * 4, slot + 8);
        const qint64 wb = wt + alpha * 2;
        w32(slot, wb);
        for (qint64 i = 1; i < alpha + 2; ++i)
            w32(slot + i * 4, wb + 2);
        for (qint64 j = 0; j < alpha; ++j)
            w16(wt + j * 2, 0x8000);
        w16(wt + alpha * 2, 0);
        w16(wt + alpha * 2 + 2, 0);
        w16(0x24, alpha);
        const qint64 l = r32(0x10);
        for (int k = 0; k < 0x30; ++k)
            w32(l + k * 4, 0);
        buildLimits(0);
    }

    qint64 decode(BitIn &bi)
    {
        if (bi.pos >= bi.end) {
            bi.bad = true;
            return 0;
        }
        const quint8 *buf = bi.buf;
        qint64 val = ((1 << bi.bl) - 1) & buf[bi.pos];
        qint64 idx = bi.bl - 1;
        qint64 tot = bi.bl;
        const qint64 lim = r32(0x10);
        if (val < r16u(lim + idx * 8)) {
            for (;;) {
                if (bad)
                    return 0;
                if (++bi.pos >= bi.end) {
                    bi.bad = true;
                    return 0;
                }
                idx += 8;
                tot += 8;
                val = (((val & 0xff) << 8) | buf[bi.pos]) & 0xffff;
                if (val >= r16u(lim + idx * 8))
                    break;
            }
        }
        --idx;
        qint64 cnt = (tot - 1) & 0xff;
        int l3 = 0;
        while (cnt) {
            const qint64 lo = lim + 2 + idx * 8;
            const qint64 th = (lo >= 0 && lo + 1 < qint64(m.size())) ? r16u(lo) : 0;
            if (val < th)
                break;
            --idx;
            --cnt;
            val >>= 1;
            ++l3;
        }
        const qint64 symt = r32(0x20);
        const qint64 level = (idx + 1) & 0xffff;
        const qint64 sa = r32(symt + level * 4);
        const qint64 k = (val - r16s(lim + level * 8)) & 0xffff;
        const qint64 p = r32(sa + k * 4);
        const qint64 sym = ((p - r32(0x18)) >> 1) & 0xffff;
        if (l3 == 0) {
            l3 = 8;
            ++bi.pos;
        }
        bi.bl = l3;
        if (bad)
            return 0;
        if (updateFreq(sym)) {
            rebuild();
            buildLimits(0);
        }
        if (sym == r16u(0x24)) {
            const qint64 raw = bi.bits(int(r16u(0x06)));
            buildLimits(addSymbol(raw));
            return raw;
        }
        return sym;
    }

private:
    std::vector<quint8> m;

    bool in(qint64 o, int n)
    {
        if (o < 0 || o + n > qint64(m.size())) {
            bad = true;
            return false;
        }
        return true;
    }
    qint64 r16u(qint64 o) { return in(o, 2) ? qint64(m[o] | (m[o + 1] << 8)) : 0; }
    qint64 r16s(qint64 o)
    {
        const qint64 v = r16u(o);
        return (v & 0x8000) ? v - 0x10000 : v;
    }
    void w16(qint64 o, qint64 v)
    {
        if (!in(o, 2))
            return;
        m[o] = quint8(v & 0xff);
        m[o + 1] = quint8((v >> 8) & 0xff);
    }
    qint64 r32(qint64 o)
    {
        if (!in(o, 4))
            return 0;
        return qint64(m[o]) | (qint64(m[o + 1]) << 8) | (qint64(m[o + 2]) << 16) | (qint64(m[o + 3]) << 24);
    }
    void w32(qint64 o, qint64 v)
    {
        if (!in(o, 4))
            return;
        for (int i = 0; i < 4; ++i)
            m[o + i] = quint8((v >> (8 * i)) & 0xff);
    }

    void buildLimits(qint64 start)
    {
        const qint64 gc = r32(0x0c), lim = r32(0x10), num = r16u(0x04);
        qint64 s3 = start == 0 ? 2 : r16s(lim + (start - 1) * 8) * 2;
        for (qint64 lv = start; lv < num && !bad; ++lv) {
            const qint64 s4 = s3 - r16s(gc + lv * 2);
            w16(lim + lv * 8, s4);
            s3 = s4 * 2;
            w16(lim + lv * 8 + 2, s3);
            w16(lim + lv * 8 + 4, s4 * 4);
            w16(lim + lv * 8 + 6, s4 * 16);
        }
    }

    bool updateFreq(qint64 sym)
    {
        const qint64 w = r32(0x18);
        w16(w + sym * 2, r16u(w + sym * 2) + 1);
        const qint64 cnt = r16s(0x00) - 1;
        w16(0x00, cnt);
        return (cnt & 0xffff) == 0;
    }

    qint64 addSymbol(qint64 newsym)
    {
        const qint64 w = r32(0x18), slot = r32(0x1c), gc = r32(0x0c), st = r32(0x20), iv = newsym * 2;
        w16(w + iv, 1);
        qint64 n = r16u(0x08);
        w32(slot + n * 4, w + iv);
        ++n;
        w16(0x08, n);
        if (n == 2)
            return 0;
        const qint64 ng = r16u(0x0a), num = r16u(0x04);
        qint64 u;
        if (ng < num) {
            u = (ng - 1) & 0xffff;
            w16(0x0a, ng + 1);
        } else {
            u = (ng - 2) & 0xffff;
            while (!bad && r16s(gc + u * 2) == 0)
                u = (u - 1) & 0xffff;
        }
        w16(gc + u * 2, r16s(gc + u * 2) - 1);
        w16(gc + 2 + u * 2, r16s(gc + 2 + u * 2) + 2);
        w32(st + (u + 1) * 4, r32(st + (u + 1) * 4) - 4);
        for (qint64 k = u + 2; k <= num && !bad; ++k)
            w32(st + k * 4, r32(st + k * 4) + 4);
        return u;
    }

    void rebuild()
    {
        // No loop below runs this long on a sane model; a corrupt one fails.
        qint64 guard = qint64(1) << 24;
        auto spin = [&] {
            if (--guard <= 0)
                bad = true;
            return !bad;
        };

        const qint64 slot = r32(0x1c), symt = r32(0x20), gc = r32(0x0c);
        const qint64 ns = r16u(0x08), upd = r16s(0x2c), num = r16u(0x04);
        qint64 maxw = 0;
        w16(0x2c, upd - 1);
        for (qint64 i = 0; i < ns && !bad; ++i) {
            const qint64 p = r32(slot + i * 4);
            qint64 wv = r16u(p);
            if (((upd - 1) & 0xffff) == 0) {
                wv >>= 1;
                w16(p, wv);
            }
            maxw = std::max(maxw, wv);
        }
        if (maxw) {
            qint64 mask = 0x8000;
            while ((maxw & mask) == 0)
                mask = (mask >> 1) | 0x8000;
            qint64 la = 0;
            while (la < ns && spin()) {
                const qint64 pcur = r32(slot + la * 4);
                if ((r16u(pcur) & mask) == 0) {
                    qint64 u17 = la + 1, ins = la;
                    if (ns <= u17)
                        break;
                    qint64 u5 = ins;
                    while (u17 < ns && spin()) {
                        const qint64 pp = slot + u17 * 4, p9 = r32(pp);
                        u5 = ins;
                        if (r16u(p9) & mask) {
                            u5 = ins + 1;
                            const qint64 pv = r32(slot + ins * 4);
                            w32(slot + ins * 4, p9);
                            w32(pp, pv);
                        }
                        ++u17;
                        ins = u5;
                    }
                    if (u5 != la)
                        la = u5 - 1;
                    const qint64 nm = mask >> 1;
                    mask = nm | 0x8000;
                    if (nm & 1)
                        break;
                } else {
                    ++la;
                }
            }
        }
        qint64 la = 0, ng = r16u(0x0a), ustk = (ng - 1) & 0xffff, moved = 0;
        if (ng) {
            while (spin()) {
                const qint64 pgc = gc + la * 2, p2 = symt + la * 4, g = r16u(pgc);
                if (g == 0) {
                    ++la;
                } else {
                    const qint64 p1 = r32(p2 + 4);
                    const qint64 wf = r16u(r32(r32(p2))), wl = r16u(r32(p1 - 4)), wl2 = r16u(r32(p1 - 8));
                    if (g < 3 || ((num - 1) & 0xffff) == la || wf < wl + wl2) {
                        qint64 p16 = p2 + 4;
                        bool found = false;
                        qint64 acc = r16u(r32(p1 - 4)), u17 = la + 2;
                        while (u17 < ng && spin()) {
                            const qint64 p4 = symt + u17 * 4;
                            acc = (acc - r16s(r32(r32(p4)))) & 0xffff;
                            const qint64 g17 = r16u(gc + u17 * 2), wn = r16u(r32(r32(p4) + 4));
                            if (g17 > 1 && ((acc & 0x8000) || acc < wn)) {
                                found = true;
                                break;
                            }
                            ++u17;
                        }
                        if (!found) {
                            ++la;
                        } else {
                            w16(pgc, r16s(pgc) - 1);
                            ++moved;
                            ++la;
                            w32(p16, r32(p16) - 4);
                            w16(gc + la * 2, r16s(gc + la * 2) + 2);
                            w32(p2 + 8, r32(p2 + 8) + 4);
                            if (la < ((u17 - 1) & 0xffff)) {
                                const qint64 span = u17 - 1 - la;
                                la += span;
                                for (qint64 s = 0; s < span && !bad; ++s) {
                                    w32(p16 + 8, r32(p16 + 8) + 4);
                                    p16 += 4;
                                }
                            }
                            w16(gc + la * 2, r16s(gc + la * 2) + 1);
                            w32(p16 + 4, r32(p16 + 4) + 4);
                            w16(gc + 2 + la * 2, r16s(gc + 2 + la * 2) - 2);
                            if (r16s(gc + ustk * 2) == 0) {
                                --ng;
                                w16(0x0a, ng);
                                ustk = (ustk - 1) & 0xffff;
                            }
                            la = 0;
                        }
                    } else {
                        ++moved;
                        w16(pgc - 2, r16s(pgc - 2) + 1);
                        w16(pgc, r16s(pgc) - 3);
                        w16(gc + 2 + la * 2, r16s(gc + 2 + la * 2) + 2);
                        w32(p2, r32(p2) + 4);
                        w32(p2 + 4, r32(p2 + 4) - 8);
                        if (ustk == la) {
                            ++ng;
                            w16(0x0a, ng);
                            ustk = (ustk + 1) & 0xffff;
                        }
                        la = 0;
                    }
                }
                if (la >= ng)
                    break;
            }
        }
        if (moved < 0x10) {
            if (moved < 8 && r16u(0x2e) != 1) {
                w16(0x02, r16u(0x02) << 1);
                w16(0x2c, r16u(0x2c) >> 1);
                w16(0x2e, r16u(0x2e) >> 1);
            }
        } else {
            w16(0x02, r16u(0x32));
            w16(0x2e, r16u(0x30));
        }
        w16(0x00, r16u(0x02));
        if (r16u(0x2c) == 0)
            w16(0x2c, r16u(0x2e));
    }
};

// ---- the opcode runner -----------------------------------------------------

struct Ops {
    const QByteArray &d;
    qint64 pos = 0;
    QString err;

    bool fail(const QString &e)
    {
        if (err.isEmpty())
            err = e;
        return false;
    }
    bool byte(quint8 *b)
    {
        if (pos >= d.size())
            return fail(QStringLiteral("the diff ends early"));
        *b = quint8(d[pos++]);
        return true;
    }
    bool take(qint64 n, const char **p)
    {
        if (n < 0 || pos + n > d.size())
            return fail(QStringLiteral("the diff ends early"));
        *p = d.constData() + pos;
        pos += n;
        return true;
    }
    bool vli(qint64 *v)
    {
        quint8 b;
        if (!byte(&b))
            return false;
        int c = 0;
        for (int m = 0x40; m && (b & m); m >>= 1)
            ++c;
        if (c > 6)
            return fail(QStringLiteral("a bad number in the diff"));
        if (c == 0) {
            *v = b & 0x3f;
        } else {
            const qint64 hi = b & ((0x40 >> c) - 1);
            const char *p;
            if (!take(c, &p))
                return false;
            qint64 t = 0;
            for (int i = 0; i < c; ++i)
                t |= qint64(quint8(p[i])) << (8 * i);
            *v = (hi << (8 * c)) | t;
        }
        if (b & 0x80)
            *v = -*v;
        return true;
    }
    // A count, offset or length: never negative.
    bool num(qint64 *v)
    {
        if (!vli(v))
            return false;
        if (*v < 0)
            return fail(QStringLiteral("a negative length in the diff"));
        return true;
    }
};

} // namespace

bool isRtpPath(const QString &path)
{
    return path.endsWith(QLatin1String(".rtp"), Qt::CaseInsensitive)
        || path.endsWith(QLatin1String(".exe"), Qt::CaseInsensitive);
}

QString rtpTypeName(int type)
{
    switch (type) {
    case RtpRecord::Rename: return QStringLiteral("RENAME");
    case RtpRecord::New: return QStringLiteral("NEW");
    case RtpRecord::Modify: return QStringLiteral("MODIFY");
    case RtpRecord::Mkdir: return QStringLiteral("MKDIR");
    case RtpRecord::Delete: return QStringLiteral("DELETE");
    }
    return QStringLiteral("type %1").arg(type);
}

std::optional<RtpPatch> rtpParse(const QByteArray &file, QString *err)
{
    QString e;
    const qint64 start = patchStart(file, &e);
    if (start < 0) {
        *err = e;
        return std::nullopt;
    }
    RtpPatch p;
    p.offset = start;
    Reader r{file, start + 2};
    auto truncated = [&] {
        *err = QStringLiteral("the patch is cut short or damaged (at byte %1)").arg(r.pos);
        return std::nullopt;
    };
    p.version = r.u16();
    if (p.version > 0x0209) {
        *err = QStringLiteral("RTPatch format %1 is newer than this reader knows (2.09)").arg(p.version, 4, 16, QLatin1Char('0'));
        return std::nullopt;
    }
    p.flags = r.u16();
    const quint32 ext = (p.flags & 0x8000) ? r.u32() : 0;
    if (ext & 7) {
        *err = QStringLiteral("unknown RTPatch options (%1)").arg(ext, 0, 16);
        return std::nullopt;
    }
    const bool extra = (ext >> 16) & 1;
    const quint16 optionFlags = r.u16();
    r.skip(4 + 4 + 2 + 2);  // total, reserved, default attributes, reserved
    const quint16 cmd = r.u16();
    if (cmd & 4)
        r.skip(4);  // combine id
    r.skip(4);
    // 5.x: where the patch finds the install, a registry key and value.
    if (p.flags & 0x1000) {
        const int n = r.u16();
        for (int i = 0; i < n && !r.bad; ++i) {
            r.skip(3);
            r.lp();
            r.lp();
            r.skip(2);
        }
    }
    if (p.flags & 0x0200) {
        const int n = r.u16();
        for (int i = 0; i < n && !r.bad; ++i)
            p.dirs << r.lp();
    }
    if (r.bad)
        return truncated();
    for (;;) {
        const quint16 h = r.u16();
        if (r.bad)
            return truncated();
        const int type = (h >> 12) & 0xf;
        if (type == 1)
            break;
        if (type < RtpRecord::Rename || type > RtpRecord::Delete) {
            *err = QStringLiteral("unknown RTPatch record type %1 (at byte %2)").arg(type).arg(r.pos - 2);
            return std::nullopt;
        }
        RtpRecord rec;
        rec.type = type;
        const quint16 opt = (h & 2) ? r.u16() : optionFlags;
        if (h & 4)
            rec.name = r.lp();
        if (opt & 0xc0) {
            r.vli();
            if (extra)
                r.vli();
        }
        if (h & 0x80)
            r.vli();
        if (h & 0x100)
            r.skip(2);
        if ((h & 0x200) && type != RtpRecord::Mkdir) {
            r.lp();
            r.lp();
        }
        if (type == RtpRecord::Mkdir)
            r.skip(6);
        r.skip(10);
        if (type == RtpRecord::New) {
            const qint64 n = r.vli();
            for (qint64 i = 0; i < n && !r.bad; ++i)
                rec.sources << readEntry(r, extra);
        } else if (type != RtpRecord::Mkdir) {
            if (type == RtpRecord::Modify) {
                r.skip(2);
                rec.sourceCount = r.vli();
            }
            const qint64 dc = r.vli();
            r.skip(4);
            rec.dataSize = r.u32();
            if (rec.sourceCount < 0 || dc < 0 || rec.sourceCount + dc > (file.size() - r.pos) / 34)
                return truncated();
            for (qint64 i = 0; i < rec.sourceCount && !r.bad; ++i)
                rec.sources << readEntry(r, extra);
            for (qint64 i = 0; i < dc && !r.bad; ++i)
                rec.targets << readEntry(r, extra);
            rec.dataOffset = r.pos;
            r.skip(rec.dataSize);
        }
        if (r.bad)
            return truncated();
        p.records << rec;
    }
    return p;
}

std::optional<RtpPatch> rtpParseFile(const QString &path, QString *err)
{
    QFile f(path);
    if (!f.open(QIODevice::ReadOnly)) {
        *err = QStringLiteral("cannot read %1: %2").arg(path, f.errorString());
        return std::nullopt;
    }
    return rtpParse(f.readAll(), err);
}

QString rtpUnsupported(const RtpPatch &patch)
{
    for (const RtpRecord &r : patch.records) {
        if (r.type != RtpRecord::Modify)
            return QStringLiteral("it has a %1 record (%2); only MODIFY records are supported")
                .arg(rtpTypeName(r.type), r.name);
        if (r.sourceCount != 1 || r.sources.size() != 1 || r.targets.size() != 1)
            return QStringLiteral("%1 is patched from %2 files at once, which is not supported")
                .arg(r.name).arg(r.sourceCount);
    }
    if (patch.records.isEmpty())
        return QStringLiteral("it changes no files");
    return {};
}

quint32 rtpChecksum(const QByteArray &data)
{
    quint32 w = 0;
    for (const char c : data) {
        const quint32 t = w ^ quint8(c);
        w = ((t << 8) | (t >> 22)) & 0x3fffffff;
    }
    return w;
}

std::optional<QByteArray> rtpDecompress(const QByteArray &file, qint64 offset, qint64 size, qint64 maxOut, QString *err)
{
    if (offset < 0 || size < 0 || offset + size > file.size()) {
        *err = QStringLiteral("the diff lies outside the patch");
        return std::nullopt;
    }
    BitIn bi{reinterpret_cast<const quint8 *>(file.constData()), offset, offset + size};
    auto truncated = [&] {
        *err = QStringLiteral("the diff is cut short or damaged");
        return std::nullopt;
    };
    if (bi.bits(16) != 0xb59c) {
        *err = QStringLiteral("not an RTPatch diff (bad magic)");
        return std::nullopt;
    }
    const bool raw = bi.bits(8);
    bi.bits(8);
    const int initP = int(bi.bits(12)), updP = int(bi.bits(12)), wflag = int(bi.bits(4));
    if (bi.bad)
        return truncated();
    const int distBits = wflag == 8 ? 7 : 6;
    std::optional<Huff> lit;
    if (!raw)
        lit.emplace(8, 0x10, initP, updP);
    Huff len(6, 0x0c, initP, updP), dist(6, 0x0c, initP, updP);
    auto broken = [&] { return bi.bad || len.bad || dist.bad || (lit && lit->bad); };

    QByteArray out;
    out.reserve(std::min(maxOut, size * 4 + 4096));
    for (;;) {
        if (out.size() >= maxOut) {
            *err = QStringLiteral("the diff unpacks to more than %1 bytes").arg(maxOut);
            return std::nullopt;
        }
        const int flag = bi.bit();
        if (bi.bad)
            return truncated();
        if (flag == 0) {
            const qint64 v = lit ? lit->decode(bi) : bi.bits(8);
            if (broken() || v > 0xff)
                return truncated();
            out.append(char(v));
            continue;
        }
        const qint64 lo = bi.bits(distBits);
        const qint64 hi = dist.decode(bi);
        if (broken())
            return truncated();
        const qint64 d = (hi << distBits) | lo;
        if (d == 0)
            break;
        const qint64 n = len.decode(bi) & 0x7f;
        if (broken())
            return truncated();
        const qint64 back = d + 1;
        for (qint64 i = 0; i < n && out.size() < maxOut; ++i)
            out.append(out.size() >= back ? out[out.size() - back] : '\0');
    }
    return out;
}

std::optional<QByteArray> rtpRun(const QByteArray &source, const QByteArray &ops, qint64 targetSize, qint64 sourceCount, QString *err)
{
    if (targetSize < 0 || targetSize > MaxTarget) {
        *err = QStringLiteral("the target is too large (%1 bytes)").arg(targetSize);
        return std::nullopt;
    }
    QByteArray out(targetSize, '\0');
    char *o = out.data();
    Ops r{ops, 0, {}};
    qint64 pos = 0, poke = 0;
    std::vector<std::pair<qint64, qint64>> gaps, stored;
    bool ended = false;

    auto failed = [&] {
        *err = r.err.isEmpty() ? QStringLiteral("the diff is damaged") : r.err;
        return std::nullopt;
    };
    auto gap = [&](qint64 n) {
        if (n > 0) {
            gaps.emplace_back(pos, n);
            pos += n;
        }
    };
    auto room = [&](qint64 at, qint64 n) {
        return at >= 0 && n >= 0 && at <= targetSize && n <= targetSize - at
            ? true
            : r.fail(QStringLiteral("the diff writes past the end of the target"));
    };
    auto copy = [&](qint64 adv, qint64 so, qint64 n) {
        gap(adv);
        if (so > source.size() || n > source.size() - so)
            return r.fail(QStringLiteral("the diff reads past the end of the source"));
        if (!room(pos, n))
            return false;
        std::memcpy(o + pos, source.constData() + so, size_t(n));
        pos += n;
        return true;
    };
    auto fill = [&](qint64 seek, const char *pat, int w, qint64 n) {
        gap(seek);
        if (!room(pos, n))
            return false;
        for (qint64 i = 0; i < n; ++i)
            o[pos + i] = pat ? pat[i % w] : '\0';
        pos += n;
        return true;
    };
    auto pokeAt = [&](qint64 at, int w, qint64 delta) {
        if (!room(at, w))
            return false;
        quint64 v = 0;
        for (int i = 0; i < w; ++i)
            v |= quint64(quint8(o[at + i])) << (8 * i);
        v += quint64(delta);
        for (int i = 0; i < w; ++i)
            o[at + i] = char((v >> (8 * i)) & 0xff);
        return true;
    };
    auto pokes = [&](int w, qint64 delta) {
        qint64 n;
        if (!r.num(&n))
            return false;
        poke = 0;
        for (qint64 i = 0; i < n; ++i) {
            qint64 step;
            if (!r.vli(&step))
                return false;
            poke += step;
            if (!pokeAt(poke, w, delta))
                return false;
        }
        return true;
    };
    auto delta = [&](int w, qint64 *d) {
        const char *p;
        if (!r.take(w, &p))
            return false;
        qint64 v = 0;
        for (int i = 0; i < w; ++i)
            v |= qint64(quint8(p[i])) << (8 * i);
        const qint64 sign = qint64(1) << (8 * w - 1);
        *d = (v ^ sign) - sign;
        return true;
    };
    auto skipSource = [&] {
        qint64 ignored;
        return sourceCount < 2 || r.vli(&ignored);
    };

    while (r.pos < ops.size()) {
        quint8 op;
        if (!r.byte(&op))
            return failed();
        bool ok = true;
        qint64 a = 0, b = 0, c = 0, d = 0;
        switch (op) {
        case 0x01:  // End
            ended = true;
            break;
        case 0x02:  // SetSource
            ok = r.vli(&a);
            pos = 0;
            poke = 0;
            break;
        case 0x03:  // Copy
        case 0x04:  // CopyGap
            ok = (op == 0x03 || r.num(&a)) && skipSource() && r.num(&b) && r.num(&c) && copy(a, b, c);
            break;
        case 0x05:  // Flush: the gaps and the rest are literal bytes
            if (targetSize > pos)
                gaps.emplace_back(pos, targetSize - pos);
            for (const auto &[at, n] : gaps) {
                const char *p;
                if (!(ok = room(at, n) && r.take(n, &p)))
                    break;
                std::memcpy(o + at, p, size_t(n));
            }
            gaps.clear();
            break;
        case 0x06:  // Poke1
            ok = r.vli(&a) && delta(1, &d);
            if (ok) {
                poke += a;
                ok = pokeAt(poke, 1, d);
            }
            break;
        case 0x07:  // Poke1xN
        case 0x0e:  // Poke1xNB
            ok = delta(1, &d) && pokes(1, d);
            break;
        case 0x08:  // Store
            ok = skipSource() && r.num(&a) && r.num(&b);
            if (ok)
                stored.emplace_back(a, b);
            break;
        case 0x09:  // Tcopy
        case 0x0a:  // TcopyGap
            ok = (op == 0x09 || r.num(&a)) && r.num(&b);
            if (ok && b >= qint64(stored.size()))
                ok = r.fail(QStringLiteral("the diff names a block it never stored"));
            if (ok)
                ok = copy(a, stored[size_t(b)].first, stored[size_t(b)].second);
            break;
        case 0x0b:  // Zfill
        case 0x0c:  // ZfillGap
            ok = (op == 0x0b || r.num(&a)) && r.num(&b) && fill(a, nullptr, 1, b);
            break;
        case 0x0d: {  // Poke1xNVar
            ok = r.num(&a);
            poke = 0;
            for (qint64 i = 0; ok && i < a; ++i) {
                qint64 step;
                ok = r.vli(&step) && delta(1, &d);
                if (ok) {
                    poke += step;
                    ok = pokeAt(poke, 1, d);
                }
            }
            break;
        }
        case 0x0f:  // Poke16xN
            ok = delta(2, &d) && pokes(2, d);
            break;
        case 0x10:  // Poke32xN
            ok = delta(4, &d) && pokes(4, d);
            break;
        case 0x11: case 0x12: case 0x13:  // Fill1/2/4
        case 0x14: case 0x15: case 0x16: {  // Fill1/2/4Gap
            const int w = (op == 0x11 || op == 0x14) ? 1 : (op == 0x12 || op == 0x15) ? 2 : 4;
            const char *pat = nullptr;
            ok = (op < 0x14 || r.num(&a)) && r.take(w, &pat) && r.num(&b) && fill(a, pat, w, b);
            break;
        }
        default:
            ok = r.fail(QStringLiteral("unknown diff opcode %1 at %2").arg(op, 2, 16, QLatin1Char('0')).arg(r.pos - 1));
        }
        if (!ok)
            return failed();
        if (ended)
            break;
    }
    if (!ended) {
        *err = QStringLiteral("the diff has no end");
        return std::nullopt;
    }
    if (!gaps.empty()) {
        *err = QStringLiteral("the diff leaves part of the target unwritten");
        return std::nullopt;
    }
    return out;
}

std::optional<QByteArray> rtpApplyRecord(const QByteArray &file, const RtpRecord &rec, const QByteArray &source, QString *err)
{
    if (rec.type != RtpRecord::Modify || rec.sources.size() != 1 || rec.targets.size() != 1 || rec.sourceCount != 1) {
        *err = QStringLiteral("unsupported record");
        return std::nullopt;
    }
    const RtpEntry &from = rec.sources.first(), &to = rec.targets.first();
    if (source.size() != from.size || rtpChecksum(source) != from.sum) {
        *err = QStringLiteral("not the version the patch was made for");
        return std::nullopt;
    }
    if (to.size > MaxTarget) {
        *err = QStringLiteral("the target is too large (%1 bytes)").arg(to.size);
        return std::nullopt;
    }
    QString e;
    const auto ops = rtpDecompress(file, rec.dataOffset, rec.dataSize, to.size * 2 + (qint64(4) << 20), &e);
    if (!ops) {
        *err = e;
        return std::nullopt;
    }
    auto out = rtpRun(source, *ops, to.size, rec.sourceCount, &e);
    if (!out) {
        *err = e;
        return std::nullopt;
    }
    if (rtpChecksum(*out) != to.sum) {
        *err = QStringLiteral("the result does not match the patch's checksum");
        return std::nullopt;
    }
    return out;
}

QString rtpSkipKey(const QString &entry)
{
    QString k = QString(entry).replace(QLatin1Char('\\'), QLatin1Char('/')).toLower();
    while (k.startsWith(QLatin1String("./")))
        k.remove(0, 2);
    return k;
}

bool rtpApplyFile(const QString &patch, const QString &dir, QStringList *changed, QStringList *notes, QString *err,
                  const QStringList &skip, bool *mismatch)
{
    if (mismatch)
        *mismatch = false;
    QFile pf(patch);
    if (!pf.open(QIODevice::ReadOnly)) {
        *err = QStringLiteral("cannot read %1: %2").arg(patch, pf.errorString());
        return false;
    }
    const QByteArray pb = pf.readAll();
    QString e;
    const auto p = rtpParse(pb, &e);
    if (!p) {
        *err = e;
        return false;
    }
    const QString why = rtpUnsupported(*p);
    if (!why.isEmpty()) {
        *err = QStringLiteral("trebucket cannot apply this patch: %1").arg(why);
        return false;
    }

    // Records by the work-dir file they land on, in patch order.
    QStringList order;
    QHash<QString, QList<const RtpRecord *>> byFile;
    QHash<QString, QString> spelled;
    for (const RtpRecord &rec : p->records) {
        QString unsafe;
        const auto safe = safeEntryPath(QString(rec.name).replace(QLatin1Char('\\'), QLatin1Char('/')), &unsafe);
        if (!safe || safe->isEmpty()) {
            *err = QStringLiteral("the patch names '%1', which is not a valid path").arg(rec.name);
            return false;
        }
        QString r = foldCase(dir, *safe);
        const qsizetype slash = r.lastIndexOf(QLatin1Char('/'));
        if (slash >= 0 && !QFileInfo(dir + QLatin1Char('/') + r.left(slash)).isDir())
            r = foldCase(dir, r.mid(slash + 1));
        if (!resolvesInside(dir, r)) {
            *err = QStringLiteral("%1 leads outside the work dir").arg(r);
            return false;
        }
        const QString key = r.toLower();
        if (!byFile.contains(key)) {
            order << key;
            spelled.insert(key, r);
        }
        byFile[key] << &rec;
    }

    struct Out {
        QString rel;
        QByteArray data;
        QFileDevice::Permissions perms;
    };
    QList<Out> outs;
    int current = 0, skipped = 0;
    QSet<QString> skipKeys;
    for (const QString &s : skip)
        skipKeys.insert(rtpSkipKey(s));
    for (const QString &s : skip)
        if (!byFile.contains(rtpSkipKey(s)))
            notes->append(QStringLiteral("skip %1: the patch does not change that file").arg(s));
    for (const QString &key : std::as_const(order)) {
        const QString r = spelled.value(key);
        if (skipKeys.contains(key)) {
            notes->append(QStringLiteral("%1: left alone (skip)").arg(r));
            ++skipped;
            continue;
        }
        const QString path = dir + QLatin1Char('/') + r;
        const QFileInfo fi(path);
        if (!fi.exists() && !fi.isSymLink()) {
            notes->append(QStringLiteral("%1: not in the work dir, skipped").arg(r));
            continue;
        }
        if (fi.isSymLink() || !fi.isFile()) {
            *err = QStringLiteral("%1 is not a regular file").arg(r);
            return false;
        }
        QFile f(path);
        if (!f.open(QIODevice::ReadOnly)) {
            *err = QStringLiteral("cannot read %1: %2").arg(r, f.errorString());
            return false;
        }
        const QByteArray src = f.readAll();
        const quint32 sum = rtpChecksum(src);
        const QList<const RtpRecord *> &recs = byFile.value(key);
        const RtpRecord *use = nullptr;
        bool done = false;
        for (const RtpRecord *rec : recs) {
            const RtpEntry &from = rec->sources.first(), &to = rec->targets.first();
            if (!use && from.size == src.size() && from.sum == sum)
                use = rec;
            if (to.size == src.size() && to.sum == sum)
                done = true;
        }
        if (!use) {
            if (done) {
                notes->append(QStringLiteral("%1: already patched").arg(r));
                ++current;
                continue;
            }
            *err = QStringLiteral("%1 matches none of the %2 version%3 the patch knows")
                       .arg(r).arg(recs.size()).arg(recs.size() == 1 ? QString() : QStringLiteral("s"));
            if (mismatch)
                *mismatch = true;
            return false;
        }
        const auto out = rtpApplyRecord(pb, *use, src, &e);
        if (!out) {
            *err = QStringLiteral("%1: %2").arg(r, e);
            return false;
        }
        outs.append({r, *out, f.permissions()});
    }
    if (outs.isEmpty() && current == 0 && skipped == 0) {
        *err = QStringLiteral("none of the files the patch changes are in the work dir");
        if (mismatch)
            *mismatch = true;
        return false;
    }
    for (const Out &o : std::as_const(outs)) {
        const QString path = dir + QLatin1Char('/') + o.rel;
        QSaveFile sf(path);
        sf.setDirectWriteFallback(false);
        if (!sf.open(QIODevice::WriteOnly) || sf.write(o.data) != o.data.size() || !sf.commit()) {
            *err = QStringLiteral("cannot write %1: %2").arg(o.rel, sf.errorString());
            return false;
        }
        QFile::setPermissions(path, o.perms);
        changed->append(o.rel);
    }
    return true;
}

} // namespace tb
