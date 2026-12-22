// SPDX-License-Identifier: EUPL-1.2
// Unit tests for the core library: globs, JSON paths/patches/diffs, schema
// validation and archive extraction safety.

#include "core/profiles.h"
#include "core/archive.h"
#include "core/bps.h"
#include "core/convert.h"
#include "core/rtpatch.h"
#include "core/build.h"
#include "core/datastore.h"
#include "core/game.h"
#include "core/hash.h"
#include "core/inotify.h"
#include "core/glob.h"
#include "core/jsonpath.h"
#include "core/localcopy.h"
#include "core/lock.h"
#include "core/manifest.h"
#include "core/migrate.h"
#include "core/padmerge.h"
#include "core/patch.h"
#include "core/process.h"
#include "core/registry.h"
#include "core/remote.h"
#include "core/savestates.h"
#include "core/settings.h"
#include "core/util.h"
#include "core/validate.h"
#include "core/wineprefix.h"

#include <QDateTime>
#include <QDir>
#include <QDirIterator>
#include <QFile>
#include <QJsonArray>
#include <QJsonDocument>
#include <QRandomGenerator>
#include <QJsonObject>
#include <QProcess>
#include <QStandardPaths>
#include <QScopeGuard>
#include <QTemporaryDir>
#include <QTest>

#include <archive.h>
#include <archive_entry.h>
#include <csignal>
#include <fcntl.h>
#include <sys/stat.h>
#include <sys/wait.h>
#include <unistd.h>

using namespace tb;

namespace {

QJsonValue J(const char *s)
{
    const QJsonDocument d = QJsonDocument::fromJson(QByteArray("[") + s + "]");
    return d.array().at(0);
}

// Writes a ZIP with the given raw entries. libarchive writes names as given
// (no sanitising), which is what a hostile archive does.
struct ZipEntry {
    QByteArray name;
    char type = 'f';            // f file, d dir, l symlink
    QByteArray data;            // file content or link target
    int mode = 0644;
};

enum class Fmt { Zip, SevenZip };

bool writeArchive(const QString &path, const QList<ZipEntry> &entries, Fmt fmt)
{
    struct archive *a = archive_write_new();
    if (fmt == Fmt::SevenZip)
        archive_write_set_format_7zip(a);  // LZMA1, solid: the common 7z layout
    else
        archive_write_set_format_zip(a);
    if (archive_write_open_filename(a, QFile::encodeName(path).constData()) != ARCHIVE_OK) {
        archive_write_free(a);
        return false;
    }
    for (const ZipEntry &z : entries) {
        struct archive_entry *e = archive_entry_new();
        if (fmt == Fmt::SevenZip)
            archive_entry_set_pathname_utf8(e, z.name.constData());  // 7z stores UTF-16
        else
            archive_entry_set_pathname(e, z.name.constData());
        archive_entry_set_perm(e, z.mode);
        if (z.type == 'd') {
            archive_entry_set_filetype(e, AE_IFDIR);
        } else if (z.type == 'l') {
            archive_entry_set_filetype(e, AE_IFLNK);
            archive_entry_set_symlink(e, z.data.constData());
        } else {
            archive_entry_set_filetype(e, AE_IFREG);
            archive_entry_set_size(e, z.data.size());
        }
        archive_write_header(a, e);
        if (z.type == 'f')
            archive_write_data(a, z.data.constData(), size_t(z.data.size()));
        archive_entry_free(e);
    }
    const bool ok = archive_write_close(a) == ARCHIVE_OK;
    archive_write_free(a);
    return ok;
}

bool writeZip(const QString &path, const QList<ZipEntry> &entries)
{
    return writeArchive(path, entries, Fmt::Zip);
}

bool write7z(const QString &path, const QList<ZipEntry> &entries)
{
    return writeArchive(path, entries, Fmt::SevenZip);
}

QStringList treeOf(const QString &root)
{
    QStringList out;
    QDirIterator it(root, QDir::AllEntries | QDir::NoDotAndDotDot | QDir::Hidden | QDir::System, QDirIterator::Subdirectories);
    while (it.hasNext())
        out << QDir(root).relativeFilePath(it.next());
    out.sort();
    return out;
}


void put(const QString &path, const QByteArray &data, bool exec = false)
{
    QDir().mkpath(QFileInfo(path).absolutePath());
    QFile f(path);
    if (!f.open(QIODevice::WriteOnly | QIODevice::Truncate))
        qFatal("cannot write %s", qPrintable(path));
    f.write(data);
    f.close();
    if (exec)
        f.setPermissions(f.permissions() | QFileDevice::ExeOwner);
}

QByteArray get(const QString &path)
{
    QFile f(path);
    return f.open(QIODevice::ReadOnly) ? f.readAll() : QByteArray("<missing>");
}

// Every regular file under `dir` with its bytes and exec bit, for comparing trees.
QMap<QString, QByteArray> filesOf(const QString &dir)
{
    QMap<QString, QByteArray> out;
    QDirIterator it(dir, QDir::Files | QDir::Hidden, QDirIterator::Subdirectories);
    while (it.hasNext()) {
        const QString p = it.next();
        out.insert(QDir(dir).relativeFilePath(p), (QFileInfo(p).isExecutable() ? "x:" : "-:") + get(p));
    }
    return out;
}

void copyTree(const QString &from, const QString &to)
{
    QDirIterator it(from, QDir::Files | QDir::Hidden, QDirIterator::Subdirectories);
    while (it.hasNext()) {
        const QString p = it.next();
        put(to + QLatin1Char('/') + QDir(from).relativeFilePath(p), get(p), QFileInfo(p).isExecutable());
    }
}

QByteArray noise(int n, quint32 seed)
{
    QByteArray b(n, Qt::Uninitialized);
    QRandomGenerator g(seed);
    for (char &c : b)
        c = char(g.bounded(256));
    return b;
}

QByteArray textLines(int n, quint32 seed)
{
    QByteArray b;
    QRandomGenerator g(seed);
    for (int i = 0; i < n; ++i)
        b += "line " + QByteArray::number(g.bounded(40)) + '\n';  // repeats on purpose
    return b;
}

// Builds orig/ and mod/ trees with every kind of change a patch records.
void makeTrees(const QString &root)
{
    const QString o = root + QStringLiteral("/orig/"), m = root + QStringLiteral("/mod/");
    const QByteArray t = textLines(300, 1);
    QByteArray t2 = t;
    t2.replace(40, 12, "changed\nmore\n");
    t2.insert(t2.indexOf("line", 2000), "inserted\n");
    t2.chop(3);  // no newline at the end
    put(o + QStringLiteral("text.txt"), t);
    put(m + QStringLiteral("text.txt"), t2);
    QByteArray bin = noise(70000, 2);
    bin[5] = 0;
    QByteArray bin2 = bin;
    bin2.replace(1000, 20, "PATCHED-BYTES-HERE!!");
    bin2.append(noise(300, 3));
    put(o + QStringLiteral("Data/game.exe"), bin);
    put(m + QStringLiteral("Data/game.exe"), bin2);  // delta
    put(o + QStringLiteral("Data/small.bin"), QByteArray("\0\1\2", 3));
    put(m + QStringLiteral("Data/small.bin"), noise(500, 4));  // literal
    put(o + QStringLiteral("gone.txt"), "bye\n");
    put(o + QStringLiteral("gone.bin"), QByteArray("\0bye", 4));
    put(m + QStringLiteral("new dir/new file.txt"), "hello\nworld\n");
    put(m + QStringLiteral("new.bin"), QByteArray("\0new", 4));
    put(m + QStringLiteral("empty"), QByteArray());
    put(o + QStringLiteral("run.sh"), "#!/bin/sh\n");
    put(m + QStringLiteral("run.sh"), "#!/bin/sh\n", true);  // mode only
    put(o + QStringLiteral("same.txt"), "same\n");
    put(m + QStringLiteral("same.txt"), "same\n");
}

QString gitPath() { return QStandardPaths::findExecutable(QStringLiteral("git")); }

// What `wine regedit /S` does with a patch, for checking captures and undos.
void applyReg(RegTree &t, const RegPatch &p)
{
    for (const QString &d : p.deletedKeys) {
        const QString l = d.toLower();
        for (auto it = t.keys.begin(); it != t.keys.end();)
            it = it.key() == l || it.key().startsWith(l + QLatin1Char('\\')) ? t.keys.erase(it) : std::next(it);
    }
    for (const RegKey &k : p.keys) {
        for (QString a = k.path; a.contains(QLatin1Char('\\'));) {
            a = a.left(a.lastIndexOf(QLatin1Char('\\')));
            t.key(a);
        }
        RegKey &dst = t.key(k.path);
        for (const RegValue &v : k.values)
            if (v.remove)
                dst.values.remove(v.name.toLower());
            else
                dst.values.insert(v.name.toLower(), v);
    }
}

// The keys (and their values) a filter covers, for comparing trees.
QMap<QString, QMap<QString, QPair<quint32, QByteArray>>> covered(const RegTree &t, const RegFilter &f)
{
    QMap<QString, QMap<QString, QPair<quint32, QByteArray>>> out;
    for (auto it = t.keys.cbegin(); it != t.keys.cend(); ++it)
        if (f.matches(it.key())) {
            auto &vals = out[it.key()];
            for (auto v = it->values.cbegin(); v != it->values.cend(); ++v)
                vals.insert(v.key(), {v->type, v->data});
        }
    return out;
}

} // namespace

class TestCore : public QObject {
    Q_OBJECT

private Q_SLOTS:
    // checkPassword runs the hand-written PBKDF2-HMAC-SHA256: RFC 7914 §11
    // vectors and a two-block key from the RFC 6070 inputs.
    // A signal sent right after the spawn waits in a blocked child instead
    // of killing it (the gamepad helper and the kiosk's pause).
    void padMerge()
    {
        using namespace pad;
        PadMerge m;
        const auto one = [](const QList<PadMerge::Change> &c, bool isAxis, int code, double v) {
            return c.size() == 1 && c[0].isAxis == isAxis && c[0].code == code && c[0].value == v;
        };
        // A button stays down until the last pad lets go.
        QVERIFY(one(m.button(1, South, true), false, South, 1));
        QVERIFY(m.button(2, South, true).isEmpty());
        QVERIFY(m.button(1, South, false).isEmpty());
        QVERIFY(one(m.button(2, South, false), false, South, 0));

        // An idle pad's jitter does not touch a stick another pad holds...
        QVERIFY(one(m.axis(1, LeftX, 1.0), true, LeftX, 1.0));
        QVERIFY(m.axis(2, LeftX, 0.02).isEmpty());
        QVERIFY(m.axis(2, LeftY, -0.03).isEmpty());
        // ...the pad pushing further takes both axes of the stick...
        QCOMPARE(m.axis(1, LeftY, 0.5).size(), 1);
        QList<PadMerge::Change> c = m.axis(2, LeftX, -1.0);
        c += m.axis(2, LeftY, -1.0);
        QCOMPARE(c.size(), 2);
        QCOMPARE(c.first().code, int(LeftX));
        QCOMPARE(c.first().value, -1.0);
        // ...and hands it back when it lets go.
        c = m.axis(2, LeftX, 0);
        c += m.axis(2, LeftY, 0);
        QCOMPARE(c.last().value, 0.5);
        // The other stick is on its own.
        QVERIFY(one(m.axis(2, RightY, 0.7), true, RightY, 0.7));

        // A trigger is as far in as the furthest.
        QVERIFY(one(m.axis(1, TriggerL, 0.4), true, TriggerL, 0.4));
        QVERIFY(one(m.axis(2, TriggerL, 0.9), true, TriggerL, 0.9));
        QVERIFY(one(m.axis(2, TriggerL, 0.1), true, TriggerL, 0.4));

        // A pad that leaves takes only its own with it.
        QVERIFY(one(m.button(1, North, true), false, North, 1));
        QVERIFY(one(m.button(2, East, true), false, East, 1));
        c = m.remove(2);
        QCOMPARE(c.size(), 2);
        QVERIFY(one({c[0]}, false, East, 0));
        QVERIFY(one({c[1]}, true, RightY, 0));
        QVERIFY(m.remove(2).isEmpty());
        QVERIFY(m.button(1, North, true).isEmpty());
        // Out of range is nothing.
        QVERIFY(m.button(1, -1, true).isEmpty());
        QVERIFY(m.axis(1, AxisCount, 1).isEmpty());
        QCOMPARE(m.remove(1).size(), 4);   // North, the left stick's two axes, TriggerL

        // At rest: nothing down, sticks and triggers near the middle.
        PadMerge r;
        QVERIFY(r.atRest());
        r.axis(1, LeftX, 0.1);
        r.axis(1, TriggerR, 0.2);
        QVERIFY(r.atRest());
        r.axis(1, LeftY, -0.6);
        QVERIFY(!r.atRest());
        r.axis(1, LeftY, 0);
        r.button(1, Start, true);
        QVERIFY(!r.atRest());
        r.remove(1);
        QVERIFY(r.atRest());
    }

    void codeExecutionGate()
    {
        QTemporaryDir dir;
        const QByteArray had = qgetenv("XDG_CONFIG_HOME");
        const auto restore = qScopeGuard([&] { had.isNull() ? qunsetenv("XDG_CONFIG_HOME") : qputenv("XDG_CONFIG_HOME", had); });
        qputenv("XDG_CONFIG_HOME", dir.filePath(QStringLiteral("xdg")).toUtf8());
        const QString mark = dir.filePath(QStringLiteral("ran"));
        SpawnSpec sp;
        sp.argv = QStringList{QStringLiteral("/bin/sh"), QStringLiteral("-c"), QStringLiteral("touch ") + mark};
        QString err;
        QVERIFY(codeExecutionAllowed());   // no settings at all
        pid_t pid = spawnProcess(sp, &err);
        QVERIFY2(pid > 0, qPrintable(err));
        int st = 0;
        QCOMPARE(waitpid(pid, &st, 0), pid);
        QVERIFY(QFile::exists(mark));
        QVERIFY(QFile::remove(mark));

        QVERIFY(forbidCodeExecution(&err));
        QVERIFY(!codeExecutionAllowed());
        QCOMPARE(spawnProcess(sp, &err), pid_t(-1));
        QVERIFY(err.contains(localSettingsFile()));
        QVERIFY(!QFile::exists(mark));
        QCOMPARE(QFileInfo(localSettingsFile()).permissions() & (QFile::ReadGroup | QFile::ReadOther), QFile::Permissions());
    }

    void spawnBlockedSignals()
    {
        QTemporaryDir dir;
        for (bool block : {false, true}) {
            const QString out = dir.filePath(block ? QStringLiteral("b") : QStringLiteral("n"));
            SpawnSpec sp;
            sp.argv = QStringList{QStringLiteral("/bin/sh"), QStringLiteral("-c"),
                                  QStringLiteral("kill -USR1 $$; echo alive > '%1'").arg(out)};
            if (block)
                sp.blockedSignals = {SIGUSR1};
            QString err;
            const pid_t pid = spawnProcess(sp, &err);
            QVERIFY2(pid > 0, qPrintable(err));
            int st = 0;
            QCOMPARE(waitpid(pid, &st, 0), pid);
            QCOMPARE(QFile::exists(out), block);
            QCOMPARE(WIFSIGNALED(st), !block);
        }
    }

    static QByteArray readFile(const QString &path)
    {
        QFile f(path);
        return f.open(QIODevice::ReadOnly) ? f.readAll() : QByteArray();
    }

    // noNetwork: a namespace with only loopback, up; the same user inside.
    void spawnNoNetwork()
    {
        if (findExecutable(QStringLiteral("bash")).isEmpty())
            QSKIP("no bash for /dev/tcp");
        QTemporaryDir dir;
        const auto f = [&](const char *n) { return dir.filePath(QLatin1String(n)); };
        SpawnSpec sp;
        sp.workingDir = dir.path();
        sp.noNetwork = true;
        sp.argv = QStringList{QStringLiteral("bash"), QStringLiteral("-c"), QStringLiteral(
            "readlink /proc/self/ns/net > ns; id -u > uid; cat /proc/net/dev > dev; cat /proc/net/route > route; "
            "cat /proc/net/ipv6_route > route6 2>/dev/null; "
            "(exec 3<>/dev/tcp/127.0.0.1/1) 2> lo; (exec 3<>/dev/tcp/192.0.2.1/80) 2> far; true")};
        QString err;
        const pid_t pid = spawnProcess(sp, &err);
        if (pid < 0 && err.contains(QLatin1String("namespace failed")))
            QSKIP(qPrintable(err));
        QVERIFY2(pid > 0, qPrintable(err));
        int st = 0;
        QCOMPARE(waitpid(pid, &st, 0), pid);
        QVERIFY(WIFEXITED(st) && WEXITSTATUS(st) == 0);
        QVERIFY(!readFile(f("ns")).trimmed().isEmpty());
        QVERIFY(readFile(f("ns")).trimmed() != netNamespaceOf(0).toUtf8());
        QCOMPARE(readFile(f("uid")).trimmed(), QByteArray::number(getuid()));
        // Besides lo there may be the fallback tunnels of loaded modules
        // (sit0, tunl0, …), which come down and without an address; what
        // counts is that nothing routes anywhere but through lo.
        QStringList ifaces;
        for (const QByteArray &l : readFile(f("dev")).split('\n'))
            if (l.contains(':'))
                ifaces << QString::fromLatin1(l.left(l.indexOf(':')).trimmed());
        QVERIFY(ifaces.contains(QStringLiteral("lo")));
        QCOMPARE(readFile(f("route")).trimmed().count('\n'), 0);   // the header only
        for (const QByteArray &l : readFile(f("route6")).split('\n'))
            if (!l.trimmed().isEmpty())
                QVERIFY2(l.trimmed().endsWith(" lo"), l.constData());
        QVERIFY2(readFile(f("lo")).contains("refused"), readFile(f("lo")).constData());   // loopback is up
        QVERIFY2(readFile(f("far")).contains("unreachable"), readFile(f("far")).constData());
    }

    // A wineserver is found by its server dir (named after the prefix's
    // device and inode), and its network namespace told apart.
    void wineserverOfPrefix()
    {
        QTemporaryDir dir;
        const QString prefix = dir.filePath(QStringLiteral("pfx")), other = dir.filePath(QStringLiteral("other"));
        QVERIFY(QDir().mkpath(prefix) && QDir().mkpath(other));
        struct stat st;
        QCOMPARE(::stat(QFile::encodeName(prefix).constData(), &st), 0);
        const QString server = dir.filePath(QStringLiteral(".wine-%1/server-%2-%3")
                                                .arg(getuid())
                                                .arg(qulonglong(st.st_dev), 0, 16)
                                                .arg(qulonglong(st.st_ino), 0, 16));
        QVERIFY(QDir().mkpath(server));
        const QString fake = dir.filePath(QStringLiteral("wineserver"));
        QVERIFY(QFile::copy(findExecutable(QStringLiteral("sleep")), fake));
        QVERIFY(QFile::setPermissions(fake, QFile::ReadOwner | QFile::ExeOwner));
        QCOMPARE(runningWineserver(prefix), pid_t(0));
        QList<pid_t> pids;
        const auto cleanup = qScopeGuard([&] {
            for (pid_t p : std::as_const(pids)) {
                ::kill(p, SIGKILL);
                waitpid(p, nullptr, 0);
            }
        });
        for (bool cut : {false, true}) {
            SpawnSpec sp;
            sp.argv = QStringList{fake, QStringLiteral("30")};
            sp.workingDir = server;
            sp.noNetwork = cut;
            QString err;
            const pid_t pid = spawnProcess(sp, &err);
            if (pid < 0 && cut && err.contains(QLatin1String("namespace failed")))
                QSKIP(qPrintable(err));
            QVERIFY2(pid > 0, qPrintable(err));
            pids << pid;
            QCOMPARE(runningWineserver(prefix), pid);
            QCOMPARE(runningWineserver(other), pid_t(0));
            QCOMPARE(netNamespaceOf(pid) == netNamespaceOf(0), !cut);
            ::kill(pid, SIGKILL);
            waitpid(pid, nullptr, 0);
            pids.removeAll(pid);
            QCOMPARE(runningWineserver(prefix), pid_t(0));
        }
    }

    void profilePasswords()
    {
        QVERIFY(checkPassword(QStringLiteral("pbkdf2-sha256$1$c2FsdA==$Eg+2z/z4syxD5yJSVsT4N6hlSMkszDVICAWYfLcL4Xs="),
                              QStringLiteral("password")));
        QVERIFY(checkPassword(QStringLiteral("pbkdf2-sha256$2$c2FsdA==$rk0Mla9rRtMtCt/5KPBt0CowP47zwlHf1uLYWpVHTEM="),
                              QStringLiteral("password")));
        QVERIFY(checkPassword(QStringLiteral("pbkdf2-sha256$4096$c2FsdFNBTFRzYWx0U0FMVHNhbHRTQUxUc2FsdFNBTFRzYWx0$"
                                             "NIyJ28vTKy8y2BS4EW6EzysXNH68GAAYHE4qH7jdU+HGNVGMfaxH6Q=="),
                              QStringLiteral("passwordPASSWORDpassword")));
        QVERIFY(!checkPassword(QStringLiteral("pbkdf2-sha256$1$c2FsdA==$Eg+2z/z4syxD5yJSVsT4N6hlSMkszDVICAWYfLcL4Xs="),
                               QStringLiteral("Password")));
        QVERIFY(!checkPassword(QStringLiteral("sha1$1$c2FsdA==$Eg+2"), QStringLiteral("password")));
        QVERIFY(!checkPassword(QString(), QString()));
        const QString h = hashPassword(QStringLiteral("hunter2 ąčę"));
        QVERIFY(h.startsWith(QLatin1String("pbkdf2-sha256$120000$")));
        QVERIFY(h != hashPassword(QStringLiteral("hunter2 ąčę")));   // salted
        QVERIFY(checkPassword(h, QStringLiteral("hunter2 ąčę")));
        QVERIFY(!checkPassword(h, QStringLiteral("hunter2")));
    }

