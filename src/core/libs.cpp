// SPDX-License-Identifier: EUPL-1.2
#include "libs.h"

#include "game.h"
#include "hash.h"
#include "lock.h"
#include "padmap.h"
#include "process.h"
#include "projectile.h"
#include "savestates.h"
#include "util.h"

#include <QCoreApplication>
#include <QCryptographicHash>
#include <QDir>
#include <QFile>
#include <QFileInfo>
#include <QJsonArray>
#include <QJsonDocument>
#include <QRegularExpression>
#include <QSet>

#include <cerrno>
#include <cstring>
#include <dirent.h>
#include <fcntl.h>
#include <sys/stat.h>
#include <unistd.h>

namespace tb {

namespace {

constexpr char kManifest[] = "lib.json";
constexpr char kProvenance[] = "provenance.json";
constexpr qint64 kMaxManifest = 64 * 1024;
constexpr qint64 kMaxReg = 1 << 20;
constexpr qint64 kMaxLibFiles = 100000;

bool validRegName(const QString &n)
{
    static const QRegularExpression re(QStringLiteral("\\A[A-Za-z0-9][A-Za-z0-9._ -]{0,63}\\.[Rr][Ee][Gg]\\z"));
    return re.match(n).hasMatch() && !n.contains(QLatin1String(".."));
}

QStringList strings(const QJsonValue &v, bool *ok)
{
    QStringList out;
    if (v.isUndefined())
        return out;
    if (!v.isArray()) {
        *ok = false;
        return out;
    }
    for (const QJsonValue &x : v.toArray()) {
        if (!x.isString())
            *ok = false;
        out << x.toString();
    }
    return out;
}

QString plainError(const QJsonObject &o, const char *key, int max)
{
    const QJsonValue v = o.value(QLatin1String(key));
    if (v.isUndefined())
        return QString();
    if (!v.isString())
        return QStringLiteral("%1 must be text").arg(QLatin1String(key));
    const QString s = v.toString();
    if (s.size() > max)
        return QStringLiteral("%1 is longer than %2 characters").arg(QLatin1String(key)).arg(max);
    if (projectile::cleanText(s.toUtf8()) != s)
        return QStringLiteral("%1 holds control characters").arg(QLatin1String(key));
    return QString();
}

// Checks a manifest (lib.json as written, before the name is known for
// sure). Fills the parsed parts.
QString manifestError(const QJsonObject &m, QStringList *overrides, QStringList *registry)
{
    static const QSet<QString> keys{QStringLiteral("name"),       QStringLiteral("version"),   QStringLiteral("description"),
                                    QStringLiteral("licence"),    QStringLiteral("url"),       QStringLiteral("wine"),
                                    QStringLiteral("gamepad"),    QStringLiteral("saveStates"), QStringLiteral("pauseKeys"),
                                    QStringLiteral("pause")};
    for (auto it = m.begin(); it != m.end(); ++it)
        if (!keys.contains(it.key()))
            return QStringLiteral("unknown key '%1'").arg(projectile::cleanText(it.key().toUtf8()));
    if (!m.value(QLatin1String("version")).isString() || !validLibVersion(m.value(QLatin1String("version")).toString()))
        return QStringLiteral("version must be letters, digits and . _ + - (up to 64), starting with a letter or digit");
    if (m.contains(QLatin1String("name"))
        && (!m.value(QLatin1String("name")).isString() || !validLibName(m.value(QLatin1String("name")).toString())))
        return QStringLiteral("name must be lower-case letters, digits and . _ + - (up to 64)");
    for (const auto &[k, max] : {std::pair{"description", 1000}, std::pair{"licence", 200}, std::pair{"url", 1000}})
        if (const QString e = plainError(m, k, max); !e.isEmpty())
            return e;
    if (m.contains(QLatin1String("url"))) {
        const QString u = m.value(QLatin1String("url")).toString();
        if (!u.startsWith(QLatin1String("https://")) && !u.startsWith(QLatin1String("http://")))
            return QStringLiteral("url must start with https:// or http://");
    }
    const QJsonValue wv = m.value(QLatin1String("wine"));
    if (!wv.isUndefined() && !wv.isObject())
        return QStringLiteral("wine must be an object");
    const QJsonObject w = wv.toObject();
    for (auto it = w.begin(); it != w.end(); ++it)
        if (it.key() != QLatin1String("dllOverrides") && it.key() != QLatin1String("registry"))
            return QStringLiteral("unknown key 'wine.%1'").arg(projectile::cleanText(it.key().toUtf8()));
    bool ok = true;
    *overrides = strings(w.value(QLatin1String("dllOverrides")), &ok);
    *registry = strings(w.value(QLatin1String("registry")), &ok);
    if (!ok)
        return QStringLiteral("wine.dllOverrides and wine.registry are lists of text");
    for (const QString &o : std::as_const(*overrides))
        if (const QString e = dllOverrideError(o); !e.isEmpty())
            return e;
    QSet<QString> seen;
    for (const QString &r : std::as_const(*registry)) {
        if (!validRegName(r))
            return QStringLiteral("registry file '%1': a .reg file name next to lib.json, no folders")
                .arg(projectile::cleanText(r.toUtf8()));
        if (seen.contains(r.toLower()))
            return QStringLiteral("registry file '%1' is listed twice").arg(r);
        seen.insert(r.toLower());
    }
    // What the versions taking it get under their own (padmap.h, savestates.h).
    const QJsonValue pad = m.value(QLatin1String("gamepad"));
    if (!pad.isUndefined()) {
        if (!pad.isObject())
            return QStringLiteral("gamepad must be an object (a mapping)");
        Issues issues;
        pad::check(pad, QStringLiteral("gamepad"), issues);
        for (const Issue &i : std::as_const(issues))
            if (i.level == Issue::Error)
                return QStringLiteral("%1: %2").arg(i.path, projectile::cleanText(i.message.toUtf8()));
    }
    if (m.value(QLatin1String("saveStates")).isBool())
        return QStringLiteral("saveStates must be an object");
    Issues issues;
    parseStateControls(m, &issues);
    if (!issues.isEmpty())
        return QStringLiteral("%1: %2").arg(issues.first().path, projectile::cleanText(issues.first().message.toUtf8()));
    return QString();
}

std::optional<QByteArray> readSmall(const QString &path, qint64 max, QString *err)
{
    QFile f(path);
    if (!f.open(QIODevice::ReadOnly)) {
        *err = QStringLiteral("cannot read %1: %2").arg(path, f.errorString());
        return std::nullopt;
    }
    const QByteArray b = f.read(max + 1);
    if (b.size() > max) {
        *err = QStringLiteral("%1 is larger than %2 bytes").arg(path).arg(max);
        return std::nullopt;
    }
    return b;
}

bool isRegularFile(const QString &path)
{
    struct stat st;
    return lstat(enc(path).constData(), &st) == 0 && S_ISREG(st.st_mode);
}

// Every regular file under `root` (not following links), path -> sha256.
// Links and special files are errors: a library is plain files. `skipTop`
// names are left out at the top level.
bool hashTree(const QString &root, const QSet<QString> &skipTop, QMap<QString, QByteArray> *out, qint64 *bytes,
              QString *err)
{
    std::function<bool(const QString &)> walk = [&](const QString &rel) {
        const QString dir = rel.isEmpty() ? root : root + QLatin1Char('/') + rel;
        DIR *d = opendir(enc(dir).constData());
        if (!d) {
            *err = QStringLiteral("cannot read %1: %2").arg(dir, dec(strerror(errno)));
            return false;
        }
        QStringList names;
        while (struct dirent *de = readdir(d))
            if (strcmp(de->d_name, ".") && strcmp(de->d_name, ".."))
                names << dec(de->d_name);
        closedir(d);
        names.sort();
        for (const QString &n : std::as_const(names)) {
            if (rel.isEmpty() && skipTop.contains(n))
                continue;
            const QString p = rel.isEmpty() ? n : rel + QLatin1Char('/') + n;
            const QString full = root + QLatin1Char('/') + p;
            struct stat st;
            if (lstat(enc(full).constData(), &st) != 0) {
                *err = QStringLiteral("cannot read %1: %2").arg(p, dec(strerror(errno)));
                return false;
            }
            if (S_ISDIR(st.st_mode)) {
                if (!walk(p))
                    return false;
            } else if (S_ISREG(st.st_mode)) {
                if (out->size() >= kMaxLibFiles) {
                    *err = QStringLiteral("more than %1 files").arg(kMaxLibFiles);
                    return false;
                }
                const QByteArray h = sha256File(full, err);
                if (h.isEmpty())
                    return false;
                out->insert(p, h);
                if (bytes)
                    *bytes += st.st_size;
            } else {
                *err = QStringLiteral("'%1' is a link or a special file; a library holds plain files only")
                           .arg(projectile::cleanText(p.toUtf8()));
                return false;
            }
        }
        return true;
    };
    return walk(QString());
}

QString contentHashOf(const QMap<QString, QByteArray> &files)
{
    QList<QPair<QByteArray, QByteArray>> v;
    for (auto it = files.cbegin(); it != files.cend(); ++it)
        v.append({it.key().toUtf8(), it.value()});
    std::sort(v.begin(), v.end(), [](const auto &a, const auto &b) { return a.first < b.first; });
    QCryptographicHash h(QCryptographicHash::Sha256);
    for (const auto &p : v) {
        h.addData(p.first);
        h.addData(QByteArrayView("\0", 1));
        h.addData(p.second);
        h.addData(QByteArrayView("\n", 1));
    }
    return QString::fromLatin1(h.result().toHex());
}

bool copyFile(const QString &from, const QString &to, QString *err)
{
    struct stat st;
    if (lstat(enc(from).constData(), &st) != 0 || !S_ISREG(st.st_mode)) {
        *err = QStringLiteral("%1 is not a file").arg(from);
        return false;
    }
    QFile in(from), out(to);
    if (!in.open(QIODevice::ReadOnly)) {
        *err = QStringLiteral("cannot read %1: %2").arg(from, in.errorString());
        return false;
    }
    if (!out.open(QIODevice::WriteOnly | QIODevice::NewOnly)) {
        *err = QStringLiteral("cannot write %1: %2").arg(to, out.errorString());
        return false;
    }
    QByteArray buf(1 << 20, Qt::Uninitialized);
    for (;;) {
        const qint64 n = in.read(buf.data(), buf.size());
        if (n < 0) {
            *err = QStringLiteral("cannot read %1: %2").arg(from, in.errorString());
            return false;
        }
        if (n == 0)
            break;
        if (out.write(buf.constData(), n) != n) {
            *err = QStringLiteral("cannot write %1: %2").arg(to, out.errorString());
            return false;
        }
    }
    if (!out.flush() || ::fsync(out.handle()) != 0) {
        *err = QStringLiteral("cannot write %1").arg(to);
        return false;
    }
    ::fchmod(out.handle(), (st.st_mode & 0111) ? 0755 : 0644);
    return true;
}

QStringList overrideNames(const QString &entry)
{
    return entry.section(QLatin1Char('='), 0, 0).toLower().split(QLatin1Char(','), Qt::SkipEmptyParts);
}

} // namespace

QString libsDir() { return configDir() + QStringLiteral("/libs"); }

QString builtinLibsDir()
{
    const QString app = selfDir();
    if (app.isEmpty())
        return QString();
    const QString d = QDir::cleanPath(app + QStringLiteral("/../share/trebucket/libs"));
    return QFileInfo(d).isDir() ? d : QString();
}

bool validLibName(const QString &name)
{
    static const QRegularExpression re(QStringLiteral("\\A[a-z0-9][a-z0-9._+-]{0,63}\\z"));
    return re.match(name).hasMatch();
}

bool validLibVersion(const QString &version)
{
    static const QRegularExpression re(QStringLiteral("\\A[0-9A-Za-z][0-9A-Za-z._+-]{0,63}\\z"));
    return re.match(version).hasMatch();
}

int compareLibVersions(const QString &a, const QString &b)
{
    static const QRegularExpression tok(QStringLiteral("[0-9]+|[^0-9]+"));
    QStringList ta, tb_;
    for (auto it = tok.globalMatch(a); it.hasNext();)
        ta << it.next().captured();
    for (auto it = tok.globalMatch(b); it.hasNext();)
        tb_ << it.next().captured();
    const auto numeric = [](const QString &s) { return !s.isEmpty() && s.at(0).isDigit(); };
    for (int i = 0; i < std::min(ta.size(), tb_.size()); ++i) {
        const QString &x = ta.at(i), &y = tb_.at(i);
        if (numeric(x) && numeric(y)) {
            QString nx = x, ny = y;
            while (nx.size() > 1 && nx.startsWith(QLatin1Char('0')))
                nx.remove(0, 1);
            while (ny.size() > 1 && ny.startsWith(QLatin1Char('0')))
                ny.remove(0, 1);
            if (nx.size() != ny.size())
                return nx.size() < ny.size() ? -1 : 1;
            if (const int c = nx.compare(ny); c)
                return c < 0 ? -1 : 1;
        } else if (const int c = x.compare(y); c) {
            return c < 0 ? -1 : 1;
        }
    }
    if (ta.size() == tb_.size())
        return 0;
    // 1.9.1 is after 1.9; 1.9b (a letter part) before it.
    const bool aLonger = ta.size() > tb_.size();
    const QString next = aLonger ? ta.at(tb_.size()) : tb_.at(ta.size());
    const bool later = numeric(next) || next.startsWith(QLatin1Char('.'));
    return (aLonger == later) ? 1 : -1;
}

QString dllOverrideError(const QString &entry)
{
    static const QRegularExpression re(
        QStringLiteral("\\A[A-Za-z0-9_.+-]+(,[A-Za-z0-9_.+-]+)*=(|d|n|b|n,b|b,n)\\z"));
    if (!re.match(entry).hasMatch())
        return QStringLiteral("DLL override '%1': names=n, b, n,b, b,n, d or nothing (like ddraw=n,b)")
            .arg(projectile::cleanText(entry.toUtf8()));
    return QString();
}

std::optional<LibInfo> readLib(const QString &dir, QString *err)
{
    const auto bad = [&](const QString &why) {
        *err = QStringLiteral("%1: %2").arg(dir, why);
        return std::nullopt;
    };
    const auto data = readSmall(dir + QLatin1Char('/') + QLatin1String(kManifest), kMaxManifest, err);
    if (!data)
        return std::nullopt;
    QJsonParseError pe;
    const QJsonDocument d = QJsonDocument::fromJson(*data, &pe);
    if (!d.isObject())
        return bad(QStringLiteral("lib.json is not a JSON object"));
    LibInfo l;
    l.manifest = d.object();
    l.dir = dir;
    QStringList reg;
    if (const QString e = manifestError(l.manifest, &l.dllOverrides, &reg); !e.isEmpty())
        return bad(e);
    l.name = l.manifest.value(QLatin1String("name")).toString();
    l.version = l.manifest.value(QLatin1String("version")).toString();
    const QString folderName = QFileInfo(dir).fileName();
    const QString parentName = QFileInfo(QFileInfo(dir).path()).fileName();
    if (l.name != parentName || l.version != folderName)
        return bad(QStringLiteral("lib.json says %1 %2, the folder %3/%4").arg(l.name, l.version, parentName, folderName));
    l.description = l.manifest.value(QLatin1String("description")).toString();
    l.licence = l.manifest.value(QLatin1String("licence")).toString();
    l.url = l.manifest.value(QLatin1String("url")).toString();
    for (const QString &r : std::as_const(reg)) {
        const QString f = dir + QLatin1Char('/') + r;
        if (!isRegularFile(f))
            return bad(QStringLiteral("registry file %1 is missing").arg(r));
        l.registry << f;
    }
    struct stat st;
    if (lstat(enc(l.filesDir()).constData(), &st) != 0 || !S_ISDIR(st.st_mode))
        return bad(QStringLiteral("files/ is missing"));
    const QString prov = dir + QLatin1Char('/') + QLatin1String(kProvenance);
    if (QFileInfo::exists(prov)) {
        QString e;
        if (const auto p = readJsonObject(prov, &e))
            l.provenance = *p;
    }
    return l;
}

QList<LibInfo> installedLibs(QStringList *warnings)
{
    QList<LibInfo> out;
    QSet<QString> seen;
    const QString builtin = builtinLibsDir();
    QList<QPair<QString, bool>> roots;
    if (!builtin.isEmpty())
        roots.append({builtin, true});
    roots.append({libsDir(), false});
    for (const auto &[root, isBuiltin] : roots) {
        const QStringList names = QDir(root).entryList(QDir::Dirs | QDir::NoDotAndDotDot, QDir::Name);
        for (const QString &n : names) {
            if (!validLibName(n))
                continue;
            const QStringList versions = QDir(root + QLatin1Char('/') + n).entryList(QDir::Dirs | QDir::NoDotAndDotDot);
            for (const QString &ver : versions) {
                if (!validLibVersion(ver) || seen.contains(n + QLatin1Char('\n') + ver))
                    continue;
                QString err;
                auto l = readLib(root + QLatin1Char('/') + n + QLatin1Char('/') + ver, &err);
                if (!l) {
                    if (warnings)
                        *warnings << err;
                    continue;
                }
                l->builtin = isBuiltin;
                seen.insert(n + QLatin1Char('\n') + ver);
                out.append(*l);
            }
        }
    }
    std::sort(out.begin(), out.end(), [](const LibInfo &a, const LibInfo &b) {
        if (a.name != b.name)
            return a.name < b.name;
        return compareLibVersions(a.version, b.version) > 0;
    });
    return out;
}

std::optional<LibInfo> findLib(const QString &name, const QString &version, QString *err)
{
    if (!validLibName(name)) {
        *err = QStringLiteral("'%1' is not a library name").arg(projectile::cleanText(name.toUtf8()));
        return std::nullopt;
    }
    if (!version.isEmpty() && !validLibVersion(version)) {
        *err = QStringLiteral("'%1' is not a library version").arg(projectile::cleanText(version.toUtf8()));
        return std::nullopt;
    }
    if (!version.isEmpty()) {
        QString lastErr;
        for (const QString &root : {builtinLibsDir(), libsDir()}) {
            if (root.isEmpty())
                continue;
            const QString dir = root + QLatin1Char('/') + name + QLatin1Char('/') + version;
            if (!QFileInfo(dir).isDir())
                continue;
            if (auto l = readLib(dir, &lastErr)) {
                l->builtin = root != libsDir();
                return l;
            }
        }
        *err = lastErr.isEmpty() ? QStringLiteral("library %1 %2 is not installed").arg(name, version) : lastErr;
        return std::nullopt;
    }
    for (const LibInfo &l : installedLibs())
        if (l.name == name)
            return l;
    *err = QStringLiteral("library %1 is not installed").arg(name);
    return std::nullopt;
}

QString libKey(const QJsonObject &manifest, const QMap<QString, QByteArray> &registry,
               const QMap<QString, QByteArray> &files)
{
    QJsonObject reg, fl;
    for (auto it = registry.cbegin(); it != registry.cend(); ++it)
        reg.insert(it.key(), QString::fromLatin1(it.value()));
    for (auto it = files.cbegin(); it != files.cend(); ++it)
        fl.insert(it.key(), QString::fromLatin1(it.value()));
    const QJsonObject all{{QStringLiteral("manifest"), manifest},
                          {QStringLiteral("registry"), reg},
                          {QStringLiteral("files"), fl}};
    return QStringLiteral("sha256:")
           + QString::fromLatin1(QCryptographicHash::hash(toJson(QJsonValue(all), true), QCryptographicHash::Sha256).toHex());
}

std::optional<QString> installedLibKey(const LibInfo &l, QString *err)
{
    QMap<QString, QByteArray> reg, files;
    for (const QString &r : l.registry) {
        const QByteArray h = sha256File(r, err);
        if (h.isEmpty())
            return std::nullopt;
        reg.insert(QFileInfo(r).fileName(), h);
    }
    if (!hashTree(l.filesDir(), {}, &files, nullptr, err))
        return std::nullopt;
    return libKey(l.manifest, reg, files);
}

std::optional<LibStage> stageLib(const QString &from, const QString &name, QString *err)
{
    LibStage s;
    s.from = from;
    s.name = name;
    if (!validLibName(name)) {
        *err = QStringLiteral("'%1' is not a library name: lower-case letters, digits and . _ + - (up to 64)")
                   .arg(projectile::cleanText(name.toUtf8()));
        return std::nullopt;
    }
    const QString mf = from + QLatin1Char('/') + QLatin1String(kManifest);
    if (!isRegularFile(mf)) {
        *err = QStringLiteral("there is no lib.json in the folder");
        return std::nullopt;
    }
    const auto data = readSmall(mf, kMaxManifest, err);
    if (!data)
        return std::nullopt;
    const QJsonDocument d = QJsonDocument::fromJson(*data);
    if (!d.isObject()) {
        *err = QStringLiteral("lib.json is not a JSON object");
        return std::nullopt;
    }
    s.manifest = d.object();
    if (const QString e = manifestError(s.manifest, &s.dllOverrides, &s.registryNames); !e.isEmpty()) {
        *err = QStringLiteral("lib.json: %1").arg(e);
        return std::nullopt;
    }
    if (s.manifest.contains(QLatin1String("name")) && s.manifest.value(QLatin1String("name")).toString() != name) {
        *err = QStringLiteral("lib.json names %1, not %2")
                   .arg(projectile::cleanText(s.manifest.value(QLatin1String("name")).toString().toUtf8()), name);
        return std::nullopt;
    }
    s.manifest.insert(QStringLiteral("name"), name);
    s.version = s.manifest.value(QLatin1String("version")).toString();
    QSet<QString> skip{QLatin1String(kManifest)};
    for (const QString &r : std::as_const(s.registryNames)) {
        const QString f = from + QLatin1Char('/') + r;
        if (!isRegularFile(f)) {
            *err = QStringLiteral("registry file %1 is not in the folder").arg(r);
            return std::nullopt;
        }
        if (!readSmall(f, kMaxReg, err))
            return std::nullopt;
        const QByteArray h = sha256File(f, err);
        if (h.isEmpty())
            return std::nullopt;
        s.registry.insert(r, h);
        skip.insert(r);
    }
    if (!hashTree(from, skip, &s.files, &s.bytes, err))
        return std::nullopt;
    if (s.files.isEmpty()) {
        *err = QStringLiteral("the library has no files besides lib.json");
        return std::nullopt;
    }
    s.contentHash = contentHashOf(s.files);
    s.key = libKey(s.manifest, s.registry, s.files);
    return s;
}

namespace {

// The keys that act on the games (gamepad map, save states, pause), as
// written: an installing user sees what will be typed into them.
void addGameKeys(QStringList &out, const QJsonObject &manifest)
{
    for (const char *k : {"gamepad", "saveStates", "pauseKeys", "pause"}) {
        const QJsonValue v = manifest.value(QLatin1String(k));
        if (v.isUndefined())
            continue;
        QByteArray j;
        if (v.isString())
            j = v.toString().toUtf8();
        else if (v.isBool())
            j = v.toBool() ? "true" : "false";
        else
            j = (v.isArray() ? QJsonDocument(v.toArray()) : QJsonDocument(v.toObject())).toJson(QJsonDocument::Compact);
        out << QStringLiteral("  %1: %2").arg(QLatin1String(k), projectile::cleanText(j));
    }
}

} // namespace

QString libStageText(const LibStage &s)
{
    const auto clean = [](const QString &t) { return projectile::cleanText(t.toUtf8()); };
    QStringList out{QStringLiteral("  %1 %2").arg(s.name, s.version)};
    for (const char *k : {"description", "licence", "url"})
        if (s.manifest.contains(QLatin1String(k)))
            out << QStringLiteral("  %1: %2").arg(QLatin1String(k), clean(s.manifest.value(QLatin1String(k)).toString()));
    for (const QString &o : s.dllOverrides)
        out << QStringLiteral("  DLL override: %1").arg(o);
    addGameKeys(out, s.manifest);
    out << QStringLiteral("  files (%1, %2 bytes):").arg(s.files.size()).arg(s.bytes);
    for (auto it = s.files.cbegin(); it != s.files.cend(); ++it)
        out << QStringLiteral("    %1  sha256:%2").arg(clean(it.key()), QString::fromLatin1(it.value()));
    for (const QString &r : s.registryNames) {
        out << QStringLiteral("  registry %1 (sha256:%2), imported into the prefix of each game that takes it:")
                   .arg(r, QString::fromLatin1(s.registry.value(r)));
        for (const QString &line : libRegistryLines(s.from + QLatin1Char('/') + r))
            out << QStringLiteral("    | %1").arg(line);
    }
    return out.join(QLatin1Char('\n'));
}

QStringList libRegistryLines(const QString &path)
{
    QString e;
    QByteArray bytes = readSmall(path, kMaxReg, &e).value_or(QByteArray());
    // regedit takes UTF-16 files; show them as text.
    if (bytes.startsWith("\xFF\xFE"))
        bytes = QString::fromUtf16(reinterpret_cast<const char16_t *>(bytes.constData() + 2), (bytes.size() - 2) / 2).toUtf8();
    QStringList out;
    for (const QString &line : projectile::cleanText(bytes, true).split(QLatin1Char('\n')))
        if (!line.trimmed().isEmpty())
            out << line.trimmed();
    return out;
}

QString libShowText(const LibInfo &l, const QStringList &users, const QStringList &others)
{
    QStringList out;
    const auto clean = [](const QString &t) { return projectile::cleanText(t.toUtf8()); };
    out << QStringLiteral("%1 %2%3").arg(l.name, l.version, l.builtin ? QStringLiteral(" (comes with trebucket)") : QString());
    if (!l.description.isEmpty())
        out << QStringLiteral("  description: ") + clean(l.description);
    if (!l.licence.isEmpty())
        out << QStringLiteral("  licence: ") + clean(l.licence);
    if (!l.url.isEmpty())
        out << QStringLiteral("  url: ") + clean(l.url);
    out << QStringLiteral("  folder: ") + l.dir;
    for (const QString &o : l.dllOverrides)
        out << QStringLiteral("  DLL override: ") + o;
    for (const QString &r : l.registry) {
        out << QStringLiteral("  registry %1:").arg(QFileInfo(r).fileName());
        for (const QString &line : libRegistryLines(r))
            out << QStringLiteral("    | ") + line;
    }
    addGameKeys(out, l.manifest);
    const QJsonObject &p = l.provenance;
    if (!p.isEmpty()) {
        out << QStringLiteral("  installed %1 by projectile %2 %3 (%4)")
                   .arg(clean(p.value(QLatin1String("installed")).toString()),
                        clean(p.value(QLatin1String("projectile")).toString()),
                        clean(p.value(QLatin1String("projectileVersion")).toString()),
                        clean(p.value(QLatin1String("sha256")).toString()));
        out << QStringLiteral("  content: ") + clean(p.value(QLatin1String("key")).toString());
    }
    out << (users.isEmpty() ? QStringLiteral("  used by no game")
                            : QStringLiteral("  used by: ") + users.join(QStringLiteral(", ")));
    if (!others.isEmpty())
        out << QStringLiteral("  other versions: ") + others.join(QStringLiteral(", "));
    return out.join(QLatin1Char('\n'));
}

QJsonObject libJson(const LibInfo &l)
{
    const auto clean = [](const QString &t) { return projectile::cleanText(t.toUtf8()); };
    QJsonArray reg;
    for (const QString &r : l.registry)
        reg.append(QFileInfo(r).fileName());
    QJsonObject o{{QStringLiteral("name"), l.name},
                  {QStringLiteral("version"), l.version},
                  {QStringLiteral("description"), clean(l.description)},
                  {QStringLiteral("licence"), clean(l.licence)},
                  {QStringLiteral("url"), clean(l.url)},
                  {QStringLiteral("builtin"), l.builtin},
                  {QStringLiteral("dir"), l.dir},
                  {QStringLiteral("dllOverrides"), QJsonArray::fromStringList(l.dllOverrides)},
                  {QStringLiteral("registry"), reg}};
    if (!l.provenance.isEmpty())
        o.insert(QStringLiteral("provenance"), l.provenance);
    return o;
}

bool installLib(const LibStage &s, const QJsonObject &provenance, QString *err)
{
    const QString parent = libsDir() + QLatin1Char('/') + s.name;
    if (!mkpath(parent, err))
        return false;
    const auto lock = lockForWrite(libsDir(), err);
    if (!lock)
        return false;
    const QString target = parent + QLatin1Char('/') + s.version;
    const QString tmp = parent + QStringLiteral("/.") + s.version + QStringLiteral(".new");
    const QString old = parent + QStringLiteral("/.") + s.version + QStringLiteral(".old");
    for (const QString &d : {tmp, old})
        if (QFileInfo::exists(d) && !removeTree(d, parent, err))
            return false;
    const auto fail = [&]() {
        QString ignored;
        removeTree(tmp, parent, &ignored);
        return false;
    };
    if (!mkpath(tmp + QStringLiteral("/files"), err))
        return fail();
    if (!atomicWrite(tmp + QLatin1Char('/') + QLatin1String(kManifest), toJson(s.manifest), err))
        return fail();
    for (const QString &r : s.registryNames)
        if (!copyFile(s.from + QLatin1Char('/') + r, tmp + QLatin1Char('/') + r, err))
            return fail();
    for (auto it = s.files.cbegin(); it != s.files.cend(); ++it) {
        const QString to = tmp + QStringLiteral("/files/") + it.key();
        if (!mkpath(QFileInfo(to).path(), err) || !copyFile(s.from + QLatin1Char('/') + it.key(), to, err))
            return fail();
        // What was shown is what goes in.
        if (sha256File(to, err) != it.value()) {
            if (err->isEmpty())
                *err = QStringLiteral("%1 changed while it was copied").arg(it.key());
            return fail();
        }
    }
    if (!atomicWrite(tmp + QLatin1Char('/') + QLatin1String(kProvenance), toJson(provenance), err))
        return fail();
    const bool replacing = QFileInfo::exists(target);
    if (replacing && ::rename(enc(target).constData(), enc(old).constData()) != 0) {
        *err = QStringLiteral("cannot move %1 aside: %2").arg(target, dec(strerror(errno)));
        return fail();
    }
    if (::rename(enc(tmp).constData(), enc(target).constData()) != 0) {
        *err = QStringLiteral("cannot install %1: %2").arg(target, dec(strerror(errno)));
        if (replacing)
            ::rename(enc(old).constData(), enc(target).constData());
        return fail();
    }
    if (replacing) {
        QString ignored;
        removeTree(old, parent, &ignored);
    }
    return true;
}

bool removeLib(const QString &name, const QString &version, QString *err)
{
    if (!validLibName(name) || !validLibVersion(version)) {
        *err = QStringLiteral("no such library");
        return false;
    }
    const QString parent = libsDir() + QLatin1Char('/') + name;
    const QString dir = parent + QLatin1Char('/') + version;
    if (!QFileInfo(dir).isDir()) {
        const QString b = builtinLibsDir();
        *err = !b.isEmpty() && QFileInfo(b + QLatin1Char('/') + name + QLatin1Char('/') + version).isDir()
                   ? QStringLiteral("%1 %2 comes with trebucket and cannot be removed").arg(name, version)
                   : QStringLiteral("library %1 %2 is not installed").arg(name, version);
        return false;
    }
    const auto lock = lockForWrite(libsDir(), err);
    if (!lock)
        return false;
    if (!removeTree(dir, parent, err))
        return false;
    QDir().rmdir(parent);
    return true;
}

QList<LibInfo> versionLibs(const Version &v)
{
    QList<LibInfo> out;
    for (const Layer &l : v.layers) {
        if (!l.isLib())
            continue;
        QString err;
        if (auto i = findLib(l.lib, l.libVersion, &err))
            out.append(*i);
    }
    return out;
}

QStringList mergedDllOverrides(const Version &v)
{
    QSet<QString> taken;
    for (const QString &o : v.wine.dllOverrides)
        for (const QString &n : overrideNames(o))
            taken.insert(n);
    QStringList fromLibs;
    const QList<LibInfo> libs = versionLibs(v);
    for (auto it = libs.crbegin(); it != libs.crend(); ++it) {
        QStringList mine;
        for (const QString &o : it->dllOverrides) {
            QStringList keep;
            for (const QString &n : overrideNames(o))
                if (!taken.contains(n))
                    keep << n;
            for (const QString &n : std::as_const(keep))
                taken.insert(n);
            if (!keep.isEmpty())
                mine << keep.join(QLatin1Char(',')) + QLatin1Char('=') + o.section(QLatin1Char('='), 1);
        }
        fromLibs = mine + fromLibs;
    }
    return fromLibs + v.wine.dllOverrides;
}

QStringList libRegistryFiles(const Version &v)
{
    QStringList out;
    for (const LibInfo &l : versionLibs(v))
        out << l.registry;
    return out;
}

QStringList libUsers(const QList<Game> &games, const QString &name, const QString &version)
{
    QStringList out;
    for (const Game &g : games) {
        for (const Version &v : g.versions()) {
            for (const Layer &l : v.layers) {
                if (l.lib != name)
                    continue;
                QString err;
                const auto i = l.libVersion.isEmpty() ? findLib(name, QString(), &err) : std::nullopt;
                if (l.libVersion == version || (i && i->version == version)) {
                    out << g.id() + QLatin1Char(':') + v.id;
                    break;
                }
            }
        }
    }
    return out;
}

} // namespace tb
