// SPDX-License-Identifier: EUPL-1.2
#include "profiles.h"
#include "game.h"
#include "library.h"
#include "lock.h"
#include "settings.h"
#include "util.h"

#include <QCryptographicHash>
#include <QDir>
#include <QFileInfo>
#include <QJsonArray>
#include <QJsonDocument>
#include <QMessageAuthenticationCode>
#include <QMutex>
#include <QRandomGenerator>
#include <QRegularExpression>
#include <QSet>

#include <cerrno>
#include <cstring>
#include <sys/stat.h>

namespace tb {

// ---- profiles.json --------------------------------------------------------

QJsonObject Profile::toJson() const
{
    QJsonObject o = extra;
    o.insert(QStringLiteral("id"), id);
    o.insert(QStringLiteral("name"), name.isEmpty() ? id : name);
    o.insert(QStringLiteral("password"), password.isEmpty() ? QJsonValue(QJsonValue::Null) : QJsonValue(password));
    o.insert(QStringLiteral("admin"), admin);
    o.insert(QStringLiteral("avatar"), avatar.isUndefined() ? QJsonValue(QJsonValue::Null) : avatar);
    if (local)
        o.insert(QStringLiteral("local"), true);
    if (!pads.isEmpty())
        o.insert(QStringLiteral("pads"), QJsonArray::fromStringList(pads));
    return o;
}

Profile Profile::fromJson(const QJsonObject &o)
{
    Profile p;
    p.id = o.value(QLatin1String("id")).toString();
    p.name = o.value(QLatin1String("name")).toString();
    p.password = o.value(QLatin1String("password")).toString();
    p.admin = o.value(QLatin1String("admin")).toBool();
    p.avatar = o.value(QLatin1String("avatar"));
    p.local = o.value(QLatin1String("local")).toBool();
    for (const QJsonValue &v : o.value(QLatin1String("pads")).toArray())
        if (v.isString() && !p.pads.contains(v.toString()))
            p.pads << v.toString();
    // Whatever the file says, a local profile cannot sign in or administer.
    if (p.local) {
        p.password.clear();
        p.admin = false;
    }
    p.extra = o;
    for (const char *k : {"id", "name", "password", "admin", "avatar", "local", "pads"})
        p.extra.remove(QLatin1String(k));
    return p;
}

QString Profiles::path() { return configDir() + QStringLiteral("/profiles.json"); }

bool Profiles::load(QString *err)
{
    list.clear();
    const QString file = path();
    if (!QFileInfo::exists(file))
        return true;
    const auto o = readJsonObject(file, err);
    if (!o)
        return false;
    QSet<QString> seen;
    for (const QJsonValue &v : o->value(QLatin1String("profiles")).toArray()) {
        Profile p = Profile::fromJson(v.toObject());
        QString why;
        if (!validProfileId(p.id, &why)) {
            if (err)
                *err = QStringLiteral("%1: profile id '%2' %3").arg(file, p.id, why);
            return false;
        }
        if (seen.contains(p.id)) {
            if (err)
                *err = QStringLiteral("%1: profile id '%2' is listed twice").arg(file, p.id);
            return false;
        }
        seen.insert(p.id);
        list.append(p);
    }
    return true;
}

Profiles Profiles::loadOrEmpty()
{
    Profiles p;
    if (!p.load())
        p.list.clear();
    return p;
}

bool Profiles::write(const QString &file, QString *err) const
{
    QJsonArray a;
    for (const Profile &p : list)
        a.append(p.toJson());
    const QJsonObject o{{QStringLiteral("schema"), 1}, {QStringLiteral("profiles"), a}};
    if (!atomicWrite(file, toJson(o), err, 0600))
        return false;
    // Password hashes: readable by the owner only (where the filesystem cares).
    QFile::setPermissions(file, QFileDevice::ReadOwner | QFileDevice::WriteOwner);
    return true;
}

bool Profiles::modify(const std::function<bool(Profiles &, QString *)> &fn, QString *err)
{
    auto lock = lockForWrite(path(), err);
    if (!lock)
        return false;
    Profiles p;
    if (!p.load(err))
        return false;
    if (!fn(p, err))
        return false;
    if (!mkpath(configDir(), err))
        return false;
    return p.write(path(), err);
}

const Profile *Profiles::find(const QString &ref) const
{
    for (const Profile &p : list)
        if (p.id == ref)
            return &p;
    for (const Profile &p : list)
        if (p.name.compare(ref, Qt::CaseInsensitive) == 0)
            return &p;
    return nullptr;
}

Profile *Profiles::find(const QString &ref) { return const_cast<Profile *>(std::as_const(*this).find(ref)); }

QString profileIdFrom(const QString &name)
{
    if (slugify(QStringLiteral("x") + name) == QLatin1String("x"))
        return QString();  // nothing usable in it
    QString s = slugify(name).left(32);
    while (s.endsWith(QLatin1Char('-')))
        s.chop(1);
    return s;
}

bool validProfileId(const QString &id, QString *why)
{
    static const QRegularExpression re(QStringLiteral("^[a-z0-9][a-z0-9_-]{0,31}$"));
    static const QSet<QString> reserved{QStringLiteral("files"),    QStringLiteral("wine"),
                                        QStringLiteral("registry"), QStringLiteral("home"),
                                        QStringLiteral("conflicts"), QStringLiteral("logs")};
    if (!re.match(id).hasMatch()) {
        if (why)
            *why = QStringLiteral("must be 1-32 of a-z, 0-9, '_' and '-', starting with a letter or digit");
        return false;
    }
    if (reserved.contains(id)) {
        if (why)
            *why = QStringLiteral("is a name data dirs use");
        return false;
    }
    return true;
}

// ---- passwords ------------------------------------------------------------

static constexpr int kIterations = 120000;

static QByteArray pbkdf2(const QByteArray &password, const QByteArray &salt, int iterations, int length)
{
    QByteArray out;
    QMessageAuthenticationCode mac(QCryptographicHash::Sha256, password);
    for (quint32 block = 1; out.size() < length; ++block) {
        QByteArray b = salt;
        b.append(char(block >> 24)).append(char(block >> 16)).append(char(block >> 8)).append(char(block));
        mac.reset();
        mac.addData(b);
        QByteArray u = mac.result();
        QByteArray t = u;
        for (int i = 1; i < iterations; ++i) {
            mac.reset();
            mac.addData(u);
            u = mac.result();
            for (int j = 0; j < t.size(); ++j)
                t[j] = char(t[j] ^ u[j]);
        }
        out += t;
    }
    return out.left(length);
}

QString hashPassword(const QString &password)
{
    QByteArray salt(16, Qt::Uninitialized);
    QRandomGenerator::system()->fillRange(reinterpret_cast<quint32 *>(salt.data()), salt.size() / 4);
    const QByteArray key = pbkdf2(password.toUtf8(), salt, kIterations, 32);
    return QStringLiteral("pbkdf2-sha256$%1$%2$%3")
        .arg(kIterations)
        .arg(QString::fromLatin1(salt.toBase64()), QString::fromLatin1(key.toBase64()));
}

bool checkPassword(const QString &stored, const QString &password)
{
    const QStringList p = stored.split(QLatin1Char('$'));
    if (p.size() != 4 || p[0] != QLatin1String("pbkdf2-sha256"))
        return false;
    bool ok = false;
    const int it = p[1].toInt(&ok);
    if (!ok || it < 1 || it > 10000000)
        return false;
    const QByteArray salt = QByteArray::fromBase64(p[2].toLatin1());
    const QByteArray want = QByteArray::fromBase64(p[3].toLatin1());
    if (salt.isEmpty() || want.isEmpty())
        return false;
    const QByteArray got = pbkdf2(password.toUtf8(), salt, it, int(want.size()));
    // Constant time.
    unsigned char diff = 0;
    for (int i = 0; i < want.size(); ++i)
        diff |= static_cast<unsigned char>(got[i] ^ want[i]);
    return diff == 0;
}

// ---- the profile in use ---------------------------------------------------

namespace {

QMutex g_mutex;
QString g_pinned;
bool g_isPinned = false;

// profiles.json, read again only when it changes.
struct Cache {
    QString path;
    qint64 size = -2;
    qint64 mtimeNs = 0;
    QStringList ids;
    QList<QPair<QString, QString>> names;  // id, name
    bool ok = true;
};
Cache g_cache;

Cache &cached()
{
    const QString file = Profiles::path();
    struct stat st;
    qint64 size = -1, mtime = 0;
    if (::stat(enc(file).constData(), &st) == 0) {
        size = st.st_size;
        mtime = qint64(st.st_mtim.tv_sec) * 1000000000 + st.st_mtim.tv_nsec;
    }
    if (g_cache.path != file || g_cache.size != size || g_cache.mtimeNs != mtime) {
        g_cache = Cache{};
        g_cache.path = file;
        g_cache.size = size;
        g_cache.mtimeNs = mtime;
        Profiles p;
        g_cache.ok = p.load();
        for (const Profile &pr : p.list) {
            g_cache.ids << pr.id;
            g_cache.names.append({pr.id, pr.name});
        }
    }
    return g_cache;
}

QString lookup(const Cache &c, const QString &ref)
{
    if (c.ids.contains(ref))
        return ref;
    for (const auto &n : c.names)
        if (n.second.compare(ref, Qt::CaseInsensitive) == 0)
            return n.first;
    return QString();
}

} // namespace

ProfileState profileState()
{
    QMutexLocker lk(&g_mutex);
    ProfileState s;
    if (g_isPinned) {
        s.enabled = !g_pinned.isEmpty();
        s.id = g_pinned;
        s.source = QStringLiteral("pinned");
        return s;
    }
    const Cache &c = cached();
    if (!c.ok) {
        s.enabled = true;
        s.error = QStringLiteral("%1 cannot be read").arg(c.path);
        return s;
    }
    s.enabled = !c.ids.isEmpty();
    if (!s.enabled)
        return s;
    const QString env = qEnvironmentVariable("TREBUCKET_PROFILE");
    if (!env.isEmpty()) {
        s.source = QStringLiteral("env");
        s.id = lookup(c, env);
        if (s.id.isEmpty())
            s.error = QStringLiteral("no profile '%1' (from --profile or $TREBUCKET_PROFILE)").arg(env);
        return s;
    }
    const QString chosen = setting(QLatin1String(kProfileKey)).toString();
    if (!chosen.isEmpty()) {
        s.id = lookup(c, chosen);
        if (!s.id.isEmpty()) {
            s.source = QStringLiteral("setting");
            return s;
        }
    }
    if (c.ids.size() == 1) {
        s.id = c.ids.first();
        s.source = QStringLiteral("only");
    }
    return s;
}

QString currentProfile() { return profileState().id; }

void pinProfile(const QString &id)
{
    QMutexLocker lk(&g_mutex);
    g_pinned = id;
    g_isPinned = true;
}

void setLocalProfile(const QString &id) { setSetting(QLatin1String(kProfileKey), id.isEmpty() ? QVariant() : QVariant(id)); }

QString profileProblem()
{
    const ProfileState s = profileState();
    if (!s.error.isEmpty())
        return s.error;
    if (s.needsPick())
        return QStringLiteral("pick a profile first: `trebucket profile use NAME` or --profile NAME");
    return QString();
}

QString withProfile(const QString &asWritten, const QString &id)
{
    static const QString ph = QStringLiteral("{profile}");
    if (asWritten.contains(ph)) {
        if (!id.isEmpty())
            return QString(asWritten).replace(ph, id);
        QString s = asWritten;
        // "data/{profile}/x" -> "data/x", "saves-{profile}" -> "saves-"
        s.replace(QStringLiteral("/") + ph, QString());
        s.replace(ph, QString());
        return s.isEmpty() ? QStringLiteral(".") : s;
    }
    if (id.isEmpty())
        return asWritten;
    QString s = asWritten;
    while (s.size() > 1 && s.endsWith(QLatin1Char('/')))
        s.chop(1);
    return s + QLatin1Char('/') + id;
}

QString statsFile(const QString &gameFolder, const QString &profile)
{
    return offlinePath(gameFolder, gameFolder + (profile.isEmpty() ? QStringLiteral("/stats.json")
                                                                   : QStringLiteral("/stats.%1.json").arg(profile)));
}

// ---- moving data between the layouts --------------------------------------

namespace {

bool renameOne(const QString &from, const QString &to, QString *err)
{
    if (::rename(enc(from).constData(), enc(to).constData()) == 0)
        return true;
    *err = QStringLiteral("cannot move %1 to %2: %3").arg(from, to, dec(strerror(errno)));
    return false;
}

// Moves `from` to `to`. When one holds the other, or `to` exists, the
// entries move one by one (skipping `keep`); an entry that exists in both
// is an error.
void moveTree(const QString &from, const QString &to, const QSet<QString> &keep, bool dryRun, ProfileMove &r)
{
    const QFileInfo fi(from);
    if (!fi.exists())
        return;
    const QString note = QStringLiteral("%1 -> %2").arg(from, to);
    const bool nested = isInside(to, from) || isInside(from, to);
    if (!nested && !QFileInfo::exists(to)) {
        QString err;
        if (dryRun) {
            r.moved << note;
        } else if (!mkpath(QFileInfo(to).absolutePath(), &err) || !renameOne(from, to, &err)) {
            r.errors << err;
        } else {
            r.moved << note;
        }
        return;
    }
    if (!fi.isDir()) {
        r.errors << QStringLiteral("cannot move %1: %2 exists").arg(from, to);
        return;
    }
    const QStringList entries = QDir(from).entryList(QDir::AllEntries | QDir::NoDotAndDotDot | QDir::Hidden | QDir::System);
    QStringList todo;
    for (const QString &e : entries) {
        const QString src = from + QLatin1Char('/') + e;
        if (keep.contains(src) || isInside(to, src))
            continue;
        if (QFileInfo::exists(to + QLatin1Char('/') + e)) {
            r.errors << QStringLiteral("cannot move %1: %2/%3 exists").arg(src, to, e);
            continue;
        }
        todo << e;
    }
    if (todo.isEmpty())
        return;
    QString err;
    if (!dryRun && !mkpath(to, &err)) {
        r.errors << err;
        return;
    }
    for (const QString &e : todo) {
        if (!dryRun && !renameOne(from + QLatin1Char('/') + e, to + QLatin1Char('/') + e, &err)) {
            r.errors << err;
            continue;
        }
        r.moved << QStringLiteral("%1/%2 -> %3/%2").arg(from, e, to);
    }
    // Back to the old layout: the profile's dir is now empty.
    if (!dryRun && isInside(from, to, false))
        QDir().rmdir(from);
}

} // namespace

ProfileMove moveProfileData(const Game &g, const QString &id, bool toProfile, bool dryRun)
{
    ProfileMove r;
    if (g.missing) {
        r.warnings << QStringLiteral("%1: not found, its data was not moved").arg(g.folder);
        return r;
    }
    if (!RunLock::probeAll(g.folder).isEmpty()) {
        r.errors << QStringLiteral("%1 is running").arg(g.title());
        return r;
    }

    // Every unprofiled data dir of the game: a dir never takes another
    // one along when its contents move.
    QList<QPair<QString, QString>> pairs;  // unprofiled, profiled
    QSet<QString> bases;
    for (const Version &v : g.versions()) {
        if (!v.isArchive())
            continue;
        const QStringList plain = g.dataDirs(v, QString());
        const QStringList prof = g.dataDirs(v, id);
        for (int i = 0; i < plain.size() && i < prof.size(); ++i) {
            bases.insert(plain[i]);
            const QPair<QString, QString> p{plain[i], prof[i]};
            if (!pairs.contains(p))
                pairs.append(p);
        }
    }
    for (const auto &p : pairs) {
        QSet<QString> keep = bases;
        keep.remove(p.first);
        if (toProfile)
            moveTree(p.first, p.second, keep, dryRun, r);
        else
            moveTree(p.second, p.first, keep, dryRun, r);
    }

    const QString plainStats = statsFile(g.folder, QString()), profStats = statsFile(g.folder, id);
    moveTree(toProfile ? plainStats : profStats, toProfile ? profStats : plainStats, {}, dryRun, r);

    // Screenshots inside a data dir moved with it.
    const QString plainShots = g.screenshotsDir(QString());
    bool inData = false;
    for (const QString &b : bases)
        inData = inData || isInside(plainShots, b);
    if (!inData) {
        const QString profShots = g.screenshotsDir(id);
        if (toProfile)
            moveTree(plainShots, profShots, {}, dryRun, r);
        else
            moveTree(profShots, plainShots, {}, dryRun, r);
    }
    return r;
}

// ---- changing profiles.json -------------------------------------------------

namespace {

ProfileOp failed(const QString &code, const QString &error)
{
    ProfileOp r;
    r.code = code;
    r.error = error;
    return r;
}

bool nameTaken(const Profiles &ps, const QString &name, const QString &exceptId)
{
    for (const Profile &p : ps.list)
        if (p.id != exceptId && (p.displayName().compare(name, Qt::CaseInsensitive) == 0 || p.id == name))
            return true;
    return false;
}

QList<Game> libraryGames()
{
    Library lib;
    if (!lib.load())
        return {};
    return lib.loadGames();
}

// Moves every library game's data between the layouts (dry run first, so
// nothing moves when any game is running).
bool moveAll(const QString &id, bool toProfile, bool dryRun, ProfileOp *r)
{
    const QList<Game> games = libraryGames();
    for (const Game &g : games) {
        const ProfileMove m = moveProfileData(g, id, toProfile, true);
        if (!m.errors.isEmpty()) {
            r->code = QStringLiteral("running");
            r->error = m.errors.join(QLatin1String("; "));
            return false;
        }
    }
    for (const Game &g : games) {
        const ProfileMove m = moveProfileData(g, id, toProfile, dryRun);
        r->moved.moved << m.moved;
        r->moved.warnings << m.warnings;
        r->moved.errors << m.errors;
    }
    return true;
}

// The kiosk's preferences (kiosk/kioskprefs.h) move with the rest of the
// data: kiosk.json becomes the first profile's, the last one's becomes
// kiosk.json again.
void moveKioskPrefs(const QString &id, bool toProfile, ProfileOp *r)
{
    const QDir dir(configDir());
    const QString shared = dir.filePath(QStringLiteral("kiosk.json"));
    const QString own = dir.filePath(QStringLiteral("kiosk.%1.json").arg(id));
    const QString from = toProfile ? shared : own, to = toProfile ? own : shared;
    if (!QFile::exists(from) || QFile::exists(to))
        return;
    if (QFile::rename(from, to))
        r->moved.moved << from + QStringLiteral(" -> ") + to;
    else
        r->moved.warnings << QStringLiteral("cannot move %1 to %2").arg(from, to);
}

// The games a profile plays right now (anywhere).
QStringList playing(const QString &id)
{
    QStringList out;
    for (const Game &g : libraryGames()) {
        if (g.missing)
            continue;
        for (const RunInfo &i : RunLock::probeAll(g.folder))
            if (i.profile == id)
                out << g.title() + i.where();
    }
    return out;
}

ProfileOp change(const QString &ref, bool dryRun, const std::function<bool(Profiles &, Profile &, ProfileOp &)> &fn)
{
    ProfileOp r;
    QString err;
    const auto apply = [&](Profiles &ps, QString *e) {
        Profile *p = ps.find(ref);
        if (!p) {
            r.code = QStringLiteral("not_found");
            *e = QStringLiteral("no profile '%1'").arg(ref);
            return false;
        }
        if (!fn(ps, *p, r)) {
            *e = r.error;
            return false;
        }
        r.profile = *p;
        return !dryRun;
    };
    if (dryRun) {
        Profiles ps;
        if (!ps.load(&err))
            return failed(QStringLiteral("invalid"), err);
        r.ok = apply(ps, &err) || r.code.isEmpty();
        if (!r.ok)
            r.error = err;
        return r;
    }
    if (!Profiles::modify(apply, &err)) {
        if (r.code.isEmpty())
            r.code = QStringLiteral("write_failed");
        r.error = err;
        return r;
    }
    r.ok = true;
    return r;
}

int adminCount(const Profiles &ps)
{
    int n = 0;
    for (const Profile &p : ps.list)
        n += p.admin ? 1 : 0;
    return n;
}

} // namespace

ProfileOp addProfile(const QString &nameIn, const QString &idIn, bool admin, const QString &password, bool dryRun,
                     bool local)
{
    if (local && (admin || !password.isEmpty()))
        return failed(QStringLiteral("local"), QStringLiteral("a local profile has no password and is not an admin"));
    const QString name = nameIn.trimmed();
    if (name.isEmpty())
        return failed(QStringLiteral("invalid"), QStringLiteral("a profile needs a name"));
    const QString id = idIn.isEmpty() ? profileIdFrom(name) : idIn;
    if (id.isEmpty())
        return failed(QStringLiteral("invalid"),
                      QStringLiteral("no id can be made from '%1'; give one with --id (a-z, 0-9, _ and -)").arg(name));
    QString why;
    if (!validProfileId(id, &why))
        return failed(QStringLiteral("invalid"), QStringLiteral("profile id '%1' %2").arg(id, why));

    Profiles before;
    QString err;
    if (!before.load(&err))
        return failed(QStringLiteral("invalid"), err);
    if (local && before.isEmpty())
        return failed(QStringLiteral("local"), QStringLiteral("the first profile cannot be local: it owns the library"));
    ProfileOp r;
    r.profile.id = id;
    r.profile.name = name;
    r.profile.admin = admin || before.isEmpty();
    r.profile.local = local;
    if (!password.isEmpty())
        r.profile.password = hashPassword(password);
    if (before.find(id) || nameTaken(before, name, QString()))
        return failed(QStringLiteral("exists"), QStringLiteral("a profile '%1' already exists").arg(before.find(id) ? id : name));
    const bool first = before.isEmpty();
    // The first profile takes the data everyone used so far.
    if (first && !moveAll(id, true, true, &r))
        return r;
    if (dryRun) {
        r.ok = true;  // r.moved lists what would move
        return r;
    }
    if (!Profiles::modify([&](Profiles &ps, QString *e) {
            if (ps.find(id) || nameTaken(ps, name, QString())) {
                r.code = QStringLiteral("exists");
                *e = QStringLiteral("a profile '%1' already exists").arg(name);
                return false;
            }
            if (ps.isEmpty() != first) {
                r.code = QStringLiteral("write_failed");
                *e = QStringLiteral("profiles.json changed meanwhile; try again");
                return false;
            }
            ps.list.append(r.profile);
            return true;
        }, &err)) {
        if (r.code.isEmpty())
            r.code = QStringLiteral("write_failed");
        r.error = err;
        return r;
    }
    if (first) {
        r.moved = ProfileMove{};
        moveAll(id, true, false, &r);
        moveKioskPrefs(id, true, &r);
    }
    r.ok = true;
    return r;
}

ProfileOp removeProfile(const QString &ref, bool dryRun)
{
    Profiles before;
    QString err;
    if (!before.load(&err))
        return failed(QStringLiteral("invalid"), err);
    const Profile *p = before.find(ref);
    if (!p)
        return failed(QStringLiteral("not_found"), QStringLiteral("no profile '%1'").arg(ref));
    const Profile gone = *p;
    const bool last = before.list.size() == 1;
    if (!last && gone.admin && adminCount(before) == 1)
        return failed(QStringLiteral("last_admin"),
                      QStringLiteral("%1 is the only admin; make another profile an admin first").arg(gone.displayName()));
    if (const QStringList on = playing(gone.id); !on.isEmpty())
        return failed(QStringLiteral("running"), QStringLiteral("%1 is playing %2").arg(gone.displayName(), on.join(QLatin1String(", "))));
    ProfileOp r;
    r.profile = gone;
    // The last one's data becomes everyone's again.
    if (last && !moveAll(gone.id, false, true, &r))
        return r;
    if (!last)
        r.notes << QStringLiteral("the saved data, stats and screenshots of %1 stay in the games' folders "
                                  "(in their data/<version>/%2 dirs); delete them by hand if no longer needed")
                       .arg(gone.displayName(), gone.id);
    if (dryRun) {
        r.ok = true;
        return r;
    }
    if (!Profiles::modify([&](Profiles &ps, QString *) {
            ps.list.removeIf([&](const Profile &x) { return x.id == gone.id; });
            return true;
        }, &err))
        return failed(QStringLiteral("write_failed"), err);
    if (last) {
        r.moved = ProfileMove{};
        moveAll(gone.id, false, false, &r);
        moveKioskPrefs(gone.id, false, &r);
    }
    if (setting(QLatin1String(kProfileKey)).toString() == gone.id)
        setLocalProfile(QString());
    r.ok = true;
    return r;
}

ProfileOp renameProfile(const QString &ref, const QString &newNameIn, bool dryRun)
{
    const QString newName = newNameIn.trimmed();
    if (newName.isEmpty())
        return failed(QStringLiteral("invalid"), QStringLiteral("a profile needs a name"));
    return change(ref, dryRun, [&](Profiles &ps, Profile &p, ProfileOp &r) {
        if (nameTaken(ps, newName, p.id)) {
            r.code = QStringLiteral("exists");
            r.error = QStringLiteral("a profile '%1' already exists").arg(newName);
            return false;
        }
        p.name = newName;
        return true;
    });
}

ProfileOp setProfilePassword(const QString &ref, const QString &password, bool dryRun)
{
    return change(ref, dryRun, [&](Profiles &, Profile &p, ProfileOp &r) {
        if (p.local && !password.isEmpty()) {
            r.code = QStringLiteral("local");
            r.error = QStringLiteral("%1 is a local profile: it has no password").arg(p.displayName());
            return false;
        }
        p.password = password.isEmpty() ? QString() : hashPassword(password);
        return true;
    });
}

ProfileOp setProfileAdmin(const QString &ref, bool admin, bool dryRun)
{
    return change(ref, dryRun, [&](Profiles &ps, Profile &p, ProfileOp &r) {
        if (!admin && p.admin && adminCount(ps) == 1) {
            r.code = QStringLiteral("last_admin");
            r.error = QStringLiteral("%1 is the only admin").arg(p.displayName());
            return false;
        }
        if (p.local && admin) {
            r.code = QStringLiteral("local");
            r.error = QStringLiteral("%1 is a local profile: it cannot be an admin").arg(p.displayName());
            return false;
        }
        p.admin = admin;
        return true;
    });
}

ProfileOp assignPad(const QString &key, const QString &ref, bool dryRun)
{
    if (key.isEmpty())
        return failed(QStringLiteral("invalid"), QStringLiteral("which pad?"));
    Profiles before;
    QString err;
    if (!before.load(&err))
        return failed(QStringLiteral("invalid"), err);
    const Profile *target = ref.isEmpty() ? nullptr : before.find(ref);
    if (!ref.isEmpty() && !target)
        return failed(QStringLiteral("not_found"), QStringLiteral("no profile '%1'").arg(ref));
    ProfileOp r;
    if (target)
        r.profile = *target;
    const QString id = target ? target->id : QString();
    if (dryRun) {
        r.ok = true;
        return r;
    }
    if (!Profiles::modify([&](Profiles &ps, QString *) {
            for (Profile &p : ps.list) {
                p.pads.removeAll(key);
                if (p.id == id) {
                    p.pads << key;
                    r.profile = p;
                }
            }
            return true;
        }, &err))
        return failed(QStringLiteral("write_failed"), err);
    r.ok = true;
    return r;
}

const Profile *padOwner(const Profiles &ps, const QString &key)
{
    for (const Profile &p : ps.list)
        if (p.pads.contains(key))
            return &p;
    return nullptr;
}

QString localProfileRefusal(const QString &ref)
{
    return QStringLiteral("%1 is a Local profile: it plays on this machine and has no remote access").arg(ref);
}

bool isLocalProfile(const QString &ref)
{
    const Profiles ps = Profiles::loadOrEmpty();
    const Profile *p = ps.find(ref);
    return p && p->local;
}

} // namespace tb
