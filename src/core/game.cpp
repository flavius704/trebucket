// SPDX-License-Identifier: EUPL-1.2
#include "game.h"
#include "libs.h"
#include "migrate.h"
#include "profiles.h"
#include "settings.h"
#include "util.h"

#include <QDir>
#include <QFileInfo>
#include <QJsonArray>
#include <QUrl>

namespace tb {

static QStringList toStringList(const QJsonValue &v)
{
    QStringList out;
    for (const QJsonValue &x : v.toArray())
        out << x.toString();
    return out;
}

QString defaultDataDirFor(const QString &versionId) { return QStringLiteral("data/") + versionId; }

Layer Layer::fromJson(const QJsonObject &o)
{
    Layer l;
    l.path = o.value(QLatin1String("path")).toString();
    l.type = o.value(QLatin1String("type")).toString();
    if (o.contains(QLatin1String("lib"))) {
        l.lib = o.value(QLatin1String("lib")).toString();
        l.libVersion = o.value(QLatin1String("version")).toString();
        l.type = QStringLiteral("lib");
    } else if (l.type.isEmpty())
        l.type = l.path.endsWith(QLatin1String(".zip"), Qt::CaseInsensitive)
                         || l.path.endsWith(QLatin1String(".7z"), Qt::CaseInsensitive)
                         || o.contains(QLatin1String("extractor")) || !extractorFor(l.path).isEmpty()
                     ? QStringLiteral("archive")
                     : QStringLiteral("folder");
    l.extractor = toStringList(o.value(QLatin1String("extractor")));
    l.sha256 = o.value(QLatin1String("sha256")).toString();
    l.contentHash = o.value(QLatin1String("contentHash")).toString();
    l.encoding = o.value(QLatin1String("encoding")).toString(QStringLiteral("CP437"));
    l.strip = o.value(QLatin1String("strip")).toInt(0);
    l.into = o.value(QLatin1String("into")).toString();
    l.include = toStringList(o.value(QLatin1String("include")));
    l.exclude = toStringList(o.value(QLatin1String("exclude")));
    l.track = toStringList(o.value(QLatin1String("track")));
    return l;
}

PatchRef PatchRef::fromJson(const QJsonValue &v)
{
    PatchRef p;
    if (v.isString()) {
        p.path = v.toString();
        return p;
    }
    const QJsonObject o = v.toObject();
    p.path = o.value(QLatin1String("path")).toString();
    p.strip = o.value(QLatin1String("strip")).toInt(1);
    p.file = o.value(QLatin1String("file")).toString();
    for (const QJsonValue &s : o.value(QLatin1String("skip")).toArray())
        p.skip << s.toString();
    return p;
}

DiscRef DiscRef::fromJson(const QJsonObject &o)
{
    DiscRef d;
    d.image = o.value(QLatin1String("image")).toString();
    d.label = o.value(QLatin1String("label")).toString();
    d.archive = o.value(QLatin1String("archive")).toString();
    d.encoding = o.value(QLatin1String("encoding")).toString(QStringLiteral("CP437"));
    d.drive = o.value(QLatin1String("drive")).toString(QStringLiteral("d")).toLower();
    d.inserted = o.value(QLatin1String("inserted")).toBool(false);
    return d;
}

Version Version::fromJson(const QJsonObject &o)
{
    Version v;
    v.id = o.value(QLatin1String("id")).toString();
    v.label = o.value(QLatin1String("label")).toString();
    v.runner = o.value(QLatin1String("runner")).toString(QStringLiteral("native"));
    v.executable = o.value(QLatin1String("executable")).toString();
    v.arguments = toStringList(o.value(QLatin1String("arguments")));
    v.workingDir = o.value(QLatin1String("workingDir")).toString();
    const QJsonObject env = o.value(QLatin1String("env")).toObject();
    for (auto it = env.begin(); it != env.end(); ++it)
        v.env.append({it.key(), it.value().toString()});
    const QJsonObject src = o.value(QLatin1String("source")).toObject();
    v.sourceType = src.value(QLatin1String("type")).toString(QStringLiteral("folder"));
    v.sourcePath = src.value(QLatin1String("path")).toString();
    v.sourceSha256 = src.value(QLatin1String("sha256")).toString();
    v.encoding = src.value(QLatin1String("encoding")).toString(QStringLiteral("CP437"));
    v.readOnlyArchive = src.value(QLatin1String("readOnly")).toBool(false);
    v.maxSize = qint64(src.value(QLatin1String("maxSize")).toDouble(0));
    v.maxFiles = qint64(src.value(QLatin1String("maxFiles")).toDouble(0));
    if (v.sourceType == QLatin1String("archive")) {
        Layer l;
        l.type = QStringLiteral("archive");
        l.path = v.sourcePath;
        l.sha256 = v.sourceSha256;
        l.contentHash = src.value(QLatin1String("contentHash")).toString();
        l.encoding = v.encoding;
        l.extractor = toStringList(src.value(QLatin1String("extractor")));
        v.layers.append(l);
    } else if (v.sourceType == QLatin1String("layers")) {
        for (const QJsonValue &x : src.value(QLatin1String("layers")).toArray())
            v.layers.append(Layer::fromJson(x.toObject()));
        if (!v.layers.isEmpty()) {
            v.sourcePath = v.layers.first().path;
            v.sourceSha256 = v.layers.first().sha256;
        }
    }
    for (const QJsonValue &p : o.value(QLatin1String("patches")).toArray())
        v.patches.append(PatchRef::fromJson(p));
    for (const QJsonValue &c : o.value(QLatin1String("pre")).toArray())
        v.pre.append(toStringList(c));
    for (const QJsonValue &c : o.value(QLatin1String("post")).toArray())
        v.post.append(toStringList(c));
    v.data = o.value(QLatin1String("data")).toString();
    if (v.data.isEmpty())
        v.data = defaultDataDirFor(v.id);
    for (const QJsonValue &r : o.value(QLatin1String("dataRules")).toArray()) {
        const QJsonObject ro = r.toObject();
        v.dataRules.append({toStringList(ro.value(QLatin1String("paths"))), ro.value(QLatin1String("dir")).toString()});
    }
    v.exclude = toStringList(o.value(QLatin1String("exclude")));
    for (const QJsonValue &e : o.value(QLatin1String("external")).toArray()) {
        const QJsonObject eo = e.toObject();
        v.external.append({eo.value(QLatin1String("path")).toString(), eo.value(QLatin1String("target")).toString()});
    }
    v.checkpoints = o.value(QLatin1String("checkpoints")).toBool(true);
    v.checkpointWatch = toStringList(o.value(QLatin1String("checkpointWatch")));
    const QJsonObject po = o.value(QLatin1String("processes")).toObject();
    v.processes.waitFor = toStringList(po.value(QLatin1String("waitFor")));
    v.processes.waitForSeconds = po.value(QLatin1String("waitForSeconds")).toInt(30);
    v.processes.ignore = toStringList(po.value(QLatin1String("ignore")));
    v.processes.quitKeys = toStringList(po.value(QLatin1String("quitKeys")));
    v.processes.quitSeconds = po.value(QLatin1String("quitSeconds")).toInt(10);
    for (const char *k : {"saveStates", "pauseKeys", "pause"})
        if (o.contains(QLatin1String(k)))
            v.stateControls.insert(QLatin1String(k), o.value(QLatin1String(k)));
    v.workRoot = o.value(QLatin1String("workRoot")).toString();
    v.verifyBeforeLaunch = o.value(QLatin1String("verifyBeforeLaunch")).toBool(false);
    v.keepBuild = o.value(QLatin1String("keepBuild")).toBool(false);
    v.home = o.value(QLatin1String("home")).toString(QStringLiteral("off"));
    v.homeLinks = toStringList(o.value(QLatin1String("homeLinks")));
    const QJsonObject w = o.value(QLatin1String("wine")).toObject();
    v.wine.binary = w.value(QLatin1String("binary")).toString();
    v.wine.prefix = w.value(QLatin1String("prefix")).toString(QStringLiteral("game"));
    v.wine.arch = w.value(QLatin1String("arch")).toString(QStringLiteral("win64"));
    v.wine.drives = w.value(QLatin1String("drives")).toObject();
    v.wine.registry = toStringList(w.value(QLatin1String("registry")));
    v.wine.saveDirs = toStringList(w.value(QLatin1String("saveDirs")));
    v.wine.dllOverrides = toStringList(w.value(QLatin1String("dllOverrides")));
    v.wine.debug = w.value(QLatin1String("debug")).toString();
    v.wine.waitWineserver = w.value(QLatin1String("waitWineserver")).toBool(true);
    v.wine.registryCapture = w.value(QLatin1String("registryCapture")).toString(QStringLiteral("off"));
    v.wine.registryKeys = toStringList(w.value(QLatin1String("registryKeys")));
    v.wine.registryIgnore = toStringList(w.value(QLatin1String("registryIgnore")));
    for (const QJsonValue &d : o.value(QLatin1String("discs")).toArray())
        v.discs.append(DiscRef::fromJson(d.toObject()));
    v.keepDataTrackCache = o.value(QLatin1String("keepDataTrackCache")).toBool(true);
    return v;
}

bool Link::isFile() const { return QUrl(url).scheme().isEmpty(); }

Link Link::fromJson(const QJsonObject &o)
{
    Link l;
    l.title = o.value(QLatin1String("title")).toString();
    l.url = o.value(QLatin1String("url")).toString();
    l.archive = o.value(QLatin1String("archive")).toString();
    l.encoding = o.value(QLatin1String("encoding")).toString(QStringLiteral("CP437"));
    return l;
}

// ---- Stats ----------------------------------------------------------------

qint64 Stats::totalSeconds() const
{
    qint64 s = 0;
    for (const VersionStats &v : versions)
        s += v.playSeconds;
    return s;
}

QString Stats::lastPlayed() const
{
    QString best;
    for (const VersionStats &v : versions)
        if (v.lastPlayed > best)
            best = v.lastPlayed;
    return best;
}

Stats Stats::load(const QString &gameFolder) { return load(gameFolder, currentProfile()); }

Stats Stats::load(const QString &gameFolder, const QString &profile)
{
    Stats s;
    const QString path = statsFile(gameFolder, profile);
    if (!QFileInfo::exists(path))
        return s;
    const auto obj = readJsonObject(path);
    if (!obj)
        return s;
    const QJsonObject vs = obj->value(QLatin1String("versions")).toObject();
    for (auto it = vs.begin(); it != vs.end(); ++it) {
        const QJsonObject o = it.value().toObject();
        VersionStats v;
        v.playSeconds = o.value(QLatin1String("playSeconds")).toInteger();
        v.lastPlayed = o.value(QLatin1String("lastPlayed")).toString();
        v.launches = o.value(QLatin1String("launches")).toInt();
        s.versions.insert(it.key(), v);
    }
    return s;
}

QJsonObject Stats::toJson() const
{
    QJsonObject vs;
    for (auto it = versions.begin(); it != versions.end(); ++it)
        vs.insert(it.key(), QJsonObject{{QStringLiteral("playSeconds"), double(it->playSeconds)},
                                        {QStringLiteral("lastPlayed"), it->lastPlayed},
                                        {QStringLiteral("launches"), it->launches}});
    return QJsonObject{{QStringLiteral("versions"), vs}};
}

bool Stats::save(const QString &gameFolder, const QString &profile, QString *err) const
{
    return atomicWrite(statsFile(gameFolder, profile), tb::toJson(toJson()), err);
}

// ---- Game -----------------------------------------------------------------

Game Game::load(const QString &folderIn)
{
    Game g;
    g.folder = QDir::cleanPath(QFileInfo(expandTilde(folderIn)).absoluteFilePath());
    // A folder that cannot be reached is used from the local copy, if there
    // is one: its kept builds can still be launched (localcopy.h).
    setFolderOffline(g.folder, false);
    if (localCopyEnabled() && QFileInfo::exists(mirrorPath(g.folder, g.filePath()))
        && !dirReachable(g.folder, {QLatin1String(kGameFile)})) {
        setFolderOffline(g.folder, true);
        g.offline = true;
    }
    const QString file = g.filePath();
    // (Offline, the folder itself is not touched: a dead mount may hang.)
    if ((!g.offline && !QFileInfo(g.folder).isDir()) || !QFileInfo::exists(file)) {
        g.missing = true;
        return g;
    }
    QString err;
    const auto obj = readJsonObject(file, &err);
    if (!obj) {
        g.loadError = err;
        return g;
    }
    g.doc = *obj;
    g.fileSchema = schemaOf(g.doc);
    if (!migrateDocument(g.doc, &err)) {
        g.loadError = err;
        return g;
    }
    g.stats = Stats::load(g.folder);
    return g;
}

bool Game::save(QString *err) { return atomicWrite(filePath(), toJson(doc), err); }

QString Game::filePath() const { return offlinePath(folder, folder + QLatin1Char('/') + QLatin1String(kGameFile)); }

QString Game::id() const
{
    const QString id = doc.value(QLatin1String("id")).toString();
    return id.isEmpty() ? QFileInfo(folder).fileName() : id;
}

QString Game::title() const
{
    const QString t = doc.value(QLatin1String("title")).toString();
    return t.isEmpty() ? QFileInfo(folder).fileName() : t;
}

QString Game::str(const char *key) const
{
    const QJsonValue v = doc.value(QLatin1String(key));
    if (v.isDouble())
        return QString::number(v.toInteger());
    return v.toString();
}

QList<Version> Game::versions() const
{
    QList<Version> out;
    for (const QJsonValue &v : doc.value(QLatin1String("versions")).toArray())
        out.append(Version::fromJson(v.toObject()));
    return out;
}

std::optional<Version> Game::version(const QString &vid) const
{
    for (const Version &v : versions())
        if (v.id == vid)
            return v;
    return std::nullopt;
}

QString Game::defaultVersionId() const
{
    const QString d = doc.value(QLatin1String("defaultVersion")).toString();
    const QList<Version> vs = versions();
    for (const Version &v : vs)
        if (v.id == d)
            return d;
    return vs.isEmpty() ? QString() : vs.first().id;
}

std::optional<Version> Game::defaultVersion() const { return version(defaultVersionId()); }

QString Game::resolveDir(const QString &asWritten) const { return offlinePath(folder, resolvePath(folder, asWritten)); }

QString Game::sourcePath(const Version &v) const
{
    return resolvePath(folder, v.sourcePath.isEmpty() ? QStringLiteral(".") : v.sourcePath);
}

QString Game::layerPath(const Layer &l) const
{
    if (l.isLib()) {
        QString err;
        if (const auto i = findLib(l.lib, l.libVersion, &err))
            return i->filesDir();
        // Not installed: a path that is not there, so whatever reads it
        // says the layer is missing.
        return QDir::cleanPath(libsDir() + QLatin1Char('/') + l.lib.section(QLatin1Char('/'), -1) + QLatin1Char('/')
                               + (l.libVersion.isEmpty() ? QStringLiteral("(none)") : l.libVersion.section(QLatin1Char('/'), -1))
                               + QStringLiteral("/files"));
    }
    return resolvePath(folder, l.path.isEmpty() ? QStringLiteral(".") : l.path);
}

QString Game::patchPath(const PatchRef &p) const { return resolvePath(folder, p.path); }

QList<Link> Game::links() const
{
    QList<Link> out;
    for (const QJsonValue &l : doc.value(QLatin1String("links")).toArray())
        out.append(Link::fromJson(l.toObject()));
    return out;
}

QString Game::dataDir(const Version &v) const { return dataDir(v, currentProfile()); }
QString Game::dataDir(const Version &v, const QString &profile) const { return resolveDir(withProfile(v.data, profile)); }

QStringList Game::dataDirs(const Version &v) const { return dataDirs(v, currentProfile()); }

QStringList Game::dataDirs(const Version &v, const QString &profile) const
{
    QStringList out{dataDir(v, profile)};
    for (const DataRule &r : v.dataRules) {
        const QString d = resolveDir(withProfile(r.dir, profile));
        if (!out.contains(d))
            out << d;
    }
    return out;
}

QStringList Game::versionsUsingDataDir(const QString &dir, const QString &exceptVersion) const
{
    return versionsUsingDataDir(dir, exceptVersion, currentProfile());
}

QStringList Game::versionsUsingDataDir(const QString &dir, const QString &exceptVersion, const QString &profile) const
{
    QStringList out;
    for (const Version &v : versions()) {
        if (v.id == exceptVersion || !v.isArchive())
            continue;
        if (dataDirs(v, profile).contains(dir))
            out << v.id;
    }
    return out;
}

QString Game::winePrefix(const Version &v) const
{
    const QString p = v.wine.prefix;
    if (p.isEmpty() || p == QLatin1String("game"))
        return winePrefixRoot() + QLatin1Char('/') + id();
    if (p == QLatin1String("version"))
        return winePrefixRoot() + QLatin1Char('/') + id() + QLatin1Char('@') + v.id;
    return resolvePath(folder, p);
}

QString Game::logsDir() const { return offlinePath(folder, folder + QStringLiteral("/logs")); }
QString Game::coverDir() const
{
    const QString d = doc.value(QLatin1String("coverDir")).toString();
    return d.isEmpty() ? offlinePath(folder, folder + QStringLiteral("/Cover")) : resolveDir(d);
}

QString Game::screenshotsDir() const { return screenshotsDir(currentProfile()); }

QString Game::screenshotsDir(const QString &profile) const
{
    QString d = doc.value(QLatin1String("screenshotsDir")).toString();
    if (d.isEmpty())
        d = QStringLiteral("Screenshots");
    if (profile.isEmpty() || d.contains(QLatin1String("{profile}")))
        return resolveDir(withProfile(d, profile));
    // Where the game itself saves them, inside a data dir: that dir's
    // copy for the profile.
    const QString plain = resolveDir(d);
    for (const Version &v : versions()) {
        if (!v.isArchive())
            continue;
        const QStringList bases = dataDirs(v, QString());
        const QStringList prof = dataDirs(v, profile);
        for (int i = 0; i < bases.size() && i < prof.size(); ++i)
            if (isInside(plain, bases[i]))
                return QDir::cleanPath(prof[i] + QLatin1Char('/') + relativeTo(plain, bases[i]));
    }
    return resolveDir(withProfile(d, profile));
}
QString Game::wineSavesDir() const { return folder + QStringLiteral("/wine-saves"); }

QString Game::runnerSummary() const
{
    QStringList r;
    for (const Version &v : versions())
        if (!r.contains(v.runner))
            r << v.runner;
    return r.join(QLatin1String(", "));
}

QString Game::sourceSummary() const
{
    QStringList r;
    for (const Version &v : versions())
        if (!r.contains(v.sourceType))
            r << v.sourceType;
    return r.join(QLatin1String(", "));
}

} // namespace tb