    void profileIdsAndPaths()
    {
        QCOMPARE(profileIdFrom(QStringLiteral("Ada")), QStringLiteral("ada"));
        QCOMPARE(profileIdFrom(QStringLiteral("Grace Hopper")), QStringLiteral("grace-hopper"));
        QCOMPARE(profileIdFrom(QStringLiteral("!!!")), QString());
        QVERIFY(validProfileId(QStringLiteral("ada")));
        QVERIFY(validProfileId(QStringLiteral("2nd_kid")));
        for (const char *bad : {"", "-x", "Ada", "a b", "files", "wine", "registry", "home",
                                "abcdefghijklmnopqrstuvwxyz0123456"})
            QVERIFY2(!validProfileId(QLatin1String(bad)), bad);

        QCOMPARE(withProfile(QStringLiteral("data/main"), QStringLiteral("ada")), QStringLiteral("data/main/ada"));
        QCOMPARE(withProfile(QStringLiteral("data/main/"), QStringLiteral("ada")), QStringLiteral("data/main/ada"));
        QCOMPARE(withProfile(QStringLiteral("data/main"), QString()), QStringLiteral("data/main"));
        QCOMPARE(withProfile(QStringLiteral("saves/{profile}/x"), QStringLiteral("ada")), QStringLiteral("saves/ada/x"));
        QCOMPARE(withProfile(QStringLiteral("saves/{profile}/x"), QString()), QStringLiteral("saves/x"));
        QCOMPARE(withProfile(QStringLiteral("{profile}"), QString()), QStringLiteral("."));
        QCOMPARE(statsFile(QStringLiteral("/g"), QString()), QStringLiteral("/g/stats.json"));
        QCOMPARE(statsFile(QStringLiteral("/g"), QStringLiteral("ada")), QStringLiteral("/g/stats.ada.json"));

        // Unknown keys and the reserved avatar survive a round trip.
        const Profile p = Profile::fromJson(QJsonObject{{QStringLiteral("id"), QStringLiteral("ada")},
                                                        {QStringLiteral("name"), QStringLiteral("Ada")},
                                                        {QStringLiteral("avatar"), QStringLiteral("ada.png")},
                                                        {QStringLiteral("colour"), QStringLiteral("teal")}});
        const QJsonObject o = p.toJson();
        QCOMPARE(o.value(QLatin1String("avatar")).toString(), QStringLiteral("ada.png"));
        QCOMPARE(o.value(QLatin1String("colour")).toString(), QStringLiteral("teal"));
        QCOMPARE(o.value(QLatin1String("admin")).toBool(), false);
    }

    // A user.reg as wineserver writes it: escapes, typed strings, hex
    // continuations, and keys left out because they only hold other keys.
    void wineRegistryFile()
    {
        QTemporaryDir tmp;
        const QString f = tmp.filePath(QStringLiteral("user.reg"));
        put(f, "WINE REGISTRY Version 2\n"
               ";; All keys relative to \\\\User\\\\S-1-5-21-0-0-0-1000\n"
               "\n"
               "#arch=win64\n"
               "\n"
               "[Software\\\\Studio\\\\Caf\\xe9 Game] 1730000000\n"
               "#time=1db2c3d4e5f6a7b\n"
               "@=\"default\"\n"
               "\"Name\"=\"Caf\\xe9 \\\"q\\\" \\\\ tab\\t end\"\n"
               "\"Count\"=dword:0000002a\n"
               "\"Bin\"=hex:01,02,03,\\\n"
               "  04,05\n"
               "\"Path\"=str(2):\"%HOME%\\\\x\"\n"
               "\"Multi\"=hex(7):41,00,00,00,00,00\n"
               "\"Oct\"=\"\\101\\x0042C\\x42C\"\n"
               "\n"
               "[Volatile Environment] 1730000000\n"
               "\"X\"=\"y\"\n");
        RegTree t;
        QString err;
        QVERIFY2(readWineRegistryFile(f, QStringLiteral("HKEY_CURRENT_USER"), t, &err), qPrintable(err));
        const RegKey *k = t.find(QStringLiteral("HKEY_CURRENT_USER\\Software\\Studio\\Café Game"));
        QVERIFY(k);
        QCOMPARE(k->path, QStringLiteral("HKEY_CURRENT_USER\\Software\\Studio\\Café Game"));
        QCOMPARE(k->values.size(), 7);
        QCOMPARE(k->values.value(QString()).data, RegValue::string(QString(), QStringLiteral("default")).data);
        QCOMPARE(k->values.value(QStringLiteral("name")).name, QStringLiteral("Name"));
        QCOMPARE(k->values.value(QStringLiteral("name")).data,
                 RegValue::string(QString(), QStringLiteral("Café \"q\" \\ tab\t end")).data);
        QCOMPARE(k->values.value(QStringLiteral("count")).type, 4u);
        QCOMPARE(k->values.value(QStringLiteral("count")).data, RegValue::dword(QString(), 42).data);
        QCOMPARE(k->values.value(QStringLiteral("bin")).type, 3u);
        QCOMPARE(k->values.value(QStringLiteral("bin")).data, QByteArray("\x01\x02\x03\x04\x05", 5));
        QCOMPARE(k->values.value(QStringLiteral("path")).type, 2u);
        QCOMPARE(k->values.value(QStringLiteral("path")).data,
                 RegValue::string(QString(), QStringLiteral("%HOME%\\x"), 2).data);
        QCOMPARE(k->values.value(QStringLiteral("multi")).type, 7u);
        QCOMPARE(k->values.value(QStringLiteral("multi")).data.size(), 6);
        QCOMPARE(k->values.value(QStringLiteral("oct")).data, RegValue::string(QString(), QStringLiteral("ABC") + QChar(0x42c)).data);
        // The parents exist although the file leaves them out.
        QVERIFY(t.find(QStringLiteral("hkey_current_user\\software\\studio")));
        QVERIFY(t.find(QStringLiteral("HKEY_CURRENT_USER\\Software")));
        QVERIFY(t.find(QStringLiteral("HKEY_CURRENT_USER\\Volatile Environment")));

        put(f, "REGEDIT4\n");
        QVERIFY(!readWineRegistryFile(f, QStringLiteral("HKEY_CURRENT_USER"), t, &err));
        put(f, "WINE REGISTRY Version 2\n[Software] 1\n\"A\"=bogus:1\n");
        QVERIFY(!readWineRegistryFile(f, QStringLiteral("HKEY_CURRENT_USER"), t, &err));
        QVERIFY2(err.contains(QLatin1String("line 3")), qPrintable(err));
    }

    void regFileRoundTrip()
    {
        RegPatch p;
        p.deletedKeys << QStringLiteral("HKEY_CURRENT_USER\\Software\\Old");
        RegKey &k = p.keys[QStringLiteral("hkey_current_user\\software\\studio")];
        k.path = QStringLiteral("HKEY_CURRENT_USER\\Software\\Studio");
        auto add = [&](const RegValue &v) { k.values.insert(v.name.toLower(), v); };
        add(RegValue::string(QString(), QStringLiteral("def")));
        add(RegValue::string(QStringLiteral("Quote \"\\"), QStringLiteral("C:\\Games\\\"x\"")));
        add(RegValue::string(QStringLiteral("Lines"), QStringLiteral("a\nb")));  // control char -> hex(1)
        add(RegValue::string(QStringLiteral("Exp"), QStringLiteral("%WINDIR%"), 2));
        add(RegValue::dword(QStringLiteral("Count"), 0xdeadbeef));
        RegValue bin;
        bin.name = QStringLiteral("Bin");
        bin.type = 3;
        for (int i = 0; i < 100; ++i)
            bin.data += char(i);
        add(bin);
        RegValue gone;
        gone.name = QStringLiteral("Gone");
        gone.remove = true;
        add(gone);
        p.keys[QStringLiteral("hkey_local_machine\\software\\empty")].path = QStringLiteral("HKEY_LOCAL_MACHINE\\Software\\Empty");

        const QString text = regText(p);
        QVERIFY(text.startsWith(QLatin1String("Windows Registry Editor Version 5.00\n")));
        QVERIFY(text.contains(QLatin1String("\"Lines\"=hex(1):")));
        QVERIFY(text.contains(QLatin1String("\"Count\"=dword:deadbeef")));
        QVERIFY(text.contains(QLatin1String("\"Gone\"=-")));
        for (const QString &line : text.split(QLatin1Char('\n')))
            QVERIFY2(line.size() <= 80, qPrintable(line));

        auto check = [&](const RegPatch &q) {
            QCOMPARE(q.deletedKeys, p.deletedKeys);
            QCOMPARE(q.keys.keys(), p.keys.keys());
            for (auto it = p.keys.cbegin(); it != p.keys.cend(); ++it) {
                const RegKey &qk = q.keys.value(it.key());
                QCOMPARE(qk.path, it->path);
                QCOMPARE(qk.values.keys(), it->values.keys());
                for (const RegValue &v : it->values) {
                    const RegValue &w = qk.values.value(v.name.toLower());
                    QCOMPARE(w.name, v.name);
                    QCOMPARE(w.remove, v.remove);
                    if (!v.remove) {
                        QCOMPARE(w.type, v.type);
                        QCOMPARE(w.data, v.data);
                    }
                }
            }
        };
        QString err;
        auto q = parseRegText(text, &err);
        QVERIFY2(q, qPrintable(err));
        check(*q);

        // Files: ASCII while it can be, UTF-16LE with a BOM when not.
        QTemporaryDir tmp;
        const QString f = tmp.filePath(QStringLiteral("r.reg"));
        QVERIFY(writeRegFile(f, p, &err));
        QVERIFY(!get(f).startsWith("\xff\xfe"));
        q = readRegFile(f, &err);
        QVERIFY2(q, qPrintable(err));
        check(*q);
        add(RegValue::string(QStringLiteral("Žodis"), QStringLiteral("ąčę")));
        QVERIFY(writeRegFile(f, p, &err));
        QVERIFY(get(f).startsWith("\xff\xfe"));
        q = readRegFile(f, &err);
        QVERIFY2(q, qPrintable(err));
        check(*q);
    }

    void regFileParse()
    {
        QString err;
        auto p = parseRegText(QStringLiteral("REGEDIT4\r\n\r\n[-HKLM\\Software\\A]\r\n[HKCU\\Software\\B]\r\n"
                                             "\"x\" = dword:00000001\r\n\"y\"=-\r\n\"z\"=hex:01,\\\r\n  02\r\n"
                                             "[HKCR\\.foo]\r\n@=\"Foo\"\r\n"),
                              &err);
        QVERIFY2(p, qPrintable(err));
        QCOMPARE(p->deletedKeys, QStringList{QStringLiteral("HKEY_LOCAL_MACHINE\\Software\\A")});
        const RegKey b = p->keys.value(QStringLiteral("hkey_current_user\\software\\b"));
        QCOMPARE(b.path, QStringLiteral("HKEY_CURRENT_USER\\Software\\B"));
        QCOMPARE(b.values.value(QStringLiteral("x")).data, RegValue::dword(QString(), 1).data);
        QVERIFY(b.values.value(QStringLiteral("y")).remove);
        QCOMPARE(b.values.value(QStringLiteral("z")).data, QByteArray("\x01\x02", 2));
        QVERIFY(p->keys.contains(QStringLiteral("hkey_local_machine\\software\\classes\\.foo")));
        QCOMPARE(p->valueCount(), 4);

        QVERIFY(!parseRegText(QStringLiteral("[HKCU\\X]\n"), &err));
        QVERIFY(!parseRegText(QStringLiteral("REGEDIT4\n\"a\"=\"b\"\n"), &err));
        QVERIFY(err.contains(QLatin1String("outside a key")));
        QVERIFY(!parseRegText(QStringLiteral("REGEDIT4\n[HKU\\X]\n"), &err));
        QVERIFY(err.contains(QLatin1String("root")));
    }

    void regKeyNames()
    {
        QCOMPARE(*normalizeRegKey(QStringLiteral("HKCU\\Software\\Studio\\")),
                 QStringLiteral("hkey_current_user\\software\\studio"));
        QCOMPARE(*normalizeRegKey(QStringLiteral(" hkey_local_machine\\\\Software ")),
                 QStringLiteral("hkey_local_machine\\software"));
        QCOMPARE(*normalizeRegKey(QStringLiteral("HKCR\\.foo")),
                 QStringLiteral("hkey_local_machine\\software\\classes\\.foo"));
        QCOMPARE(*normalizeRegKey(QStringLiteral("HKLM\\System\\CurrentControlSet\\Control")),
                 QStringLiteral("hkey_local_machine\\system\\controlset001\\control"));
        QCOMPARE(*normalizeRegKey(QStringLiteral("HKLM\\System\\CurrentControlSetX")),
                 QStringLiteral("hkey_local_machine\\system\\currentcontrolsetx"));
        QString why;
        QVERIFY(!normalizeRegKey(QStringLiteral("HKU\\.Default"), &why));
        QVERIFY(!why.isEmpty());
        QVERIFY(!normalizeRegKey(QStringLiteral("Software\\Studio")));
    }

