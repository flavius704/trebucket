// SPDX-License-Identifier: EUPL-1.2
#include "glob.h"

#include <vector>

namespace tb {

static bool chEq(QChar a, QChar b) { return a.toCaseFolded() == b.toCaseFolded(); }

// Returns the index after the class, or -1 if malformed. Sets matched.
static int matchClass(const QString &p, int i, QChar c, bool *matched)
{
    // p[i] == '['
    int j = i + 1;
    bool neg = false;
    if (j < p.size() && (p[j] == QLatin1Char('!') || p[j] == QLatin1Char('^'))) {
        neg = true;
        ++j;
    }
    bool any = false;
    bool first = true;
    const QChar cf = c.toCaseFolded();
    while (j < p.size() && (first || p[j] != QLatin1Char(']'))) {
        first = false;
        QChar lo = p[j];
        if (j + 2 < p.size() && p[j + 1] == QLatin1Char('-') && p[j + 2] != QLatin1Char(']')) {
            QChar hi = p[j + 2];
            if ((cf >= lo.toCaseFolded() && cf <= hi.toCaseFolded()) || (c >= lo && c <= hi))
                any = true;
            j += 3;
        } else {
            if (chEq(lo, c))
                any = true;
            ++j;
        }
    }
    if (j >= p.size())
        return -1;
    *matched = (any != neg) && c != QLatin1Char('/');
    return j + 1;
}

// The places (pattern index, path index) from which nothing matched. A
// pattern with several stars comes back to the same place by many ways;
// remembering the dead ends keeps that from growing exponentially.
struct DeadEnds {
    std::vector<bool> seen;
    qsizetype width = 0;
    bool known(int pi, int si) const { return !seen.empty() && seen[size_t(pi * width + si)]; }
    void mark(int pi, int si)
    {
        if (!seen.empty())
            seen[size_t(pi * width + si)] = true;
    }
};

static bool matchFrom(const QString &p, int pi, const QString &s, int si, DeadEnds &dead);

static bool matchHere(const QString &p, int pi, const QString &s, int si, DeadEnds &dead)
{
    if (dead.known(pi, si))
        return false;
    const bool ok = matchFrom(p, pi, s, si, dead);
    if (!ok)
        dead.mark(pi, si);
    return ok;
}

static bool matchFrom(const QString &p, int pi, const QString &s, int si, DeadEnds &dead)
{
    while (pi < p.size()) {
        const QChar pc = p[pi];
        if (pc == QLatin1Char('*')) {
            const bool dbl = pi + 1 < p.size() && p[pi + 1] == QLatin1Char('*');
            if (dbl) {
                int next = pi + 2;
                // "**/" may also match zero directories.
                if (next < p.size() && p[next] == QLatin1Char('/')) {
                    if (matchHere(p, next + 1, s, si, dead))
                        return true;
                }
                for (int k = si; k <= s.size(); ++k)
                    if (matchHere(p, next, s, k, dead))
                        return true;
                return false;
            }
            for (int k = si; k <= s.size(); ++k) {
                if (matchHere(p, pi + 1, s, k, dead))
                    return true;
                if (k < s.size() && s[k] == QLatin1Char('/'))
                    break;
            }
            return false;
        }
        if (si >= s.size())
            return false;
        if (pc == QLatin1Char('?')) {
            if (s[si] == QLatin1Char('/'))
                return false;
        } else if (pc == QLatin1Char('[')) {
            bool m = false;
            const int end = matchClass(p, pi, s[si], &m);
            if (end < 0) {
                if (!chEq(pc, s[si]))
                    return false;
            } else {
                if (!m)
                    return false;
                pi = end;
                ++si;
                continue;
            }
        } else if (!chEq(pc, s[si])) {
            return false;
        }
        ++pi;
        ++si;
    }
    return si == s.size();
}

static bool matchHere(const QString &p, const QString &s)
{
    DeadEnds dead;
    // One star cannot come back to a place twice.
    if (p.count(QLatin1Char('*')) > 1) {
        dead.width = s.size() + 1;
        dead.seen.assign(size_t((p.size() + 1) * dead.width), false);
    }
    return matchFrom(p, 0, s, 0, dead);
}

bool globMatch(const QString &patternIn, const QString &path)
{
    QString pattern = patternIn.trimmed();
    if (pattern.startsWith(QLatin1String("./")))
        pattern = pattern.mid(2);
    while (pattern.startsWith(QLatin1Char('/')))
        pattern = pattern.mid(1);
    if (pattern.isEmpty())
        return false;
    if (!pattern.contains(QLatin1Char('/'))) {
        const int slash = path.lastIndexOf(QLatin1Char('/'));
        return matchHere(pattern, path.mid(slash + 1));
    }
    if (pattern.endsWith(QLatin1String("/**"))) {
        const QString dir = pattern.left(pattern.size() - 3);
        if (matchHere(dir, path))
            return true;
    }
    if (pattern.endsWith(QLatin1Char('/')))
        pattern.chop(1);
    return matchHere(pattern, path);
}

bool globMatchAny(const QStringList &patterns, const QString &path)
{
    for (const QString &p : patterns)
        if (globMatch(p, path))
            return true;
    return false;
}

QString globError(const QString &pattern)
{
    if (pattern.trimmed().isEmpty())
        return QStringLiteral("empty pattern");
    // Classes end where the matcher ends them: "[[]" is one, for a '['.
    for (int i = 0; i < pattern.size(); ++i) {
        if (pattern[i] != QLatin1Char('['))
            continue;
        bool ignored = false;
        const int end = matchClass(pattern, i, QLatin1Char('x'), &ignored);
        if (end > 0)
            i = end - 1;
        else if (pattern.indexOf(QLatin1Char(']'), i) < 0)
            return QStringLiteral("unterminated '[' in pattern");
    }
    if (pattern.contains(QLatin1String("..")))
        return QStringLiteral("pattern must not contain '..'");
    return QString();
}

} // namespace tb
