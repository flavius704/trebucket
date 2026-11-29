// SPDX-License-Identifier: EUPL-1.2
#include "discs.h"
#include "archive.h"
#include "build.h"
#include "disc.h"
#include "launchspec.h"
#include "manifest.h"
#include "util.h"
#include "wineprefix.h"

#include <QDateTime>
#include <QDir>
#include <QDirIterator>
#include <QFileInfo>
#include <QJsonArray>
#include <QJsonObject>
#include <QProcess>
#include <QSet>
#include <QThread>
#include <QTimeZone>

#include <cerrno>
#include <cstring>
#include <fcntl.h>
#include <sys/file.h>
#include <sys/stat.h>
#include <unistd.h>

namespace tb {

namespace {

constexpr const char *kFolderCache = "disc-cache";
constexpr const char *kStamp = "stamp.json";
// The empty dir a Wine drive with no disc in it points at; no slot is
// called that (theirs keep the image's extension).
constexpr const char *kNoDisc = "no-disc";
// Held while a disc is changed (changeDisc).
constexpr const char *kChangeLock = ".disc-change.lock";
// The version of the .trebucket-cd the files dir holds ("cd" in the
// stamp); files dirs without it are made again.
constexpr int kCdVersion = 1;

// A name for a disc's dir in the cache, from its image's: letters, digits
// and ._- kept, never starting with a dot (the dirs being filled do).
QString slotName(const QString &image)
{
    QString n = QFileInfo(image).fileName();
    for (QChar &c : n)
        if (!(c.isLetterOrNumber() && c.unicode() < 128) && c != QLatin1Char('.') && c != QLatin1Char('-')
            && c != QLatin1Char('_'))
            c = QLatin1Char('_');
    if (n.isEmpty() || n.startsWith(QLatin1Char('.')))
        n.prepend(QLatin1Char('_'));
    return n;
}

// The image's own name inside its archive (its last part).
QString entryName(const DiscRef &d)
{
    const auto p = safeEntryPath(d.image, nullptr);
    return p && !p->isEmpty() ? p->section(QLatin1Char('/'), -1) : QFileInfo(d.image).fileName();
}

// A file beside `image` by name, in any case; empty if there is none.
QString besideAnyCase(const QString &image, const QString &name)
{
    const QDir dir = QFileInfo(image).absoluteDir();
    if (QFileInfo(dir.filePath(name)).isFile())
        return dir.filePath(name);
    for (const QString &n : dir.entryList(QDir::Files | QDir::Hidden))
        if (n.compare(name, Qt::CaseInsensitive) == 0)
            return dir.filePath(n);
    return QString();
}

QJsonArray signatureOf(const QStringList &files, QStringList *missing)
{
    QJsonArray out;
    for (const QString &f : files) {
        struct stat st;
        if (stat(enc(f).constData(), &st) != 0 || !S_ISREG(st.st_mode)) {
            missing->append(f);
            continue;
        }
        const qint64 ms = qint64(st.st_mtim.tv_sec) * 1000 + st.st_mtim.tv_nsec / 1000000;
        out.append(QJsonArray{f, double(st.st_size), double(ms)});
    }
    return out;
}

bool chmodTree(const QString &dir, QString *err)
{
    QDirIterator it(dir, QDir::Files | QDir::Hidden | QDir::System | QDir::NoDotAndDotDot,
                    QDirIterator::Subdirectories);
    while (it.hasNext()) {
        const QString f = it.next();
        struct stat st;
        if (lstat(enc(f).constData(), &st) != 0 || !S_ISREG(st.st_mode))
            continue;
        if (::chmod(enc(f).constData(), 0444) != 0) {
            *err = QStringLiteral("cannot make %1 read-only: %2").arg(f, dec(strerror(errno)));
            return false;
        }
    }
    return true;
}

// A dir being filled, under `slot`: gone if a run before was cut short.
bool freshDir(const QString &dir, const QString &under, QString *err)
{
    if (QFileInfo::exists(dir) && !removeTree(dir, under, err))
        return false;
    return mkpath(dir, err);
}

bool renameDir(const QString &from, const QString &to, QString *err)
{
    if (::rename(enc(from).constData(), enc(to).constData()) != 0) {
        *err = QStringLiteral("cannot move %1 to %2: %3").arg(from, to, dec(strerror(errno)));
        return false;
    }
    return true;
}

} // namespace

QString discCacheRoot(const Game &g, const Version &v)
{
    if (v.isArchive())
        return keptBuildDir(g, v) + QStringLiteral(".discs");
    return g.folder + QLatin1Char('/') + QLatin1String(kFolderCache) + QLatin1Char('/') + v.id;
}

QList<DiscSlot> discSlots(const Game &g, const Version &v)
{
    QList<DiscSlot> out;
    const QString root = discCacheRoot(g, v);
    QSet<QString> taken;
    for (int i = 0; i < v.discs.size(); ++i) {
        const DiscRef &d = v.discs[i];
        DiscSlot s;
        s.index = i;
        s.drive = d.drive;
        s.packed = !d.archive.isEmpty();
        const QString base = slotName(s.packed ? entryName(d) : d.image);
        QString name = base;
        for (int n = 2; taken.contains(name.toLower()); ++n)
            name = base + QLatin1Char('-') + QString::number(n);
        taken.insert(name.toLower());
        s.dir = root + QLatin1Char('/') + name;
        s.files = s.dir + QStringLiteral("/files");
        s.image = s.packed ? s.dir + QStringLiteral("/image/") + entryName(d) : resolvePath(g.folder, d.image);
        out.append(s);
    }
    return out;
}

QList<QPair<QString, QList<int>>> discDrives(const Version &v)
{
    QList<QPair<QString, QList<int>>> out;
    for (int i = 0; i < v.discs.size(); ++i) {
        const DiscRef &d = v.discs[i];
        auto it = std::find_if(out.begin(), out.end(), [&](const auto &p) { return p.first == d.drive; });
        if (it == out.end()) {
            out.append({d.drive, {}});
            it = out.end() - 1;
        }
        if (d.inserted && !it->second.isEmpty() && !v.discs[it->second.first()].inserted)
            it->second.prepend(i);
        else
            it->second.append(i);
    }
    return out;
}

QStringList discSourceFiles(const Game &g, const DiscRef &d)
{
    if (!d.archive.isEmpty())
        return {resolvePath(g.folder, d.archive)};
    const QString image = resolvePath(g.folder, d.image);
    QStringList out{image};
    if (const auto names = discFileNames(image, nullptr))
        for (const QString &n : *names) {
            const QString f = besideAnyCase(image, n);
            if (!f.isEmpty() && !out.contains(f))
                out.append(f);
        }
    return out;
}

bool prepareDiscs(const Game &g, const Version &v, const DiscPrepareContext &ctx, QStringList *warnings,
                  QString *err)
{
    const QString root = discCacheRoot(g, v);
    const QString under = QFileInfo(root).absolutePath();
    const QList<DiscSlot> slots = discSlots(g, v);
    const auto status = [&](const QString &m) {
        if (ctx.status)
            ctx.status(m);
    };
    const auto log = [&](const QString &m) {
        if (ctx.log)
            ctx.log(m);
    };

    // Dirs of discs no longer in the list.
    if (QFileInfo(root).isDir()) {
        QSet<QString> names;
        for (const DiscSlot &s : slots)
            names.insert(QFileInfo(s.dir).fileName());
        for (const QFileInfo &fi : QDir(root).entryInfoList(QDir::Dirs | QDir::Hidden | QDir::NoDotAndDotDot)) {
            if (names.contains(fi.fileName()) || fi.isSymLink() || fi.fileName() == QLatin1String(kNoDisc))
                continue;
            QString e;
            if (!removeTree(fi.filePath(), root, &e))
                warnings->append(QStringLiteral("cannot delete %1 from the disc cache: %2").arg(fi.filePath(), e));
            else
                log(QStringLiteral("disc cache: deleted %1 (no longer a disc of this version)").arg(fi.fileName()));
        }
    }

    if (ctx.files) {
        const QString none = root + QLatin1Char('/') + QLatin1String(kNoDisc);
        if (!mkpath(none, err))
            return false;
        if (::chmod(enc(none).constData(), 0555) != 0) {
            *err = QStringLiteral("cannot make %1 read-only: %2").arg(none, dec(strerror(errno)));
            return false;
        }
    }

    for (const DiscSlot &s : slots) {
        const DiscRef &d = v.discs[s.index];
        const QString what = QStringLiteral("disc %1 (%2)").arg(s.index + 1).arg(QFileInfo(d.image).fileName());
        const bool needFiles = ctx.files;
        if (!s.packed && !needFiles) {
            if (!QFileInfo(s.image).isFile()) {
                *err = QStringLiteral("%1: %2 not found").arg(what, s.image);
                return false;
            }
            continue;
        }

        // What the cache was made from; anything else and it is made again.
        QStringList missing;
        const QJsonObject spec{{QStringLiteral("image"), d.image},
                               {QStringLiteral("archive"), s.packed ? resolvePath(g.folder, d.archive) : QString()},
                               {QStringLiteral("encoding"), s.packed ? d.encoding : QString()}};
        const QJsonArray sources = signatureOf(discSourceFiles(g, d), &missing);
        const QString stampPath = s.dir + QLatin1Char('/') + QLatin1String(kStamp);
        QJsonObject stamp = readJsonObject(stampPath).value_or(QJsonObject());
        const bool haveImage = stamp.value(QLatin1String("image")).toBool() && QFileInfo(s.image).isFile();
        const bool haveFiles = stamp.value(QLatin1String("files")).toBool() && QFileInfo(s.files).isDir();
        if (!missing.isEmpty()) {
            // An offline game plays what the cache holds.
            if (stamp.value(QLatin1String("spec")).toObject() == spec && (!s.packed || haveImage)
                && (!needFiles || haveFiles)) {
                warnings->append(QStringLiteral("%1: %2 cannot be reached; playing the copy in the disc cache")
                                     .arg(what, missing.join(QLatin1String(", "))));
                continue;
            }
            *err = QStringLiteral("%1: %2 not found").arg(what, missing.join(QLatin1String(", ")));
            return false;
        }
        if (stamp.value(QLatin1String("spec")).toObject() != spec
            || stamp.value(QLatin1String("sources")).toArray() != sources) {
            if (QFileInfo::exists(s.dir) && !stamp.isEmpty())
                log(QStringLiteral("disc cache: %1 changed, taking it out again").arg(what));
            if (QFileInfo::exists(s.dir) && !removeTree(s.dir, root, err))
                return false;
            stamp = QJsonObject{{QStringLiteral("spec"), spec}, {QStringLiteral("sources"), sources}};
        }
        // A part deleted by hand is taken out again.
        if (!haveImage)
            stamp.remove(QStringLiteral("image"));
        // The descriptor has absolute paths: a cache that moved writes it again.
        if (!haveFiles || stamp.value(QLatin1String("cd")).toInt() != kCdVersion
            || stamp.value(QLatin1String("cdDir")).toString() != s.dir)
            stamp.remove(QStringLiteral("files"));
        if (!mkpath(s.dir, err))
            return false;
        const auto saveStamp = [&] { return atomicWrite(stampPath, toJson(stamp), err); };

        if (s.packed && !stamp.value(QLatin1String("image")).toBool()) {
            status(QStringLiteral("Taking %1 out of %2…").arg(what, QFileInfo(d.archive).fileName()));
            const QString archive = resolvePath(g.folder, d.archive);
            const auto rel = safeEntryPath(d.image, err);
            if (!rel || rel->isEmpty()) {
                *err = QStringLiteral("%1: '%2' is not a path inside the archive").arg(what, d.image);
                return false;
            }
            const QString tmp = s.dir + QStringLiteral("/.image.tmp");
            if (!freshDir(tmp, s.dir, err))
                return false;
            const QString name = entryName(d);
            const auto take = [&](const QString &entry, const QString &file) {
                if (extractEntry(archive, d.encoding, entry, tmp + QLatin1Char('/') + file, err))
                    return true;
                if (err->isEmpty())
                    *err = QStringLiteral("%1: %2 has no %3").arg(what, QFileInfo(archive).fileName(), entry);
                return false;
            };
            if (!take(*rel, name))
                return false;
            QString why;
            const auto names = discFileNames(tmp + QLatin1Char('/') + name, &why);
            if (!names) {
                *err = QStringLiteral("%1: %2").arg(what, why);
                return false;
            }
            const QString inDir = rel->contains(QLatin1Char('/')) ? rel->section(QLatin1Char('/'), 0, -2)
                                                                   + QLatin1Char('/')
                                                                 : QString();
            for (const QString &n : *names)
                if (n.compare(name, Qt::CaseInsensitive) != 0 && !take(inDir + n, n))
                    return false;
            const QString dest = QFileInfo(s.image).absolutePath();
            if ((QFileInfo::exists(dest) && !removeTree(dest, s.dir, err)) || !chmodTree(tmp, err)
                || !renameDir(tmp, dest, err))
                return false;
            stamp.insert(QStringLiteral("image"), true);
            if (!saveStamp())
                return false;
            log(QStringLiteral("disc cache: took %1 out of %2").arg(what, archive));
        }

        if (needFiles && !stamp.value(QLatin1String("files")).toBool()) {
            status(QStringLiteral("Reading %1…").arg(what));
            const QString tmp = s.dir + QStringLiteral("/.files.tmp");
            if (!freshDir(tmp, s.dir, err))
                return false;
            QString why;
            if (discLayout(s.image, &why)) {
                ExtractOptions o;
                int shown = -1;
                o.progress = [&](qint64 done, qint64 total) {
                    const int pct = total > 0 ? int(done * 100 / total) : 0;
                    if (pct / 10 != shown / 10) {
                        shown = pct;
                        status(QStringLiteral("Reading %1… %2%").arg(what).arg(pct));
                    }
                };
                Manifest m;
                const ExtractResult r = extractArchive(s.image, tmp, o, &m);
                for (const QString &w : r.warnings)
                    warnings->append(QStringLiteral("%1: %2").arg(what, w));
                if (!r.ok) {
                    *err = QStringLiteral("%1: %2").arg(what, r.error);
                    return false;
                }
                // What Windows calls the disc.
                if (const auto vol = discVolume(s.image, &why)) {
                    if (!atomicWrite(tmp + QStringLiteral("/.windows-label"), vol->label.toUtf8(), err)
                        || !atomicWrite(tmp + QStringLiteral("/.windows-serial"),
                                        QByteArray::number(vol->serial, 16).rightJustified(8, '0') + '\n', err))
                        return false;
                } else {
                    warnings->append(QStringLiteral("%1: no label (%2)").arg(what, why));
                }
                log(QStringLiteral("disc cache: %1 files (%2 MB) of %3").arg(r.files).arg(r.bytes >> 20).arg(what));
            } else {
                // An audio CD: an empty drive to Windows, its tracks for the audio driver.
                warnings->append(QStringLiteral("%1 has no files to show (%2)").arg(what, why));
            }
            // The tracks, for the CD audio driver.
            QString tocWhy;
            std::optional<QByteArray> cd;
            if (const auto toc = discToc(s.image, &tocWhy))
                cd = cdDescriptor(*toc, &tocWhy);
            if (cd) {
                if (!atomicWrite(tmp + QLatin1Char('/') + QLatin1String(kCdDescriptor), *cd, err))
                    return false;
            } else {
                warnings->append(QStringLiteral("%1: its audio tracks cannot be played (%2)").arg(what, tocWhy));
            }
            if ((QFileInfo::exists(s.files) && !removeTree(s.files, s.dir, err)) || !chmodTree(tmp, err)
                || !renameDir(tmp, s.files, err))
                return false;
            stamp.insert(QStringLiteral("files"), true);
            stamp.insert(QStringLiteral("cd"), kCdVersion);
            stamp.insert(QStringLiteral("cdDir"), s.dir);
            if (!saveStamp())
                return false;
        }
    }
    return true;
}

std::optional<QByteArray> cdDescriptor(const DiscToc &toc, QString *why)
{
    QByteArray out = "trebucket-cd 1\nleadout " + QByteArray::number(toc.leadout) + '\n';
    for (const DiscTrack &t : toc.tracks) {
        const QByteArray path = t.file.toUtf8();
        if (!t.file.startsWith(QLatin1Char('/')) || path.contains('\n') || path.contains('\r')
            || path.contains('\\')) {
            *why = QStringLiteral("track %1 is in %2, a path the CD audio driver cannot read").arg(t.number).arg(t.file);
            return std::nullopt;
        }
        out += "track " + QByteArray::number(t.number) + (t.audio ? " audio " : " data ")
               + QByteArray::number(t.lba) + ' ' + QByteArray::number(t.sectors) + ' '
               + QByteArray::number(t.sectorSize) + ' ' + QByteArray::number(t.offset) + ' ' + path + '\n';
    }
    return out;
}

bool cdDescriptorHasAudio(const QByteArray &descriptor)
{
    for (const QByteArray &line : descriptor.split('\n'))
        if (line.startsWith("track ") && line.split(' ').value(2) == "audio")
            return true;
    return false;
}

bool dropDiscCache(const Game &g, const Version &v, QString *err)
{
    const QString root = discCacheRoot(g, v);
    const QString parent = QFileInfo(root).absolutePath();
    if (QFileInfo::exists(root) && !removeTree(root, parent, err))
        return false;
    if (!v.isArchive())
        QDir().rmdir(parent);   // disc-cache/, when no other version has one
    return true;
}

// ---- changing discs ---------------------------------------------------------

QString discName(const DiscRef &d)
{
    return d.label.isEmpty() ? QFileInfo(d.image).completeBaseName() : d.label;
}

QJsonObject sessionDiscsInfo(const Game &g, const Version &v, const LaunchSpec *spec)
{
    if (v.discs.isEmpty())
        return {};
    QJsonArray names, files, drives;
    for (const DiscRef &d : v.discs)
        names.append(discName(d));
    for (const DiscSlot &s : discSlots(g, v))
        files.append(s.files);
    for (const auto &d : discDrives(v)) {
        QList<int> sorted = d.second;
        std::sort(sorted.begin(), sorted.end());
        QJsonArray idx;
        for (int i : sorted)
            idx.append(i);
        drives.append(QJsonObject{{QStringLiteral("letter"), d.first}, {QStringLiteral("discs"), idx},
                                  {QStringLiteral("atLaunch"), d.second.first()}});
    }
    QJsonObject o{{QStringLiteral("runner"), v.runner}, {QStringLiteral("names"), names},
                  {QStringLiteral("drives"), drives}};
    if (spec) {
        QJsonObject env;
        for (const auto &e : spec->env)
            env.insert(e.first, e.second);
        o.insert(QStringLiteral("files"), files);
        o.insert(QStringLiteral("noDisc"), discCacheRoot(g, v) + QLatin1Char('/') + QLatin1String(kNoDisc));
        o.insert(QStringLiteral("wine"), QJsonObject{{QStringLiteral("binary"), spec->wineBinary},
                                                     {QStringLiteral("prefix"), spec->winePrefix},
                                                     {QStringLiteral("env"), env}});
    }
    return o;
}

namespace {

QString driveLink(const QJsonObject &info, const QString &letter)
{
    return info.value(QLatin1String("wine")).toObject().value(QLatin1String("prefix")).toString()
           + QStringLiteral("/dosdevices/") + letter + QLatin1Char(':');
}

// Where a drive points, as an index in `files`, -1 for the empty dir,
// kUnknownDisc for anything else.
int insertedIn(const QJsonObject &info, const QString &letter)
{
    const QString target = QFile::symLinkTarget(driveLink(info, letter));
    if (target.isEmpty())
        return kUnknownDisc;
    const QString t = QDir::cleanPath(target);
    if (t == QDir::cleanPath(info.value(QLatin1String("noDisc")).toString()))
        return -1;
    const QJsonArray files = info.value(QLatin1String("files")).toArray();
    for (int i = 0; i < files.size(); ++i)
        if (t == QDir::cleanPath(files.at(i).toString()))
            return i;
    return kUnknownDisc;
}

int runProcess(const QStringList &argv, const QStringList &env, QString *out)
{
    QProcess p;
    p.setProgram(argv.value(0));
    p.setArguments(argv.mid(1));
    p.setEnvironment(env);
    p.setProcessChannelMode(QProcess::MergedChannels);
    p.setStandardInputFile(QProcess::nullDevice());
    p.start();
    if (!p.waitForStarted(10000)) {
        *out = p.errorString();
        return -1;
    }
    if (!p.waitForFinished(60000)) {
        p.kill();
        p.waitForFinished(2000);
        *out = QStringLiteral("it did not finish within a minute");
        return -1;
    }
    *out = QString::fromLocal8Bit(p.readAll()).trimmed();
    return p.exitStatus() == QProcess::NormalExit ? p.exitCode() : -1;
}

} // namespace

std::optional<SessionDiscs> sessionDiscs(const SessionInfo &s)
{
    const QJsonObject &info = s.discs;
    if (info.isEmpty())
        return std::nullopt;
    SessionDiscs out;
    out.runner = info.value(QLatin1String("runner")).toString();
    for (const QJsonValue &n : info.value(QLatin1String("names")).toArray())
        out.names << n.toString();
    out.changeable = info.contains(QLatin1String("wine"));
    for (const QJsonValue &dv : info.value(QLatin1String("drives")).toArray()) {
        const QJsonObject d = dv.toObject();
        SessionDrive drive;
        drive.letter = d.value(QLatin1String("letter")).toString();
        for (const QJsonValue &i : d.value(QLatin1String("discs")).toArray())
            if (i.toInt(-1) >= 0 && i.toInt() < out.names.size())
                drive.discs << i.toInt();
        if (drive.letter.size() != 1 || drive.discs.isEmpty())
            continue;
        const int atLaunch = d.value(QLatin1String("atLaunch")).toInt(-1);
        drive.inserted = out.changeable ? insertedIn(info, drive.letter)
                                        : drive.discs.contains(atLaunch) ? atLaunch : drive.discs.first();
        out.drives << drive;
    }
    if (out.drives.isEmpty())
        return std::nullopt;
    return out;
}

bool changeDisc(const SessionInfo &s, const QString &driveIn, const QString &target, const DiscChangeContext &ctx,
                QString *done, QString *err)
{
    const auto discs = sessionDiscs(s);
    if (!discs) {
        *err = QStringLiteral("%1 has no discs").arg(s.title.isEmpty() ? s.gameId : s.title);
        return false;
    }
    if (!discs->changeable) {
        *err = QStringLiteral("%1 reads the disc images itself; change the disc there").arg(discs->runner);
        return false;
    }
    if (s.state != QLatin1String("running")) {
        *err = QStringLiteral("the game is not running yet (it is %1)").arg(s.state);
        return false;
    }

    // The disc asked for, and its drive.
    int number = -1;
    bool isNumber = false;
    number = target.toInt(&isNumber) - 1;
    if (isNumber && (number < 0 || number >= discs->names.size())) {
        *err = QStringLiteral("there is no disc %1 (the version has %2)").arg(target).arg(discs->names.size());
        return false;
    }
    if (!isNumber && target != QLatin1String("next") && target != QLatin1String("previous")
        && target != QLatin1String("eject")) {
        *err = QStringLiteral("%1: say next, previous, eject or a disc's number").arg(target);
        return false;
    }
    const QString wantDrive = driveIn.toLower();
    const SessionDrive *drive = nullptr;
    for (const SessionDrive &d : discs->drives)
        if (wantDrive.isEmpty() ? (isNumber ? d.discs.contains(number) : true) : d.letter == wantDrive) {
            drive = &d;
            break;
        }
    if (!drive) {
        *err = wantDrive.isEmpty() ? QStringLiteral("disc %1 is in no drive").arg(target)
                                   : QStringLiteral("drive %1: holds none of the discs").arg(wantDrive.toUpper());
        return false;
    }
    if (isNumber && !drive->discs.contains(number)) {
        *err = QStringLiteral("disc %1 (%2) goes in another drive, not %3:")
                   .arg(number + 1).arg(discs->names.at(number), drive->letter.toUpper());
        return false;
    }
    int want = -1;   // what goes in: an index, -1 nothing
    if (isNumber) {
        want = number;
    } else if (target != QLatin1String("eject")) {
        const int at = drive->discs.indexOf(drive->inserted);
        const int n = int(drive->discs.size());
        if (target == QLatin1String("next"))
            want = drive->discs.at(at < 0 ? 0 : (at + 1) % n);
        else
            want = drive->discs.at(at < 0 ? n - 1 : (at + n - 1) % n);
    }
    const QString D = drive->letter.toUpper() + QLatin1Char(':');
    const auto describe = [&](int i) {
        return i < 0 ? QStringLiteral("drive %1 is empty").arg(D)
                     : QStringLiteral("disc %1 (%2) is in drive %3").arg(i + 1).arg(discs->names.at(i), D);
    };
    if (want == drive->inserted) {
        *done = describe(want) + QStringLiteral(" already");
        return true;
    }

    const QJsonObject &info = s.discs;
    const QString noDisc = info.value(QLatin1String("noDisc")).toString();
    const QJsonArray files = info.value(QLatin1String("files")).toArray();
    if (noDisc.isEmpty() || files.size() != discs->names.size()) {
        *err = QStringLiteral("the session's disc list is incomplete");
        return false;
    }

    // One change at a time per version.
    const QString lockPath = QFileInfo(noDisc).absolutePath() + QLatin1Char('/') + QLatin1String(kChangeLock);
    const int lockFd = ::open(enc(lockPath).constData(), O_RDWR | O_CREAT | O_CLOEXEC, 0600);
    if (lockFd < 0) {
        *err = QStringLiteral("cannot open %1: %2").arg(lockPath, dec(strerror(errno)));
        return false;
    }
    struct Closer {
        int fd;
        ~Closer() { ::close(fd); }
    } closer{lockFd};
    if (::flock(lockFd, LOCK_EX | LOCK_NB) != 0) {
        *err = QStringLiteral("a disc is being changed already");
        return false;
    }

    const QJsonObject wine = info.value(QLatin1String("wine")).toObject();
    EnvList envChanges;
    const QJsonObject envObj = wine.value(QLatin1String("env")).toObject();
    for (auto it = envObj.begin(); it != envObj.end(); ++it)
        envChanges.append({it.key(), it.value().toString()});
    envChanges.append({QStringLiteral("WINEPREFIX"), wine.value(QLatin1String("prefix")).toString()});
    envChanges.append({QStringLiteral("WINEDEBUG"), QStringLiteral("-all")});
    const QStringList env = mergedEnvironment(envChanges);
    const QString helper = ctx.helper.isEmpty() ? wineHelper(QStringLiteral("i386"), QStringLiteral("trbdisc.exe"))
                           : QFileInfo(ctx.helper).isFile() ? ctx.helper : QString();
    bool labelKept = false;

    const auto put = [&](const QString &dir) {
        if (!QFileInfo(dir).isDir()) {
            *err = QStringLiteral("%1 is missing (was the disc cache deleted?)").arg(dir);
            return false;
        }
        if (helper.isEmpty()) {
            // Without trbdisc.exe: the link alone. Files follow; the label
            // and serial number Wine read at launch stay.
            const QString link = driveLink(info, drive->letter);
            const QString tmp = link + QStringLiteral(".new");
            ::unlink(enc(tmp).constData());
            if (::symlink(enc(dir).constData(), enc(tmp).constData()) != 0
                || ::rename(enc(tmp).constData(), enc(link).constData()) != 0) {
                *err = QStringLiteral("cannot point %1 at %2: %3").arg(link, dir, dec(strerror(errno)));
                ::unlink(enc(tmp).constData());
                return false;
            }
            labelKept = true;
            return true;
        }
        QString out;
        const QStringList argv{wine.value(QLatin1String("binary")).toString(), helper, drive->letter, dir};
        const int rc = ctx.run ? ctx.run(argv, env, &out) : runProcess(argv, env, &out);
        if (rc != 0) {
            *err = QStringLiteral("Wine did not change the disc in %1%2").arg(D, out.isEmpty() ? QString() : QStringLiteral(": ") + out);
            return false;
        }
        return true;
    };

    if (drive->inserted != -1 && want >= 0) {
        // The tray opens: an empty drive for a moment.
        if (!put(noDisc))
            return false;
        if (ctx.sleep)
            ctx.sleep(ctx.pauseMs);
        else
            QThread::msleep(ulong(qMax(0, ctx.pauseMs)));
    }
    if (!put(want < 0 ? noDisc : files.at(want).toString()))
        return false;
    *done = describe(want);
    if (labelKept && want >= 0)
        *done += QStringLiteral(" (trbdisc.exe is not installed: Wine still reports the volume label of the disc in it at launch)");
    return true;
}

} // namespace tb