    // The local copy of a shared config folder: one-sided changes are copied,
    // play time, deleted.txt and the library merge, anything else conflicts
    // (the share keeps its version); a share that is gone is read from the copy.
    void localCopySync()
    {
        QTemporaryDir tmp;
        QVERIFY(tmp.isValid());
        const QByteArray oldCfg = qgetenv("XDG_CONFIG_HOME"), oldCache = qgetenv("XDG_CACHE_HOME"),
                         oldDir = qgetenv("TREBUCKET_CONFIG_DIR");
        const auto restore = qScopeGuard([&] {
            for (const auto &[k, v] : {std::pair{"XDG_CONFIG_HOME", oldCfg}, std::pair{"XDG_CACHE_HOME", oldCache},
                                       std::pair{"TREBUCKET_CONFIG_DIR", oldDir}})
                v.isNull() ? qunsetenv(k) : qputenv(k, v);
            forgetReachability();
        });
        qputenv("XDG_CONFIG_HOME", tmp.filePath(QStringLiteral("xdg")).toUtf8());
        qputenv("XDG_CACHE_HOME", tmp.filePath(QStringLiteral("cache")).toUtf8());
        qunsetenv("TREBUCKET_CONFIG_DIR");
        forgetReachability();

        const QString share = tmp.filePath(QStringLiteral("share"));
        const QString folder = share + QStringLiteral("/games/g");
        QVERIFY(!localCopyEnabled());
        put(tmp.filePath(QStringLiteral("xdg/trebucket/trebucket.conf")), "[config]\ndir=" + share.toUtf8() + "\n");
        QVERIFY(localCopyEnabled());
        put(share + QStringLiteral("/library.json"), R"({"version":1,"games":["games/g"]})");
        put(folder + QStringLiteral("/trebucket.json"), R"({"schema":1,"id":"g","title":"G","versions":[{"id":"main",
            "runner":"native","executable":"./x","keepBuild":true,"source":{"type":"archive","path":"a.zip"}}]})");
        put(folder + QStringLiteral("/stats.json"),
            R"({"versions":{"main":{"playSeconds":10,"launches":1,"lastPlayed":"2026-01-01T00:00:00"}}})");
        const Game g = Game::load(folder);
        QVERIFY2(g.loadError.isEmpty() && !g.missing && !g.offline, qPrintable(g.loadError));
        const Version v = *g.version(QStringLiteral("main"));
        // A kept build here: only its saves are copied.
        put(keptBuildDir(g, v) + QStringLiteral(".build.json"), R"({"format":1,"complete":true})");
        const QString D = g.dataDirs(v, QString()).first();
        put(D + QStringLiteral("/files/save.dat"), "one");
        put(D + QStringLiteral("/deleted.txt"), "a\nb\n");
        const auto M = [&](const QString &p) { return mirrorPath(folder, p); };

        SyncReport r = LocalCopy::sync(LocalCopy::Scope::Full);
        QVERIFY2(r.errors.isEmpty(), qPrintable(r.errors.join(QLatin1Char('\n'))));
        QVERIFY(r.configOnline);
        QCOMPARE(r.pulled, 5);  // library, trebucket.json, stats, save.dat, deleted.txt
        QCOMPARE(get(M(D + QStringLiteral("/files/save.dat"))), QByteArray("one"));
        QCOMPARE(get(localCopyDir() + QStringLiteral("/config/library.json")), get(share + QStringLiteral("/library.json")));
        QCOMPARE(LocalCopy::sync(LocalCopy::Scope::Full).summary(), QStringLiteral("up to date"));

        // With nothing changed, a sync does not write to the share at all:
        // the disk it is on may be waiting to spin down. Not even a chmod
        // to the mode it has (that is a ctime change, an inode write).
        put(share + QStringLiteral("/gamepad.json"), "{}");
        QCOMPARE(LocalCopy::sync(LocalCopy::Scope::Full).pulled, 1);
        QCOMPARE(QFileInfo(share + QStringLiteral("/gamepad.json")).permissions() & 0x7077,   // owner, group, others
                 QFileDevice::ReadOwner | QFileDevice::WriteOwner);
        const auto changes = [&share] {
            QStringList out;
            QDirIterator it(share, QDir::AllEntries | QDir::Hidden | QDir::System | QDir::NoDotAndDotDot,
                            QDirIterator::Subdirectories);
            for (QString p = share; !p.isEmpty(); p = it.hasNext() ? it.next() : QString()) {
                struct stat st;
                if (::lstat(QFile::encodeName(p).constData(), &st) == 0)
                    out << QStringLiteral("%1 %2.%3").arg(p).arg(st.st_ctim.tv_sec).arg(st.st_ctim.tv_nsec);
            }
            return out;
        };
        const QStringList before = changes();
        QTest::qWait(20);   // past the file system's timestamp granularity
        QCOMPARE(LocalCopy::sync(LocalCopy::Scope::Full).summary(), QStringLiteral("up to date"));
        QCOMPARE(changes(), before);

        // One side each.
        put(D + QStringLiteral("/files/save.dat"), "two!");
        put(M(D + QStringLiteral("/deleted.txt")), "a\nb\nc\n");
        r = LocalCopy::sync(LocalCopy::Scope::Full);
        QCOMPARE(r.pulled, 1);
        QCOMPARE(r.pushed, 1);
        QCOMPARE(get(M(D + QStringLiteral("/files/save.dat"))), QByteArray("two!"));
        QCOMPARE(get(D + QStringLiteral("/deleted.txt")), QByteArray("a\nb\nc\n"));

        // Both sides.
        put(folder + QStringLiteral("/stats.json"),
            R"({"versions":{"main":{"playSeconds":30,"launches":2,"lastPlayed":"2026-02-01T00:00:00"}}})");
        put(M(folder + QStringLiteral("/stats.json")),
            R"({"versions":{"main":{"playSeconds":15,"launches":3,"lastPlayed":"2026-03-01T00:00:00"}}})");
        put(D + QStringLiteral("/deleted.txt"), "a\nc\n");
        put(M(D + QStringLiteral("/deleted.txt")), "a\nb\nc\nd\n");
        put(share + QStringLiteral("/library.json"), R"({"version":1,"games":["games/g","games/h"]})");
        put(localCopyDir() + QStringLiteral("/config/library.json"), R"({"version":1,"games":["games/g","games/i"]})");
        put(D + QStringLiteral("/files/save.dat"), "three");
        put(M(D + QStringLiteral("/files/save.dat")), "local!!");
        r = LocalCopy::sync(LocalCopy::Scope::Full);
        QVERIFY2(r.errors.isEmpty(), qPrintable(r.errors.join(QLatin1Char('\n'))));
        QCOMPARE(r.merged, 3);
        QCOMPARE(r.conflicts.size(), 1);
        const QJsonObject st = QJsonDocument::fromJson(get(folder + QStringLiteral("/stats.json"))).object();
        const QJsonObject mv = st.value(QLatin1String("versions")).toObject().value(QLatin1String("main")).toObject();
        QCOMPARE(mv.value(QLatin1String("playSeconds")).toInt(), 35);
        QCOMPARE(mv.value(QLatin1String("launches")).toInt(), 4);
        QCOMPARE(mv.value(QLatin1String("lastPlayed")).toString(), QStringLiteral("2026-03-01T00:00:00"));
        QCOMPARE(get(M(folder + QStringLiteral("/stats.json"))), get(folder + QStringLiteral("/stats.json")));
        QCOMPARE(get(D + QStringLiteral("/deleted.txt")), QByteArray("a\nc\nd\n"));
        const QJsonArray lib = QJsonDocument::fromJson(get(share + QStringLiteral("/library.json"))).object().value(QLatin1String("games")).toArray();
        QCOMPARE(lib, (QJsonArray{QStringLiteral("games/g"), QStringLiteral("games/h"), QStringLiteral("games/i")}));
        QCOMPARE(get(D + QStringLiteral("/files/save.dat")), QByteArray("three"));
        QCOMPARE(get(M(D + QStringLiteral("/files/save.dat"))), QByteArray("three"));
        const SyncConflict c = r.conflicts.first();
        QCOMPARE(c.file, D + QStringLiteral("/files/save.dat"));
        QVERIFY2(c.copy.startsWith(D + QStringLiteral("/conflicts/")) && c.copy.endsWith(QLatin1String("/files/save.dat")),
                 qPrintable(c.copy));
        QCOMPARE(get(c.copy), QByteArray("local!!"));
        QCOMPARE(c.game, folder);
        QCOMPARE(LocalCopy::sync(LocalCopy::Scope::Full).summary(), QStringLiteral("up to date"));

        // Picking the local version: it goes to the share, the copy goes.
        QCOMPARE(LocalCopy::conflicts().size(), 1);
        QString err;
        QVERIFY(!LocalCopy::resolve(1, true, &err));
        QVERIFY2(LocalCopy::resolve(0, true, &err), qPrintable(err));
        QCOMPARE(get(D + QStringLiteral("/files/save.dat")), QByteArray("local!!"));
        QVERIFY(!QFileInfo::exists(D + QStringLiteral("/conflicts")));
        QVERIFY(LocalCopy::conflicts().isEmpty());
        QCOMPARE(LocalCopy::sync(LocalCopy::Scope::Full).pulled, 1);

        // A file deleted on one side goes on the other.
        QVERIFY(QFile::remove(D + QStringLiteral("/files/save.dat")));
        r = LocalCopy::sync(LocalCopy::Scope::Full);
        QCOMPARE(r.removed, 1);
        QVERIFY(!QFileInfo::exists(M(D + QStringLiteral("/files/save.dat"))));
        QVERIFY(!LocalCopy::hasLocalChanges(folder));
        put(M(D + QStringLiteral("/files/new.dat")), "n");
        QVERIFY(LocalCopy::hasLocalChanges(folder));
        QCOMPARE(LocalCopy::sync(LocalCopy::Scope::Full).pushed, 1);
        QCOMPARE(get(D + QStringLiteral("/files/new.dat")), QByteArray("n"));

        // The share goes away once the sync has begun (the game was loaded):
        // its empty mount point is not a folder whose files were all deleted.
        QVERIFY(QFile::rename(share, share + QStringLiteral(".away")));
        QVERIFY(QDir().mkpath(share));
        r = LocalCopy::syncGame(g);
        QCOMPARE(r.removed, 0);
        QVERIFY(!r.errors.isEmpty());
        QCOMPARE(get(M(D + QStringLiteral("/files/new.dat"))), QByteArray("n"));
        QVERIFY(QFileInfo::exists(M(folder + QStringLiteral("/stats.json"))));
        QVERIFY(QDir(share).removeRecursively());
        QVERIFY(QFile::rename(share + QStringLiteral(".away"), share));
        QCOMPARE(LocalCopy::sync(LocalCopy::Scope::Full).summary(), QStringLiteral("up to date"));

        // The share is gone: the copy is read, and nothing in it is wiped.
        QVERIFY(QFile::rename(share, share + QStringLiteral(".away")));
        forgetReachability();
        QVERIFY(configDirOffline());
        QCOMPARE(configDir(), localCopyDir() + QStringLiteral("/config"));
        const Game off = Game::load(folder);
        QVERIFY(off.offline);
        QCOMPARE(off.title(), QStringLiteral("G"));
        QCOMPARE(off.filePath(), M(folder + QStringLiteral("/trebucket.json")));
        QCOMPARE(off.dataDirs(v, QString()).first(), M(D));
        // An empty mount point is no share either.
        QVERIFY(QDir().mkpath(share));
        forgetReachability();
        QVERIFY(configDirOffline());
        r = LocalCopy::sync(LocalCopy::Scope::Full);
        QVERIFY2(r.errors.isEmpty(), qPrintable(r.errors.join(QLatin1Char('\n'))));
        QVERIFY(!r.configOnline);
        QVERIFY(r.offlineGames.contains(folder));
        QCOMPARE(get(M(D + QStringLiteral("/files/new.dat"))), QByteArray("n"));
        QVERIFY(QDir(share).removeRecursively());
        QVERIFY(QFile::rename(share + QStringLiteral(".away"), share));
        forgetReachability();
        QVERIFY(!configDirOffline());
        QVERIFY(!Game::load(folder).offline);
    }

    void checkpointWatch()
    {
        using TW = TreeWatcher;
        const QStringList saves{QStringLiteral("Saves")};
        QCOMPARE(TW::coverage(saves, QString()), TW::Partial);
        QCOMPARE(TW::coverage(saves, QStringLiteral("Saves")), TW::Full);
        QCOMPARE(TW::coverage(saves, QStringLiteral("saves/slot1")), TW::Full);
        QCOMPARE(TW::coverage(saves, QStringLiteral("Data")), TW::None);
        const QStringList deep{QStringLiteral("users/*/Saved Games"), QStringLiteral("**/config")};
        QCOMPARE(TW::coverage(deep, QStringLiteral("users")), TW::Partial);
        QCOMPARE(TW::coverage(deep, QStringLiteral("users/bob")), TW::Partial);
        QCOMPARE(TW::coverage(deep, QStringLiteral("users/bob/Saved Games/x")), TW::Full);
        QCOMPARE(TW::coverage(deep, QStringLiteral("a/b/config")), TW::Full);
        QCOMPARE(TW::coverage(deep, QStringLiteral("a/b")), TW::Partial);
        QCOMPARE(TW::coverage({QStringLiteral("Saves/**")}, QStringLiteral("Saves")), TW::Full);

        QTemporaryDir tmp;
        const QString root = tmp.path();
        QVERIFY(QDir().mkpath(root + QStringLiteral("/Saves/slot1")));
        QVERIFY(QDir().mkpath(root + QStringLiteral("/Data/maps")));
        TreeWatcher w({}, {QStringLiteral("./Saves/")});
        QVERIFY(w.start(root));
        QCOMPARE(w.watchCount(), 3);  // root (for new folders), Saves, Saves/slot1
        bool overflow = false;
        put(root + QStringLiteral("/Data/maps/m.dat"), "x");
        put(root + QStringLiteral("/top.ini"), "x");
        QVERIFY(!w.process(&overflow));
        put(root + QStringLiteral("/Saves/slot1/s.sav"), "x");
        QVERIFY(w.process(&overflow));
        QVERIFY(QDir().mkpath(root + QStringLiteral("/Other")));
        QVERIFY(!w.process(&overflow));
        QCOMPARE(w.watchCount(), 3);
        QVERIFY(QDir().mkpath(root + QStringLiteral("/Saves/slot2")));
        QVERIFY(w.process(&overflow));
        QCOMPARE(w.watchCount(), 4);
        put(root + QStringLiteral("/Saves/slot2/s.sav"), "x");
        QVERIFY(w.process(&overflow));
        QVERIFY(!overflow);

        ValidateOptions o;
        o.checkFiles = false;
        QJsonObject doc = J("{\"schema\":1,\"id\":\"g\",\"title\":\"G\",\"versions\":[{\"id\":\"main\",\"runner\":\"native\","
                            "\"executable\":\"./x\",\"checkpoints\":true,"
                            "\"checkpointWatch\":[\"Saves\",\"/abs\",\"a/../b\",\"**/cfg\"],"
                            "\"source\":{\"type\":\"layers\",\"layers\":[{\"path\":\"base.7z\"}]}}]}")
                              .toObject();
        QStringList seen;
        for (const Issue &i : validateDocument(doc, root, o))
            seen << QStringLiteral("%1 %2").arg(i.level == Issue::Error ? QLatin1String("E") : QLatin1String("W"), i.path);
        seen.sort();
        QCOMPARE(seen, (QStringList{QStringLiteral("E versions.main.checkpointWatch.1"), QStringLiteral("E versions.main.checkpointWatch.2"),
                                    QStringLiteral("W versions.main.checkpointWatch.3")}));
    }

    void regFilter()
    {
        const RegFilter listed = RegFilter::from(QStringLiteral("listed"),
                                                 {QStringLiteral("HKLM\\Software\\Studio"), QStringLiteral("bogus")},
                                                 {QStringLiteral("HKLM\\Software\\Studio\\Cache")});
        QCOMPARE(listed.mode, RegFilter::Listed);
        QVERIFY(listed.matches(QStringLiteral("hkey_local_machine\\software\\studio")));
        QVERIFY(listed.matches(QStringLiteral("hkey_local_machine\\software\\studio\\game")));
        QVERIFY(listed.matches(QStringLiteral("hkey_local_machine\\software\\wow6432node\\studio\\game")));
        QVERIFY(!listed.matches(QStringLiteral("hkey_local_machine\\software\\studios")));
        QVERIFY(!listed.matches(QStringLiteral("hkey_local_machine\\software\\studio\\cache\\x")));
        QVERIFY(!listed.matches(QStringLiteral("hkey_local_machine\\software\\wow6432node\\studio\\cache")));
        QVERIFY(!listed.matches(QStringLiteral("hkey_current_user\\software\\studio")));

        const RegFilter all = RegFilter::from(QStringLiteral("all"), {}, {QStringLiteral("HKCU\\Software\\Noisy")});
        QVERIFY(all.matches(QStringLiteral("hkey_current_user\\software\\studio")));
        QVERIFY(!all.matches(QStringLiteral("hkey_current_user\\software\\noisy\\x")));
        QVERIFY(!all.matches(QStringLiteral("hkey_current_user\\software\\wine\\direct3d")));
        QVERIFY(!all.matches(QStringLiteral("hkey_local_machine\\software\\wow6432node\\microsoft\\cryptography")));
        QVERIFY(!all.matches(QStringLiteral("hkey_local_machine\\system\\controlset001\\enum\\pci")));
        QVERIFY(!RegFilter::from(QStringLiteral("off"), {QStringLiteral("HKCU")}, {}).matches(
            QStringLiteral("hkey_current_user")));
    }

    // A session: the prefix starts at `base`, the game changes it, the diff
    // is the capture. Next session: undo then capture must give the state the
    // game left, whatever the prefix went through in between.
    void regDiffAndUndo()
    {
        const RegFilter f = RegFilter::from(QStringLiteral("all"), {}, {});
        RegTree base;
        auto set = [](RegTree &t, const QString &key, const RegValue &v) {
            for (QString a = key; a.contains(QLatin1Char('\\'));) {
                a = a.left(a.lastIndexOf(QLatin1Char('\\')));
                t.key(a);
            }
            t.key(key).values.insert(v.name.toLower(), v);
        };
        const QString studio = QStringLiteral("HKEY_CURRENT_USER\\Software\\Studio");
        set(base, studio + QStringLiteral("\\Game"), RegValue::string(QStringLiteral("Lang"), QStringLiteral("en")));
        set(base, studio + QStringLiteral("\\Game"), RegValue::dword(QStringLiteral("Old"), 1));
        set(base, studio + QStringLiteral("\\Removed"), RegValue::dword(QStringLiteral("x"), 1));
        set(base, studio + QStringLiteral("\\Removed\\Sub"), RegValue::dword(QStringLiteral("y"), 2));
        set(base, QStringLiteral("HKEY_CURRENT_USER\\Software\\Wine\\X11"), RegValue::dword(QStringLiteral("n"), 1));

        RegTree played = base;
        set(played, studio + QStringLiteral("\\Game"), RegValue::string(QStringLiteral("Lang"), QStringLiteral("lt")));
        set(played, studio + QStringLiteral("\\Game"), RegValue::dword(QStringLiteral("New"), 7));
        played.keys[studio.toLower() + QStringLiteral("\\game")].values.remove(QStringLiteral("old"));
        set(played, studio + QStringLiteral("\\Game\\Fresh\\Deep"), RegValue::dword(QStringLiteral("z"), 3));
        played.keys.remove(studio.toLower() + QStringLiteral("\\removed"));
        played.keys.remove(studio.toLower() + QStringLiteral("\\removed\\sub"));
        set(played, QStringLiteral("HKEY_CURRENT_USER\\Software\\Wine\\X11"), RegValue::dword(QStringLiteral("n"), 2));

        const RegPatch cap = diffRegistry(base, played, f);
        QCOMPARE(cap.deletedKeys, QStringList{studio + QStringLiteral("\\Removed")});   // topmost only
        QVERIFY(!cap.keys.contains(QStringLiteral("hkey_current_user\\software\\wine\\x11")));   // noise
        const RegKey g = cap.keys.value(studio.toLower() + QStringLiteral("\\game"));
        QCOMPARE(g.values.keys(), (QStringList{QStringLiteral("lang"), QStringLiteral("new"), QStringLiteral("old")}));
        QVERIFY(g.values.value(QStringLiteral("old")).remove);
        QVERIFY(cap.keys.contains(studio.toLower() + QStringLiteral("\\game\\fresh")));
        QVERIFY(cap.keys.contains(studio.toLower() + QStringLiteral("\\game\\fresh\\deep")));
        QVERIFY(diffRegistry(base, base, f).isEmpty());

        // Base + capture = what the game left.
        RegTree t = base;
        applyReg(t, cap);
        QCOMPARE(covered(t, f), covered(played, f));

        // A later session in the same prefix: the old capture was imported,
        // the game played on (another key, Lang back to en), and the build
        // was refreshed meanwhile (something outside the capture changed).
        // Undo of everything both captures touched, then the new capture,
        // must equal base + the new capture's changes.
        RegTree second = played;
        set(second, studio + QStringLiteral("\\Game"), RegValue::string(QStringLiteral("Lang"), QStringLiteral("en")));
        set(second, studio + QStringLiteral("\\Other"), RegValue::dword(QStringLiteral("o"), 1));
        const RegPatch cap2 = diffRegistry(base, second, f);
        const RegPatch undo = undoPatch(base, {cap, cap2});
        RegTree prefix = second;
        applyReg(prefix, undo);
        QCOMPARE(covered(prefix, f), covered(base, f));
        applyReg(prefix, cap2);
        QCOMPARE(covered(prefix, f), covered(second, f));

        // The undo survives a .reg round trip.
        QString err;
        const auto u2 = parseRegText(regText(undo), &err);
        QVERIFY2(u2, qPrintable(err));
        RegTree again = second;
        applyReg(again, *u2);
        QCOMPARE(covered(again, f), covered(base, f));

        // Keys sorting between a key and its subkeys ("Game Two" between
        // "Game" and "Game\\…") must not hide a nested created key.
        RegTree created = base;
        set(created, studio + QStringLiteral("\\New"), RegValue::dword(QStringLiteral("a"), 1));
        set(created, studio + QStringLiteral("\\New Two"), RegValue::dword(QStringLiteral("b"), 1));
        set(created, studio + QStringLiteral("\\New\\Inner"), RegValue::dword(QStringLiteral("c"), 1));
        const RegPatch u3 = undoPatch(base, {diffRegistry(base, created, f)});
        QCOMPARE(u3.deletedKeys,
                 (QStringList{studio + QStringLiteral("\\New"), studio + QStringLiteral("\\New Two")}));
        applyReg(created, u3);
        QCOMPARE(covered(created, f), covered(base, f));
    }

    void glob_data()
    {
        QTest::addColumn<QString>("pattern");
        QTest::addColumn<QString>("path");
        QTest::addColumn<bool>("match");
        QTest::newRow("basename any depth") << "*.log" << "a/b/x.LOG" << true;
        QTest::newRow("basename top") << "*.log" << "x.log" << true;
        QTest::newRow("star no slash") << "a/*.txt" << "a/b/c.txt" << false;
        QTest::newRow("double star") << "a/**/c.txt" << "a/b/d/c.txt" << true;
        QTest::newRow("double star zero dirs") << "a/**/c.txt" << "a/c.txt" << true;
        QTest::newRow("dir itself") << "Save/**" << "Save" << true;
        QTest::newRow("dir content") << "Save/**" << "save/x/y" << true;
        QTest::newRow("question") << "s?v" << "sav" << true;
        QTest::newRow("question no slash") << "a?b" << "a/b" << false;
        QTest::newRow("class") << "[abc].dat" << "B.dat" << true;
        QTest::newRow("negated class") << "[!abc].dat" << "d.dat" << true;
        QTest::newRow("negated class miss") << "[!abc].dat" << "a.dat" << false;
        QTest::newRow("anchored") << "cache/*" << "x/cache/y" << false;
    }
    void glob()
    {
        QFETCH(QString, pattern);
        QFETCH(QString, path);
        QFETCH(bool, match);
        QCOMPARE(globMatch(pattern, path), match);
    }
    void globErrors()
    {
        QVERIFY(globError(QStringLiteral("*.log")).isEmpty());
        QVERIFY(!globError(QStringLiteral("[abc")).isEmpty());
        // A class may hold a '['.
        QVERIFY(globError(QStringLiteral("a[[]b")).isEmpty());
        QVERIFY(globMatch(QStringLiteral("a[[]b"), QStringLiteral("a[b")));
        QVERIFY(globError(QStringLiteral("[]a]")).isEmpty());
        QVERIFY(!globError(QStringLiteral("a[[")).isEmpty());
    }

    // What cannot be read is an error, not a deletion: the saves in it stay.
    // The archive takes the folder's place: it must not lack a file silently.
    void packUnreadable()
    {
        if (::geteuid() == 0)
            QSKIP("root reads everything");
        QTemporaryDir d;
        const QString root = d.filePath(QStringLiteral("game")), zip = d.filePath(QStringLiteral("game.zip"));
        put(root + QStringLiteral("/a.txt"), "a");
        put(root + QStringLiteral("/data/b.txt"), "b");
        put(root + QStringLiteral("/logs/c.txt"), "c");
        const PackJob job{root, zip, {root + QStringLiteral("/logs")}, PackLevel::Fast};
        const QByteArray data = QFile::encodeName(root + QStringLiteral("/data"));
        QCOMPARE(::chmod(data.constData(), 0), 0);
        const ConvertResult bad = packFolder(job);
        QCOMPARE(::chmod(data.constData(), 0755), 0);
        QVERIFY(!bad.ok);
        QVERIFY2(bad.error.contains(QStringLiteral("/data")), qPrintable(bad.error));
        QCOMPARE(QDir(d.path()).entryList(QDir::Files), QStringList());
        const ConvertResult good = packFolder(job);
        QVERIFY2(good.ok, qPrintable(good.error));
        QCOMPARE(good.files, 2);
    }

    void diffUnreadable()
    {
        if (::geteuid() == 0)
            QSKIP("root reads everything");
        QTemporaryDir d;
        const QString root = d.filePath(QStringLiteral("work")), store = d.filePath(QStringLiteral("data"));
        const QStringList files{QStringLiteral("gone.dat"), QStringLiteral("keep.dat"), QStringLiteral("saves/a.dat"),
                                QStringLiteral("saves/deep/b.dat"), QStringLiteral("saves2/c.dat")};
        Manifest m;
        for (const QString &f : files) {
            put(root + QLatin1Char('/') + f, f.toUtf8());
            put(store + QStringLiteral("/files/") + f, f.toUtf8());
        }
        for (const QString &f : files + QStringList{QStringLiteral("saves"), QStringLiteral("saves/deep"), QStringLiteral("saves2")})
            m.current.insert(f, *scanPath(root + QLatin1Char('/') + f, true));
        QVERIFY(diffTree(root, m, {}).changes.isEmpty());

        QVERIFY(QFile::remove(root + QStringLiteral("/gone.dat")));
        const QByteArray saves = QFile::encodeName(root + QStringLiteral("/saves"));
        QCOMPARE(::chmod(saves.constData(), 0), 0);
        const auto readable = qScopeGuard([&] { ::chmod(saves.constData(), 0755); });
        const DiffResult diff = diffTree(root, m, {});
        QCOMPARE(diff.errors.size(), 1);
        QCOMPARE(diff.changes.size(), 1);
        QCOMPARE(diff.changes.first().path, QStringLiteral("gone.dat"));
        DataStore(store, {}, {}).save(root, diff, m);
        QVERIFY(!QFileInfo::exists(store + QStringLiteral("/files/gone.dat")));
        QCOMPARE(get(store + QStringLiteral("/files/saves/a.dat")), QByteArray("saves/a.dat"));
        QVERIFY(m.current.contains(QStringLiteral("saves/deep/b.dat")));

        // The work dir itself is gone.
        const DiffResult none = diffTree(d.filePath(QStringLiteral("nowhere")), m, {});
        QCOMPARE(none.errors.size(), 1);
        QVERIFY(none.changes.isEmpty());
    }

    // deleted.txt: every name comes back as it was, and only names inside the
    // work dir are deleted.
    void deletedNames()
    {
        QTemporaryDir d;
        const QString data = d.filePath(QStringLiteral("data")), root = d.filePath(QStringLiteral("work"));
        const QStringList names{QStringLiteral(" lead.txt"), QStringLiteral("#notes.txt"), QStringLiteral("a/#b"),
                                QStringLiteral("foo..bar")};
        QString err;
        QVERIFY2(DataStore::writeDeleted(data, names, &err), qPrintable(err));
        QCOMPARE(DataStore::readDeleted(data), names);
        for (const QString &n : names)
            put(root + QLatin1Char('/') + n, "x");
        put(root + QStringLiteral("/kept"), "x");
        put(d.filePath(QStringLiteral("outside")), "x");
        // Written by hand: a comment, the work dir itself, a path out of it.
        put(DataStore::deletedFile(data), get(DataStore::deletedFile(data)) + "# comment\n./\n.\n../outside\na/../../outside\n");
        Manifest m;
        QVERIFY2(DataStore(data, {}, {}).apply(root, m, nullptr, &err), qPrintable(err));
        for (const QString &n : names)
            QVERIFY2(!QFileInfo::exists(root + QLatin1Char('/') + n), qPrintable(n));
        QVERIFY(QFileInfo::exists(root + QStringLiteral("/kept")));
        QVERIFY(QFileInfo::exists(d.filePath(QStringLiteral("outside"))));
    }

    // Half a list of the saves would read as deletions on the other side.
    void remoteDataUnreadable()
    {
        if (::geteuid() == 0)
            QSKIP("root reads everything");
        QTemporaryDir d;
        const QString a = d.filePath(QStringLiteral("a"));
        put(a + QStringLiteral("/files/one"), "1");
        put(a + QStringLiteral("/files/sub/two"), "2");
        QString err;
        const auto all = remoteDataFiles({a, d.filePath(QStringLiteral("none"))}, &err);
        QVERIFY2(all, qPrintable(err));
        QCOMPARE(all->size(), 2);
        for (const char *what : {"/files/sub", "/files/sub/two"}) {
            const QByteArray p = QFile::encodeName(a) + what;
            struct stat st;
            QCOMPARE(::stat(p.constData(), &st), 0);
            QCOMPARE(::chmod(p.constData(), 0), 0);
            // Not the hash remembered from the first listing.
            struct timespec times[2] = {{1000, 0}, {1000, 0}};
            ::utimensat(AT_FDCWD, p.constData(), times, 0);
            err.clear();
            const auto part = remoteDataFiles({a}, &err);
            ::chmod(p.constData(), st.st_mode & 07777);
            QVERIFY(!part);
            QVERIFY2(err.contains(QLatin1String("cannot read")), qPrintable(err));
        }
    }

    // A running program whose file was replaced finds the new one.
    void selfAfterUpgrade()
    {
        QTemporaryDir d;
        const QString bin = d.filePath(QStringLiteral("prog"));
        QVERIFY(QFile::copy(QStringLiteral("/proc/self/exe"), bin));
        QVERIFY(QFile::setPermissions(bin, QFileDevice::ReadOwner | QFileDevice::WriteOwner | QFileDevice::ExeOwner));
        QProcess p;
        QProcessEnvironment env = QProcessEnvironment::systemEnvironment();
        env.insert(QStringLiteral("TB_TEST_PRINT_SELF"), QStringLiteral("1"));
        p.setProcessEnvironment(env);
        p.start(bin, {});
        QVERIFY(p.waitForStarted());
        QVERIFY(p.waitForReadyRead(30000));
        QCOMPARE(p.readLine().trimmed(), bin.toUtf8());
        QVERIFY(QFile::copy(bin, bin + QStringLiteral(".new")));
        QCOMPARE(::rename(QFile::encodeName(bin + QStringLiteral(".new")).constData(), QFile::encodeName(bin).constData()), 0);
        p.write("\n");
        QVERIFY(p.waitForFinished(30000));
        QCOMPARE(p.readAllStandardOutput().trimmed(), bin.toUtf8());
    }

    void jsonPath()
    {
        QJsonObject doc = J(R"({"versions":[{"id":"en","wine":{"arch":"win64"}},{"id":"de"}],"links":[]})").toObject();
        QCOMPARE(jsonGet(doc, QStringLiteral("versions.en.wine.arch"))->toString(), QStringLiteral("win64"));
        QCOMPARE(jsonGet(doc, QStringLiteral("versions.1.id"))->toString(), QStringLiteral("de"));
        QVERIFY(!jsonGet(doc, QStringLiteral("versions.fr")));
        QString err;
        QVERIFY(jsonSet(doc, QStringLiteral("versions.de.wine.prefix"), QStringLiteral("game"), &err));
        QCOMPARE(jsonGet(doc, QStringLiteral("versions.de.wine.prefix"))->toString(), QStringLiteral("game"));
        QVERIFY(jsonSet(doc, QStringLiteral("links.+"), J(R"({"url":"x"})"), &err));
        QCOMPARE(doc.value(QLatin1String("links")).toArray().size(), 1);
        QVERIFY(jsonSet(doc, QStringLiteral("versions.en.wine"), QJsonValue(), &err, true));
        QVERIFY(!doc.value(QLatin1String("versions")).toArray().at(0).toObject().contains(QLatin1String("wine")));

        // Ids with dots in them, as "en-1.1"
        doc = J(R"({"versions":[{"id":"en-1.1","source":{"layers":[{"path":"a"}]}},{"id":"en-1.10"}]})").toObject();
        QCOMPARE(jsonGet(doc, QStringLiteral("versions.en-1.1.source.layers.0.path"))->toString(), QStringLiteral("a"));
        QCOMPARE(jsonGet(doc, QStringLiteral("versions.en-1.10.id"))->toString(), QStringLiteral("en-1.10"));
        QVERIFY(jsonSet(doc, QStringLiteral("versions.en-1.1.source.layers.0.sha256"), QStringLiteral("x"), &err));
        QCOMPARE(jsonGet(doc, QStringLiteral("versions.0.source.layers.0.sha256"))->toString(), QStringLiteral("x"));
        QVERIFY(jsonSet(doc, QStringLiteral("versions.en-1.10.label"), QStringLiteral("y"), &err));
        QCOMPARE(jsonGet(doc, QStringLiteral("versions.1.label"))->toString(), QStringLiteral("y"));
        QVERIFY(jsonSet(doc, QStringLiteral("versions.en-1.1"), QJsonValue(), &err, true));
        QCOMPARE(doc.value(QLatin1String("versions")).toArray().size(), 1);
        QVERIFY(!jsonGet(doc, QStringLiteral("versions.en-1.2.id")));

        // Ids that are all digits or look like version numbers: an id wins
        // over an index, and the longest dotted id over a shorter one.
        doc = J(R"({"versions":[{"id":"1.0"},{"id":"1.1"},{"id":"1"},{"id":"1.3"},{"id":"0"}]})").toObject();
        QCOMPARE(jsonGet(doc, QStringLiteral("versions.1.3.id"))->toString(), QStringLiteral("1.3"));
        QCOMPARE(jsonGet(doc, QStringLiteral("versions.1.0.id"))->toString(), QStringLiteral("1.0"));
        QCOMPARE(jsonGet(doc, QStringLiteral("versions.1.id"))->toString(), QStringLiteral("1"));
        QCOMPARE(jsonGet(doc, QStringLiteral("versions.0.id"))->toString(), QStringLiteral("0"));
        QCOMPARE(jsonGet(doc, QStringLiteral("versions.4.id"))->toString(), QStringLiteral("0"));   // no such id: an index
        QVERIFY(jsonSet(doc, QStringLiteral("versions.1.3.source.sha256"), QStringLiteral("x"), &err));
        const QJsonArray vs = doc.value(QLatin1String("versions")).toArray();
        QCOMPARE(vs.at(3).toObject().value(QLatin1String("source")).toObject().value(QLatin1String("sha256")).toString(),
                 QStringLiteral("x"));
        QCOMPARE(vs.at(1).toObject().keys(), QStringList{QStringLiteral("id")});
        QCOMPARE(vs.at(2).toObject().keys(), QStringList{QStringLiteral("id")});
    }

    void cliValue()
    {
        QCOMPARE(parseCliValue(QStringLiteral("1994")), QJsonValue(1994));
        QCOMPARE(parseCliValue(QStringLiteral("true")), QJsonValue(true));
        QCOMPARE(parseCliValue(QStringLiteral("My Game")), QJsonValue(QStringLiteral("My Game")));
        QCOMPARE(parseCliValue(QStringLiteral("\"1994\"")), QJsonValue(QStringLiteral("1994")));
        QVERIFY(parseCliValue(QStringLiteral("[\"a\"]")).isArray());
    }

    // RFC 7396 appendix A
    void mergePatch_data()
    {
        QTest::addColumn<QString>("target");
        QTest::addColumn<QString>("patch");
        QTest::addColumn<QString>("result");
        QTest::newRow("1") << R"({"a":"b"})" << R"({"a":"c"})" << R"({"a":"c"})";
        QTest::newRow("2") << R"({"a":"b"})" << R"({"b":"c"})" << R"({"a":"b","b":"c"})";
        QTest::newRow("3") << R"({"a":"b"})" << R"({"a":null})" << R"({})";
        QTest::newRow("4") << R"({"a":"b","b":"c"})" << R"({"a":null})" << R"({"b":"c"})";
        QTest::newRow("5") << R"({"a":["b"]})" << R"({"a":"c"})" << R"({"a":"c"})";
        QTest::newRow("6") << R"({"a":"c"})" << R"({"a":["b"]})" << R"({"a":["b"]})";
        QTest::newRow("7") << R"({"a":{"b":"c"}})" << R"({"a":{"b":"d","c":null}})" << R"({"a":{"b":"d"}})";
        QTest::newRow("8") << R"({"a":[{"b":"c"}]})" << R"({"a":[1]})" << R"({"a":[1]})";
        QTest::newRow("9") << R"(["a","b"])" << R"(["c","d"])" << R"(["c","d"])";
        QTest::newRow("10") << R"({"a":"b"})" << R"(["c"])" << R"(["c"])";
        QTest::newRow("11") << R"({"a":"foo"})" << R"(null)" << R"(null)";
        QTest::newRow("12") << R"({"a":"foo"})" << R"("bar")" << R"("bar")";
        QTest::newRow("13") << R"({"e":null})" << R"({"a":1})" << R"({"e":null,"a":1})";
        QTest::newRow("14") << R"([1,2])" << R"({"a":"b","c":null})" << R"({"a":"b"})";
        QTest::newRow("15") << R"({})" << R"({"a":{"bb":{"ccc":null}}})" << R"({"a":{"bb":{}}})";
    }
    void mergePatch()
    {
        QFETCH(QString, target);
        QFETCH(QString, patch);
        QFETCH(QString, result);
        QCOMPARE(tb::mergePatch(J(target.toUtf8().constData()), J(patch.toUtf8().constData())), J(result.toUtf8().constData()));
    }

    void diff()
    {
        const QJsonArray d = jsonDiff(J(R"({"a":1,"b":{"c":2},"x":[1]})"), J(R"({"a":2,"b":{},"y":true,"x":[1]})"));
        QStringList paths;
        for (const QJsonValue &c : d)
            paths << c.toObject().value(QLatin1String("path")).toString();
        paths.sort();
        QCOMPARE(paths, (QStringList{QStringLiteral("a"), QStringLiteral("b.c"), QStringLiteral("y")}));
        for (const QJsonValue &c : d) {
            const QJsonObject o = c.toObject();
            if (o.value(QLatin1String("path")) == QLatin1String("b.c")) {
                QVERIFY(o.contains(QLatin1String("old")));
                QVERIFY(!o.contains(QLatin1String("new")));
            }
        }
        QVERIFY(jsonDiff(J(R"({"a":[1,2]})"), J(R"({"a":[1,2]})")).isEmpty());
    }

    void schema()
    {
        QTemporaryDir dir;
        ValidateOptions o;
        o.checkFiles = false;
        const QJsonObject good = J(R"({"schema":1,"id":"mygame","title":"My Game","versions":[{"id":"main","runner":"native","executable":"./x","source":{"type":"folder","path":"."}}]})").toObject();
        QVERIFY2(!hasErrors(validateDocument(good, dir.path(), o)), "valid document rejected");

        QJsonObject bad = good;
        bad.insert(QStringLiteral("sortTitle"), QStringLiteral("x"));  // additionalProperties: false
        QVERIFY(hasErrors(validateDocument(bad, dir.path(), o)));

        bad = good;
        bad.insert(QStringLiteral("year"), QStringLiteral("1994"));
        QVERIFY(hasErrors(validateDocument(bad, dir.path(), o)));

        bad = good;
        bad.insert(QStringLiteral("defaultVersion"), QStringLiteral("nope"));
        QVERIFY(hasErrors(validateDocument(bad, dir.path(), o)));

        bad = good;
        bad.insert(QStringLiteral("id"), QStringLiteral("Not A Slug!"));
        QVERIFY(hasErrors(validateDocument(bad, dir.path(), o)));

        o.otherIds = {QStringLiteral("mygame")};
        QVERIFY(hasErrors(validateDocument(good, dir.path(), o)));  // duplicate id
    }

    // Older files are upgraded step by step as they are read; newer ones are
    // refused. A fake schema 2 renames a key.
    void migrate()
    {
        QTemporaryDir dir;
        const QByteArray v1 = R"({"schema":1,"id":"g","title":"G","oldKey":"x","versions":[{"id":"main","runner":"native","executable":"./x","source":{"type":"folder","path":"."}}]})";
        setMigrationsForTest({{1, QStringLiteral("rename oldKey to sortTitle2"),
                               [](QJsonObject &d, QStringList *notes) {
                                   d.insert(QStringLiteral("sortTitle2"), d.take(QLatin1String("oldKey")));
                                   notes->append(QStringLiteral("oldKey renamed"));
                               }}},
                             2);
        QJsonObject doc = J(v1.constData()).toObject();
        QString err;
        auto r = migrateDocument(doc, &err);
        QVERIFY2(r, qPrintable(err));
        QCOMPARE(r->from, 1);
        QCOMPARE(r->to, 2);
        QCOMPARE(r->notes.size(), 2);
        QCOMPARE(doc.value(QLatin1String("schema")).toInt(), 2);
        QCOMPARE(doc.value(QLatin1String("sortTitle2")).toString(), QStringLiteral("x"));
        QVERIFY(!doc.contains(QLatin1String("oldKey")));

        // Missing key: 0 -> 1 -> 2.
        doc = J(v1.constData()).toObject();
        doc.remove(QStringLiteral("schema"));
        r = migrateDocument(doc, &err);
        QVERIFY(r);
        QCOMPARE(r->from, 0);
        QCOMPARE(doc.value(QLatin1String("schema")).toInt(), 2);

        // Game::load upgrades in memory; validateGame still flags the file.
        put(dir.path() + QStringLiteral("/trebucket.json"), v1);
        Game g = Game::load(dir.path());
        QVERIFY(g.loadError.isEmpty());
        QCOMPARE(g.fileSchema, 1);
        QCOMPARE(g.doc.value(QLatin1String("schema")).toInt(), 2);
        QVERIFY(get(dir.path() + QStringLiteral("/trebucket.json")).contains("oldKey"));  // not written
        bool flagged = false;
        for (const Issue &i : validateGame(g))
            flagged = flagged || (i.path == QLatin1String("schema") && i.level == Issue::Warning && i.message.contains(QLatin1String("migrate")));
        QVERIFY(flagged);
        resetMigrationsForTest();

        // Newer than this build: refused, document untouched.
        doc = J(v1.constData()).toObject();
        doc.insert(QStringLiteral("schema"), kSchemaVersion + 1);
        const QJsonObject before = doc;
        QVERIFY(!migrateDocument(doc, &err));
        QVERIFY(err.contains(QLatin1String("newer")));
        QCOMPARE(doc, before);
        put(dir.path() + QStringLiteral("/trebucket.json"), QJsonDocument(doc).toJson());
        QVERIFY(Game::load(dir.path()).loadError.contains(QLatin1String("newer")));
        ValidateOptions o;
        o.checkFiles = false;
        QVERIFY(hasErrors(validateDocument(doc, dir.path(), o)));
    }

    void entryNames_data()
    {
        QTest::addColumn<QString>("name");
        QTest::addColumn<bool>("ok");
        QTest::addColumn<QString>("normalised");
        QTest::newRow("plain") << "a/b.txt" << true << "a/b.txt";
        QTest::newRow("backslash") << "A\\B.TXT" << true << "A/B.TXT";
        QTest::newRow("dots") << "./a//./b" << true << "a/b";
        QTest::newRow("dotdot") << "a/../../etc/passwd" << false << "";
        QTest::newRow("dotdot backslash") << "..\\x" << false << "";
        QTest::newRow("absolute") << "/etc/passwd" << false << "";
        QTest::newRow("drive") << "C:\\x" << false << "";
    }
    void entryNames()
    {
        QFETCH(QString, name);
        QFETCH(bool, ok);
        QFETCH(QString, normalised);
        QString why;
        const auto r = safeEntryPath(name, &why);
        QCOMPARE(bool(r), ok);
        if (ok)
            QCOMPARE(*r, normalised);
        else
            QVERIFY(!why.isEmpty());
    }

    // Save states (savestates.h): slot templates, relative slot keys, the
    // state files and their pictures.
    void saveStates()
    {
        QCOMPARE(fillSlot(QStringLiteral("ctrl+f{n}"), 3), QStringLiteral("ctrl+f3"));
        QCOMPARE(fillSlot(QStringLiteral("{i}"), 3), QStringLiteral("2"));
        QCOMPARE(fillSlot(QStringLiteral("s/*.{n:02}.p2s"), 4), QStringLiteral("s/*.04.p2s"));

        const auto parse = [](const char *json, QStringList *problems = nullptr) {
            Issues issues;
            const StateControls c = parseStateControls(QJsonDocument::fromJson(json).object(), &issues);
            if (problems)
                for (const Issue &i : issues)
                    *problems << i.path + QStringLiteral(": ") + i.message;
            return c;
        };
        // Relative keys: the moves from the current slot first.
        QStringList problems;
        StateControls c = parse("{\"saveStates\": {\"slots\": 5, \"save\": [\"f1\"], \"load\": [\"f3\"],"
                                "\"select\": {\"next\": \"f2\", \"previous\": \"shift+f2\", \"start\": 2}}}",
                                &problems);
        QVERIFY2(problems.isEmpty(), qPrintable(problems.join('\n')));
        QVERIFY(c.relative());
        int current = c.start;
        QCOMPARE(stateKeys(c, true, 4, &current), (QStringList{QStringLiteral("f2"), QStringLiteral("f2"), QStringLiteral("f1")}));
        QCOMPARE(current, 4);
        QCOMPARE(stateKeys(c, false, 1, &current),
                 (QStringList{QStringLiteral("shift+f2"), QStringLiteral("shift+f2"), QStringLiteral("shift+f2"), QStringLiteral("f3")}));
        QCOMPARE(current, 1);
        // One list per slot.
        c = parse("{\"saveStates\": {\"slots\": 2, \"save\": [[\"a\"], [\"b\", \"c\"]], \"load\": [\"f{n}\"]}}");
        QCOMPARE(stateKeys(c, true, 2, nullptr), (QStringList{QStringLiteral("b"), QStringLiteral("c")}));
        QCOMPARE(stateKeys(c, false, 2, nullptr), QStringList{QStringLiteral("f2")});

        // What is wrong is said, with where.
        problems.clear();
        parse("{\"saveStates\": {\"slots\": 3, \"save\": [[\"a\"]], \"load\": [\"f{n}\"],"
              "\"files\": \"../s/{n}\", \"thumbnail\": \"png\", \"what\": 1}, \"pause\": \"maybe\"}",
              &problems);
        const auto has = [&problems](const char *what) {
            for (const QString &p : problems)
                if (p.startsWith(QLatin1String(what)))
                    return true;
            return false;
        };
        QVERIFY2(has("saveStates.save: 1 lists for 3 slots"), qPrintable(problems.join('\n')));
        QVERIFY2(has("saveStates.files"), qPrintable(problems.join('\n')));
        QVERIFY2(has("saveStates.thumbnail"), qPrintable(problems.join('\n')));
        QVERIFY2(has("saveStates.what: unknown key"), qPrintable(problems.join('\n')));
        QVERIFY2(has("pause"), qPrintable(problems.join('\n')));
        problems.clear();
        parse("{\"saveStates\": {\"slots\": 3, \"save\": [\"f{n}\"], \"load\": [\"f{n}\"],"
              "\"select\": {\"next\": \"f2\"}}}", &problems);
        QVERIFY2(has("saveStates.select: needs the next and previous keys"), qPrintable(problems.join('\n')));

        // The newest file of a slot, matched without case; its sidecar picture.
        QTemporaryDir tmp;
        const QString root = tmp.path();
        const auto put = [&root](const QString &rel, const QByteArray &data, int ageSecs) {
            QDir().mkpath(QFileInfo(root + QLatin1Char('/') + rel).path());
            QFile f(root + QLatin1Char('/') + rel);
            QVERIFY(f.open(QIODevice::WriteOnly));
            f.write(data);
            f.flush();   // else the write on close is the time
            f.setFileTime(QDateTime::currentDateTime().addSecs(-ageSecs), QFileDevice::FileModificationTime);
        };
        put(QStringLiteral("SStates/GAME-A.02.p2s"), "old", 600);
        put(QStringLiteral("SStates/GAME-B.02.p2s"), "new", 60);
        put(QStringLiteral("SStates/GAME-B.02.jpg"), "pic", 60);
        put(QStringLiteral("SStates/GAME-B.12.p2s"), "other slot", 10);
        const QString files = QStringLiteral("sstates/*.{n:02}.p2s");
        const auto f = findSlotFile(root, files, 2);
        QVERIFY(f);
        QCOMPARE(f->path, root + QStringLiteral("/SStates/GAME-B.02.p2s"));
        QVERIFY(!findSlotFile(root, files, 3));
        QVERIFY(!findSlotFile(root + QStringLiteral("/nope"), files, 2));
        QCOMPARE(slotThumbnail(*f, QStringLiteral("sidecar:.jpg"), QString()), root + QStringLiteral("/SStates/GAME-B.02.jpg"));
        QCOMPARE(slotThumbnail(*f, QStringLiteral("sidecar:.png"), QString()), QString());

        // A state that is a zip with its picture in it.
        const QString zip = root + QStringLiteral("/SStates/GAME-C.03.p2s");
        QVERIFY(writeZip(zip, {{"Screenshot.png", 'f', "png data"}, {"eeMemory.bin", 'f', "x"}}));
        const auto z = findSlotFile(root, files, 3);
        QVERIFY(z);
        const QString cache = tmp.filePath(QStringLiteral("cache"));
        const QString pic = slotThumbnail(*z, QStringLiteral("zip:Screenshot.png"), cache);
        QVERIFY(pic.startsWith(cache + QLatin1Char('/')));
        QVERIFY(pic.endsWith(QLatin1String(".png")));
        QFile out(pic);
        QVERIFY(out.open(QIODevice::ReadOnly));
        QCOMPARE(out.readAll(), QByteArray("png data"));
        QCOMPARE(slotThumbnail(*z, QStringLiteral("zip:nope.png"), cache), QString());
    }

    void extractGood()
    {
        QTemporaryDir tmp;
        const QString zip = tmp.filePath(QStringLiteral("g.zip"));
        QVERIFY(writeZip(zip, {{"GAME/", 'd', {}, 0755},
                               {"GAME/RUN.EXE", 'f', "MZ", 04755},
                               {"GAME/data.dat", 'f', "hello"},
                               {"GAME/link", 'l', "data.dat"}}));
        const QString dest = tmp.filePath(QStringLiteral("out"));
        QDir().mkpath(dest);
        Manifest m;
        const ExtractResult r = extractArchive(zip, dest, {}, &m);
        QVERIFY2(r.ok, qPrintable(r.error));
        QCOMPARE(treeOf(dest), (QStringList{QStringLiteral("GAME"), QStringLiteral("GAME/RUN.EXE"), QStringLiteral("GAME/data.dat"),
                                            QStringLiteral("GAME/link")}));
        struct stat st;
        QCOMPARE(stat(QFile::encodeName(dest + QStringLiteral("/GAME/RUN.EXE")).constData(), &st), 0);
        QCOMPARE(int(st.st_mode & 07000), 0);  // setuid dropped
        QVERIFY(m.original.contains(QStringLiteral("GAME/data.dat")));
        QCOMPARE(m.current.keys(), m.original.keys());
        QVERIFY(m.current.value(QStringLiteral("GAME/data.dat")).sameContent(m.original.value(QStringLiteral("GAME/data.dat"))));
    }

    void extractTraversal_data()
    {
        QTest::addColumn<QByteArray>("name");
        QTest::newRow("dotdot") << QByteArray("../evil.txt");
        QTest::newRow("nested dotdot") << QByteArray("a/../../evil.txt");
        QTest::newRow("absolute") << QByteArray("/tmp/evil.txt");
        QTest::newRow("backslash dotdot") << QByteArray("..\\evil.txt");
    }
    void extractTraversal()
    {
        QFETCH(QByteArray, name);
        QTemporaryDir tmp;
        const QString zip = tmp.filePath(QStringLiteral("bad.zip"));
        QVERIFY(writeZip(zip, {{"ok.txt", 'f', "x"}, {name, 'f', "pwned"}}));
        const QString dest = tmp.filePath(QStringLiteral("a/out"));
        QDir().mkpath(dest);
        Manifest m;
        const ExtractResult r = extractArchive(zip, dest, {}, &m);
        QVERIFY(!r.ok);
        QVERIFY(!QFile::exists(tmp.filePath(QStringLiteral("a/evil.txt"))));
        QVERIFY(!QFile::exists(tmp.filePath(QStringLiteral("evil.txt"))));
        QVERIFY(!QFile::exists(QStringLiteral("/tmp/evil.txt")) || name != "/tmp/evil.txt");
    }

    void extractSymlinkEscape()
    {
        QTemporaryDir tmp;
        const QString outside = tmp.filePath(QStringLiteral("outside"));
        QDir().mkpath(outside);
        const QString zip = tmp.filePath(QStringLiteral("bad.zip"));
        QVERIFY(writeZip(zip, {{"esc", 'l', QFile::encodeName(outside)},
                               {"esc/pwned.txt", 'f', "pwned"},
                               {"rel", 'l', "../../outside"},
                               {"rel/pwned2.txt", 'f', "pwned"}}));
        const QString dest = tmp.filePath(QStringLiteral("a/out"));
        QDir().mkpath(dest);
        Manifest m;
        extractArchive(zip, dest, {}, &m);  // may fail or skip; nothing may land outside
        QCOMPARE(treeOf(outside), QStringList());
        QVERIFY(!QFileInfo(dest + QStringLiteral("/esc")).isSymLink());
        QVERIFY(!QFileInfo(dest + QStringLiteral("/rel")).isSymLink());
    }

    void extractLimits()
    {
        QTemporaryDir tmp;
        const QString zip = tmp.filePath(QStringLiteral("many.zip"));
        QList<ZipEntry> es;
        for (int i = 0; i < 20; ++i)
            es << ZipEntry{QByteArray("f") + QByteArray::number(i), 'f', QByteArray(100, 'x')};
        QVERIFY(writeZip(zip, es));
        const QString dest = tmp.filePath(QStringLiteral("out"));
        QDir().mkpath(dest);
        ExtractOptions o;
        o.limits.maxFiles = 10;
        Manifest m;
        ExtractResult r = extractArchive(zip, dest, o, &m);
        QVERIFY(!r.ok);
        QCOMPARE(treeOf(dest), QStringList());  // checked before anything is written

        o.limits.maxFiles = 1000;
        o.limits.maxSize = 1000;
        r = extractArchive(zip, dest, o, &m);
        QVERIFY(!r.ok);
    }

    void archiveFileNames()
    {
        QVERIFY(isArchiveFileName(QStringLiteral("game.zip")));
        QVERIFY(isArchiveFileName(QStringLiteral("GAME.ZIP")));
        QVERIFY(isArchiveFileName(QStringLiteral("dir/game.7z")));
        QVERIFY(isArchiveFileName(QStringLiteral("GAME.7Z")));
        QVERIFY(!isArchiveFileName(QStringLiteral("game")));
        QVERIFY(!isArchiveFileName(QStringLiteral("game.7zip")));
        QVERIFY(!isArchiveFileName(QStringLiteral("zip")));
    }

    void extract7zGood()
    {
        QTemporaryDir tmp;
        const QString a = tmp.filePath(QStringLiteral("g.7z"));
        QVERIFY(write7z(a, {{"GAME/", 'd', {}, 0755},
                            {"GAME/RUN.EXE", 'f', "MZ", 04755},
                            {"GAME/data.dat", 'f', QByteArray(100000, 'z')},
                            {"GAME/Sch\xc3\xa4tze.txt", 'f', "gold"},
                            {"GAME/empty", 'f', {}}}));
        QList<ArchiveEntryInfo> list;
        QString err;
        QVERIFY2(listArchive(a, QStringLiteral("CP437"), &list, &err), qPrintable(err));
        const QString dest = tmp.filePath(QStringLiteral("out"));
        QDir().mkpath(dest);
        Manifest m;
        const ExtractResult r = extractArchive(a, dest, {}, &m);
        QVERIFY2(r.ok, qPrintable(r.error));
        QCOMPARE(treeOf(dest), (QStringList{QStringLiteral("GAME"), QStringLiteral("GAME/RUN.EXE"),
                                            QString::fromUtf8("GAME/Sch\xc3\xa4tze.txt"), QStringLiteral("GAME/data.dat"),
                                            QStringLiteral("GAME/empty")}));
        QFile f(dest + QStringLiteral("/GAME/data.dat"));
        QVERIFY(f.open(QIODevice::ReadOnly));
        QCOMPARE(f.readAll(), QByteArray(100000, 'z'));
        struct stat st;
        QCOMPARE(stat(QFile::encodeName(dest + QStringLiteral("/GAME/RUN.EXE")).constData(), &st), 0);
        QCOMPARE(int(st.st_mode & 07000), 0);
        QVERIFY(m.original.contains(QString::fromUtf8("GAME/Sch\xc3\xa4tze.txt")));

        // Sequential reads work on a solid archive: hash all files, then test.
        auto hashes = hashArchiveEntries(a, QString(), {}, &err);
        QVERIFY2(hashes.has_value(), qPrintable(err));
        QCOMPARE(hashes->size(), 4);
        QVERIFY(testArchive(a, QString()).ok);
    }

    void extract7zTraversal_data()
    {
        QTest::addColumn<QByteArray>("name");
        QTest::newRow("dotdot") << QByteArray("../evil.txt");
        QTest::newRow("nested dotdot") << QByteArray("a/../../evil.txt");
        QTest::newRow("absolute") << QByteArray("/tmp/evil-7z.txt");
    }
    void extract7zTraversal()
    {
        QFETCH(QByteArray, name);
        QTemporaryDir tmp;
        const QString a = tmp.filePath(QStringLiteral("bad.7z"));
        QVERIFY(write7z(a, {{"ok.txt", 'f', "x"}, {name, 'f', "pwned"}}));
        const QString dest = tmp.filePath(QStringLiteral("a/out"));
        QDir().mkpath(dest);
        Manifest m;
        const ExtractResult r = extractArchive(a, dest, {}, &m);
        QVERIFY(!r.ok);
        QCOMPARE(treeOf(dest), QStringList());
        QVERIFY(!QFile::exists(tmp.filePath(QStringLiteral("a/evil.txt"))));
        QVERIFY(!QFile::exists(tmp.filePath(QStringLiteral("evil.txt"))));
        QVERIFY(!QFile::exists(QStringLiteral("/tmp/evil-7z.txt")));
    }

    void truncated7z()
    {
        QTemporaryDir tmp;
        const QString a = tmp.filePath(QStringLiteral("t.7z"));
        QVERIFY(write7z(a, {{"big", 'f', QByteArray(200000, 'q')}}));
        QFile f(a);
        QVERIFY(f.open(QIODevice::ReadWrite));
        QVERIFY(f.resize(f.size() / 2));
        f.close();
        const QString dest = tmp.filePath(QStringLiteral("out"));
        QDir().mkpath(dest);
        Manifest m;
        QVERIFY(!extractArchive(a, dest, {}, &m).ok);
        QVERIFY(!testArchive(a, QString()).ok);
    }

    void extractNeedsEmptyDest()
    {
        QTemporaryDir tmp;
        const QString zip = tmp.filePath(QStringLiteral("g.zip"));
        QVERIFY(writeZip(zip, {{"a", 'f', "x"}}));
        const QString dest = tmp.filePath(QStringLiteral("out"));
        QDir().mkpath(dest);
        QFile f(dest + QStringLiteral("/existing"));
        QVERIFY(f.open(QIODevice::WriteOnly));
        f.close();
        Manifest m;
        QVERIFY(!extractArchive(zip, dest, {}, &m).ok);
    }

    void layersOverlay()
    {
        QTemporaryDir tmp;
        const QString base = tmp.filePath(QStringLiteral("base.zip"));
        const QString patch = tmp.filePath(QStringLiteral("patch.7z"));
        QVERIFY(writeZip(base, {{"GAME/", 'd', {}, 0755},
                                {"GAME/DATA/", 'd', {}, 0755},
                                {"GAME/DATA/a.dat", 'f', "base"},
                                {"GAME/GAME.exe", 'f', "old"},
                                {"GAME/Readme.txt", 'f', "orig"}}));
        QVERIFY(write7z(patch, {{"app/Data/a.dat", 'f', "patch"},
                                {"app/game.exe", 'f', "new"},
                                {"app/Readme.txt", 'f', "studio"},
                                {"app/New/b.txt", 'f', "b"}}));
        const QString dest = tmp.filePath(QStringLiteral("out"));
        QDir().mkpath(dest);
        Manifest m;
        ExtractOptions o;
        o.map.strip = 1;
        ExtractResult r = extractArchive(base, dest, o, &m);
        QVERIFY2(r.ok, qPrintable(r.error));
        o.overlay = true;
        o.map.exclude = {QStringLiteral("readme.txt")};
        r = extractArchive(patch, dest, o, &m);
        QVERIFY2(r.ok, qPrintable(r.error));
        QCOMPARE(treeOf(dest), (QStringList{QStringLiteral("DATA"), QStringLiteral("DATA/a.dat"), QStringLiteral("GAME.exe"),
                                            QStringLiteral("New"), QStringLiteral("New/b.txt"), QStringLiteral("Readme.txt")}));
        auto read = [&](const char *rel) {
            QFile f(dest + QLatin1Char('/') + QLatin1String(rel));
            return f.open(QIODevice::ReadOnly) ? f.readAll() : QByteArray();
        };
        QCOMPARE(read("DATA/a.dat"), QByteArray("patch"));
        QCOMPARE(read("GAME.exe"), QByteArray("new"));
        QCOMPARE(read("Readme.txt"), QByteArray("orig"));
        QVERIFY(m.original.contains(QStringLiteral("GAME.exe")));
        QVERIFY(!m.original.contains(QStringLiteral("game.exe")));
        QCOMPARE(m.original.value(QStringLiteral("GAME.exe")).size, qint64(3));
        QCOMPARE(m.current.keys(), m.original.keys());

        // The composite listing predicts the same tree.
        QList<LayerSource> ls(2);
        ls[0].path = base;
        ls[0].map.strip = 1;
        ls[1].path = patch;
        ls[1].map.strip = 1;
        ls[1].map.exclude = {QStringLiteral("readme.txt")};
        QMap<QString, CompositeEntry> comp;
        QString err;
        QVERIFY2(compositeEntries(ls, &comp, &err), qPrintable(err));
        QCOMPARE(comp.keys(), treeOf(dest));
        QCOMPARE(comp.value(QStringLiteral("GAME.exe")).layer, 1);
        QCOMPARE(comp.value(QStringLiteral("GAME.exe")).from, QStringLiteral("app/game.exe"));
        QCOMPARE(comp.value(QStringLiteral("Readme.txt")).layer, 0);
    }

    void layersFolder()
    {
        QTemporaryDir tmp;
        const QString base = tmp.filePath(QStringLiteral("base.zip"));
        QVERIFY(writeZip(base, {{"game.dat", 'f', "g"}}));
        const QString src = tmp.filePath(QStringLiteral("engine"));
        QDir().mkpath(src + QStringLiteral("/data/saves"));
        for (const char *n : {"Engine", "data/saves/1.sav", "VERSION"}) {
            QFile f(src + QLatin1Char('/') + QLatin1String(n));
            QVERIFY(f.open(QIODevice::WriteOnly));
            f.write(n);
        }
        QFile::setPermissions(src + QStringLiteral("/Engine"), QFile::ReadOwner | QFile::ExeOwner);  // 0500
        QVERIFY(QFile::link(src + QStringLiteral("/VERSION"), src + QStringLiteral("/link")));
        const QString dest = tmp.filePath(QStringLiteral("out"));
        QDir().mkpath(dest);
        Manifest m;
        ExtractOptions o;
        QVERIFY(extractArchive(base, dest, o, &m).ok);
        o.overlay = true;
        o.map.into = QStringLiteral("Engine");
        o.map.include = {QStringLiteral("Engine"), QStringLiteral("link")};
        const ExtractResult r = copyFolder(src, dest, o, &m);
        QVERIFY2(r.ok, qPrintable(r.error));
        QCOMPARE(treeOf(dest), (QStringList{QStringLiteral("Engine"), QStringLiteral("Engine/Engine"), QStringLiteral("game.dat")}));
        QCOMPARE(r.warnings.size(), 1);  // the symlink
        struct stat st;
        QCOMPARE(stat(QFile::encodeName(dest + QStringLiteral("/Engine/Engine")).constData(), &st), 0);
        QCOMPARE(int(st.st_mode & 0777), 0700);  // owner rw added, x kept
        QVERIFY(m.original.contains(QStringLiteral("Engine/Engine")));
        QCOMPARE(m.current.keys(), m.original.keys());
    }

    // Outside unpackers: the command set for the longest matching
    // extension, a layer's own one first; the placeholders; and the move
    // that lays the program's output into the work dir.
    void outsideUnpackers()
    {
        QTemporaryDir tmp;
        QVERIFY(tmp.isValid());
        const QByteArray oldDir = qgetenv("TREBUCKET_CONFIG_DIR");
        const auto restore = qScopeGuard([&] { oldDir.isNull() ? qunsetenv("TREBUCKET_CONFIG_DIR") : qputenv("TREBUCKET_CONFIG_DIR", oldDir); });
        qputenv("TREBUCKET_CONFIG_DIR", tmp.filePath(QStringLiteral("cfg")).toUtf8());
        QDir().mkpath(tmp.filePath(QStringLiteral("cfg")));

        const QStringList zst{QStringLiteral("zstd"), QStringLiteral("-d"), QStringLiteral("{in}"), QStringLiteral("-o"), QStringLiteral("{out}/x")};
        const QStringList tzst{QStringLiteral("tar"), QStringLiteral("-xf"), QStringLiteral("{in}"), QStringLiteral("-C"), QStringLiteral("{out}")};
        setExtractor(QStringLiteral("zst"), zst);
        setExtractor(QStringLiteral("tar.zst"), tzst);
        QCOMPARE(tb::extractors().size(), 2);
        QCOMPARE(extractorFor(QStringLiteral("dir/Game.TAR.ZST")), tzst);
        QCOMPARE(extractorFor(QStringLiteral("game.zst")), zst);
        QVERIFY(extractorFor(QStringLiteral("gamezst")).isEmpty());
        QVERIFY(extractorFor(QStringLiteral("game.7z")).isEmpty());

        // The extension makes the path an archive layer; a folder never runs one.
        Layer l = Layer::fromJson(QJsonObject{{QStringLiteral("path"), QStringLiteral("game.tar.zst")}});
        QVERIFY(l.isArchive());
        QCOMPARE(layerExtractor(l), tzst);
        l = Layer::fromJson(QJsonObject{{QStringLiteral("path"), QStringLiteral("game.tar.zst")},
                                        {QStringLiteral("extractor"), QJsonArray{QStringLiteral("cat"), QStringLiteral("{in}")}}});
        QCOMPARE(layerExtractor(l), (QStringList{QStringLiteral("cat"), QStringLiteral("{in}")}));
        l = Layer::fromJson(QJsonObject{{QStringLiteral("path"), QStringLiteral("game.tar.zst")}, {QStringLiteral("type"), QStringLiteral("folder")}});
        QVERIFY(layerExtractor(l).isEmpty());
        setExtractor(QStringLiteral("zst"), {});
        QCOMPARE(tb::extractors().keys(), QStringList{QStringLiteral("tar.zst")});

        QCOMPARE(extractorArgv({QStringLiteral("x"), QStringLiteral("{in}"), QStringLiteral("--to={out}/sub"), QStringLiteral("{gamedir}")},
                               QStringLiteral("/g/a b.z"), QStringLiteral("/w/o"), QStringLiteral("/g")),
                 (QStringList{QStringLiteral("x"), QStringLiteral("/g/a b.z"), QStringLiteral("--to=/w/o/sub"), QStringLiteral("/g")}));

        // Move: the files leave the source; strip and the manifest apply as for a copy.
        const QString src = tmp.filePath(QStringLiteral("unpacked"));
        QDir().mkpath(src + QStringLiteral("/top/sub"));
        for (const char *n : {"top/run", "top/sub/a"}) {
            QFile f(src + QLatin1Char('/') + QLatin1String(n));
            QVERIFY(f.open(QIODevice::WriteOnly));
            f.write(n);
        }
        const QString dest = tmp.filePath(QStringLiteral("out"));
        QDir().mkpath(dest);
        Manifest m;
        ExtractOptions o;
        o.move = true;
        o.map.strip = 1;
        const ExtractResult r = copyFolder(src, dest, o, &m);
        QVERIFY2(r.ok, qPrintable(r.error));
        QCOMPARE(r.files, qint64(2));
        QCOMPARE(treeOf(dest), (QStringList{QStringLiteral("run"), QStringLiteral("sub"), QStringLiteral("sub/a")}));
        QVERIFY(!QFileInfo::exists(src + QStringLiteral("/top/run")));
        QVERIFY(m.original.contains(QStringLiteral("sub/a")));
        QCOMPARE(m.original.value(QStringLiteral("sub/a")).size, qint64(9));
    }

    void layersConflict()
    {
        QTemporaryDir tmp;
        const QString base = tmp.filePath(QStringLiteral("base.zip"));
        const QString top = tmp.filePath(QStringLiteral("top.zip"));
        QVERIFY(writeZip(base, {{"Saves/", 'd', {}, 0755}, {"Saves/a", 'f', "a"}}));
        QVERIFY(writeZip(top, {{"SAVES", 'f', "file where a folder is"}}));
        const QString dest = tmp.filePath(QStringLiteral("out"));
        QDir().mkpath(dest);
        Manifest m;
        ExtractOptions o;
        QVERIFY(extractArchive(base, dest, o, &m).ok);
        o.overlay = true;
        const ExtractResult r = extractArchive(top, dest, o, &m);
        QVERIFY(!r.ok);
        QVERIFY2(r.error.contains(QLatin1String("Saves")), qPrintable(r.error));
        // Without overlay a non-empty dest is refused, as before.
        o.overlay = false;
        QVERIFY(!extractArchive(top, dest, o, &m).ok);
    }

    void layerMapping_data()
    {
        QTest::addColumn<int>("strip");
        QTest::addColumn<QString>("into");
        QTest::addColumn<QString>("include");
        QTest::addColumn<QString>("exclude");
        QTest::addColumn<QString>("path");
        QTest::addColumn<QString>("result");
        QTest::newRow("plain") << 0 << "" << "" << "" << "a/b" << "a/b";
        QTest::newRow("strip") << 1 << "" << "" << "" << "app/a/b" << "a/b";
        QTest::newRow("strip top") << 1 << "" << "" << "" << "app" << "-";
        QTest::newRow("into") << 0 << "x" << "" << "" << "a" << "x/a";
        QTest::newRow("include miss") << 0 << "" << "*.exe" << "" << "a/b.txt" << "-";
        QTest::newRow("include hit") << 0 << "" << "*.exe" << "" << "a/B.EXE" << "a/B.EXE";
        QTest::newRow("exclude") << 1 << "" << "" << "Readme.txt" << "app/README.TXT" << "-";
        QTest::newRow("exclude dir") << 0 << "" << "" << "data/**" << "data/s/1" << "-";
    }
    void layerMapping()
    {
        QFETCH(int, strip);
        QFETCH(QString, into);
        QFETCH(QString, include);
        QFETCH(QString, exclude);
        QFETCH(QString, path);
        QFETCH(QString, result);
        LayerMap m;
        m.strip = strip;
        m.into = into;
        if (!include.isEmpty())
            m.include = {include};
        if (!exclude.isEmpty())
            m.exclude = {exclude};
        const auto r = m.apply(path);
        QCOMPARE(r ? *r : QStringLiteral("-"), result);
    }

    void extractOneEntry()
    {
        QTemporaryDir tmp;
        const QString a = tmp.filePath(QStringLiteral("d.7z"));
        QVERIFY(write7z(a, {{"Docs/MANUAL.PDF", 'f', "%PDF"}, {"game.exe", 'f', "MZ"}}));
        const QString out = tmp.filePath(QStringLiteral("cache/x/Docs/manual.pdf"));
        QString err;
        QVERIFY2(extractEntry(a, QStringLiteral("CP437"), QStringLiteral("docs/manual.pdf"), out, &err), qPrintable(err));
        QFile f(out);
        QVERIFY(f.open(QIODevice::ReadOnly));
        QCOMPARE(f.readAll(), QByteArray("%PDF"));
        QVERIFY(!extractEntry(a, QStringLiteral("CP437"), QStringLiteral("nope.txt"), tmp.filePath(QStringLiteral("n")), &err));
        QVERIFY(err.isEmpty());
        QVERIFY(!QFileInfo::exists(tmp.filePath(QStringLiteral("n"))));
    }

    // The gamepad mapping: key names and layers checked per level, layer
    // buttons may name a layer of another level (here the runner default),
    // a broken runner default only warns, and only for games that opt in.
    void validateGamepad()
    {
        QTemporaryDir dir;
        QVERIFY(dir.isValid());
        const QByteArray oldDir = qgetenv("TREBUCKET_CONFIG_DIR");
        const auto restore = qScopeGuard([&] {
            oldDir.isNull() ? qunsetenv("TREBUCKET_CONFIG_DIR") : qputenv("TREBUCKET_CONFIG_DIR", oldDir);
        });
        qputenv("TREBUCKET_CONFIG_DIR", dir.filePath(QStringLiteral("cfg")).toUtf8());
        put(dir.filePath(QStringLiteral("cfg/gamepad.json")),
            R"({"runners":{"wine":{"layers":{"menu":{"buttons":{"south":"esc"}}}}}})");
        put(dir.filePath(QStringLiteral("game/game.exe")), "MZ");
        const QString folder = dir.filePath(QStringLiteral("game"));
        const auto doc = [](const char *gameLevel, const char *versionLevel) {
            QByteArray s = R"({"schema":1,"id":"g","title":"G",)";
            if (gameLevel)
                s += QByteArray(R"("gamepad":)") + gameLevel + ',';
            s += R"("versions":[{"id":"main","runner":"wine","executable":"game.exe")";
            if (versionLevel)
                s += QByteArray(R"(,"gamepad":)") + versionLevel;
            s += "}]}";
            return J(s).toObject();
        };
        // Only the gamepad's issues: there is no wine in this config folder.
        const auto check = [&folder](const QJsonObject &d) {
            Issues out;
            for (const Issue &i : validateDocument(d, folder, ValidateOptions()))
                if (i.path.startsWith(QLatin1String("gamepad")) || i.path.contains(QLatin1String(".gamepad")))
                    out << i;
            return out;
        };
        const auto show = [](const Issues &is) {
            QStringList l;
            for (const Issue &i : is)
                l << i.path + QLatin1String(": ") + i.message;
            return l.join(QLatin1String("; "));
        };

        Issues is = check(doc(R"({"buttons":{"l1":{"layer":"menu"},"west":{"key":"space","turbo":10}}})", nullptr));
        QVERIFY2(is.isEmpty(), qPrintable(show(is)));

        is = check(doc(R"({"buttons":{"south":"ctrl+nosuchkey"}})", nullptr));
        QVERIFY2(hasErrors(is), qPrintable(show(is)));
        QCOMPARE(is.first().path, QStringLiteral("gamepad.buttons.south"));

        is = check(doc("{}", R"({"buttons":{"l1":{"layer":"nowhere"}}})"));
        QVERIFY2(hasErrors(is), qPrintable(show(is)));
        QVERIFY2(is.first().path.startsWith(QLatin1String("versions.main.gamepad")), qPrintable(show(is)));

        // Off for the version: nothing merged, so nothing to check there.
        is = check(doc("{}", "false"));
        QVERIFY2(is.isEmpty(), qPrintable(show(is)));

        put(dir.filePath(QStringLiteral("cfg/gamepad.json")), R"({"runners":{"wine":{"buttons":{"south":"nosuchkey"}}}})");
        is = check(doc("{}", nullptr));
        QVERIFY2(!is.isEmpty() && !hasErrors(is), qPrintable(show(is)));
        QVERIFY(is.first().message.contains(QLatin1String("gamepad.json")));
        // Not opted in: the runner default is not this game's business.
        is = check(doc(nullptr, nullptr));
        QVERIFY2(is.isEmpty(), qPrintable(show(is)));
    }

    void validateLayers()
    {
        QTemporaryDir dir;
        QVERIFY(write7z(dir.filePath(QStringLiteral("base.7z")), {{"GAME.exe", 'f', "MZ"}, {"Docs/Map.pdf", 'f', "%PDF"}}));
        QVERIFY(QDir().mkpath(dir.filePath(QStringLiteral("Engine"))));
        {
            QFile f(dir.filePath(QStringLiteral("Engine/run")));
            QVERIFY(f.open(QIODevice::WriteOnly));
        }
        ValidateOptions o;
        const QJsonObject good = J(R"({"schema":1,"id":"g","title":"G",
            "links":[{"title":"Map","url":"Docs/MAP.PDF","archive":"base.7z"},{"title":"Mail","url":"mailto:a@example.org"}],
            "versions":[{"id":"main","runner":"native","executable":"./Engine/run",
              "source":{"type":"layers","layers":[{"path":"base.7z"},{"path":"Engine","into":"Engine"}]}}]})").toObject();
        Issues is = validateDocument(good, dir.path(), o);
        QVERIFY2(is.isEmpty(), is.isEmpty() ? "" : qPrintable(is.first().path + QLatin1String(": ") + is.first().message));

        QJsonObject bad = good;
        QJsonArray vs = bad.value(QLatin1String("versions")).toArray();
        QJsonObject v = vs.at(0).toObject();
        v.insert(QStringLiteral("executable"), QStringLiteral("./missing.exe"));
        vs[0] = v;
        bad.insert(QStringLiteral("versions"), vs);
        QVERIFY(hasErrors(validateDocument(bad, dir.path(), o)));

        bad = good;
        bad.insert(QStringLiteral("links"), J(R"([{"url":"Docs/nope.pdf"}])"));
        is = validateDocument(bad, dir.path(), o);
        QCOMPARE(is.size(), 1);
        QCOMPARE(is.first().path, QStringLiteral("links.0.url"));
        // Packed but not named: the layers are not searched any more.
        bad.insert(QStringLiteral("links"), J(R"([{"url":"Docs/Map.pdf"}])"));
        is = validateDocument(bad, dir.path(), o);
        QCOMPARE(is.size(), 1);
        bad.insert(QStringLiteral("links"), J(R"([{"url":"Docs/nope.pdf","archive":"base.7z"}])"));
        is = validateDocument(bad, dir.path(), o);
        QCOMPARE(is.size(), 1);
        QCOMPARE(is.first().path, QStringLiteral("links.0.url"));
        bad.insert(QStringLiteral("links"), J(R"([{"url":"Docs/Map.pdf","archive":"docs.7z"}])"));
        is = validateDocument(bad, dir.path(), o);
        QCOMPARE(is.size(), 1);
        QCOMPARE(is.first().path, QStringLiteral("links.0.archive"));
        bad.insert(QStringLiteral("links"), J(R"([{"url":"Docs/Map.pdf","archive":"Engine"}])"));
        is = validateDocument(bad, dir.path(), o);
        QCOMPARE(is.size(), 1);
        QCOMPARE(is.first().path, QStringLiteral("links.0.archive"));

        bad = good;
        vs = bad.value(QLatin1String("versions")).toArray();
        v = vs.at(0).toObject();
        v.insert(QStringLiteral("source"), J(R"({"type":"layers","layers":[{"path":"base.7z","strip":-1}]})"));
        vs[0] = v;
        bad.insert(QStringLiteral("versions"), vs);
        QVERIFY(hasErrors(validateDocument(bad, dir.path(), o)));  // schema minimum 0
    }

    void validGameRefs()
    {
        for (const char *ok : {"mygame", "Castle of Sand II", "a.b_c-d", "Żaidimas"})
            QVERIFY2(validGameRef(QString::fromUtf8(ok)), ok);
        for (const char *bad : {"", "-x", "--all", ".", "..", ".hidden", "~", "a/b", "../x", "a\\b", "C:", "a\nb", "a\x7f"})
            QVERIFY2(!validGameRef(QString::fromUtf8(bad)), bad);
        QVERIFY(validGameRef(QString(255, QLatin1Char('a'))));
        QVERIFY(!validGameRef(QString(256, QLatin1Char('a'))));
    }

    void crcMatchesTheStandard()
    {
        QCOMPARE(tb::crc32(QByteArray("123456789")), 0xCBF43926u);
        QCOMPARE(tb::crc32(QByteArray()), 0u);
        // Chained in two steps, as one.
        QCOMPARE(tb::crc32("456789", 6, tb::crc32("123", 3)), 0xCBF43926u);
    }

    void bpsHugeTarget()
    {
        // A short, well-formed patch that promises 2^40 bytes: an error, or a
        // failed check once applied; never a crash and never a success.
        QByteArray p("BPS1");
        const auto var = [&p](quint64 v) {
            for (;;) {
                const quint64 x = v & 0x7f;
                v >>= 7;
                if (!v) {
                    p.append(char(0x80 | x));
                    return;
                }
                p.append(char(x));
                --v;
            }
        };
        var(4);                  // source size
        var(quint64(1) << 40);   // target size
        var(0);                  // metadata
        const QByteArray source("abcd");
        const auto le = [&p](quint32 c) {
            for (int i = 0; i < 4; ++i)
                p.append(char((c >> (8 * i)) & 0xff));
        };
        le(tb::crc32(source));
        le(0);
        le(tb::crc32(p));
        QString err;
        QVERIFY(!bpsApply(p, source, &err));
        QVERIFY(!err.isEmpty());
    }

    void bpsRoundTrip()
    {
        // The IEEE CRC32 check value.
        QCOMPARE(crc32(QByteArray("123456789")), 0xCBF43926u);
        QRandomGenerator rng(7);
        QByteArray base(100000, Qt::Uninitialized);
        for (char &c : base)
            c = char(rng.bounded(256));
        QByteArray flipped = base;
        for (int i = 0; i < 40; ++i)
            flipped[int(rng.bounded(flipped.size()))] ^= 0x5a;
        QByteArray moved = base.mid(60000) + QByteArray(3000, 'z') + base.left(60000);
        const QList<QPair<QByteArray, QByteArray>> cases{
            {base, flipped}, {base, moved}, {QByteArray(), base.left(500)}, {base.left(10), QByteArray()},
            {base, base}, {QByteArray("a"), QByteArray(5000, 'a')}};
        for (const auto &[a, b] : cases) {
            const QByteArray p = bpsMake(a, b);
            QString err;
            const auto out = bpsApply(p, a, &err);
            QVERIFY2(out.has_value(), qPrintable(err));
            QCOMPARE(*out, b);
            const auto info = bpsInfo(p, &err);
            QVERIFY(info);
            QCOMPARE(info->sourceSize, qint64(a.size()));
            QCOMPARE(info->targetSize, qint64(b.size()));
        }
        QVERIFY(bpsMake(base, flipped).size() < 1000);
        QVERIFY(bpsMake(base, moved).size() < 100);

        // Wrong source: same size, other bytes; and another size.
        const QByteArray p = bpsMake(base, flipped);
        QString err;
        QVERIFY(!bpsApply(p, flipped, &err));
        QVERIFY2(err.contains(QLatin1String("not the one the patch was made for")), qPrintable(err));
        QVERIFY(!bpsApply(p, base.left(99999), &err));
        QVERIFY2(err.contains(QLatin1String("99999 bytes")), qPrintable(err));
        // A damaged patch is caught by its own CRC, wherever the damage is.
        for (int at : {0, 5, int(p.size() / 2), int(p.size() - 1)}) {
            QByteArray d = p;
            d[at] = char(d[at] ^ 1);
            QVERIFY(!bpsApply(d, base, &err));
        }
        QVERIFY(!bpsInfo(QByteArray("BPS1"), &err));
        QVERIFY(!bpsInfo(QByteArray(30, 'x'), &err));

        // Linear: same offsets only, any pair of sizes.
        QByteArray grown = flipped + QByteArray(777, 'g');
        const QList<QPair<QByteArray, QByteArray>> lin{
            {base, flipped}, {base, grown}, {grown, base}, {QByteArray(), base.left(500)}, {base.left(10), QByteArray()},
            {base, base}, {base.left(3), QByteArray("xyz")}, {QByteArray("abcdef"), QByteArray("abcxef")}};
        for (const auto &[a, b] : lin) {
            const QByteArray lp = bpsMake(a, b, BpsMethod::Linear);
            const auto out = bpsApply(lp, a, &err);
            QVERIFY2(out.has_value(), qPrintable(err));
            QCOMPARE(*out, b);
            const auto *ua = reinterpret_cast<const uchar *>(a.constData());
            const auto *ub = reinterpret_cast<const uchar *>(b.constData());
            QVERIFY2(bpsReproduces(lp, ua, a.size(), ub, b.size(), &err), qPrintable(err));
        }
        // 40 flipped bytes: 40 short runs of data between long reads.
        QVERIFY(bpsMake(base, flipped, BpsMethod::Linear).size() < 400);
        QVERIFY(bpsMake(base, base, BpsMethod::Linear).size() < 30);
        // A patch checked against another result, without making it.
        {
            const QByteArray lp = bpsMake(base, flipped);
            const auto *ub = reinterpret_cast<const uchar *>(base.constData());
            QByteArray other = flipped;
            other[50000] = char(other[50000] ^ 1);
            QVERIFY(!bpsReproduces(lp, ub, base.size(), reinterpret_cast<const uchar *>(other.constData()), other.size(), &err));
            QVERIFY(!bpsReproduces(lp, ub, base.size(), reinterpret_cast<const uchar *>(other.constData()), other.size() - 1, &err));
            QVERIFY(bpsReproduces(lp, ub, base.size(), reinterpret_cast<const uchar *>(flipped.constData()), flipped.size(), &err));
        }
        QVERIFY(!bpsLinearFor(1 << 20, 2 << 20));
        QVERIFY(bpsLinearFor(qint64(1096220672), qint64(1096220672)));
        QVERIFY(bpsLinearFor(qint64(700) << 20, qint64(701) << 20));
    }

    void bpsApplyToFile()
    {
        QTemporaryDir d;
        const QString dir = d.path();
        QVERIFY(QDir(dir).mkpath(QStringLiteral("Data")));
        QFile f(dir + QStringLiteral("/Data/Game.EXE"));
        QVERIFY(f.open(QIODevice::WriteOnly));
        f.write("original bytes of the game");
        f.close();
        QVERIFY(QFile::setPermissions(f.fileName(), QFileDevice::ReadOwner | QFileDevice::WriteOwner | QFileDevice::ExeOwner));
        QTemporaryDir pd;
        const QString patch = pd.filePath(QStringLiteral("x.bps"));
        QFile pf(patch);
        QVERIFY(pf.open(QIODevice::WriteOnly));
        pf.write(bpsMake("original bytes of the game", "patched bytes of the game!"));
        pf.close();
        QString written, err;
        // Matched regardless of case; keeps the spelling and the mode.
        QVERIFY2(bpsApplyFile(patch, dir, QStringLiteral("data/game.exe"), &written, &err), qPrintable(err));
        QCOMPARE(written, QStringLiteral("Data/Game.EXE"));
        QVERIFY(f.open(QIODevice::ReadOnly));
        QCOMPARE(f.readAll(), QByteArray("patched bytes of the game!"));
        f.close();
        QVERIFY(QFileInfo(f.fileName()).permissions() & QFileDevice::ExeOwner);
        // Applied twice: the file is no longer the original, nothing changes.
        QVERIFY(!bpsApplyFile(patch, dir, QStringLiteral("data/game.exe"), &written, &err));
        QVERIFY(f.open(QIODevice::ReadOnly));
        QCOMPARE(f.readAll(), QByteArray("patched bytes of the game!"));
        f.close();
        QVERIFY(!bpsApplyFile(patch, dir, QStringLiteral("../x"), &written, &err));
        QVERIFY(!bpsApplyFile(patch, dir, QStringLiteral("missing.exe"), &written, &err));
        QVERIFY2(err.contains(QLatin1String("not in the work dir")), qPrintable(err));
        // A patch from nothing creates the file; nothing is left beside it.
        QVERIFY(pf.open(QIODevice::WriteOnly | QIODevice::Truncate));
        pf.write(bpsMake(QByteArray(), "new file"));
        pf.close();
        QVERIFY2(bpsApplyFile(patch, dir, QStringLiteral("sub/new.txt"), &written, &err), qPrintable(err));
        QFile nf(dir + QStringLiteral("/sub/new.txt"));
        QVERIFY(nf.open(QIODevice::ReadOnly));
        QCOMPARE(nf.readAll(), QByteArray("new file"));
        QCOMPARE(QDir(dir + QStringLiteral("/sub")).entryList(QDir::Files | QDir::Hidden).size(), 1);
        // One to an empty file.
        QVERIFY(pf.open(QIODevice::WriteOnly | QIODevice::Truncate));
        pf.write(bpsMake("new file", QByteArray()));
        pf.close();
        QVERIFY2(bpsApplyFile(patch, dir, QStringLiteral("sub/new.txt"), &written, &err), qPrintable(err));
        QCOMPARE(QFileInfo(dir + QStringLiteral("/sub/new.txt")).size(), 0);
        // A damaged result is not written over the file, and leaves no temp file.
        {
            QByteArray src(4096, 'a'), dst(4096, 'b');
            put(dir + QStringLiteral("/sub/big.bin"), src);
            QByteArray bp = bpsMake(src, dst, BpsMethod::Linear);
            // The target CRC (and with it the patch's own) made wrong.
            bp[bp.size() - 8] = char(bp[bp.size() - 8] ^ 1);
            const quint32 c = crc32(bp.constData(), bp.size() - 4);
            for (int i = 0; i < 4; ++i)
                bp[bp.size() - 4 + i] = char((c >> (8 * i)) & 0xff);
            QVERIFY(pf.open(QIODevice::WriteOnly | QIODevice::Truncate));
            pf.write(bp);
            pf.close();
            QVERIFY(!bpsApplyFile(patch, dir, QStringLiteral("sub/big.bin"), &written, &err));
            QVERIFY2(err.contains(QLatin1String("damaged")), qPrintable(err));
            QFile bf(dir + QStringLiteral("/sub/big.bin"));
            QVERIFY(bf.open(QIODevice::ReadOnly));
            QCOMPARE(bf.readAll(), src);
            QCOMPARE(QDir(dir + QStringLiteral("/sub")).entryList(QDir::Files | QDir::Hidden).size(), 2);
        }
    }

