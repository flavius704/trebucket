// SPDX-License-Identifier: EUPL-1.2
#include "validate.h"
#include "registry.h"
#include "archive.h"
#include "bps.h"
#include "rtpatch.h"
#include "disc.h"
#include "glob.h"
#include "migrate.h"
#include "padmap.h"
#include "quitkeys.h"
#include "savestates.h"
#include "launchspec.h"
#include "libs.h"
#include "patch.h"
#include "players.h"
#include "util.h"

#include <QDir>
#include <QFileInfo>
#include <QHash>
#include <QJsonArray>
#include <QSet>

namespace tb {

bool hasErrors(const Issues &issues)
{
    for (const Issue &i : issues)
        if (i.level == Issue::Error)
            return true;
    return false;
}

static void err(Issues &out, const QString &path, const QString &msg) { out.append({Issue::Error, path, msg}); }
static void warn(Issues &out, const QString &path, const QString &msg) { out.append({Issue::Warning, path, msg}); }

// Checks a program in folder mode (or a native program on the host).
static void checkProgram(Issues &out, const QString &path, const QString &exe, const QString &workingDir)
{
    if (exe.isEmpty())
        return;
    if (exe.contains(QLatin1Char('{')))
        return;  // unknown placeholder, reported elsewhere
    QString full = mapRunner(exe);
    if (!full.contains(QLatin1Char('/'))) {
        if (findExecutable(full).isEmpty())
            err(out, path, QStringLiteral("'%1' not found in PATH; set it as a runner in Settings or with "
                                          "`trebucket config runner %1 PATH`").arg(exe));
        return;
    }
    if (QFileInfo(full).isRelative())
        full = resolvePath(workingDir, full);
    const QFileInfo fi(full);
    if (!fi.exists())
        err(out, path, QStringLiteral("%1 does not exist").arg(full));
    else if (!fi.isFile() || !fi.isExecutable())
        err(out, path, QStringLiteral("%1 is not an executable file").arg(full));
}

static void checkGlobs(Issues &out, const QString &path, const QStringList &globs)
{
    for (int i = 0; i < globs.size(); ++i) {
        const QString e = globError(globs[i]);
        if (!e.isEmpty())
            err(out, QStringLiteral("%1.%2").arg(path).arg(i), e);
    }
}

static QString oldSchemaMessage(int schema)
{
    return schema == 0 ? QStringLiteral("missing; `trebucket migrate` sets it to %1").arg(currentSchema())
                       : QStringLiteral("%1 is older than the current %2; `trebucket migrate` upgrades the file")
                             .arg(schema)
                             .arg(currentSchema());
}

// The gamepad mapping (padmap.h): each level as written, then what each
// mapped version ends up with, its runner's default from gamepad.json
// included (a layer button may name a layer defined at another level).
static void checkMultiplayer(Issues &out, const QJsonObject &doc, const QList<Version> &versions, const QStringList &layers)
{
    const QJsonArray vdocs = doc.value(QLatin1String("versions")).toArray();
    const auto checkLevel = [&](const QJsonObject &level, const QString &prefix, const Multiplayer &m) {
        for (int n : pad::playerMappings(level)) {
            const QString key = QStringLiteral("player%1Mapping").arg(n);
            pad::check(level.value(key), prefix + key, out, layers);
            if (!m.split())
                warn(out, prefix + key, QStringLiteral("only used with isMultiplayer split"));
            else if (n > m.maxPlayers)
                warn(out, prefix + key, QStringLiteral("this game takes %1 players at most").arg(m.maxPlayers));
        }
    };
    for (const Version &v : versions) {
        const Multiplayer m = multiplayerOf(doc, v.id);
        const QString vp = QStringLiteral("versions.%1").arg(v.id);
        const bool hasMax = doc.contains(QLatin1String("maxPlayers")) || [&] {
            for (const QJsonValue &x : vdocs)
                if (x.toObject().value(QLatin1String("id")).toString() == v.id)
                    return x.toObject().contains(QLatin1String("maxPlayers"));
            return false;
        }();
        if (m.split() && !hasMax)
            err(out, vp, QStringLiteral("isMultiplayer split needs maxPlayers"));
        else if (m.split() && m.maxPlayers < 2)
            warn(out, vp, QStringLiteral("a split game with maxPlayers 1 has nobody to split with"));
        for (const QJsonValue &x : vdocs)
            if (x.toObject().value(QLatin1String("id")).toString() == v.id)
                checkLevel(x.toObject(), vp + QLatin1Char('.'), m);
    }
    if (!versions.isEmpty())
        checkLevel(doc, QString(), multiplayerOf(doc, versions.first().id));
}

static void checkGamepad(Issues &out, const QJsonObject &doc, const QList<Version> &versions)
{
    QString defaultsErr;
    const QJsonObject defaults = pad::loadDefaults(&defaultsErr);
    const QJsonArray vdocs = doc.value(QLatin1String("versions")).toArray();
    const auto versionLevel = [&vdocs](const QString &id) {
        for (const QJsonValue &x : vdocs)
            if (x.toObject().value(QLatin1String("id")).toString() == id)
                return x.toObject().value(QLatin1String("gamepad"));
        return QJsonValue(QJsonValue::Undefined);
    };
    QStringList layers;
    const auto addLayers = [&layers](const QJsonValue &level) {
        layers << level.toObject().value(QLatin1String("layers")).toObject().keys();
    };
    addLayers(doc.value(QLatin1String("gamepad")));
    for (const Version &v : versions) {
        addLayers(versionLevel(v.id));
        addLayers(pad::versionDefault(defaults, v));
    }
    pad::check(doc.value(QLatin1String("gamepad")), QStringLiteral("gamepad"), out, layers);
    bool anyMapped = false;
    for (const Version &v : versions) {
        const QString path = QStringLiteral("versions.%1.gamepad").arg(v.id);
        pad::check(versionLevel(v.id), path, out, layers);
        const auto merged = pad::resolve(doc, v, defaults);
        if (!merged)
            continue;
        anyMapped = true;
        Issues mergedIssues;
        pad::parse(*merged, &mergedIssues);
        for (const Issue &i : std::as_const(mergedIssues))
            if (i.message.startsWith(QLatin1String("no layer ")))
                err(out, path, i.message + QStringLiteral(" (after merging the levels)"));
        const QJsonObject def = pad::runnerDefault(defaults, pad::runnerKey(v));
        if (!def.isEmpty()) {
            Issues defIssues;
            pad::check(def, QString(), defIssues);
            for (const Issue &i : std::as_const(defIssues))
                warn(out, path, QStringLiteral("the %1 default in %2: %3: %4")
                                    .arg(pad::runnerKey(v), pad::defaultsFile(), i.path, i.message));
        }
    }
    if (anyMapped && !defaultsErr.isEmpty())
        warn(out, QStringLiteral("gamepad"), defaultsErr);
    checkMultiplayer(out, doc, versions, layers);
}

Issues validateDocument(const QJsonObject &doc, const QString &folder, const ValidateOptions &opts)
{
    Issues out = validateSchema(doc);
    if (hasErrors(out))
        return out;  // the semantic checks assume the shapes are right

    Game g;
    g.folder = folder;
    g.doc = doc;

    const int schema = schemaOf(doc);
    if (schema > currentSchema())
        err(out, QStringLiteral("schema"),
            QStringLiteral("%1 is newer than this trebucket reads (up to %2); update trebucket").arg(schema).arg(currentSchema()));
    else if (schema < currentSchema())
        warn(out, QStringLiteral("schema"), oldSchemaMessage(schema));
    const QString id = doc.value(QLatin1String("id")).toString();
    if (id.isEmpty())
        err(out, QStringLiteral("id"), QStringLiteral("missing"));
    else if (opts.otherIds.contains(id))
        err(out, QStringLiteral("id"), QStringLiteral("'%1' is already used by another game in the library").arg(id));

    const QList<Version> versions = g.versions();
    QSet<QString> vids;
    for (const Version &v : versions) {
        if (vids.contains(v.id))
            err(out, QStringLiteral("versions.%1.id").arg(v.id), QStringLiteral("duplicate version id"));
        vids.insert(v.id);
    }
    const QString def = doc.value(QLatin1String("defaultVersion")).toString();
    if (!def.isEmpty() && !vids.contains(def))
        err(out, QStringLiteral("defaultVersion"), QStringLiteral("no version '%1'").arg(def));
    checkGamepad(out, doc, versions);

    // Data dir sharing between versions with different sources (§5.5).
    QMap<QString, QStringList> dirUsers;
    for (const Version &v : versions)
        if (v.isArchive())
            for (const QString &d : g.dataDirs(v))
                dirUsers[d] << v.id;

    QHash<QString, QSet<QString>> discArchives;  // archive + encoding -> its files, lower case
    for (const Version &v : versions) {
        const QString vp = QStringLiteral("versions.%1").arg(v.id);
        const QString root = v.isArchive() ? QStringLiteral("/nonexistent-work-dir") : g.sourcePath(v);
        const LaunchSpec spec = buildLaunchSpec(g, v, root);
        for (const QString &e : spec.errors)
            err(out, vp, e);

        if (v.executable.isEmpty())
            err(out, vp + QStringLiteral(".executable"), QStringLiteral("missing"));

        // Source.
        const QJsonObject vo = [&] {
            for (const QJsonValue &x : doc.value(QLatin1String("versions")).toArray())
                if (x.toObject().value(QLatin1String("id")).toString() == v.id)
                    return x.toObject();
            return QJsonObject();
        }();
        const QJsonObject so = vo.value(QLatin1String("source")).toObject();
        const QString src = g.sourcePath(v);
        QMap<QString, CompositeEntry> composite;
        bool listed = false;
        if (v.isArchive()) {
            const QString sp = vp + QStringLiteral(".source");
            const QJsonArray rawLayers = so.value(QLatin1String("layers")).toArray();
            if (v.isLayered()) {
                if (v.layers.isEmpty())
                    err(out, sp + QStringLiteral(".layers"), QStringLiteral("no layers"));
                for (const char *k : {"path", "sha256", "encoding"})
                    if (so.contains(QLatin1String(k)))
                        warn(out, sp + QLatin1Char('.') + QLatin1String(k),
                             QStringLiteral("ignored with type \"layers\" (set it on the layer)"));
            }
            bool readable = opts.checkFiles;
            bool unpackedByProgram = false;
            for (int i = 0; i < v.layers.size(); ++i) {
                const Layer &l = v.layers[i];
                const QString lp = v.isLayered() ? sp + QStringLiteral(".layers.%1").arg(i) : sp;
                const QJsonObject raw = v.isLayered() ? rawLayers[i].toObject() : so;
                const QString full = g.layerPath(l);
                const QString what = v.isLayered() ? QStringLiteral("layer") : QStringLiteral("archive");
                if (l.isLib()) {
                    if (!v.isLayered())
                        err(out, lp + QStringLiteral(".lib"), QStringLiteral("only a source of type \"layers\" takes libraries"));
                    for (const char *k : {"path", "type", "sha256", "encoding", "strip"})
                        if (raw.contains(QLatin1String(k)))
                            err(out, lp + QLatin1Char('.') + QLatin1String(k), QStringLiteral("not used with lib"));
                    QString why;
                    if (!validLibName(l.lib))
                        err(out, lp + QStringLiteral(".lib"), QStringLiteral("not a library name"));
                    else if (!l.libVersion.isEmpty() && !validLibVersion(l.libVersion))
                        err(out, lp + QStringLiteral(".version"), QStringLiteral("not a library version"));
                    else if (opts.checkFiles && !findLib(l.lib, l.libVersion, &why)) {
                        err(out, lp + QStringLiteral(".lib"), why);
                        readable = false;
                    }
                } else if (raw.contains(QLatin1String("version"))) {
                    err(out, lp + QStringLiteral(".version"), QStringLiteral("only used with lib"));
                }
                if (!l.isArchive() && !l.isLib() && l.type != QLatin1String("folder"))
                    err(out, lp + QStringLiteral(".type"), QStringLiteral("must be archive or folder"));
                if (l.isLib()) {
                    // Checked above; findLib() read its files/ folder.
                } else if (v.isLayered() && !raw.contains(QLatin1String("path"))) {
                    err(out, lp + QStringLiteral(".path"), QStringLiteral("a layer needs path or lib"));
                    readable = false;
                } else if (l.isArchive() && l.path.isEmpty()) {
                    err(out, lp + QStringLiteral(".path"), QStringLiteral("archive path missing"));
                    readable = false;
                } else if (opts.checkFiles && l.isArchive() && !QFileInfo(full).isFile()) {
                    err(out, lp + QStringLiteral(".path"), QStringLiteral("archive %1 not found").arg(full));
                    readable = false;
                } else if (opts.checkFiles && !l.isArchive() && !QFileInfo(full).isDir()) {
                    err(out, lp + QStringLiteral(".path"), QStringLiteral("folder %1 not found").arg(full));
                    readable = false;
                }
                const QStringList extractor = layerExtractor(l);
                unpackedByProgram = unpackedByProgram || !extractor.isEmpty();
                if (raw.contains(QLatin1String("extractor"))) {
                    if (!l.isArchive())
                        err(out, lp + QStringLiteral(".extractor"), QStringLiteral("only used for archive layers"));
                    else if (l.extractor.isEmpty() || l.extractor.first().isEmpty())
                        err(out, lp + QStringLiteral(".extractor"), QStringLiteral("the command is empty"));
                    else if (!l.extractor.join(QChar(1)).contains(QLatin1String("{out}")))
                        err(out, lp + QStringLiteral(".extractor"),
                            QStringLiteral("the command must say where to unpack: {out}"));
                    else if (!l.extractor.join(QChar(1)).contains(QLatin1String("{in}")))
                        warn(out, lp + QStringLiteral(".extractor"),
                             QStringLiteral("the command has no {in}: it is not told which file to unpack"));
                }
                if (l.isArchive() && !l.path.isEmpty() && !isArchiveFileName(l.path) && extractor.isEmpty())
                    warn(out, lp + QStringLiteral(".path"),
                         QStringLiteral("%1 does not end in .zip or .7z; the format is detected from the content")
                             .arg(l.path));
                if (l.isArchive() && l.path.endsWith(QLatin1String(".7z"), Qt::CaseInsensitive)
                    && raw.contains(QLatin1String("encoding")))
                    warn(out, lp + QStringLiteral(".encoding"),
                         QStringLiteral("not used for 7z archives (names are always Unicode)"));
                if (!l.isArchive() && raw.contains(QLatin1String("sha256")))
                    warn(out, lp + QStringLiteral(".sha256"), QStringLiteral("only used for archives"));
                if (l.strip < 0)
                    err(out, lp + QStringLiteral(".strip"), QStringLiteral("must not be negative"));
                if (!l.into.isEmpty()) {
                    QString why;
                    const auto into = safeEntryPath(l.into, &why);
                    if (!into || into->isEmpty())
                        err(out, lp + QStringLiteral(".into"), QStringLiteral("not a safe relative path (%1)").arg(why));
                }
                checkGlobs(out, lp + QStringLiteral(".include"), l.include);
                checkGlobs(out, lp + QStringLiteral(".exclude"), l.exclude);
                checkGlobs(out, lp + QStringLiteral(".track"), l.track);
                if (raw.contains(QLatin1String("track")) && l.isArchive())
                    warn(out, lp + QStringLiteral(".track"), QStringLiteral("only used for folder layers"));
                else if (raw.contains(QLatin1String("track")) && !v.keepBuild)
                    warn(out, lp + QStringLiteral(".track"), QStringLiteral("only used with keepBuild"));
                if (isInside(g.dataDir(v), folder) && !l.path.isEmpty() && isInside(full, g.dataDir(v)))
                    err(out, vp + QStringLiteral(".data"), QStringLiteral("the %1 is inside the data dir").arg(what));
                if (!l.isArchive() && l.include.isEmpty() && isInside(g.dataDir(v), full))
                    warn(out, lp, QStringLiteral("the folder holds the data dir %1; leave it out with include or exclude")
                                      .arg(relativeTo(g.dataDir(v), folder)));
            }
            // A program's output is known only once it has run.
            if (readable && !v.layers.isEmpty() && !unpackedByProgram) {
                QString e;
                if (compositeEntries(layerSources(g, v), &composite, &e))
                    listed = true;
                else
                    err(out, v.isLayered() ? sp + QStringLiteral(".layers") : sp + QStringLiteral(".path"),
                        QStringLiteral("cannot read %1: %2").arg(v.isLayered() ? QStringLiteral("a layer")
                                                                               : QStringLiteral("archive"),
                                                                 e));
            }
            const QStringList users = dirUsers.value(g.dataDir(v));
            if (users.size() > 1) {
                QSet<QString> sources;
                for (const QString &u : users)
                    if (auto ov = g.version(u)) {
                        QStringList paths;
                        for (const Layer &l : ov->layers)
                            paths << g.layerPath(l);
                        sources.insert(paths.join(QLatin1Char('\n')));
                    }
                if (sources.size() > 1)
                    warn(out, vp + QStringLiteral(".data"),
                         QStringLiteral("data dir is shared with versions that use another archive (%1); a saved file "
                                        "overrides each archive's own original")
                             .arg(users.join(QLatin1String(", "))));
            }
        } else {
            if (opts.checkFiles && !QFileInfo(src).isDir())
                err(out, vp + QStringLiteral(".source.path"), QStringLiteral("folder %1 not found").arg(src));
            for (const char *k : {"data", "dataRules", "exclude", "external", "checkpoints", "workRoot",
                                  "verifyBeforeLaunch", "keepBuild", "home", "homeLinks", "checkpointWatch"})
                if (vo.contains(QLatin1String(k)))
                    warn(out, vp + QLatin1Char('.') + QLatin1String(k), QStringLiteral("only used in archive mode"));
            if (so.contains(QLatin1String("layers")))
                warn(out, vp + QStringLiteral(".source.layers"), QStringLiteral("only used with type \"layers\""));
        }

        // Patches.
        if (!v.patches.isEmpty() && !v.isArchive()) {
            err(out, vp + QStringLiteral(".patches"),
                QStringLiteral("only used in archive mode (a patch is applied to the work dir)"));
        } else if (!v.patches.isEmpty()) {
            QHash<QString, QString> spelling;  // lower case -> composite path
            for (auto it = composite.begin(); it != composite.end(); ++it)
                spelling.insert(it.key().toLower(), it.key());
            QSet<QString> created;  // by earlier patches, lower case
            QSet<QString> touched;  // changed by earlier patches, lower case
            QSet<QString> gone;     // deleted by earlier patches, lower case
            const QString where = v.isLayered() ? QStringLiteral("layers") : QStringLiteral("archive");
            for (int i = 0; i < v.patches.size(); ++i) {
                const PatchRef &p = v.patches[i];
                const QString pp = vp + QStringLiteral(".patches.%1").arg(i);
                if (p.path.isEmpty()) {
                    err(out, pp, QStringLiteral("path missing"));
                    continue;
                }
                if (!p.skip.isEmpty() && !isRtpPath(p.path))
                    warn(out, pp + QStringLiteral(".skip"), QStringLiteral("only used by RTPatch patches"));
                if (isBpsPath(p.path)) {
                    QString why;
                    const auto rel = p.file.isEmpty() ? std::nullopt : safeEntryPath(p.file, &why);
                    if (p.file.isEmpty())
                        err(out, pp + QStringLiteral(".file"), QStringLiteral("a .bps patch needs \"file\": the work-dir file it patches"));
                    else if (!rel || rel->isEmpty())
                        err(out, pp + QStringLiteral(".file"), QStringLiteral("not a valid relative path (%1)").arg(why));
                    const QString full = g.patchPath(p);
                    if (!opts.checkFiles)
                        continue;
                    if (!QFileInfo(full).isFile()) {
                        err(out, pp, QStringLiteral("%1 not found").arg(full));
                        continue;
                    }
                    QString e;
                    const auto info = bpsInfoFile(full, &e);
                    if (!info) {
                        err(out, pp, e);
                        continue;
                    }
                    if (!rel || rel->isEmpty() || !listed)
                        continue;
                    const QString low = rel->toLower();
                    const auto it = spelling.constFind(low);
                    if (it == spelling.cend()) {
                        if (created.contains(low) || touched.contains(low))
                            continue;
                        if (info->sourceSize == 0)
                            created.insert(low);  // the patch makes it
                        else
                            err(out, pp + QStringLiteral(".file"), QStringLiteral("%1 is not in the %2").arg(*rel, where));
                        continue;
                    }
                    const qint64 size = composite.value(*it).info.size;
                    if (!touched.contains(low) && size != info->sourceSize)
                        err(out, pp, QStringLiteral("%1 is %2 bytes in the %3; the patch is for a file of %4 bytes "
                                                    "(made for another version?)")
                                         .arg(*it).arg(size).arg(where).arg(info->sourceSize));
                    touched.insert(low);
                    continue;
                }
                if (isRtpPath(p.path)) {
                    if (!p.file.isEmpty())
                        warn(out, pp + QStringLiteral(".file"), QStringLiteral("not used: an RTPatch patch names its own files"));
                    const QString full = g.patchPath(p);
                    if (!opts.checkFiles)
                        continue;
                    if (!QFileInfo(full).isFile()) {
                        err(out, pp, QStringLiteral("%1 not found").arg(full));
                        continue;
                    }
                    QString e;
                    const auto rtp = rtpParseFile(full, &e);
                    if (!rtp) {
                        err(out, pp, e);
                        continue;
                    }
                    const QString why = rtpUnsupported(*rtp);
                    if (!why.isEmpty()) {
                        err(out, pp, QStringLiteral("trebucket cannot apply this patch: %1").arg(why));
                        continue;
                    }
                    {
                        QSet<QString> names;  // every path a record can land on
                        for (const RtpRecord &r : rtp->records) {
                            const QString low = rtpSkipKey(r.name);
                            names << low << low.section(QLatin1Char('/'), -1);
                        }
                        for (int k = 0; k < p.skip.size(); ++k)
                            if (!names.contains(rtpSkipKey(p.skip[k])))
                                warn(out, pp + QStringLiteral(".skip.%1").arg(k),
                                     QStringLiteral("%1: the patch does not change that file").arg(p.skip[k]));
                    }
                    if (!listed)
                        continue;
                    // As when applied: the record's path, else its file name at the top.
                    QHash<QString, QSet<qint64>> sizes;  // lower-case target -> sizes the patch knows
                    for (const RtpRecord &r : rtp->records) {
                        QString low = QString(r.name).replace(QLatin1Char('\\'), QLatin1Char('/')).toLower();
                        if (!spelling.contains(low))
                            low = low.section(QLatin1Char('/'), -1);
                        sizes[low] << r.sources.first().size << r.targets.first().size;
                    }
                    QSet<QString> skip;
                    for (const QString &s : p.skip)
                        skip.insert(rtpSkipKey(s));
                    int present = 0, skipped = 0;
                    for (auto it = sizes.cbegin(); it != sizes.cend(); ++it) {
                        const auto sp = spelling.constFind(it.key());
                        if (sp == spelling.cend() || gone.contains(it.key()))
                            continue;
                        if (skip.contains(it.key())) {
                            ++skipped;
                            continue;
                        }
                        ++present;
                        const qint64 size = composite.value(*sp).info.size;
                        if (!touched.contains(it.key()) && !it.value().contains(size))
                            err(out, pp, QStringLiteral("%1 is %2 bytes in the %3, a size the patch does not know "
                                                        "(made for another version?)")
                                             .arg(*sp).arg(size).arg(where));
                        touched.insert(it.key());
                    }
                    if (present == 0 && skipped == 0)
                        err(out, pp, QStringLiteral("none of the %1 files the patch changes are in the %2").arg(sizes.size()).arg(where));
                    continue;
                }
                if (!p.file.isEmpty())
                    warn(out, pp + QStringLiteral(".file"), QStringLiteral("only used by .bps patches"));
                if (p.strip < 0)
                    err(out, pp + QStringLiteral(".strip"), QStringLiteral("must be 0 or more"));
                const QString full = g.patchPath(p);
                if (!opts.checkFiles)
                    continue;
                if (!QFileInfo(full).isFile()) {
                    err(out, pp, QStringLiteral("%1 not found").arg(full));
                    continue;
                }
                if (p.strip < 0)
                    continue;
                QString e;
                const auto pf = patchFiles(full, p.strip, &e);
                if (!pf) {
                    err(out, pp, QStringLiteral("not a patch: %1").arg(e));
                    continue;
                }
                if (!listed)
                    continue;
                // Paths match regardless of case, as when the patch is applied.
                for (const QString &f : pf->files) {
                    const QString low = f.toLower();
                    const bool there = !gone.contains(low) && (spelling.contains(low) || created.contains(low));
                    if (pf->created.contains(f)) {
                        if (there && !pf->deleted.contains(f))
                            err(out, pp, QStringLiteral("%1 is already in the %2; the patch creates it").arg(f, where));
                        continue;
                    }
                    if (!there)
                        warn(out, pp, QStringLiteral("%1 is not in the %2 (wrong strip? default 1)").arg(f, where));
                }
                for (const QString &f : pf->deleted) {
                    gone.insert(f.toLower());
                    created.remove(f.toLower());
                }
                for (const QString &f : pf->created) {
                    gone.remove(f.toLower());
                    created.insert(f.toLower());
                }
                for (const QString &f : pf->files)
                    touched.insert(f.toLower());
            }
        }

        // Executable.
        if (opts.checkFiles && !v.executable.isEmpty() && spec.errors.isEmpty()) {
            if (v.isWine()) {
                const QString wine = spec.wineBinary;
                if (opts.checkPrograms && !QFileInfo(wine).isExecutable()) {
                    const QString name = wineRunnerName(v.wine.binary);
                    err(out, vp + QStringLiteral(".wine.binary"),
                        name.isEmpty() ? QStringLiteral("wine not found: %1").arg(wine)
                                       : QStringLiteral("wine not found: %1; set the runner '%2' in Settings or with "
                                                        "`trebucket config runner %2 PATH`").arg(wine, name));
                }
                const QString exe = spec.argv.value(1);
                if (!exe.contains(QLatin1Char('\\')) && !exe.contains(QLatin1Char(':'))) {
                    const QString full = QFileInfo(exe).isRelative() ? resolvePath(spec.workingDir, exe) : exe;
                    if (!v.isArchive()) {
                        if (!QFileInfo::exists(full))
                            warn(out, vp + QStringLiteral(".executable"), QStringLiteral("%1 does not exist").arg(full));
                    } else if (listed && full.startsWith(root + QLatin1Char('/'))) {
                        // Wine finds files regardless of case.
                        const QString rel = full.mid(root.size() + 1);
                        bool found = false;
                        for (auto it = composite.keyBegin(); it != composite.keyEnd() && !found; ++it)
                            found = it->compare(rel, Qt::CaseInsensitive) == 0;
                        if (!found)
                            err(out, vp + QStringLiteral(".executable"),
                                QStringLiteral("%1 is not in the %2 (wrong strip?)")
                                    .arg(rel, v.isLayered() ? QStringLiteral("layers") : QStringLiteral("archive")));
                    }
                }
            } else if (v.isArchive()) {
                const QString exe = spec.argv.value(0);
                if (listed && exe.startsWith(root + QLatin1Char('/'))) {
                    const QString rel = exe.mid(root.size() + 1);
                    if (!composite.contains(rel))
                        err(out, vp + QStringLiteral(".executable"),
                            QStringLiteral("%1 is not in the %2").arg(rel, v.isLayered() ? QStringLiteral("layers")
                                                                                          : QStringLiteral("archive")));
                } else if (opts.checkPrograms && !exe.startsWith(root)) {
                    checkProgram(out, vp + QStringLiteral(".executable"), exe, folder);
                }
            } else if (opts.checkPrograms) {
                checkProgram(out, vp + QStringLiteral(".executable"), spec.argv.value(0), spec.workingDir);
            }
        }
        for (int i = 0; i < spec.pre.size(); ++i)
            if (opts.checkFiles && opts.checkPrograms && !spec.pre[i].value(0).startsWith(root))
                checkProgram(out, vp + QStringLiteral(".pre.%1").arg(i), spec.pre[i].value(0), spec.workingDir);
        for (int i = 0; i < spec.post.size(); ++i)
            if (opts.checkFiles && opts.checkPrograms && !spec.post[i].value(0).startsWith(root))
                checkProgram(out, vp + QStringLiteral(".post.%1").arg(i), spec.post[i].value(0), spec.workingDir);

        // Globs and paths.
        checkGlobs(out, vp + QStringLiteral(".exclude"), v.exclude);
        for (int i = 0; i < v.dataRules.size(); ++i)
            checkGlobs(out, vp + QStringLiteral(".dataRules.%1.paths").arg(i), v.dataRules[i].paths);
        for (int i = 0; i < v.external.size(); ++i) {
            QString why;
            const auto p = safeEntryPath(v.external[i].path, &why);
            if (!p || p->isEmpty())
                err(out, vp + QStringLiteral(".external.%1.path").arg(i),
                    QStringLiteral("must be a relative path inside the work dir%1").arg(why.isEmpty() ? QString() : QStringLiteral(" (%1)").arg(why)));
            QStringList unknown;
            const QString t = expandPlaceholders(v.external[i].target, spec.ph, &unknown);
            if (!unknown.isEmpty())
                err(out, vp + QStringLiteral(".external.%1.target").arg(i),
                    QStringLiteral("unknown placeholder {%1}").arg(unknown.first()));
            else if (opts.checkFiles && !t.contains(QLatin1String("/nonexistent-work-dir"))
                     && !QFileInfo::exists(resolvePath(folder, t)))
                warn(out, vp + QStringLiteral(".external.%1.target").arg(i),
                     QStringLiteral("%1 does not exist").arg(resolvePath(folder, t)));
        }

        // Home.
        if (v.isArchive()) {
            if (!v.homeLinks.isEmpty() && !v.redirectsHome())
                warn(out, vp + QStringLiteral(".homeLinks"), QStringLiteral("only used with home xdg or full"));
            for (int i = 0; i < v.homeLinks.size(); ++i) {
                const QString c = QDir::cleanPath(v.homeLinks[i]);
                if (c.isEmpty() || c == QLatin1String(".") || c.startsWith(QLatin1String("..")) || QDir::isAbsolutePath(c))
                    err(out, vp + QStringLiteral(".homeLinks.%1").arg(i),
                        QStringLiteral("must be a path relative to the home folder, e.g. .asoundrc"));
            }
        }

        // Checkpoints and processes.
        if (v.isArchive() && !v.checkpointWatch.isEmpty()) {
            if (!v.checkpoints)
                warn(out, vp + QStringLiteral(".checkpointWatch"), QStringLiteral("only used with checkpoints on"));
            for (int i = 0; i < v.checkpointWatch.size(); ++i) {
                const QString &p = v.checkpointWatch[i];
                if (const QString e = globError(p); !e.isEmpty())
                    err(out, vp + QStringLiteral(".checkpointWatch.%1").arg(i), e);
                else if (p.startsWith(QLatin1Char('/')) || p.split(QLatin1Char('/')).contains(QLatin1String("..")))
                    err(out, vp + QStringLiteral(".checkpointWatch.%1").arg(i),
                        QStringLiteral("must be a folder relative to the work dir, e.g. Saves"));
                else if (p.startsWith(QLatin1String("**")))
                    warn(out, vp + QStringLiteral(".checkpointWatch.%1").arg(i),
                         QStringLiteral("starts with **, so every folder is watched"));
            }
        }
        checkGlobs(out, vp + QStringLiteral(".processes.waitFor"), v.processes.waitFor);
        checkGlobs(out, vp + QStringLiteral(".processes.ignore"), v.processes.ignore);
        if (v.processes.waitFor.isEmpty() && vo.value(QLatin1String("processes")).toObject().contains(QLatin1String("waitForSeconds")))
            warn(out, vp + QStringLiteral(".processes.waitForSeconds"), QStringLiteral("only used with waitFor"));
        if (v.processes.waitForSeconds < 0)
            err(out, vp + QStringLiteral(".processes.waitForSeconds"), QStringLiteral("must be 0 or more"));
        for (int i = 0; i < v.processes.quitKeys.size(); ++i) {
            QString e;
            if (parseQuitKeys({v.processes.quitKeys.at(i)}, &e).isEmpty())
                err(out, vp + QStringLiteral(".processes.quitKeys.%1").arg(i), e);
        }
        if (v.processes.quitKeys.isEmpty() && vo.value(QLatin1String("processes")).toObject().contains(QLatin1String("quitSeconds")))
            warn(out, vp + QStringLiteral(".processes.quitSeconds"), QStringLiteral("only used with quitKeys"));
        if (v.processes.quitSeconds < 1)
            err(out, vp + QStringLiteral(".processes.quitSeconds"), QStringLiteral("must be 1 or more"));

        // Save states and pausing (savestates.h), with the libraries' under
        // the version's own.
        {
            Issues stateIssues;
            const StateControls sc = parseStateControls(stateControls(v), &stateIssues, vp);
            for (const Issue &i : std::as_const(stateIssues))
                err(out, i.path, i.message);
            if (sc.pauseOnFocus && !sc.pauseKeys.isEmpty() && v.stateControls.contains(QLatin1String("pauseKeys")))
                warn(out, vp + QStringLiteral(".pauseKeys"), QStringLiteral("not typed with pause \"focus\""));
            if (sc.hasStates() && sc.pauseKeys.isEmpty()
                && v.stateControls.value(QLatin1String("saveStates")).toObject().contains(QLatin1String("whilePaused")))
                warn(out, vp + QStringLiteral(".saveStates.whilePaused"), QStringLiteral("only used with pauseKeys"));
        }

        // Discs.
        {
            const QJsonArray rawDiscs = vo.value(QLatin1String("discs")).toArray();
            QSet<QString> insertedIn;
            for (int i = 0; i < v.discs.size(); ++i) {
                const DiscRef &d = v.discs[i];
                const QString dp = vp + QStringLiteral(".discs.%1").arg(i);
                const QJsonObject raw = rawDiscs.at(i).toObject();
                const QString l = d.drive;
                if (l.size() != 1 || l[0] < QLatin1Char('a') || l[0] > QLatin1Char('y') || l == QLatin1String("c"))
                    err(out, dp + QStringLiteral(".drive"), QStringLiteral("drive letter must be a-y and not c"));
                else if (v.isWine() && (v.wine.drives.contains(l) || v.wine.drives.contains(l.toUpper())))
                    err(out, dp + QStringLiteral(".drive"), QStringLiteral("drive %1: is in wine.drives too").arg(l));
                if (d.inserted) {
                    if (insertedIn.contains(l))
                        err(out, dp + QStringLiteral(".inserted"),
                            QStringLiteral("another disc is already in drive %1 at launch").arg(l));
                    insertedIn.insert(l);
                }
                if (d.image.isEmpty()) {
                    err(out, dp + QStringLiteral(".image"), QStringLiteral("missing"));
                    continue;
                }
                if (!isDiscImageName(d.image))
                    warn(out, dp + QStringLiteral(".image"),
                         QStringLiteral("not named like an .iso, .cue, .mds, .bin, .img or .mdf image"));
                if (d.archive.isEmpty()) {
                    if (raw.contains(QLatin1String("encoding")))
                        warn(out, dp + QStringLiteral(".encoding"), QStringLiteral("only used with archive"));
                    if (!opts.checkFiles)
                        continue;
                    const QString img = resolvePath(folder, d.image);
                    if (!QFileInfo(img).isFile()) {
                        err(out, dp + QStringLiteral(".image"), QStringLiteral("%1 not found").arg(img));
                        continue;
                    }
                    QString why;
                    const auto names = discFileNames(img, &why);
                    bool complete = bool(names);
                    if (!names)
                        err(out, dp + QStringLiteral(".image"), why);
                    else {
                        const QStringList beside = QFileInfo(img).absoluteDir().entryList(QDir::Files | QDir::Hidden);
                        for (const QString &n : *names) {
                            const bool found = beside.contains(n, Qt::CaseInsensitive);
                            if (!found) {
                                complete = false;
                                err(out, dp + QStringLiteral(".image"),
                                    QStringLiteral("%1 needs %2 beside it").arg(QFileInfo(img).fileName(), n));
                            }
                        }
                    }
                    if (complete && v.isWine() && !discLayout(img, &why))
                        warn(out, dp + QStringLiteral(".image"), QStringLiteral("Wine sees no files on it: %1").arg(why));
                    continue;
                }
                QString why;
                const auto rel = safeEntryPath(d.image, &why);
                if (!rel || rel->isEmpty()) {
                    err(out, dp + QStringLiteral(".image"),
                        QStringLiteral("not a safe path inside the archive (%1)").arg(why.isEmpty() ? d.image : why));
                    continue;
                }
                if (!isArchiveFileName(d.archive))
                    warn(out, dp + QStringLiteral(".archive"),
                         QStringLiteral("%1 does not end in .zip or .7z; the format is detected from the content")
                             .arg(d.archive));
                if (d.archive.endsWith(QLatin1String(".7z"), Qt::CaseInsensitive) && raw.contains(QLatin1String("encoding")))
                    warn(out, dp + QStringLiteral(".encoding"),
                         QStringLiteral("not used for 7z archives (names are always Unicode)"));
                if (!opts.checkFiles)
                    continue;
                const QString a = resolvePath(folder, d.archive);
                if (!QFileInfo(a).isFile()) {
                    err(out, dp + QStringLiteral(".archive"), QStringLiteral("%1 not found").arg(a));
                    continue;
                }
                const QString key = a + QLatin1Char('\x01') + d.encoding;
                if (!discArchives.contains(key)) {
                    QList<ArchiveEntryInfo> entries;
                    QString e;
                    QSet<QString> files;
                    if (listArchive(a, d.encoding, &entries, &e)) {
                        for (const ArchiveEntryInfo &x : entries)
                            if (x.type == EntryType::File)
                                files.insert(x.path.toLower());
                    } else {
                        err(out, dp + QStringLiteral(".archive"), QStringLiteral("cannot read %1: %2").arg(a, e));
                    }
                    discArchives.insert(key, files);
                }
                const QSet<QString> &files = discArchives[key];
                if (!files.isEmpty() && !files.contains(rel->toLower()))
                    err(out, dp + QStringLiteral(".image"),
                        QStringLiteral("%1 has no %2").arg(QFileInfo(a).fileName(), *rel));
            }
            if (vo.contains(QLatin1String("keepDataTrackCache")) && v.discs.isEmpty())
                warn(out, vp + QStringLiteral(".keepDataTrackCache"), QStringLiteral("only used with discs"));
        }

        // Wine.
        if (!v.isWine()) {
            if (vo.contains(QLatin1String("wine")))
                warn(out, vp + QStringLiteral(".wine"), QStringLiteral("only used with runner wine"));
            continue;
        }
        for (auto it = v.wine.drives.begin(); it != v.wine.drives.end(); ++it) {
            const QString l = it.key().toLower();
            if (l.size() != 1 || l[0] < QLatin1Char('a') || l[0] > QLatin1Char('y') || l == QLatin1String("c"))
                err(out, vp + QStringLiteral(".wine.drives.") + it.key(),
                    QStringLiteral("drive letter must be a-y and not c"));
            QStringList unknown;
            expandPlaceholders(it.value().toObject().value(QLatin1String("path")).toString(), spec.ph, &unknown);
            if (!unknown.isEmpty())
                err(out, vp + QStringLiteral(".wine.drives.") + it.key(),
                    QStringLiteral("unknown placeholder {%1}").arg(unknown.first()));
        }
        for (int i = 0; i < v.wine.registry.size(); ++i)
            if (opts.checkFiles && !QFileInfo(resolvePath(folder, v.wine.registry[i])).isFile())
                err(out, vp + QStringLiteral(".wine.registry.%1").arg(i),
                    QStringLiteral("%1 not found").arg(v.wine.registry[i]));
        for (int i = 0; i < v.wine.saveDirs.size(); ++i) {
            const QString c = QDir::cleanPath(v.wine.saveDirs[i]);
            if (c.isEmpty() || c == QLatin1String(".") || c.startsWith(QLatin1String("..")) || QDir::isAbsolutePath(c))
                err(out, vp + QStringLiteral(".wine.saveDirs.%1").arg(i),
                    QStringLiteral("must be a path relative to the user profile, e.g. AppData/Roaming/Studio"));
        }
        for (const char *k : {"registryKeys", "registryIgnore"}) {
            const QStringList &keys = QLatin1String(k) == QLatin1String("registryKeys") ? v.wine.registryKeys : v.wine.registryIgnore;
            for (int i = 0; i < keys.size(); ++i) {
                QString why;
                if (!normalizeRegKey(keys[i], &why))
                    err(out, vp + QStringLiteral(".wine.%1.%2").arg(QLatin1String(k)).arg(i), why);
            }
        }
        if (v.wine.registryCapture == QLatin1String("listed") && v.wine.registryKeys.isEmpty())
            warn(out, vp + QStringLiteral(".wine.registryKeys"), QStringLiteral("registryCapture listed captures nothing without registryKeys"));
        else if (!v.wine.registryKeys.isEmpty() && v.wine.registryCapture != QLatin1String("listed"))
            warn(out, vp + QStringLiteral(".wine.registryKeys"), QStringLiteral("only used with registryCapture listed"));
        if (v.wine.capturesRegistry() && !v.wine.waitWineserver)
            warn(out, vp + QStringLiteral(".wine.registryCapture"),
                 QStringLiteral("Wine writes the registry to disk when wineserver exits; without waitWineserver the "
                                "last changes may be missed"));
        if (!v.wine.prefix.isEmpty() && v.wine.prefix != QLatin1String("game") && v.wine.prefix != QLatin1String("version")
            && isInside(g.winePrefix(v), folder))
            warn(out, vp + QStringLiteral(".wine.prefix"),
                 QStringLiteral("a prefix inside the game folder makes the folder large and machine-specific"));
    }

    // Links: a file path is either in the folder or, with `archive`, inside
    // that archive (the details pane extracts it on click).
    const QList<Link> links = g.links();
    QMap<QString, QSet<QString>> archiveFiles;  // archive -> its file paths, lower case
    for (int i = 0; i < links.size(); ++i) {
        const Link &l = links[i];
        const QString lp = QStringLiteral("links.%1").arg(i);
        if (!l.isFile()) {
            if (!l.archive.isEmpty())
                warn(out, lp + QStringLiteral(".archive"), QStringLiteral("only used when url is a file path"));
            continue;
        }
        if (!opts.checkFiles)
            continue;
        if (l.archive.isEmpty()) {
            if (!QFileInfo::exists(resolvePath(folder, l.url)))
                warn(out, lp + QStringLiteral(".url"),
                     QStringLiteral("%1 does not exist (set archive if it is packed)").arg(resolvePath(folder, l.url)));
            continue;
        }
        const QString a = resolvePath(folder, l.archive);
        if (!isArchiveFileName(a)) {
            warn(out, lp + QStringLiteral(".archive"), QStringLiteral("must be a .zip or .7z archive"));
            continue;
        }
        if (!QFileInfo(a).isFile()) {
            warn(out, lp + QStringLiteral(".archive"), QStringLiteral("%1 not found").arg(a));
            continue;
        }
        const QString key = a + QLatin1Char('\n') + l.encoding;
        if (!archiveFiles.contains(key)) {
            QList<ArchiveEntryInfo> entries;
            QString e;
            QSet<QString> files;
            if (!listArchive(a, l.encoding, &entries, &e))
                warn(out, lp + QStringLiteral(".archive"), QStringLiteral("cannot read %1: %2").arg(a, e));
            for (const ArchiveEntryInfo &x : entries)
                if (x.type == EntryType::File)
                    files.insert(x.path.toLower());
            archiveFiles.insert(key, files);
        }
        const QSet<QString> &files = archiveFiles[key];
        if (!files.isEmpty() && !files.contains(QDir::cleanPath(l.url).toLower()))
            warn(out, lp + QStringLiteral(".url"), QStringLiteral("%1 is not in %2").arg(l.url, l.archive));
    }
    return out;
}

Issues validateGame(const Game &g, const ValidateOptions &opts)
{
    if (g.missing)
        return {{Issue::Error, QString(), QStringLiteral("no trebucket.json in %1").arg(g.folder)}};
    if (!g.loadError.isEmpty())
        return {{Issue::Error, QString(), g.loadError}};
    // g.doc was upgraded as it was read; the file itself may still be old.
    Issues out;
    if (g.fileSchema < currentSchema())
        warn(out, QStringLiteral("schema"), oldSchemaMessage(g.fileSchema));
    return out + validateDocument(g.doc, g.folder, opts);
}

} // namespace tb
