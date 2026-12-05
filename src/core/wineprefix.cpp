// SPDX-License-Identifier: EUPL-1.2
#include "wineprefix.h"
#include "libs.h"
#include "discs.h"
#include "datastore.h"
#include "hash.h"
#include "registry.h"
#include "util.h"
#include "process.h"

#include <QCoreApplication>
#include <QDir>
#include <QFile>
#include <QDirIterator>
#include <QFileInfo>
#include <QJsonArray>
#include <QJsonObject>
#include <QHash>
#include <QMutex>
#include <QProcess>

#include <cerrno>
#include <cstring>
#include <pwd.h>
#include <sys/stat.h>
#include <sys/wait.h>
#include <unistd.h>

namespace tb {

static const char *kMarker = ".trebucket-prefix.json";
static const char *kSnapshotDir = ".trebucket-registry";      // in the prefix, while a session runs
static const char *kUndoFile = ".trebucket-registry-undo.reg";

static QString userName()
{
    if (struct passwd *pw = getpwuid(getuid()))
        return dec(pw->pw_name);
    return qEnvironmentVariable("USER", QStringLiteral("user"));
}

// The Windows user name a wine build runs as: Proton's Wine (Valve's tree,
// also as Gentoo's wine-proton) is always "steamuser" and says "Proton" in
// its --version; other builds use the Unix user name.
static QString wineUserName(const QString &wineBinary)
{
    if (wineBinary.isEmpty())
        return userName();
    static QMutex mutex;
    static QHash<QString, QString> cache;
    const QString key = QFileInfo(wineBinary).canonicalFilePath();
    QMutexLocker lock(&mutex);
    const auto it = cache.constFind(key);
    if (it != cache.constEnd())
        return *it;
    QProcess p;
    p.setProcessChannelMode(QProcess::MergedChannels);
    p.start(wineBinary, {QStringLiteral("--version")});
    bool proton = false;
    if (p.waitForFinished(5000))
        proton = p.readAll().contains("Proton");
    else if (p.state() != QProcess::NotRunning) {
        p.kill();
        p.waitForFinished();
    }
    const QString name = proton ? QStringLiteral("steamuser") : userName();
    if (!key.isEmpty())
        cache.insert(key, name);
    return name;
}

QString wineUserProfile(const QString &prefix, const QString &wineBinary)
{
    return prefix + QStringLiteral("/drive_c/users/") + wineUserName(wineBinary);
}

QString unixToWinePath(const QString &path)
{
    QString p = QDir::cleanPath(path);
    p.replace(QLatin1Char('/'), QLatin1Char('\\'));
    return QStringLiteral("Z:") + p;
}

pid_t runningWineserver(const QString &prefix)
{
    struct stat st;
    if (::stat(enc(prefix).constData(), &st) != 0)
        return 0;
    const QString dir = QStringLiteral(".wine-%1/server-%2-%3")
                            .arg(getuid())
                            .arg(qulonglong(st.st_dev), 0, 16)
                            .arg(qulonglong(st.st_ino), 0, 16);
    static const QStringList names{QStringLiteral("wineserver*")};
    const uid_t me = getuid();
    for (const ProcInfo &p : listProcesses()) {
        if (p.uid != me || !processMatches(p.pid, names))
            continue;
        const QString cwd = QFileInfo(QStringLiteral("/proc/%1/cwd").arg(p.pid)).symLinkTarget();
        if (cwd.endsWith(QLatin1Char('/') + dir))
            return p.pid;
    }
    return 0;
}

QString netNamespaceOf(pid_t pid)
{
    const QString link = pid ? QStringLiteral("/proc/%1/ns/net").arg(pid) : QStringLiteral("/proc/self/ns/net");
    char buf[64];
    const ssize_t n = ::readlink(enc(link).constData(), buf, sizeof(buf) - 1);
    return n > 0 ? QString::fromLatin1(buf, int(n)) : QString();
}

bool isManagedPrefix(const QString &prefix) { return QFileInfo::exists(prefix + QLatin1Char('/') + QLatin1String(kMarker)); }

QString saveDirTarget(const Game &g, const Version &v, const QString &saveDir)
{
    const QString clean = QDir::cleanPath(saveDir);
    if (v.isArchive()) {
        const DataStore ds = DataStore::forVersion(g, v);
        const QString rel = QStringLiteral("wine/") + clean;
        return ds.dirFor(rel).path + QLatin1Char('/') + rel;
    }
    return g.wineSavesDir() + QLatin1Char('/') + clean;
}

static bool okStatus(int st) { return WIFEXITED(st) && WEXITSTATUS(st) == 0; }

QString cdAudioDriver(const QString &arch)
{
    return wineHelper(arch, QStringLiteral("trbcda.dll"));
}

QString wineHelper(const QString &arch, const QString &file)
{
    const QString app = selfDir();
    if (app.isEmpty())
        return QString();
    const QString name = QStringLiteral("/wine/") + arch + QLatin1Char('/') + file;
    // Installed (share/trebucket next to bin/), then the build tree.
    for (const QString &dir : {app + QStringLiteral("/../share/trebucket"), app + QStringLiteral("/..")}) {
        const QString f = QDir::cleanPath(dir + name);
        if (QFileInfo(f).isFile())
            return f;
    }
    return QString();
}

namespace {

std::optional<QByteArray> readSmall(const QString &path, QString *err)
{
    QFile f(path);
    if (!f.open(QIODevice::ReadOnly)) {
        *err = QStringLiteral("cannot read %1: %2").arg(path, f.errorString());
        return std::nullopt;
    }
    return f.read(16 << 20);
}

// Copies trbcda.dll into the prefix where it differs; *detail says which
// builds it has. In a win64 prefix system32 is the 64-bit one.
bool installCdAudio(const WinePrepareContext &ctx, const QString &windows, bool wow, QStringList *warnings,
                    QString *detail)
{
    const QList<QPair<QString, QString>> copies =
        wow ? QList<QPair<QString, QString>>{{QStringLiteral("x86_64"), QStringLiteral("system32")},
                                             {QStringLiteral("i386"), QStringLiteral("syswow64")}}
            : QList<QPair<QString, QString>>{{QStringLiteral("i386"), QStringLiteral("system32")}};
    QStringList parts;
    for (const auto &c : copies) {
        const QString from = cdAudioDriver(c.first);
        if (from.isEmpty()) {
            if (c.first == QLatin1String("i386")) {
                warnings->append(QStringLiteral("the discs' audio tracks are not played: trbcda.dll is not "
                                                "installed (trebucket built with -DTREBUCKET_CDAUDIO=OFF)"));
                return false;
            }
            ctx.log(QStringLiteral("no x86_64 trbcda.dll: 64-bit programs in this prefix get no CD audio"));
            continue;
        }
        QString e;
        const std::optional<QByteArray> data = readSmall(from, &e);
        const QString to = windows + QLatin1Char('/') + c.second + QStringLiteral("/trbcda.dll");
        QString ignored;
        if (!data || (readSmall(to, &ignored).value_or(QByteArray()) != *data && !atomicWrite(to, *data, &e))) {
            warnings->append(QStringLiteral("CD audio driver: %1").arg(e));
            return false;
        }
        parts << c.first;
    }
    *detail = parts.join(QLatin1Char(' '));
    return true;
}

// Makes `driver` winmm's cdaudio driver. winmm reads it from the MCI key,
// Wine's own setup writes MCI32, so both get it; a 32-bit program reads
// them under Wow6432Node.
bool registerCdAudio(const WinePrepareContext &ctx, const QString &prefix, bool wow, const QString &driver,
                     QStringList *warnings)
{
    QByteArray reg = "Windows Registry Editor Version 5.00\r\n";
    for (const char *view : {"", "Wow6432Node\\"}) {
        if (*view && !wow)
            continue;
        for (const char *key : {"MCI", "MCI32"})
            reg += QByteArray("\r\n[HKEY_LOCAL_MACHINE\\Software\\") + view + "Microsoft\\Windows NT\\CurrentVersion\\"
                   + key + "]\r\n\"CDAudio\"=\"" + driver.toLatin1() + "\"\r\n";
    }
    const QString regFile = prefix + QStringLiteral("/.trebucket-cdaudio.reg");
    QString e;
    if (!atomicWrite(regFile, reg, &e)) {
        warnings->append(e);
        return false;
    }
    const int st = ctx.run({ctx.spec->wineBinary, QStringLiteral("regedit"), QStringLiteral("/S"), unixToWinePath(regFile)},
                           {}, &e);
    QFile::remove(regFile);
    if (!e.isEmpty() || !okStatus(st)) {
        warnings->append(QStringLiteral("could not make %1 the CD audio driver: %2")
                             .arg(driver, e.isEmpty() ? QStringLiteral("status %1").arg(st) : e));
        return false;
    }
    ctx.log(QStringLiteral("CD audio driver: %1").arg(driver));
    return true;
}

} // namespace

QString registryCaptureFile(const Game &g, const Version &v)
{
    return (v.isArchive() ? g.dataDir(v) : g.wineSavesDir()) + QStringLiteral("/registry.reg");
}

static QStringList toStringList(const QJsonValue &v)
{
    QStringList out;
    for (const QJsonValue &x : v.toArray())
        out << x.toString();
    return out;
}

RegistryCapture finishRegistryCapture(const QString &prefix)
{
    RegistryCapture r;
    const QString snap = prefix + QLatin1Char('/') + QLatin1String(kSnapshotDir);
    const auto session = readJsonObject(snap + QStringLiteral("/session.json"));
    if (!session)
        return r;
    r.ran = true;
    r.file = session->value(QLatin1String("capture")).toString();
    const RegFilter f = RegFilter::from(session->value(QLatin1String("mode")).toString(),
                                        toStringList(session->value(QLatin1String("keys"))),
                                        toStringList(session->value(QLatin1String("ignore"))));
    QString e;
    const auto before = readWinePrefixRegistry(snap, &e);
    const auto after = before ? readWinePrefixRegistry(prefix, &e) : std::nullopt;
    if (!after) {
        r.error = e;
        return r;
    }
    const RegPatch cap = diffRegistry(*before, *after, f);
    if (cap.isEmpty()) {
        if (QFileInfo::exists(r.file) && !QFile::remove(r.file)) {
            r.error = QStringLiteral("cannot delete %1").arg(r.file);
            return r;
        }
    } else if (!mkpath(QFileInfo(r.file).absolutePath(), &e) || !writeRegFile(r.file, cap, &e)) {
        r.error = e;
        return r;
    }
    // The undo file: everything any capture touched, as the snapshot has it.
    const QString undoFile = prefix + QLatin1Char('/') + QLatin1String(kUndoFile);
    QList<RegPatch> touched{cap};
    if (QFileInfo::exists(undoFile)) {
        auto old = readRegFile(undoFile, &e);
        if (!old) {
            r.error = e;
            return r;
        }
        touched << *old;
    }
    const RegPatch undo = undoPatch(*before, touched);
    if (undo.isEmpty())
        QFile::remove(undoFile);
    else if (!writeRegFile(undoFile, undo, &e)) {
        r.error = e;
        return r;
    }
    removeTree(snap, prefix, nullptr);
    r.keys = cap.keyPaths();
    r.values = cap.valueCount();
    return r;
}

// Snapshot, then this version's capture imported (see wineprefix.h).
static bool startRegistryCapture(const WinePrepareContext &ctx, QString *err)
{
    const Version &v = *ctx.version;
    const LaunchSpec &s = *ctx.spec;
    const QString prefix = s.winePrefix;
    const QString snap = prefix + QLatin1Char('/') + QLatin1String(kSnapshotDir);
    QString e;
    ctx.run({s.wineserver, QStringLiteral("-w")}, {}, &e);  // the registry on disk
    if (QFileInfo::exists(snap) && !removeTree(snap, prefix, err))
        return false;
    if (!mkpath(snap, err))
        return false;
    for (const char *f : {"/user.reg", "/system.reg"})
        if (!copyFileAtomic(prefix + QLatin1String(f), snap + QLatin1String(f), err))
            return false;
    const QString file = registryCaptureFile(*ctx.game, v);
    const QJsonObject session{{QStringLiteral("capture"), file},
                              {QStringLiteral("mode"), v.wine.registryCapture},
                              {QStringLiteral("keys"), QJsonArray::fromStringList(v.wine.registryKeys)},
                              {QStringLiteral("ignore"), QJsonArray::fromStringList(v.wine.registryIgnore)},
                              {QStringLiteral("started"), nowIso()}};
    if (!atomicWrite(snap + QStringLiteral("/session.json"), toJson(session), err))
        return false;
    if (!QFileInfo::exists(file)) {
        ctx.log(QStringLiteral("registry capture (%1): nothing saved yet, %2").arg(v.wine.registryCapture, file));
        return true;
    }
    // A capture that cannot be checked or imported would be saved over with
    // less at the end: stop instead.
    auto cap = readRegFile(file, &e);
    if (!cap) {
        *err = QStringLiteral("registry capture: %1").arg(e);
        return false;
    }
    ctx.status(QStringLiteral("Importing saved registry…"));
    ctx.log(QStringLiteral("importing registry capture %1 (%2 keys, %3 values)")
                .arg(file).arg(cap->keyPaths().size()).arg(cap->valueCount()));
    const int st = ctx.run({s.wineBinary, QStringLiteral("regedit"), QStringLiteral("/S"), unixToWinePath(file)}, {}, &e);
    if (!e.isEmpty() || !okStatus(st)) {
        removeTree(snap, prefix, nullptr);
        *err = QStringLiteral("importing the registry capture %1 failed: %2")
                   .arg(file, e.isEmpty() ? QStringLiteral("status %1").arg(st) : e);
        return false;
    }
    return true;
}

// Replaces links into $HOME (Desktop, Documents, ...) with empty dirs.
static void sandbox(const QString &prefix, const QString &wineBinary, QStringList *changed)
{
    const QString profile = wineUserProfile(prefix, wineBinary);
    const QStringList names{QStringLiteral("Desktop"), QStringLiteral("Documents"), QStringLiteral("My Documents"),
                            QStringLiteral("Downloads"), QStringLiteral("Music"), QStringLiteral("My Music"),
                            QStringLiteral("Pictures"), QStringLiteral("My Pictures"), QStringLiteral("Videos"),
                            QStringLiteral("My Videos"), QStringLiteral("Templates")};
    for (const QString &n : names) {
        const QString p = profile + QLatin1Char('/') + n;
        struct stat st;
        if (lstat(enc(p).constData(), &st) != 0 || !S_ISLNK(st.st_mode))
            continue;
        const QString target = QFileInfo(p).symLinkTarget();
        // Only links that leave the prefix (i.e. into $HOME) are replaced.
        if (isInside(target, prefix))
            continue;
        if (::unlink(enc(p).constData()) == 0 && ::mkdir(enc(p).constData(), 0755) == 0)
            changed->append(n);
    }
}

static QString linkTarget(const QString &p)
{
    char buf[4096];
    const ssize_t n = readlink(enc(p).constData(), buf, sizeof(buf));
    return n > 0 ? QString::fromUtf8(buf, int(n)) : QString();
}

// Moves the content of `from` into `to` (dirs merged, existing files in `to`
// win; conflicting files from `from` are left behind and reported).
static bool mergeInto(const QString &from, const QString &to, QStringList *conflicts, QString *err)
{
    if (!mkpath(to, err))
        return false;
    QDir d(from);
    for (const QFileInfo &fi : d.entryInfoList(QDir::AllEntries | QDir::Hidden | QDir::System | QDir::NoDotAndDotDot)) {
        const QString dst = to + QLatin1Char('/') + fi.fileName();
        if (fi.isDir() && !fi.isSymLink()) {
            QFileInfo dfi(dst);
            if (dfi.exists() && dfi.isDir() && !dfi.isSymLink()) {
                if (!mergeInto(fi.filePath(), dst, conflicts, err))
                    return false;
                QDir().rmdir(fi.filePath());
                continue;
            }
        }
        struct stat st;
        if (lstat(enc(dst).constData(), &st) == 0) {
            conflicts->append(fi.filePath());
            continue;
        }
        if (::rename(enc(fi.filePath()).constData(), enc(dst).constData()) != 0) {
            if (err)
                *err = QStringLiteral("cannot move %1 to %2: %3").arg(fi.filePath(), dst, dec(strerror(errno)));
            return false;
        }
    }
    return true;
}

static bool linkSaveDir(const QString &profileDir, const QString &target, QStringList *warnings, QString *err)
{
    if (!mkpath(target, err))
        return false;
    struct stat st;
    if (lstat(enc(profileDir).constData(), &st) == 0) {
        if (S_ISLNK(st.st_mode)) {
            if (linkTarget(profileDir) == target)
                return true;
            ::unlink(enc(profileDir).constData());
        } else if (S_ISDIR(st.st_mode)) {
            // Saves made before the dir was declared: move them out.
            QStringList conflicts;
            if (!mergeInto(profileDir, target, &conflicts, err))
                return false;
            if (!conflicts.isEmpty() || !QDir().rmdir(profileDir)) {
                const auto bak = moveAside(profileDir, err);
                if (!bak)
                    return false;
                warnings->append(QStringLiteral("%1 had files that conflict with %2; kept in %3")
                                     .arg(profileDir, target, *bak));
            }
        } else {
            const auto bak = moveAside(profileDir, err);
            if (!bak)
                return false;
        }
    }
    if (!mkpath(QFileInfo(profileDir).absolutePath(), err))
        return false;
    if (::symlink(enc(target).constData(), enc(profileDir).constData()) != 0) {
        if (err)
            *err = QStringLiteral("cannot link %1: %2").arg(profileDir, dec(strerror(errno)));
        return false;
    }
    return true;
}

bool prepareWinePrefix(const WinePrepareContext &ctx, QStringList *warnings, QString *err)
{
    const Game &g = *ctx.game;
    const Version &v = *ctx.version;
    const LaunchSpec &s = *ctx.spec;
    const QString prefix = s.winePrefix;
    const QString markerPath = prefix + QLatin1Char('/') + QLatin1String(kMarker);
    const EnvList archEnv{{QStringLiteral("WINEARCH"), v.wine.arch.isEmpty() ? QStringLiteral("win64") : v.wine.arch}};

    if (!QFileInfo(s.wineBinary).isExecutable()) {
        *err = QStringLiteral("wine binary not found: %1").arg(s.wineBinary);
        return false;
    }

    QJsonObject marker;
    const bool exists = QFileInfo::exists(prefix + QStringLiteral("/system.reg"));
    bool managed = isManagedPrefix(prefix);
    if (managed) {
        if (auto m = readJsonObject(markerPath))
            marker = *m;
    }
    if (!exists) {
        if (!mkpath(prefix, err))
            return false;
        ctx.status(QStringLiteral("Creating Wine prefix…"));
        ctx.log(QStringLiteral("creating Wine prefix %1 (%2)").arg(prefix, archEnv.first().second));
        QString e;
        const int st = ctx.run({s.wineBinary, QStringLiteral("wineboot"), QStringLiteral("-i")}, archEnv, &e);
        if (!e.isEmpty() || !okStatus(st)) {
            *err = QStringLiteral("wineboot failed: %1").arg(e.isEmpty() ? QStringLiteral("status %1").arg(st) : e);
            return false;
        }
        ctx.run({s.wineserver, QStringLiteral("-w")}, {}, &e);
        managed = true;
        marker = QJsonObject{{QStringLiteral("created"), nowIso()},
                             {QStringLiteral("arch"), archEnv.first().second},
                             {QStringLiteral("game"), g.folder}};
    }

    if (managed) {
        QStringList changed;
        sandbox(prefix, s.wineBinary, &changed);
        if (!changed.isEmpty())
            ctx.log(QStringLiteral("sandboxed: %1").arg(changed.join(QLatin1String(", "))));
    }

    // Drives: dosdevices links every launch ({root} changes every time).
    QJsonObject driveTypes = marker.value(QLatin1String("driveTypes")).toObject();
    QJsonObject newTypes;
    for (auto it = v.wine.drives.begin(); it != v.wine.drives.end(); ++it) {
        const QString letter = it.key().toLower();
        const QJsonObject d = it.value().toObject();
        const QString path = resolvePath(g.folder, expandPlaceholders(d.value(QLatin1String("path")).toString(), s.ph));
        const QString link = prefix + QStringLiteral("/dosdevices/") + letter + QLatin1Char(':');
        ::unlink(enc(link).constData());
        if (::symlink(enc(path).constData(), enc(link).constData()) != 0) {
            *err = QStringLiteral("cannot map drive %1: to %2: %3").arg(letter, path, dec(strerror(errno)));
            return false;
        }
        if (!QFileInfo::exists(path))
            warnings->append(QStringLiteral("drive %1: points to a missing path %2").arg(letter, path));
        const QString type = d.value(QLatin1String("type")).toString();
        if (!type.isEmpty())
            newTypes.insert(letter, type);
    }
    // Disc drives (discs.h): the inserted disc's files, a cdrom with no
    // device, so Wine takes its label and serial from .windows-label and
    // .windows-serial there.
    const QList<DiscSlot> slots = discSlots(g, v);
    QStringList discLetters;
    for (const auto &drive : discDrives(v)) {
        const QString letter = drive.first;
        const QString path = slots.at(drive.second.first()).files;
        const QString link = prefix + QStringLiteral("/dosdevices/") + letter + QLatin1Char(':');
        ::unlink(enc(link).constData());
        ::unlink(enc(link + QLatin1Char(':')).constData());   // a device: Wine would read that instead
        if (::symlink(enc(path).constData(), enc(link).constData()) != 0) {
            *err = QStringLiteral("cannot map drive %1: to %2: %3").arg(letter, path, dec(strerror(errno)));
            return false;
        }
        newTypes.insert(letter, QStringLiteral("cdrom"));
        discLetters << letter;
    }
    // Letters an earlier launch gave discs that nothing maps now.
    for (const QJsonValue &x : marker.value(QLatin1String("discDrives")).toArray()) {
        const QString letter = x.toString();
        if (letter.size() == 1 && letter.at(0) >= QLatin1Char('a') && letter.at(0) <= QLatin1Char('y')
            && !discLetters.contains(letter) && !v.wine.drives.contains(letter)
            && !v.wine.drives.contains(letter.toUpper()))
            ::unlink(enc(prefix + QStringLiteral("/dosdevices/") + letter + QLatin1Char(':')).constData());
    }
    if (discLetters.isEmpty())
        marker.remove(QStringLiteral("discDrives"));
    else
        marker.insert(QStringLiteral("discDrives"), QJsonArray::fromStringList(discLetters));
    if (newTypes != driveTypes) {
        for (auto it = newTypes.begin(); it != newTypes.end(); ++it) {
            QString e;
            const int st = ctx.run({s.wineBinary, QStringLiteral("reg"), QStringLiteral("add"),
                                    QStringLiteral("HKLM\\Software\\Wine\\Drives"), QStringLiteral("/v"),
                                    it.key() + QLatin1Char(':'), QStringLiteral("/d"), it.value().toString(),
                                    QStringLiteral("/f")},
                                   {}, &e);
            if (!okStatus(st))
                warnings->append(QStringLiteral("could not set the type of drive %1:").arg(it.key()));
        }
        for (auto it = driveTypes.begin(); it != driveTypes.end(); ++it) {
            if (newTypes.contains(it.key()))
                continue;
            QString e;
            ctx.run({s.wineBinary, QStringLiteral("reg"), QStringLiteral("delete"),
                     QStringLiteral("HKLM\\Software\\Wine\\Drives"), QStringLiteral("/v"), it.key() + QLatin1Char(':'),
                     QStringLiteral("/f")},
                    {}, &e);
        }
        marker.insert(QStringLiteral("driveTypes"), newTypes);
        // Wine reads the drive types when a session starts (mountmgr): the
        // one reg started has the old ones, so it has to end first.
        QString e;
        ctx.run({s.wineserver, QStringLiteral("-w")}, {}, &e);
    }

    // CD audio: trebucket's MCI driver reads the tracks off the images
    // (.trebucket-cd in each disc's files). Only in prefixes trebucket made.
    if (managed) {
        const QString windows = prefix + QStringLiteral("/drive_c/windows");
        const bool wow = QFileInfo(windows + QStringLiteral("/syswow64")).isDir();
        const bool had = marker.contains(QLatin1String("cdaudio"));
        if (!discLetters.isEmpty()) {
            // The DLLs are compared every launch (a new trebucket brings a
            // new one); the registry is written once.
            QString detail;
            if (installCdAudio(ctx, windows, wow, warnings, &detail)
                && (had || registerCdAudio(ctx, prefix, wow, QStringLiteral("trbcda.dll"), warnings)))
                marker.insert(QStringLiteral("cdaudio"), detail);
        } else if (had && registerCdAudio(ctx, prefix, wow, QStringLiteral("mcicda.dll"), warnings)) {
            QFile::remove(windows + QStringLiteral("/system32/trbcda.dll"));
            QFile::remove(windows + QStringLiteral("/syswow64/trbcda.dll"));
            marker.remove(QStringLiteral("cdaudio"));
        }
    } else if (!discLetters.isEmpty()) {
        bool audio = false;
        for (const DiscSlot &slot : slots) {
            QString e;
            audio = audio || cdDescriptorHasAudio(readSmall(slot.files + QLatin1Char('/') + QLatin1String(kCdDescriptor), &e)
                                                      .value_or(QByteArray()));
        }
        if (audio)
            warnings->append(QStringLiteral("the discs' audio tracks are not played: trebucket puts its CD audio "
                                            "driver only in Wine prefixes it made"));
    }

    // A capture a session left unfinished (it crashed) is saved now, then
    // what the captures changed is put back.
    const RegistryCapture left = finishRegistryCapture(prefix);
    if (left.ran) {
        if (!left.error.isEmpty()) {
            *err = QStringLiteral("the registry changes of the last session in this prefix could not be saved: %1")
                       .arg(left.error);
            return false;
        }
        ctx.log(QStringLiteral("saved the registry changes of an unfinished session to %1 (%2 keys)")
                    .arg(left.file)
                    .arg(left.keys.size()));
    }
    const QString undoFile = prefix + QLatin1Char('/') + QLatin1String(kUndoFile);
    if (v.wine.capturesRegistry() && QFileInfo::exists(undoFile)) {
        ctx.log(QStringLiteral("putting back what earlier registry captures changed"));
        QString e;
        const int st = ctx.run({s.wineBinary, QStringLiteral("regedit"), QStringLiteral("/S"), unixToWinePath(undoFile)}, {}, &e);
        if (!e.isEmpty() || !okStatus(st)) {
            *err = QStringLiteral("importing %1 failed: %2").arg(undoFile, e.isEmpty() ? QStringLiteral("status %1").arg(st) : e);
            return false;
        }
    }

    // Registry files: import new or changed ones, the libraries' first. The
    // version's own come after any library file imported now, so that what
    // the version sets itself stays set.
    QJsonObject regHashes = marker.value(QLatin1String("registry")).toObject();
    const QStringList libReg = libRegistryFiles(v);
    QStringList regFiles = libReg;
    for (const QString &r : v.wine.registry)
        regFiles << resolvePath(g.folder, r);
    bool libImported = false;
    for (int i = 0; i < regFiles.size(); ++i) {
        const QString &file = regFiles.at(i);
        const bool fromLib = i < libReg.size();
        const QString r = fromLib ? file : v.wine.registry.at(i - libReg.size());
        QString e;
        const QByteArray h = hashFile(file, &e);
        if (h.isEmpty()) {
            warnings->append(QStringLiteral("registry file %1: %2").arg(r, e));
            continue;
        }
        if (regHashes.value(file).toString() == QString::fromLatin1(h) && (fromLib || !libImported))
            continue;
        libImported = libImported || fromLib;
        ctx.status(QStringLiteral("Importing %1…").arg(QFileInfo(file).fileName()));
        ctx.log(QStringLiteral("importing registry file %1").arg(file));
        const int st = ctx.run({s.wineBinary, QStringLiteral("regedit"), QStringLiteral("/S"), unixToWinePath(file)}, {}, &e);
        if (!e.isEmpty() || !okStatus(st)) {
            warnings->append(QStringLiteral("importing %1 failed").arg(r));
            continue;
        }
        regHashes.insert(file, QString::fromLatin1(h));
    }
    marker.insert(QStringLiteral("registry"), regHashes);

    if (v.wine.capturesRegistry() && !startRegistryCapture(ctx, err))
        return false;

    // Save dirs.
    const QString profile = wineUserProfile(prefix, s.wineBinary);
    for (const QString &sd : v.wine.saveDirs) {
        const QString clean = QDir::cleanPath(sd);
        if (clean.isEmpty() || clean.startsWith(QLatin1String("..")) || QDir::isAbsolutePath(clean)) {
            warnings->append(QStringLiteral("saveDir %1 ignored: must be relative to the user profile").arg(sd));
            continue;
        }
        if (!linkSaveDir(profile + QLatin1Char('/') + clean, saveDirTarget(g, v, clean), warnings, err))
            return false;
    }

    if (managed) {
        QString e;
        if (!atomicWrite(markerPath, toJson(marker), &e))
            warnings->append(e);
    }
    return true;
}

bool resetWinePrefix(const QString &prefix, bool managedOnly, QString *err)
{
    if (!QFileInfo::exists(prefix))
        return true;
    if (managedOnly && !isManagedPrefix(prefix)) {
        *err = QStringLiteral("%1 was not created by trebucket; refusing to delete it").arg(prefix);
        return false;
    }
    if (prefix == QDir::homePath() || QDir::cleanPath(prefix) == QStringLiteral("/")) {
        *err = QStringLiteral("refusing to delete %1").arg(prefix);
        return false;
    }
    return removeTree(prefix, QString(), err);
}

} // namespace tb