private:
    // RTPatch: a raw-mode diff stream holding `ops` (every op byte a literal),
    // ended by distance 0: a 1 flag, six low bits, then the fresh distance
    // tree's escape (one 0 bit) and six raw bits.
    static QByteArray rtpStream(const QByteArray &ops)
    {
        QByteArray out;
        int nbits = 0;
        auto put = [&](quint32 v, int n) {
            for (int i = n - 1; i >= 0; --i) {
                if (nbits % 8 == 0)
                    out.append('\0');
                if ((v >> i) & 1)
                    out[out.size() - 1] = char(quint8(out.back()) | (0x80 >> (nbits % 8)));
                ++nbits;
            }
        };
        put(0xb59c, 16);
        put(1, 8);      // raw literals
        put(0, 8);
        put(0x100, 12);
        put(0x100, 12);
        put(0, 4);      // 6 low distance bits
        for (const char c : ops) {
            put(0, 1);
            put(quint8(c), 8);
        }
        put(1, 1);
        put(0, 6);
        put(0, 1);
        put(0, 6);
        return out;
    }

    struct RtpTestRec {
        QByteArray name, from, to, ops;
    };

    static QByteArray rtpFile(const QList<RtpTestRec> &recs, const QStringList &dirs = {})
    {
        QByteArray f("K*");
        auto u16 = [&](quint32 v) { f.append(char(v & 0xff)).append(char((v >> 8) & 0xff)); };
        auto u32 = [&](quint32 v) { u16(v & 0xffff); u16(v >> 16); };
        auto lp = [&](const QByteArray &s) { f.append(char(s.size() + 1)).append(s).append('\0'); };
        // 24 bytes (the 8.3 name in 16, the size at 16), then 10 (two bytes,
        // a checksum we do not use, ours).
        auto entry = [&](const QByteArray &name, const QByteArray &data) {
            QByteArray name16 = name.left(15);
            name16.append(QByteArray(16 - name16.size(), '\0'));
            f.append(name16);
            u32(quint32(data.size()));
            u32(0);
            f.append(QByteArray(2, '\0'));
            u32(0);
            u32(rtpChecksum(data));
        };
        u16(0x01fe);
        u16(dirs.isEmpty() ? 0 : 0x0200);
        u16(0);       // option flags
        u32(0);       // total
        u32(0);
        u16(0);
        u16(0);
        u16(0);       // command flags
        u32(0);
        if (!dirs.isEmpty()) {
            u16(quint32(dirs.size()));
            for (const QString &d : dirs)
                lp(d.toLatin1());
        }
        for (const RtpTestRec &r : recs) {
            u16(0x4004);  // MODIFY, with a name
            lp(r.name);
            f.append(QByteArray(10, '\0'));
            u16(0);
            f.append(char(1));  // one source
            f.append(char(1));  // one target
            u32(0);
            const QByteArray s = rtpStream(r.ops);
            u32(quint32(s.size()));
            const QByteArray base = r.name.mid(r.name.lastIndexOf('\\') + 1).toUpper();
            entry(base, r.from);
            entry(base, r.to);
            f.append(s);
        }
        u16(0x1000);
        return f;
    }

    // Ops that turn `from` into `to`: the whole of `to` as literal bytes.
    static QByteArray rtpLiteralOps(const QByteArray &to) { return QByteArray("\x02\x00\x05", 3) + to + '\x01'; }

