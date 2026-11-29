// SPDX-License-Identifier: EUPL-1.2
#include "registry.h"
#include "util.h"

#include <QFile>
#include <QStringDecoder>

#include <algorithm>

namespace tb {

static const QString kHkcu = QStringLiteral("HKEY_CURRENT_USER");
static const QString kHklm = QStringLiteral("HKEY_LOCAL_MACHINE");

static QByteArray utf16z(const QString &s)
{
    QByteArray b;
    b.reserve((s.size() + 1) * 2);
    for (QChar c : s) {
        b.append(char(c.unicode() & 0xff));
        b.append(char(c.unicode() >> 8));
    }
    b.append('\0');
    b.append('\0');
    return b;
}

RegValue RegValue::string(const QString &name, const QString &s, quint32 type)
{
    RegValue v;
    v.name = name;
    v.type = type;
    v.data = utf16z(s);
    return v;
}

RegValue RegValue::dword(const QString &name, quint32 x)
{
    RegValue v;
    v.name = name;
    v.type = 4;
    v.data = QByteArray(4, '\0');
    for (int i = 0; i < 4; ++i)
        v.data[i] = char((x >> (8 * i)) & 0xff);
    return v;
}

static QString parentOf(const QString &path)
{
    const int i = path.lastIndexOf(QLatin1Char('\\'));
    return i < 0 ? QString() : path.left(i);
}

RegKey &RegTree::key(const QString &path)
{
    const QString k = path.toLower();
    auto it = keys.find(k);
    if (it == keys.end())
        it = keys.insert(k, RegKey{path, {}});
    return *it;
}

const RegKey *RegTree::find(const QString &path) const
{
    const auto it = keys.constFind(path.toLower());
    return it == keys.cend() ? nullptr : &*it;
}

int RegPatch::valueCount() const
{
    int n = 0;
    for (const RegKey &k : keys)
        n += int(k.values.size());
    return n;
}

QStringList RegPatch::keyPaths() const
{
    QStringList out = deletedKeys;
    for (const RegKey &k : keys)
        out << k.path;
    return out;
}

// ---- reading Wine's files ---------------------------------------------------

static int hexDigit(QChar c)
{
    const char16_t u = c.unicode();
    if (u >= '0' && u <= '9')
        return u - '0';
    if (u >= 'a' && u <= 'f')
        return u - 'a' + 10;
    if (u >= 'A' && u <= 'F')
        return u - 'A' + 10;
    return -1;
}

// From s[i] (after the opening quote or bracket) up to an unescaped `close`,
// undoing wineserver's escapes; i ends after `close`.
static bool readWineString(const QString &s, int &i, QChar close, QString *out)
{
    QString r;
    while (i < s.size()) {
        const QChar c = s[i++];
        if (c == close) {
            *out = r;
            return true;
        }
        if (c != QLatin1Char('\\')) {
            r += c;
            continue;
        }
        if (i >= s.size())
            return false;
        const QChar e = s[i++];
        switch (e.unicode()) {
        case 'a': r += QChar(7); break;
        case 'b': r += QChar(8); break;
        case 'e': r += QChar(27); break;
        case 'f': r += QChar(12); break;
        case 'n': r += QChar(10); break;
        case 'r': r += QChar(13); break;
        case 't': r += QChar(9); break;
        case 'v': r += QChar(11); break;
        case 'x': {
            uint v = 0;
            int n = 0;
            while (n < 4 && i < s.size() && hexDigit(s[i]) >= 0) {
                v = v * 16 + uint(hexDigit(s[i]));
                ++i;
                ++n;
            }
            r += n ? QChar(char16_t(v)) : QLatin1Char('x');
            break;
        }
        default:
            if (e >= QLatin1Char('0') && e <= QLatin1Char('7')) {
                uint v = e.unicode() - '0';
                int n = 1;
                while (n < 3 && i < s.size() && s[i] >= QLatin1Char('0') && s[i] <= QLatin1Char('7')) {
                    v = v * 8 + (s[i].unicode() - '0');
                    ++i;
                    ++n;
                }
                r += QChar(char16_t(v));
            } else {
                r += e;
            }
        }
    }
    return false;
}

// "01,02,ff" (spaces allowed); a trailing '\' means the bytes go on.
static bool readHexBytes(QStringView s, QByteArray &out, bool *more)
{
    s = s.trimmed();
    *more = s.endsWith(QLatin1Char('\\'));
    if (*more)
        s.chop(1);
    for (QStringView t : s.split(QLatin1Char(','))) {
        t = t.trimmed();
        if (t.isEmpty())
            continue;
        if (t.size() > 2)
            return false;
        int v = 0;
        for (QChar c : t) {
            const int d = hexDigit(c);
            if (d < 0)
                return false;
            v = v * 16 + d;
        }
        out.append(char(v));
    }
    return true;
}

static QStringList splitLines(const QString &text)
{
    QStringList lines = text.split(QLatin1Char('\n'));
    for (QString &l : lines)
        if (l.endsWith(QLatin1Char('\r')))
            l.chop(1);
    return lines;
}

// "str(2):", "hex(7):" -> the type; i ends after ':'.
static bool readTypeTag(const QString &s, int &i, quint32 *type)
{
    if (i >= s.size() || s[i] != QLatin1Char('('))
        return false;
    const int close = s.indexOf(QLatin1Char(')'), i);
    if (close < 0 || close + 1 >= s.size() || s[close + 1] != QLatin1Char(':'))
        return false;
    bool ok = false;
    *type = s.mid(i + 1, close - i - 1).toUInt(&ok, 16);
    i = close + 2;
    return ok;
}

bool readWineRegistryFile(const QString &file, const QString &root, RegTree &into, QString *err)
{
    QFile f(file);
    if (!f.open(QIODevice::ReadOnly)) {
        if (err)
            *err = QStringLiteral("cannot read %1: %2").arg(file, f.errorString());
        return false;
    }
    // wineserver escapes everything above 127, so the file is ASCII.
    const QStringList lines = splitLines(QString::fromLatin1(f.readAll()));
    if (lines.value(0) != QLatin1String("WINE REGISTRY Version 2")) {
        if (err)
            *err = QStringLiteral("%1 is not a Wine registry file").arg(file);
        return false;
    }
    auto bad = [&](int n) {
        if (err)
            *err = QStringLiteral("%1: cannot read line %2").arg(file).arg(n + 1);
        return false;
    };
    RegKey *cur = nullptr;
    for (int n = 1; n < lines.size(); ++n) {
        const QString &line = lines[n];
        if (line.isEmpty() || line[0] == QLatin1Char(';') || line[0] == QLatin1Char('#'))
            continue;
        int i = 1;
        if (line[0] == QLatin1Char('[')) {
            QString path;
            if (!readWineString(line, i, QLatin1Char(']'), &path))
                return bad(n);
            cur = &into.key(path.isEmpty() ? root : root + QLatin1Char('\\') + path);
            continue;
        }
        if (!cur)
            continue;
        RegValue v;
        if (line[0] == QLatin1Char('@')) {
            i = 1;
        } else if (line[0] == QLatin1Char('"')) {
            if (!readWineString(line, i, QLatin1Char('"'), &v.name))
                return bad(n);
        } else {
            continue;  // nothing else is written at this level
        }
        if (i >= line.size() || line[i] != QLatin1Char('='))
            return bad(n);
        ++i;
        const QStringView rest = QStringView(line).mid(i);
        if (rest.startsWith(QLatin1Char('"')) || rest.startsWith(QLatin1String("str("))) {
            v.type = 1;
            if (rest.startsWith(QLatin1String("str("))) {
                i += 3;
                if (!readTypeTag(line, i, &v.type))
                    return bad(n);
            }
            if (i >= line.size() || line[i] != QLatin1Char('"'))
                return bad(n);
            ++i;
            QString s;
            if (!readWineString(line, i, QLatin1Char('"'), &s))
                return bad(n);
            v.data = utf16z(s);
        } else if (rest.startsWith(QLatin1String("dword:"))) {
            bool ok = false;
            const quint32 x = rest.mid(6).trimmed().toUInt(&ok, 16);
            if (!ok)
                return bad(n);
            v = RegValue::dword(v.name, x);
        } else if (rest.startsWith(QLatin1String("hex"))) {
            i += 3;
            v.type = 3;
            if (i < line.size() && line[i] == QLatin1Char('(')) {
                if (!readTypeTag(line, i, &v.type))
                    return bad(n);
            } else if (i < line.size() && line[i] == QLatin1Char(':')) {
                ++i;
            } else {
                return bad(n);
            }
            bool more = false;
            if (!readHexBytes(QStringView(line).mid(i), v.data, &more))
                return bad(n);
            while (more && n + 1 < lines.size()) {
                ++n;
                if (!readHexBytes(lines[n], v.data, &more))
                    return bad(n);
            }
        } else {
            return bad(n);
        }
        cur->values.insert(v.name.toLower(), v);
    }
    // wineserver leaves out keys that only hold other keys; they exist all
    // the same.
    QList<RegKey> missing;
    for (const RegKey &k : std::as_const(into.keys))
        for (QString p = parentOf(k.path); !p.isEmpty(); p = parentOf(p)) {
            if (into.keys.contains(p.toLower()))
                break;
            missing.append(RegKey{p, {}});
        }
    for (const RegKey &k : missing)
        into.keys.insert(k.path.toLower(), k);
    return true;
}

std::optional<RegTree> readWinePrefixRegistry(const QString &dir, QString *err)
{
    RegTree t;
    if (!readWineRegistryFile(dir + QStringLiteral("/user.reg"), kHkcu, t, err)
        || !readWineRegistryFile(dir + QStringLiteral("/system.reg"), kHklm, t, err))
        return std::nullopt;
    return t;
}

// ---- key names ----------------------------------------------------------------

// The root of `key` in its long form; nullopt for an unknown one.
static std::optional<QString> expandRoot(const QString &key)
{
    const int i = key.indexOf(QLatin1Char('\\'));
    const QString root = (i < 0 ? key : key.left(i)).toUpper();
    const QString rest = i < 0 ? QString() : key.mid(i);
    if (root == QLatin1String("HKCU") || root == kHkcu)
        return kHkcu + rest;
    if (root == QLatin1String("HKLM") || root == kHklm)
        return kHklm + rest;
    if (root == QLatin1String("HKCR") || root == QLatin1String("HKEY_CLASSES_ROOT"))
        return kHklm + QStringLiteral("\\Software\\Classes") + rest;
    return std::nullopt;
}

std::optional<QString> normalizeRegKey(const QString &key, QString *why)
{
    QString k = key.trimmed();
    while (k.endsWith(QLatin1Char('\\')))
        k.chop(1);
    while (k.contains(QLatin1String("\\\\")))
        k.replace(QLatin1String("\\\\"), QLatin1String("\\"));
    const auto full = expandRoot(k);
    if (!full) {
        if (why)
            *why = QStringLiteral("must start with HKCU, HKLM or HKCR (or their long names)");
        return std::nullopt;
    }
    QString l = full->toLower();
    static const QString ccs = QStringLiteral("hkey_local_machine\\system\\currentcontrolset");
    if (l == ccs || l.startsWith(ccs + QLatin1Char('\\')))
        l = QStringLiteral("hkey_local_machine\\system\\controlset001") + l.mid(ccs.size());
    return l;
}

// ---- regedit files ------------------------------------------------------------

// regedit's escapes: \\ and \" (and \n \r \0, as Wine's regedit reads them).
static bool readRegString(const QString &s, int &i, QString *out)
{
    QString r;
    while (i < s.size()) {
        const QChar c = s[i++];
        if (c == QLatin1Char('"')) {
            *out = r;
            return true;
        }
        if (c != QLatin1Char('\\') || i >= s.size()) {
            r += c;
            continue;
        }
        const QChar e = s[i++];
        switch (e.unicode()) {
        case '\\': r += QLatin1Char('\\'); break;
        case '"': r += QLatin1Char('"'); break;
        case 'n': r += QChar(10); break;
        case 'r': r += QChar(13); break;
        case '0': r += QChar(0); break;
        default: r += c; r += e;
        }
    }
    return false;
}

std::optional<RegPatch> parseRegText(const QString &text, QString *err)
{
    QStringList lines = splitLines(text);
    int n = 0;
    while (n < lines.size() && lines[n].trimmed().isEmpty())
        ++n;
    const QString head = n < lines.size() ? lines[n].trimmed() : QString();
    if (head != QLatin1String("Windows Registry Editor Version 5.00") && head != QLatin1String("REGEDIT4")) {
        if (err)
            *err = QStringLiteral("not a .reg file (no \"Windows Registry Editor Version 5.00\" line)");
        return std::nullopt;
    }
    auto bad = [&](int at, const QString &what) {
        if (err)
            *err = QStringLiteral("line %1: %2").arg(at + 1).arg(what);
        return std::nullopt;
    };
    RegPatch p;
    RegKey *cur = nullptr;
    for (++n; n < lines.size(); ++n) {
        const int at = n;
        QString line = lines[n].trimmed();
        while (line.endsWith(QLatin1Char('\\')) && n + 1 < lines.size())
            line = line.chopped(1) + lines[++n].trimmed();
        if (line.isEmpty() || line.startsWith(QLatin1Char(';')))
            continue;
        if (line.startsWith(QLatin1Char('['))) {
            const int close = line.lastIndexOf(QLatin1Char(']'));
            if (close < 0)
                return bad(at, QStringLiteral("no ] after the key"));
            const bool del = line.size() > 1 && line[1] == QLatin1Char('-');
            const auto full = expandRoot(line.mid(del ? 2 : 1, close - (del ? 2 : 1)));
            if (!full)
                return bad(at, QStringLiteral("unsupported root key"));
            if (del) {
                p.deletedKeys << *full;
                cur = nullptr;
            } else {
                const QString k = full->toLower();
                auto it = p.keys.find(k);
                if (it == p.keys.end())
                    it = p.keys.insert(k, RegKey{*full, {}});
                cur = &*it;
            }
            continue;
        }
        if (!cur)
            return bad(at, QStringLiteral("value outside a key"));
        RegValue v;
        int i = 1;
        if (line[0] == QLatin1Char('@')) {
            i = 1;
        } else if (line[0] == QLatin1Char('"')) {
            if (!readRegString(line, i, &v.name))
                return bad(at, QStringLiteral("unterminated name"));
        } else {
            return bad(at, QStringLiteral("cannot read the line"));
        }
        while (i < line.size() && line[i].isSpace())
            ++i;
        if (i >= line.size() || line[i] != QLatin1Char('='))
            return bad(at, QStringLiteral("no = after the name"));
        ++i;
        while (i < line.size() && line[i].isSpace())
            ++i;
        const QStringView rest = QStringView(line).mid(i);
        if (rest == QLatin1String("-")) {
            v.remove = true;
        } else if (rest.startsWith(QLatin1Char('"'))) {
            ++i;
            QString s;
            if (!readRegString(line, i, &s))
                return bad(at, QStringLiteral("unterminated string"));
            v.data = utf16z(s);
        } else if (rest.startsWith(QLatin1String("dword:"), Qt::CaseInsensitive)) {
            bool ok = false;
            const quint32 x = rest.mid(6).trimmed().toUInt(&ok, 16);
            if (!ok)
                return bad(at, QStringLiteral("bad dword"));
            v = RegValue::dword(v.name, x);
        } else if (rest.startsWith(QLatin1String("hex"), Qt::CaseInsensitive)) {
            i += 3;
            v.type = 3;
            if (i < line.size() && line[i] == QLatin1Char('(')) {
                if (!readTypeTag(line, i, &v.type))
                    return bad(at, QStringLiteral("bad hex(type)"));
            } else if (i < line.size() && line[i] == QLatin1Char(':')) {
                ++i;
            } else {
                return bad(at, QStringLiteral("bad hex value"));
            }
            bool more = false;
            if (!readHexBytes(QStringView(line).mid(i), v.data, &more))
                return bad(at, QStringLiteral("bad hex bytes"));
        } else {
            return bad(at, QStringLiteral("unknown value type"));
        }
        cur->values.insert(v.name.toLower(), v);
    }
    return p;
}

std::optional<RegPatch> readRegFile(const QString &file, QString *err)
{
    QFile f(file);
    if (!f.open(QIODevice::ReadOnly)) {
        if (err)
            *err = QStringLiteral("cannot read %1: %2").arg(file, f.errorString());
        return std::nullopt;
    }
    const QByteArray raw = f.readAll();
    QString text;
    if (raw.startsWith("\xff\xfe")) {
        QStringDecoder d(QStringDecoder::Utf16LE);
        text = d(raw.mid(2));
    } else {
        text = QString::fromUtf8(raw.startsWith("\xef\xbb\xbf") ? raw.mid(3) : raw);
    }
    QString e;
    auto p = parseRegText(text, &e);
    if (!p && err)
        *err = QStringLiteral("%1: %2").arg(file, e);
    return p;
}

static QString escapeReg(const QString &s)
{
    QString r = s;
    r.replace(QLatin1Char('\\'), QLatin1String("\\\\"));
    r.replace(QLatin1Char('"'), QLatin1String("\\\""));
    return r;
}

// The text of a REG_SZ that can be written as "…": terminated once, no
// control characters.
static std::optional<QString> plainString(const RegValue &v)
{
    if (v.type != 1 || v.data.size() < 2 || v.data.size() % 2)
        return std::nullopt;
    const int n = int(v.data.size() / 2);
    QString s;
    s.reserve(n - 1);
    for (int i = 0; i < n; ++i) {
        const char16_t u = char16_t(uchar(v.data[2 * i]) | (uchar(v.data[2 * i + 1]) << 8));
        if (i == n - 1)
            return u == 0 ? std::optional<QString>(s) : std::nullopt;
        if (u < 0x20 || u == 0x7f)
            return std::nullopt;
        s += QChar(u);
    }
    return std::nullopt;
}

static QString valueLine(const RegValue &v)
{
    const QString name = v.name.isEmpty() ? QStringLiteral("@") : QLatin1Char('"') + escapeReg(v.name) + QLatin1Char('"');
    if (v.remove)
        return name + QStringLiteral("=-");
    if (const auto s = plainString(v))
        return name + QStringLiteral("=\"") + escapeReg(*s) + QLatin1Char('"');
    if (v.type == 4 && v.data.size() == 4) {
        quint32 x = 0;
        for (int i = 3; i >= 0; --i)
            x = (x << 8) | uchar(v.data[i]);
        return name + QStringLiteral("=dword:%1").arg(x, 8, 16, QLatin1Char('0'));
    }
    QString out;
    QString line = name + (v.type == 3 ? QStringLiteral("=hex:") : QStringLiteral("=hex(%1):").arg(v.type, 0, 16));
    for (int i = 0; i < v.data.size(); ++i) {
        const QString b = QStringLiteral("%1").arg(uchar(v.data[i]), 2, 16, QLatin1Char('0'))
                          + (i + 1 < v.data.size() ? QStringLiteral(",") : QString());
        if (line.size() + b.size() > 78 && line.endsWith(QLatin1Char(','))) {
            out += line + QStringLiteral("\\\n");
            line = QStringLiteral("  ");
        }
        line += b;
    }
    return out + line;
}

QString regText(const RegPatch &p)
{
    QString t = QStringLiteral("Windows Registry Editor Version 5.00\n\n");
    for (const QString &k : p.deletedKeys)
        t += QStringLiteral("[-%1]\n\n").arg(k);
    for (const RegKey &k : p.keys) {
        t += QLatin1Char('[') + k.path + QStringLiteral("]\n");
        for (const RegValue &v : k.values)
            t += valueLine(v) + QLatin1Char('\n');
        t += QLatin1Char('\n');
    }
    return t;
}

bool writeRegFile(const QString &file, const RegPatch &p, QString *err)
{
    const QString t = regText(p);
    const bool ascii = std::all_of(t.cbegin(), t.cend(), [](QChar c) { return c.unicode() < 0x80; });
    QByteArray out;
    if (ascii) {
        out = t.toLatin1();
    } else {
        out = QByteArray("\xff\xfe", 2);
        const QByteArray z = utf16z(t);
        out += z.left(z.size() - 2);
    }
    return atomicWrite(file, out, err);
}

// ---- filters, diffs, undo -----------------------------------------------------

// HKLM\Software\X <-> HKLM\Software\Wow6432Node\X (where a 32-bit program
// on a 64-bit prefix really writes); empty when there is no twin.
static QString wowTwin(const QString &k)
{
    static const QString sw = QStringLiteral("hkey_local_machine\\software\\");
    static const QString wow = QStringLiteral("hkey_local_machine\\software\\wow6432node\\");
    if (k.startsWith(wow))
        return sw + k.mid(wow.size());
    if (k.startsWith(sw) && k.size() > sw.size() && k != wow.chopped(1))
        return wow + k.mid(sw.size());
    return QString();
}

static QStringList withTwins(const QStringList &keys)
{
    QStringList out;
    for (const QString &k : keys) {
        out << k;
        const QString t = wowTwin(k);
        if (!t.isEmpty())
            out << t;
    }
    out.removeDuplicates();
    return out;
}

static bool under(const QString &path, const QString &k)
{
    return path.startsWith(k) && (path.size() == k.size() || path[k.size()] == QLatin1Char('\\'));
}

static bool underAny(const QString &path, const QStringList &keys)
{
    for (const QString &k : keys)
        if (under(path, k))
            return true;
    return false;
}

const QStringList &RegFilter::noise()
{
    static const QStringList list = withTwins({
        QStringLiteral("hkey_local_machine\\system\\controlset001\\enum"),
        QStringLiteral("hkey_local_machine\\system\\controlset001\\control\\class"),
        QStringLiteral("hkey_local_machine\\system\\controlset001\\control\\deviceclasses"),
        QStringLiteral("hkey_local_machine\\system\\controlset001\\control\\video"),
        QStringLiteral("hkey_local_machine\\system\\controlset001\\control\\graphicsdrivers"),
        QStringLiteral("hkey_local_machine\\system\\controlset001\\control\\session manager\\environment"),
        QStringLiteral("hkey_local_machine\\system\\controlset001\\services"),
        QStringLiteral("hkey_local_machine\\system\\controlset001\\hardware profiles"),
        QStringLiteral("hkey_local_machine\\system\\mounteddevices"),
        QStringLiteral("hkey_local_machine\\hardware"),
        QStringLiteral("hkey_local_machine\\software\\wine"),
        QStringLiteral("hkey_local_machine\\software\\microsoft\\cryptography"),
        QStringLiteral("hkey_local_machine\\software\\microsoft\\windows nt\\currentversion\\fonts"),
        QStringLiteral("hkey_local_machine\\software\\microsoft\\windows nt\\currentversion\\networkcards"),
        QStringLiteral("hkey_local_machine\\software\\microsoft\\windows nt\\currentversion\\perflib"),
        QStringLiteral("hkey_current_user\\software\\wine"),
        QStringLiteral("hkey_current_user\\software\\microsoft\\windows\\currentversion\\explorer"),
        QStringLiteral("hkey_current_user\\software\\microsoft\\windows\\shell"),
        QStringLiteral("hkey_current_user\\software\\microsoft\\windows\\shellnoroam"),
        QStringLiteral("hkey_current_user\\volatile environment"),
    });
    return list;
}

RegFilter RegFilter::from(const QString &mode, const QStringList &keys, const QStringList &ignore)
{
    RegFilter f;
    f.mode = mode == QLatin1String("all") ? All : mode == QLatin1String("listed") ? Listed : Off;
    auto norm = [](const QStringList &in) {
        QStringList out;
        for (const QString &k : in)
            if (auto n = normalizeRegKey(k))
                out << *n;
        return withTwins(out);
    };
    f.keys = norm(keys);
    f.ignore = norm(ignore);
    return f;
}

bool RegFilter::matches(const QString &path) const
{
    if (mode == Off || underAny(path, ignore))
        return false;
    if (mode == All)
        return !underAny(path, noise());
    return underAny(path, keys);
}

RegPatch diffRegistry(const RegTree &before, const RegTree &after, const RegFilter &f)
{
    RegPatch p;
    for (auto it = before.keys.cbegin(); it != before.keys.cend(); ++it) {
        if (after.keys.contains(it.key()) || !f.matches(it.key()))
            continue;
        // Only the topmost key deleted (regedit deletes what is below).
        const QString par = parentOf(it.key());
        if (!par.isEmpty() && before.keys.contains(par) && !after.keys.contains(par) && f.matches(par))
            continue;
        p.deletedKeys << it->path;
    }
    for (auto it = after.keys.cbegin(); it != after.keys.cend(); ++it) {
        if (!f.matches(it.key()))
            continue;
        const auto b = before.keys.constFind(it.key());
        if (b == before.keys.cend()) {
            p.keys.insert(it.key(), *it);
            continue;
        }
        RegKey out{it->path, {}};
        for (auto v = it->values.cbegin(); v != it->values.cend(); ++v) {
            const auto bv = b->values.constFind(v.key());
            if (bv == b->values.cend() || !bv->sameAs(*v))
                out.values.insert(v.key(), *v);
        }
        for (auto bv = b->values.cbegin(); bv != b->values.cend(); ++bv)
            if (!it->values.contains(bv.key())) {
                RegValue r;
                r.name = bv->name;
                r.remove = true;
                out.values.insert(bv.key(), r);
            }
        if (!out.values.isEmpty())
            p.keys.insert(it.key(), out);
    }
    return p;
}

RegPatch undoPatch(const RegTree &baseline, const QList<RegPatch> &touched)
{
    QMap<QString, QString> whole;                      // keys created or deleted
    QMap<QString, QMap<QString, QString>> values;      // key -> value name (lower -> spelled)
    for (const RegPatch &p : touched) {
        for (const QString &k : p.deletedKeys)
            whole.insert(k.toLower(), k);
        for (auto it = p.keys.cbegin(); it != p.keys.cend(); ++it) {
            if (!baseline.keys.contains(it.key())) {
                whole.insert(it.key(), it->path);
                continue;
            }
            auto &names = values[it.key()];
            for (auto v = it->values.cbegin(); v != it->values.cend(); ++v)
                names.insert(v.key(), v->name);
        }
    }
    QStringList top;  // `whole` without the keys below another one
    for (auto it = whole.cbegin(); it != whole.cend(); ++it)
        if (!underAny(it.key(), top))
            top << it.key();

    RegPatch u;
    for (const QString &w : top) {
        u.deletedKeys << whole.value(w);
        for (auto it = baseline.keys.lowerBound(w); it != baseline.keys.cend() && it.key().startsWith(w); ++it)
            if (under(it.key(), w))
                u.keys.insert(it.key(), *it);
    }
    for (auto it = values.cbegin(); it != values.cend(); ++it) {
        if (underAny(it.key(), top))
            continue;
        const RegKey b = baseline.keys.value(it.key());
        RegKey out{b.path, {}};
        for (auto n = it->cbegin(); n != it->cend(); ++n) {
            const auto bv = b.values.constFind(n.key());
            if (bv != b.values.cend()) {
                out.values.insert(n.key(), *bv);
            } else {
                RegValue r;
                r.name = n.value();
                r.remove = true;
                out.values.insert(n.key(), r);
            }
        }
        if (!out.values.isEmpty())
            u.keys.insert(it.key(), out);
    }
    return u;
}

} // namespace tb