private Q_SLOTS:

    void rtpRunner()
    {
        const QByteArray src("ABCDEFGHIJ");
        QString err;
        // CopyGap, Fill4, Flush (gaps), Poke1, Poke16xN, End.
        auto out = rtpRun(src,
                          QByteArray::fromHex("0200" "04020304" "137778797a03" "05616258595a" "060201" "0f01010106" "01"),
                          12, 1, &err);
        QVERIFY2(out, qPrintable(err));
        QCOMPARE(*out, QByteArray("abEEFGxyyXYZ"));
        // Store, Tcopy, Zfill, Copy, then Poke1xNVar: +1 at 4, -1 at 3 (a negative step).
        out = rtpRun(src, QByteArray::fromHex("0200" "080004" "0900" "0b02" "030202" "0d02" "0401" "81ff" "01"), 8, 1, &err);
        QVERIFY2(out, qPrintable(err));
        QCOMPARE(*out, QByteArray("ABCC\x01\0CD", 8));
        // Strict: past the source, past the target, no end, a gap left, junk.
        QVERIFY(!rtpRun(src, QByteArray::fromHex("0200030805" "01"), 5, 1, &err));
        QVERIFY2(err.contains(QLatin1String("source")), qPrintable(err));
        QVERIFY(!rtpRun(src, QByteArray::fromHex("0200030006" "01"), 5, 1, &err));
        QVERIFY2(err.contains(QLatin1String("target")), qPrintable(err));
        QVERIFY(!rtpRun(src, QByteArray::fromHex("0200030005"), 5, 1, &err));
        QVERIFY(!rtpRun(src, QByteArray::fromHex("020004020003" "01"), 5, 1, &err));
        QVERIFY(!rtpRun(src, QByteArray::fromHex("0200" "17"), 5, 1, &err));
        QVERIFY(!rtpRun(src, QByteArray::fromHex("0200" "0901" "01"), 5, 1, &err));
        QVERIFY(!rtpRun(src, QByteArray::fromHex("0200" "037f"), 5, 1, &err));
        QCOMPARE(rtpChecksum(QByteArray()), 0u);
    }

    void rtpRoundTrip()
    {
        const QByteArray from("version one of the file"), to("version 1.1 of the file, longer");
        const QByteArray f = rtpFile({{"DATA\\game.dat", from, to, rtpLiteralOps(to)}}, {QStringLiteral("DATA")});
        QString err;
        const auto p = rtpParse(f, &err);
        QVERIFY2(p, qPrintable(err));
        QCOMPARE(p->version, 0x01fe);
        QCOMPARE(p->dirs, QStringList{QStringLiteral("DATA")});
        QCOMPARE(p->records.size(), 1);
        const RtpRecord &r = p->records.first();
        QCOMPARE(r.type, int(RtpRecord::Modify));
        QCOMPARE(r.name, QStringLiteral("DATA\\game.dat"));
        QCOMPARE(r.sources.first().size, from.size());
        QCOMPARE(r.targets.first().sum, rtpChecksum(to));
        QVERIFY(rtpUnsupported(*p).isEmpty());
        const auto ops = rtpDecompress(f, r.dataOffset, r.dataSize, 1 << 20, &err);
        QVERIFY2(ops, qPrintable(err));
        QCOMPARE(*ops, rtpLiteralOps(to));
        auto out = rtpApplyRecord(f, r, from, &err);
        QVERIFY2(out, qPrintable(err));
        QCOMPARE(*out, to);
        QVERIFY(!rtpApplyRecord(f, r, to, &err));
        QVERIFY(!rtpApplyRecord(f, r, QByteArray(from).replace('o', 'O'), &err));
        // A diff that gives other bytes than the target's checksum says.
        const QByteArray bad = rtpFile({{"x", from, to, rtpLiteralOps(QByteArray(to).replace('1', '2'))}});
        const auto pb = rtpParse(bad, &err);
        QVERIFY(pb);
        QVERIFY(!rtpApplyRecord(bad, pb->records.first(), from, &err));
        QVERIFY2(err.contains(QLatin1String("checksum")), qPrintable(err));
        // Cut short anywhere, flipped anywhere: an error, never a crash.
        for (qsizetype n = 0; n < f.size(); ++n)
            QVERIFY(!rtpParse(f.left(n), &err));
        for (qsizetype i = r.dataOffset; i < r.dataOffset + r.dataSize; ++i) {
            QByteArray g = f;
            g[i] = char(g[i] ^ 0x5a);
            // The last byte's padding after the end marker does not matter.
            const auto o = rtpApplyRecord(g, r, from, &err);
            QVERIFY(!o || *o == to);
        }
        // Newer formats and other record types are refused.
        QByteArray newer = f;
        newer[2] = '\x10';
        newer[3] = '\x02';
        QVERIFY(!rtpParse(newer, &err));
        QByteArray other = f;
        const qsizetype rec = other.indexOf("\x04\x40", 0);
        QVERIFY(rec > 0);
        other[rec + 1] = '\x60';  // DELETE
        const auto po = rtpParse(other, &err);
        QVERIFY(!po || !rtpUnsupported(*po).isEmpty());
    }

    void rtpSelfApplyingExe()
    {
        // A minimal PE: headers, one section of 0x200 bytes at 0x200, then the patch.
        QByteArray exe(0x400, '\0');
        auto put32 = [&](int at, quint32 v) {
            for (int i = 0; i < 4; ++i)
                exe[at + i] = char((v >> (8 * i)) & 0xff);
        };
        exe[0] = 'M';
        exe[1] = 'Z';
        put32(0x3c, 0x80);
        exe.replace(0x80, 4, QByteArray("PE\0\0", 4));
        exe[0x86] = 1;      // sections
        exe[0x94] = '\xe0'; // optional header size
        put32(0x80 + 24 + 0xe0 + 16, 0x200);  // raw size
        put32(0x80 + 24 + 0xe0 + 20, 0x200);  // raw offset
        exe[0x300] = 'K';   // a decoy inside the image
        exe[0x301] = '*';
        const QByteArray to("new");
        const QByteArray f = rtpFile({{"a.txt", "old", to, rtpLiteralOps(to)}});
        QString err;
        const auto p = rtpParse(exe + f, &err);
        QVERIFY2(p, qPrintable(err));
        QCOMPARE(p->offset, 0x400);
        QCOMPARE(p->records.size(), 1);
        const auto out = rtpApplyRecord(exe + f, p->records.first(), "old", &err);
        QVERIFY2(out, qPrintable(err));
        QCOMPARE(*out, to);
        QVERIFY(!rtpParse(exe, &err));
        QVERIFY(!rtpParse(QByteArray("plain text"), &err));
        QVERIFY(isRtpPath(QStringLiteral("update.EXE")));
        QVERIFY(isRtpPath(QStringLiteral("x.rtp")));
        QVERIFY(!isRtpPath(QStringLiteral("x.bps")));
    }

    void rtpApplyToFiles()
    {
        QTemporaryDir d;
        const QString dir = d.path();
        auto write = [&](const QString &rel, const QByteArray &data) {
            QDir(dir).mkpath(QFileInfo(rel).path());
            QFile f(dir + QLatin1Char('/') + rel);
            return f.open(QIODevice::WriteOnly) && f.write(data) == data.size();
        };
        auto read = [&](const QString &rel) {
            QFile f(dir + QLatin1Char('/') + rel);
            return f.open(QIODevice::ReadOnly) ? f.readAll() : QByteArray("<missing>");
        };
        const QByteArray gameA("game exe, release A"), gameB("game exe, release B (other size)"), game11("game exe 1.1");
        const QByteArray dat("data 1.0"), dat11("data 1.1"), extra("an optional file");
        // Two versions of Game.exe in variant folders, a file in Data, one that is missing.
        const QByteArray f = rtpFile({{"1\\Game.exe", gameA, game11, rtpLiteralOps(game11)},
                                      {"2\\Game.exe", gameB, game11, rtpLiteralOps(game11)},
                                      {"DATA\\events.dat", dat, dat11, rtpLiteralOps(dat11)},
                                      {"secdrv.sys", extra, extra + "!", rtpLiteralOps(extra + "!")}},
                                     {QStringLiteral("DATA"), QStringLiteral("1"), QStringLiteral("2")});
        QTemporaryDir pd;
        const QString patch = pd.filePath(QStringLiteral("update.exe"));
        {
            QFile pf(patch);
            QVERIFY(pf.open(QIODevice::WriteOnly));
            pf.write(f);
        }
        QVERIFY(write(QStringLiteral("GAME.EXE"), gameB));
        QVERIFY(write(QStringLiteral("Data/Events.dat"), dat));
        QVERIFY(QFile::setPermissions(dir + QStringLiteral("/GAME.EXE"),
                                      QFileDevice::ReadOwner | QFileDevice::WriteOwner | QFileDevice::ExeOwner));
        QStringList changed, notes;
        QString err;
        QVERIFY2(rtpApplyFile(patch, dir, &changed, &notes, &err), qPrintable(err));
        QCOMPARE(changed, (QStringList{QStringLiteral("GAME.EXE"), QStringLiteral("Data/Events.dat")}));
        QCOMPARE(notes.size(), 1);
        QVERIFY2(notes.first().contains(QLatin1String("secdrv.sys")), qPrintable(notes.first()));
        QCOMPARE(read(QStringLiteral("GAME.EXE")), game11);
        QCOMPARE(read(QStringLiteral("Data/Events.dat")), dat11);
        QVERIFY(QFileInfo(dir + QStringLiteral("/GAME.EXE")).permissions() & QFileDevice::ExeOwner);
        // Again: everything is already patched, nothing is written.
        changed.clear();
        notes.clear();
        QVERIFY2(rtpApplyFile(patch, dir, &changed, &notes, &err), qPrintable(err));
        QVERIFY(changed.isEmpty());
        QCOMPARE(notes.size(), 3);
        // All or nothing: an unknown version of one file leaves the other alone.
        QVERIFY(write(QStringLiteral("GAME.EXE"), gameA));
        QVERIFY(write(QStringLiteral("Data/Events.dat"), "something else"));
        changed.clear();
        bool mismatch = false;
        QVERIFY(!rtpApplyFile(patch, dir, &changed, &notes, &err, {}, &mismatch));
        QVERIFY2(err.contains(QLatin1String("Events.dat")) && err.contains(QLatin1String("none of the 1 version")), qPrintable(err));
        QVERIFY(mismatch);
        QCOMPARE(read(QStringLiteral("GAME.EXE")), gameA);
        QVERIFY(changed.isEmpty());
        // skip: a re-release's own exe is left alone, the rest is patched.
        const QByteArray rerelease("game exe, unprotected re-release");
        QVERIFY(write(QStringLiteral("GAME.EXE"), rerelease));
        QVERIFY(write(QStringLiteral("Data/Events.dat"), dat));
        QVERIFY(!rtpApplyFile(patch, dir, &changed, &notes, &err));
        QVERIFY2(err.contains(QLatin1String("GAME.EXE")) && err.contains(QLatin1String("none of the 2 versions")), qPrintable(err));
        notes.clear();
        QVERIFY2(rtpApplyFile(patch, dir, &changed, &notes, &err,
                              {QStringLiteral("game.exe"), QStringLiteral(".\\data\\nope.dat")}),
                 qPrintable(err));
        QCOMPARE(changed, QStringList{QStringLiteral("Data/Events.dat")});
        QCOMPARE(read(QStringLiteral("GAME.EXE")), rerelease);
        QCOMPARE(read(QStringLiteral("Data/Events.dat")), dat11);
        QVERIFY2(notes.join(QLatin1Char('\n')).contains(QLatin1String("GAME.EXE: left alone (skip)")), qPrintable(notes.join(QLatin1Char('\n'))));
        QVERIFY2(notes.join(QLatin1Char('\n')).contains(QLatin1String("skip .\\data\\nope.dat: the patch does not change that file")),
                 qPrintable(notes.join(QLatin1Char('\n'))));
        QCOMPARE(rtpSkipKey(QStringLiteral(".\\DATA\\Events.dat")), QStringLiteral("data/events.dat"));
        // Only skipped files present: nothing to do, not an error.
        {
            QTemporaryDir only;
            QFile g(only.filePath(QStringLiteral("game.exe")));
            QVERIFY(g.open(QIODevice::WriteOnly));
            g.write(rerelease);
            g.close();
            changed.clear();
            QVERIFY2(rtpApplyFile(patch, only.path(), &changed, &notes, &err, {QStringLiteral("GAME.exe")}), qPrintable(err));
            QVERIFY(changed.isEmpty());
        }
        // Nothing the patch knows is there at all.
        QTemporaryDir empty;
        QVERIFY(!rtpApplyFile(patch, empty.path(), &changed, &notes, &err, {}, &mismatch));
        QVERIFY2(err.contains(QLatin1String("none of the files")), qPrintable(err));
        QVERIFY(mismatch);
        // A record that climbs out is refused.
        const QByteArray evil = rtpFile({{"..\\..\\x", "a", "b", rtpLiteralOps("b")}});
        QFile ef(pd.filePath(QStringLiteral("evil.rtp")));
        QVERIFY(ef.open(QIODevice::WriteOnly));
        ef.write(evil);
        ef.close();
        QVERIFY(!rtpApplyFile(ef.fileName(), dir, &changed, &notes, &err, {}, &mismatch));
        QVERIFY(!mismatch);
        // Not a patch at all: broken, not a mismatch.
        QVERIFY(!rtpApplyFile(pd.filePath(QStringLiteral("nope.rtp")), dir, &changed, &notes, &err, {}, &mismatch));
        QVERIFY(!mismatch);
    }

    // trebucket's own patches: made, checked, applied to a copy, compared.
    void patchRoundTrip()
    {
        QTemporaryDir d;
        const QString root = d.path();
        makeTrees(root);
        int files = 0;
        QString err;
        const auto patch = makePatch(root + QStringLiteral("/orig"), root + QStringLiteral("/mod"), {}, &files, &err);
        QVERIFY2(patch, qPrintable(err));
        QCOMPARE(files, 9);
        QVERIFY(patch->contains("GIT binary patch\ndelta "));
        QVERIFY(patch->contains("GIT binary patch\nliteral "));
        QVERIFY(patch->contains("\\ No newline at end of file"));
        QVERIFY2(checkPatch(*patch, root + QStringLiteral("/orig"), root + QStringLiteral("/mod"), {}, &err), qPrintable(err));
        put(root + QStringLiteral("/p.patch"), *patch);
        copyTree(root + QStringLiteral("/orig"), root + QStringLiteral("/work"));
        QStringList changed;
        QVERIFY2(applyPatch(root + QStringLiteral("/p.patch"), 1, root + QStringLiteral("/work"), &changed, &err), qPrintable(err));
        QCOMPARE(filesOf(root + QStringLiteral("/work")), filesOf(root + QStringLiteral("/mod")));
        QCOMPARE(changed.size(), 9);
        // Applied again: nothing matches and nothing changes.
        bool mismatch = false;
        QVERIFY(!applyPatch(root + QStringLiteral("/p.patch"), 1, root + QStringLiteral("/work"), &changed, &err, &mismatch));
        QVERIFY(mismatch);
        QCOMPARE(filesOf(root + QStringLiteral("/work")), filesOf(root + QStringLiteral("/mod")));

        // Two files: --path names it; identical files make no patch.
        const auto one = makePatch(root + QStringLiteral("/orig/text.txt"), root + QStringLiteral("/mod/text.txt"),
                                   QStringLiteral("Docs/README.TXT"), &files, &err);
        QVERIFY2(one && files == 1, qPrintable(err));
        QVERIFY(one->startsWith("diff --git a/Docs/README.TXT b/Docs/README.TXT\n"));
        QVERIFY2(checkPatch(*one, root + QStringLiteral("/orig/text.txt"), root + QStringLiteral("/mod/text.txt"),
                            QStringLiteral("Docs/README.TXT"), &err), qPrintable(err));
        QVERIFY(!checkPatch(*one, root + QStringLiteral("/orig/text.txt"), root + QStringLiteral("/orig/text.txt"),
                            QStringLiteral("Docs/README.TXT"), &err));
        const auto none = makePatch(root + QStringLiteral("/orig/same.txt"), root + QStringLiteral("/mod/same.txt"),
                                    QStringLiteral("same.txt"), &files, &err);
        QVERIFY(none && none->isEmpty() && files == 0);
    }

    // Patches made by git apply here, and trebucket's patches apply with git.
    void patchGitCompat()
    {
        const QString git = gitPath();
        if (git.isEmpty())
            QSKIP("git not installed");
        QTemporaryDir d;
        const QString root = d.path();
        makeTrees(root);
        QProcess p;
        p.setWorkingDirectory(root);
        p.start(git, {QStringLiteral("diff"), QStringLiteral("--no-index"), QStringLiteral("--binary"), QStringLiteral("--full-index"),
                      QStringLiteral("orig"), QStringLiteral("mod")});
        QVERIFY(p.waitForFinished());
        put(root + QStringLiteral("/git.patch"), p.readAllStandardOutput());
        // git's own names are a/orig/… : strip 2. Folders are matched in any case.
        copyTree(root + QStringLiteral("/orig"), root + QStringLiteral("/work"));
        QVERIFY(QDir(root + QStringLiteral("/work")).rename(QStringLiteral("Data"), QStringLiteral("DATA")));
        QStringList changed;
        QString err;
        QVERIFY2(applyPatch(root + QStringLiteral("/git.patch"), 2, root + QStringLiteral("/work"), &changed, &err), qPrintable(err));
        QVERIFY(QDir(root + QStringLiteral("/work")).rename(QStringLiteral("DATA"), QStringLiteral("Data")));
        QCOMPARE(filesOf(root + QStringLiteral("/work")), filesOf(root + QStringLiteral("/mod")));

        // A short index (no --full-index) is still checked by prefix.
        p.start(git, {QStringLiteral("diff"), QStringLiteral("--no-index"), QStringLiteral("--binary"),
                      QStringLiteral("orig/Data/game.exe"), QStringLiteral("mod/Data/game.exe")});
        QVERIFY(p.waitForFinished());
        put(root + QStringLiteral("/short.patch"), p.readAllStandardOutput());
        copyTree(root + QStringLiteral("/orig"), root + QStringLiteral("/work2"));
        QVERIFY2(applyPatch(root + QStringLiteral("/short.patch"), 2, root + QStringLiteral("/work2"), &changed, &err), qPrintable(err));
        QCOMPARE(get(root + QStringLiteral("/work2/Data/game.exe")), get(root + QStringLiteral("/mod/Data/game.exe")));

        // Ours, applied by git.
        int files = 0;
        const auto ours = makePatch(root + QStringLiteral("/orig"), root + QStringLiteral("/mod"), {}, &files, &err);
        QVERIFY2(ours, qPrintable(err));
        put(root + QStringLiteral("/ours.patch"), *ours);
        copyTree(root + QStringLiteral("/orig"), root + QStringLiteral("/work3"));
        p.setWorkingDirectory(root + QStringLiteral("/work3"));
        p.start(git, {QStringLiteral("apply"), root + QStringLiteral("/ours.patch")});
        QVERIFY(p.waitForFinished());
        QVERIFY2(p.exitCode() == 0, p.readAllStandardError().constData());
        QCOMPARE(filesOf(root + QStringLiteral("/work3")), filesOf(root + QStringLiteral("/mod")));
    }

    void patchApplyRules()
    {
        QTemporaryDir d;
        const QString w = d.filePath(QStringLiteral("w")), pp = d.filePath(QStringLiteral("x.patch"));
        const auto apply = [&](const QByteArray &patch, QString *err, int strip = 1) {
            put(pp, patch);
            QStringList changed;
            return applyPatch(pp, strip, w, &changed, err);
        };
        QString err;
        QByteArray body;
        for (int i = 1; i <= 20; ++i)
            body += "row " + QByteArray::number(i) + '\n';
        put(w + QStringLiteral("/A.txt"), body);
        put(w + QStringLiteral("/B.txt"), "keep\n");

        // At an offset: three lines were added at the top since the patch was made.
        put(w + QStringLiteral("/A.txt"), "x\ny\nz\n" + body);
        QVERIFY2(apply("--- a/a.txt\n+++ b/a.txt\n@@ -9,3 +9,3 @@\n row 9\n-row 10\n+ROW 10\n row 11\n", &err), qPrintable(err));
        QVERIFY(get(w + QStringLiteral("/A.txt")).contains("row 9\nROW 10\nrow 11\n"));

        // All or nothing: the second file fails, so the first is not written either.
        const QByteArray before = get(w + QStringLiteral("/A.txt"));
        QVERIFY(!apply("--- a/A.txt\n+++ b/A.txt\n@@ -1,2 +1,2 @@\n-x\n+X\n y\n"
                       "--- a/B.txt\n+++ b/B.txt\n@@ -1 +1 @@\n-other\n+changed\n", &err));
        QVERIFY2(err.contains(QLatin1String("B.txt")) && err.contains(QLatin1String("does not match")), qPrintable(err));
        QCOMPARE(get(w + QStringLiteral("/A.txt")), before);
        QVERIFY(!QDir(w).entryList(QDir::Files).join(QLatin1Char(',')).contains(QLatin1String("~")));

        // A hunk at line 1 must match at the top, not further down.
        put(w + QStringLiteral("/C.txt"), "a\nb\nhead\nc\n");
        QVERIFY(!apply("--- a/C.txt\n+++ b/C.txt\n@@ -1,2 +1,2 @@\n-head\n+HEAD\n c\n", &err));

        // Paths may not leave the work dir; quoted names are read.
        QVERIFY(!apply("--- a/../evil\n+++ b/../evil\n@@ -0,0 +1 @@\n+x\n", &err));
        QVERIFY(!apply("diff --git a/x b/x\nnew file mode 100644\n--- /dev/null\n+++ \"b/\\056\\056/evil\"\n@@ -0,0 +1 @@\n+x\n", &err));
        QVERIFY(!QFile::exists(d.filePath(QStringLiteral("evil"))));
        QVERIFY2(apply("diff --git \"a/sp ace\\tx\" \"b/sp ace\\tx\"\nnew file mode 100755\n--- /dev/null\n+++ \"b/sp ace\\tx\"\n"
                       "@@ -0,0 +1 @@\n+tab\n", &err), qPrintable(err));
        QCOMPARE(get(w + QStringLiteral("/sp ace\tx")), QByteArray("tab\n"));
        QVERIFY(QFileInfo(w + QStringLiteral("/sp ace\tx")).isExecutable());

        // New files must not exist; a deleted file must match; renames move.
        QVERIFY(!apply("diff --git a/B.txt b/B.txt\nnew file mode 100644\n--- /dev/null\n+++ b/B.txt\n@@ -0,0 +1 @@\n+x\n", &err));
        QVERIFY2(err.contains(QLatin1String("already exists")), qPrintable(err));
        QVERIFY(!apply("diff --git a/B.txt b/B.txt\ndeleted file mode 100644\n--- a/B.txt\n+++ /dev/null\n@@ -1 +0,0 @@\n-nope\n", &err));
        QVERIFY2(apply("diff --git a/B.txt b/sub/C2.txt\nsimilarity index 80%\nrename from B.txt\nrename to sub/C2.txt\n"
                       "--- a/B.txt\n+++ b/sub/C2.txt\n@@ -1 +1 @@\n-keep\n+kept\n", &err), qPrintable(err));
        QVERIFY(!QFile::exists(w + QStringLiteral("/B.txt")));
        QCOMPARE(get(w + QStringLiteral("/sub/C2.txt")), QByteArray("kept\n"));
        QVERIFY2(apply("diff --git a/sub/C2.txt b/sub/C2.txt\ndeleted file mode 100644\n--- a/sub/C2.txt\n+++ /dev/null\n"
                       "@@ -1 +0,0 @@\n-kept\n", &err), qPrintable(err));
        QVERIFY(!QFile::exists(w + QStringLiteral("/sub/C2.txt")));

        // Binary: checked by hash before; a patch without data is refused.
        put(w + QStringLiteral("/bin"), QByteArray("\0abc", 4));
        put(d.filePath(QStringLiteral("o.bin")), QByteArray("\0xyz", 4));
        put(d.filePath(QStringLiteral("m.bin")), QByteArray("\0xyz!", 5));
        int files = 0;
        const auto bp = makePatch(d.filePath(QStringLiteral("o.bin")), d.filePath(QStringLiteral("m.bin")), QStringLiteral("bin"), &files, &err);
        QVERIFY2(bp && bp->contains("GIT binary patch"), qPrintable(err));
        QVERIFY(!apply(*bp, &err));
        QVERIFY2(err.contains(QLatin1String("not the file")), qPrintable(err));
        QCOMPARE(get(w + QStringLiteral("/bin")), QByteArray("\0abc", 4));
        QVERIFY(!apply("diff --git a/bin b/bin\nindex 1234567..89abcde 100644\nBinary files a/bin and b/bin differ\n", &err));
        QVERIFY2(err.contains(QLatin1String("--binary")), qPrintable(err));
        QVERIFY(!apply("diff --git a/bin b/bin\nGIT binary patch\nliteral 5\nzcmZpb000310RR91\n\n", &err));
        QVERIFY2(err.contains(QLatin1String("damaged")), qPrintable(err));

        // Not a patch at all.
        QVERIFY(!apply("hello\n", &err));
        QVERIFY2(err.contains(QLatin1String("no patch found")), qPrintable(err));
        QVERIFY(!apply("--- a/A.txt\n+++ b/A.txt\n@@ -1,3 +1,3 @@\n x\n-y\n", &err));
        QVERIFY2(err.contains(QLatin1String("cut short")), qPrintable(err));
    }

    // Kept builds: what a launch compares, and what prune and remove do.
    void keptBuild()
    {
        QTemporaryDir root;
        const QString gdir = root.path() + QStringLiteral("/game");
        QDir().mkpath(gdir);
        QVERIFY(writeZip(gdir + QStringLiteral("/base.zip"), {{"game.dat", 'f', "base"}, {"cfg.ini", 'f', "a=1"}}));
        put(gdir + QStringLiteral("/mod/tool"), "tool 1");
        put(gdir + QStringLiteral("/mod/log.txt"), "log");
        put(gdir + QStringLiteral("/mod2/extra"), "x");
        const auto writeDoc = [&](const char *layers) {
            put(gdir + QStringLiteral("/trebucket.json"),
                QStringLiteral(R"({"schema":1,"id":"kb","title":"KB","versions":[{"id":"main","runner":"native","executable":"./x","keepBuild":true,"workRoot":"%1","source":{"type":"layers","layers":[%2]}}]})")
                    .arg(root.path() + QStringLiteral("/work"), QLatin1String(layers))
                    .toUtf8());
        };
        const char *two = R"({"type":"archive","path":"base.zip"},{"type":"folder","path":"mod","track":["tool"]})";
        writeDoc(two);
        Game g = Game::load(gdir);
        QVERIFY2(g.loadError.isEmpty(), qPrintable(g.loadError));
        Version v = *g.version(QStringLiteral("main"));
        QCOMPARE(trackedFiles(gdir + QStringLiteral("/mod"), v.layers.at(1)), QStringList{QStringLiteral("tool")});
        Layer all = v.layers.at(1);
        all.track.clear();
        all.exclude = {QStringLiteral("*.txt")};
        QCOMPARE(trackedFiles(gdir + QStringLiteral("/mod"), all), QStringList{QStringLiteral("tool")});

        const QString dir = keptBuildDir(g, v);
        QCOMPARE(dir, root.path() + QStringLiteral("/work/kb@main"));
        QVERIFY(!checkBuild(g, v, true).exists);
        QVERIFY(missingSourcesForLaunch(g, v).isEmpty());

        // A finished build, as a session records it: folder files hashed.
        const auto record = [&] {
            QDir().mkpath(dir);
            put(dir + QStringLiteral(".manifest"), "{}");
            BuildRecord r;
            r.dir = dir;
            r.gameFolder = gdir;
            r.gameId = g.id();
            r.version = v.id;
            r.built = QDateTime::currentDateTime().toString(Qt::ISODate);
            r.complete = true;
            r.recipe = buildRecipe(g, v);
            r.sources = snapshotSources(g, v);
            for (SourceStamp &s : r.sources)
                for (auto it = s.files.begin(); it != s.files.end(); ++it)
                    it->hash = QString::fromLatin1(hashFile(s.path + QLatin1Char('/') + it.key()));
            QString err;
            QVERIFY2(r.save(&err), qPrintable(err));
        };
        record();
        {
            const BuildCheck c = checkBuild(g, v, true);
            QVERIFY(c.exists && c.complete);
            QVERIFY2(c.reusable(), qPrintable(c.changes.join(QLatin1String("; "))));
            const auto back = BuildRecord::load(dir);
            QVERIFY(back);
            QCOMPARE(back->sources.size(), 2);
            QCOMPARE(back->sources.at(1).files.keys(), QStringList{QStringLiteral("tool")});
        }

        // Untracked files never count; a touched file with the same content
        // is unsure by stat and the same by hash.
        put(gdir + QStringLiteral("/mod/log.txt"), "a longer log");
        QVERIFY(checkBuild(g, v, true).reusable());
        {
            QFile f(gdir + QStringLiteral("/mod/tool"));
            QVERIFY(f.open(QIODevice::ReadWrite));
            QVERIFY(f.setFileTime(QDateTime::currentDateTime().addSecs(-3600), QFileDevice::FileModificationTime));
        }
        QVERIFY(!checkBuild(g, v, false).unsure.isEmpty());
        QVERIFY(checkBuild(g, v, true).reusable());
        put(gdir + QStringLiteral("/mod/tool"), "tool 2");
        {
            const BuildCheck c = checkBuild(g, v, true);
            QVERIFY(!c.reusable());
            QVERIFY2(c.changes.join(QLatin1Char(';')).contains(QLatin1String("tool changed")), qPrintable(c.changes.join(QLatin1Char(';'))));
        }
        record();

        // A missing source: usable, with a warning first.
        QVERIFY(QFile::rename(gdir + QStringLiteral("/base.zip"), gdir + QStringLiteral("/base.zip.away")));
        {
            const BuildCheck c = checkBuild(g, v, true);
            QVERIFY(c.usable());
            QCOMPARE(c.missing, QStringList{gdir + QStringLiteral("/base.zip")});
            QCOMPARE(missingSourcesForLaunch(g, v), c.missing);
        }
        QVERIFY(QFile::rename(gdir + QStringLiteral("/base.zip.away"), gdir + QStringLiteral("/base.zip")));
        QVERIFY(checkBuild(g, v, true).reusable());

        // Layers added or removed, and the settings that shape the build.
        writeDoc(R"({"type":"archive","path":"base.zip"},{"type":"folder","path":"mod","track":["tool"]},{"type":"folder","path":"mod2"})");
        g = Game::load(gdir);
        v = *g.version(QStringLiteral("main"));
        QVERIFY(checkBuild(g, v, true).changes.join(QLatin1Char(';')).contains(QLatin1String("was added")));
        writeDoc(R"({"type":"archive","path":"base.zip"})");
        g = Game::load(gdir);
        v = *g.version(QStringLiteral("main"));
        QVERIFY(checkBuild(g, v, true).changes.join(QLatin1Char(';')).contains(QLatin1String("was removed")));
        writeDoc(R"({"type":"archive","path":"base.zip"},{"type":"folder","path":"mod","track":["tool"],"into":"sub"})");
        g = Game::load(gdir);
        v = *g.version(QStringLiteral("main"));
        QCOMPARE(checkBuild(g, v, true).changes, QStringList{QStringLiteral("the build settings changed")});
        // Two layers of one folder, each with its own files.
        writeDoc(R"({"type":"folder","path":"mod","include":["tool"]},{"type":"folder","path":"mod","include":["*.txt"],"into":"sub"})");
        g = Game::load(gdir);
        v = *g.version(QStringLiteral("main"));
        record();
        {
            const BuildCheck c = checkBuild(g, v, false);
            QVERIFY2(c.reusable(), qPrintable(c.changes.join(QLatin1String("; "))));
            for (const SourceStamp &s : c.now)
                QVERIFY(!s.files.isEmpty() && !s.files.first().hash.isEmpty());   // carried over
        }
        writeDoc(R"({"type":"folder","path":"mod","include":["tool"]})");
        g = Game::load(gdir);
        v = *g.version(QStringLiteral("main"));
        QVERIFY(checkBuild(g, v, true).changes.join(QLatin1Char(';')).contains(QLatin1String("was removed")));

        writeDoc(two);
        g = Game::load(gdir);
        v = *g.version(QStringLiteral("main"));
        record();
        QVERIFY(checkBuild(g, v, true).reusable());

        // An unfinished build is never reused.
        {
            auto r = *BuildRecord::load(dir);
            r.complete = false;
            QVERIFY(r.save());
            QVERIFY(!checkBuild(g, v, true).usable());
            r.complete = true;
            QVERIFY(r.save());
        }

        // Listing, pruning and removal.
        const QStringList roots{root.path() + QStringLiteral("/work")};
        QList<BuildInfo> bs = listBuilds(roots);
        QCOMPARE(bs.size(), 1);
        QCOMPARE(bs.first().status, QStringLiteral("current"));
        QVERIFY(pruneBuilds(roots, 1).removed.isEmpty());  // built just now
        {
            auto r = *BuildRecord::load(dir);
            r.lastLaunch = QDateTime::currentDateTime().addMonths(-4).toString(Qt::ISODate);
            QVERIFY(r.save());
        }
        QVERIFY(pruneBuilds(roots, 0).removed.isEmpty());
        QVERIFY(pruneBuilds(roots, 183).removed.isEmpty());
        QVERIFY(pruneBuilds(roots, 91, dir).removed.isEmpty());
        QCOMPARE(pruneBuilds(roots, 91, QString(), true).removed, QStringList{dir});
        QVERIFY(QFileInfo(dir).isDir());
        {
            const auto lock = lockBuild(dir, 0);
            QVERIFY(lock);
            QVERIFY(pruneBuilds(roots, 91).removed.isEmpty());
            QString err;
            QVERIFY(!removeBuild(dir, roots.first(), false, &err));
            QVERIFY(err.contains(QLatin1String("in use")));
        }
        put(dir + QStringLiteral(".session.json"), "{}");
        QCOMPARE(listBuilds(roots).first().status, QStringLiteral("unsaved"));
        QVERIFY(pruneBuilds(roots, 91).removed.isEmpty());
        QFile::remove(dir + QStringLiteral(".session.json"));
        QCOMPARE(pruneBuilds(roots, 91).removed, QStringList{dir});
        QVERIFY(!QFileInfo::exists(dir));
        QVERIFY(!QFileInfo::exists(buildRecordPath(dir)));
        QVERIFY(!QFileInfo::exists(dir + QStringLiteral(".manifest")));
        QVERIFY(listBuilds(roots).isEmpty());
    }

    // The heartbeat keeps the lock's beat fresh and notices when another
    // machine rewrote the file (it judged this session stale and took over).
    void runLockBeat()
    {
        QTemporaryDir d;
        RunLock::setBeatIntervalForTest(50);
        const QString path = d.path() + QStringLiteral("/.trebucket.lock");
        {
            QString err;
            auto lock = RunLock::acquire(d.path(), QStringLiteral("main"), &err);
            QVERIFY2(lock, qPrintable(err));
            const qint64 first = QJsonDocument::fromJson(get(path)).object().value(QLatin1String("beat")).toInteger();
            QVERIFY(first > 0);
            QTest::qWait(200);
            QVERIFY(!lock->lost());
            QVERIFY(QJsonDocument::fromJson(get(path)).isObject());  // rewrites stay whole

            // The other machine writes its own record over ours.
            QFile f(path);
            QVERIFY(f.open(QIODevice::WriteOnly | QIODevice::Truncate));
            f.write(QStringLiteral(R"({"version":"main","pid":7,"host":"otherbox","machine":"x","token":"theirs","beat":%1})")
                        .arg(QDateTime::currentSecsSinceEpoch()).toUtf8());
            f.close();
            QTRY_VERIFY_WITH_TIMEOUT(lock->lost(), 2000);
            QVERIFY(lock->lostTo().contains(QLatin1String("otherbox")));
        }
        // A lost lock is left as the other machine wrote it.
        QVERIFY(get(path).contains("otherbox"));
        RunLock::setBeatIntervalForTest(RunLock::kBeatSeconds * 1000);
    }

    void patchFilesList()
    {
        QTemporaryDir d;
        const QString pp = d.filePath(QStringLiteral("x.patch"));
        put(pp, "diff --git a/x/old.txt b/x/new.txt\nrename from x/old.txt\nrename to x/new.txt\n"
                "diff --git a/x/add.txt b/x/add.txt\nnew file mode 100644\n--- /dev/null\n+++ b/x/add.txt\n@@ -0,0 +1 @@\n+a\n"
                "diff --git a/x/del.txt b/x/del.txt\ndeleted file mode 100644\n--- a/x/del.txt\n+++ /dev/null\n@@ -1 +0,0 @@\n-a\n");
        QString err;
        const auto pf = patchFiles(pp, 2, &err);
        QVERIFY2(pf, qPrintable(err));
        QCOMPARE(pf->files, (QStringList{QStringLiteral("old.txt"), QStringLiteral("new.txt"), QStringLiteral("add.txt"), QStringLiteral("del.txt")}));
        QCOMPARE(pf->created, (QSet<QString>{QStringLiteral("new.txt"), QStringLiteral("add.txt")}));
        QCOMPARE(pf->deleted, (QSet<QString>{QStringLiteral("old.txt"), QStringLiteral("del.txt")}));
        QVERIFY(!patchFiles(pp, 3, &err));
    }
};

// As the program selfAfterUpgrade() starts: says where it is, twice.
static int printSelf()
{
    const auto say = [] {
        const QByteArray l = selfExecutable().toUtf8() + '\n';
        return ::write(1, l.constData(), size_t(l.size())) == l.size();
    };
    char c;
    return say() && ::read(0, &c, 1) == 1 && say() ? 0 : 1;
}

int main(int argc, char **argv)
{
    if (qEnvironmentVariableIsSet("TB_TEST_PRINT_SELF"))
        return printSelf();
    QCoreApplication app(argc, argv);
    TestCore tc;
    QTEST_SET_MAIN_SOURCE_PATH
    return QTest::qExec(&tc, argc, argv);
}
#include "test_core.moc"
